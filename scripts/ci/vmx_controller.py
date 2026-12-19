#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Installed outside the checkout. One scan, one ephemeral D runner at a time.

Trusted runs are pushes to develop or owner workflow_dispatch runs of the base
ci.yml. All active repository runs are scanned, and any queued job whose
nonempty labels are a subset of RUNNER_LABELS blocks launch unless it is the
trusted Intel VMX candidate. The queue is rescanned before JIT creation. A job
queued after that final scan can still claim the runner: cross-workflow TOCTOU
is unavoidable, so keep the runner labels restricted.
"""
import fcntl
import json
from pathlib import Path
import re
import secrets
import subprocess

OWNER = 'James7zy'
REPO = OWNER + '/hypervisor'
BASE = Path(__file__).resolve().parent
GH = ['gh', 'api', '--hostname', 'github.com']
WORKFLOW = '.github/workflows/ci.yml'
WORKFLOW_NAME = 'Hypervisor CI'
JOB_NAME = 'Intel VMX (KVM)'
RUNNER_LABELS = ('self-hosted', 'linux', 'x64', 'intel-vmx')
RUNNER_LABEL_SET = {label.lower() for label in RUNNER_LABELS}
RUN_STATUSES = ('queued', 'in_progress', 'waiting', 'requested', 'pending')
RUNNER_CMD = '~/Music/hv-artifacts/intel-vmx-ci/isolated-runner run'
SSH = ['ssh', '-T', '-o', 'BatchMode=yes', '-o', 'ForwardAgent=no', 'D', RUNNER_CMD]
RUN_TIMEOUT = 1700


def api(path, data=None, integer=None, method=None):
    args = GH + [f'/repos/{REPO}/{path}']
    if method:
        args += ['--method', method]
    for key, value in (data or {}).items():
        if isinstance(value, (list, tuple)):
            for item in value:
                args += ['-f', f'{key}[]={item}']
        else:
            args += ['-f', f'{key}={value}']
    for key, value in (integer or {}).items():
        args += ['-F', f'{key}={value}']
    return json.loads(subprocess.check_output(args, timeout=30))


def pages(path, key=None):
    separator = '&' if '?' in path else '?'
    page = 1
    while True:
        data = api(f'{path}{separator}per_page=100&page={page}')
        items = data[key] if key else data
        yield from items
        if len(items) < 100:
            return
        page += 1


def positive(value):
    return type(value) is int and value > 0


def valid_sha(value):
    return isinstance(value, str) and re.fullmatch('[0-9a-f]{40}', value) is not None


def login(entity):
    return entity.get('login') if isinstance(entity, dict) else None


def full_name(repo):
    return repo.get('full_name') if isinstance(repo, dict) else None


def trusted_run(run):
    if not isinstance(run, dict):
        return False
    if (not positive(run.get('id')) or not positive(run.get('run_attempt'))
            or not valid_sha(run.get('head_sha'))):
        return False
    if (run.get('path') != WORKFLOW or run.get('name') != WORKFLOW_NAME
            or run.get('status') not in ('queued', 'in_progress')):
        return False
    if full_name(run.get('repository')) != REPO or full_name(run.get('head_repository')) != REPO:
        return False
    if run.get('event') == 'push':
        return run.get('head_branch') == 'develop'
    if run.get('event') == 'workflow_dispatch':
        branch = run.get('head_branch')
        return login(run.get('actor')) == OWNER and isinstance(branch, str) and bool(branch)
    return False


def labels_of(job):
    labels = job.get('labels') if isinstance(job, dict) else None
    if not isinstance(labels, list) or not all(isinstance(label, str) for label in labels):
        return set()
    return {label.lower() for label in labels}


def candidate_job(run, job):
    return (job.get('name') == JOB_NAME and job.get('status') == 'queued'
            and labels_of(job) == set(RUNNER_LABELS)
            and job.get('run_id') == run['id'] and job.get('run_attempt') == run['run_attempt']
            and job.get('head_sha') == run['head_sha'])


def fetch_jobs(run_id, attempt):
    jobs = {}
    duplicates = set()
    for job in pages(f'actions/runs/{run_id}/attempts/{attempt}/jobs', 'jobs'):
        if not isinstance(job, dict):
            continue
        job_id = job.get('id')
        if not positive(job_id):
            continue
        if job_id in jobs:
            duplicates.add(job_id)
        else:
            jobs[job_id] = job
    return [job for job_id, job in jobs.items() if job_id not in duplicates]


def find_queued():
    runs = {}
    duplicates = set()
    for status in RUN_STATUSES:
        for run in pages(f'actions/runs?status={status}', 'workflow_runs'):
            if not isinstance(run, dict):
                continue
            run_id = run.get('id')
            if not positive(run_id):
                continue
            if run_id in runs or run_id in duplicates:
                duplicates.add(run_id)
            else:
                runs[run_id] = run
    for run_id in duplicates:
        runs.pop(run_id, None)
    if duplicates:
        return None

    candidates = []
    unsafe = []
    for run in runs.values():
        if not (positive(run.get('run_attempt')) and valid_sha(run.get('head_sha'))):
            unsafe.append((run, None))
            continue
        trusted = trusted_run(run)
        for job in fetch_jobs(run['id'], run['run_attempt']):
            if job.get('status') != 'queued':
                continue
            labels = labels_of(job)
            if not labels or not labels <= RUNNER_LABEL_SET:
                continue
            if trusted and candidate_job(run, job):
                candidates.append((run, job))
            else:
                unsafe.append((run, job))
    if unsafe or not candidates:
        return None
    return min(candidates, key=lambda pair: (pair[0]['id'], pair[1]['id']))


def generate_jitconfig(run, job):
    name = f"vmx-{run['id']}-{run['run_attempt']}-{run['head_sha'][:12]}-{secrets.token_hex(4)}"
    response = api('actions/runners/generate-jitconfig',
                   data={'name': name,
                         'labels': list(RUNNER_LABELS),
                         'work_folder': '_work'},
                   integer={'runner_group_id': 1},
                   method='POST')
    if not isinstance(response, dict):
        raise ValueError('Invalid JIT config response')
    jit = response.get('encoded_jit_config')
    if not isinstance(jit, str) or not jit or '\n' in jit or '\r' in jit:
        raise ValueError('Invalid JIT config')
    return jit


def run_runner(run, jit):
    directory = BASE / 'accept'
    directory.mkdir(parents=True, exist_ok=True)
    log_path = directory / f"vmx-{run['head_sha']}-{run['id']}-{run['run_attempt']}.log"
    print(f'D log: {log_path}', flush=True)
    with log_path.open('ab') as log:
        try:
            result = subprocess.run(SSH, input=(jit + '\n').encode(),
                                    stdout=log, stderr=subprocess.STDOUT,
                                    timeout=RUN_TIMEOUT, check=False)
        except subprocess.TimeoutExpired:
            return 124
    return result.returncode


def job_status(run, job):
    found = [item for item in fetch_jobs(run['id'], run['run_attempt'])
             if item.get('id') == job['id']]
    if len(found) != 1:
        return None
    return found[0].get('status')


def process_selected(run, job):
    try:
        selected = find_queued()
    except (OSError, subprocess.SubprocessError, ValueError, KeyError, TypeError) as exc:
        print(f'Queue recheck failed: {type(exc).__name__}', flush=True)
        return
    if (not selected or selected[0].get('id') != run.get('id')
            or selected[0].get('run_attempt') != run.get('run_attempt')
            or selected[0].get('head_sha') != run.get('head_sha')
            or selected[1].get('id') != job.get('id')):
        print('Queue changed; skip launch', flush=True)
        return
    try:
        jit = generate_jitconfig(run, job)
    except (OSError, subprocess.SubprocessError, ValueError, KeyError, TypeError) as exc:
        print(f'JIT config failed: {type(exc).__name__}', flush=True)
        return
    print(f"Intel VMX job {job['id']} on run {run['id']} attempt {run['run_attempt']} "
          f"({run['head_sha']})", flush=True)
    try:
        rc = run_runner(run, jit)
    except (OSError, subprocess.SubprocessError) as exc:
        print(f'Runner failed: {type(exc).__name__}', flush=True)
        rc = 255
    finally:
        jit = ''
    if rc:
        print(f'Runner exited with rc={rc}', flush=True)
    try:
        status = job_status(run, job)
    except (OSError, subprocess.SubprocessError, ValueError, KeyError, TypeError) as exc:
        print(f'Job verify failed: {type(exc).__name__}', flush=True)
        return
    if status == 'queued':
        print('VMX job still queued; retry next tick', flush=True)
    elif status:
        print(f'VMX job status: {status}', flush=True)
    else:
        print('VMX job state unavailable', flush=True)


def main():
    # Serialize timer/manual invocations as well as sharing D with the other gates.
    with (BASE / 'vmx.lock').open('a') as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            return
        if subprocess.check_output(GH + ['/user', '--jq', '.login'], timeout=30).strip() != OWNER.encode():
            raise SystemExit('Expected the repository owner as gh operator')
        for index in (0, 1):
            with (BASE / f'slot{index}.lock').open('a') as slot:
                try:
                    fcntl.flock(slot, fcntl.LOCK_EX | fcntl.LOCK_NB)
                except BlockingIOError:
                    continue
                try:
                    selected = find_queued()
                    if selected:
                        process_selected(*selected)
                except (KeyError, TypeError, ValueError, OSError, subprocess.SubprocessError) as exc:
                    print(f'Skipped tick: {type(exc).__name__}', flush=True)
                return


if __name__ == '__main__':
    main()
