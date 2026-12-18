#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Installed outside the checkout. One scan, one D job at a time."""
import fcntl
import json
from pathlib import Path
import re
import subprocess
import tempfile

OWNER = 'James7zy'
REPO = OWNER + '/hypervisor'
BASE = Path(__file__).resolve().parent
GH = ['gh', 'api', '--hostname', 'github.com']


def api(path, **fields):
    args = GH + [f'/repos/{REPO}/{path}']
    for key, value in fields.items():
        args.extend(['-f', f'{key}={value}'])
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
    return isinstance(value, str) and re.fullmatch('[0-9a-f]{40}', value)


def approved(number, head):
    # Comments do not replace a review decision; dismissal or changes requested do.
    decision = None
    for review in pages(f'pulls/{number}/reviews'):
        if (review['user']['login'] == OWNER and review['commit_id'] == head
                and review['state'] in ('APPROVED', 'DISMISSED', 'CHANGES_REQUESTED')):
            decision = review['state']
    return decision == 'APPROVED'


def target(run):
    head = run['head_sha']
    source = run['head_repository']['full_name']
    if run['event'] in ('push', 'workflow_dispatch'):
        if source != REPO or run['head_branch'] != 'develop':
            return None
        if (run['event'] == 'workflow_dispatch'
                and api('git/ref/heads/develop')['object']['sha'] != head):
            return None
        return head, 'refs/heads/develop'
    if run['event'] != 'pull_request':
        return None

    prs = run['pull_requests']
    if not prs:  # GitHub can omit the association for fork heads.
        prs = [pr for pr in pages(f'commits/{head}/pulls')
               if pr['state'] == 'open' and pr['head']['sha'] == head
               and pr['base']['ref'] == 'develop']
    if len(prs) != 1 or not positive(prs[0]['number']):
        return None
    number = prs[0]['number']
    pr = api(f'pulls/{number}')
    if (pr['number'] != number or pr['state'] != 'open' or pr['base']['ref'] != 'develop'
            or pr['base']['repo']['full_name'] != REPO or pr['head']['sha'] != head
            or pr['head']['repo']['full_name'] != source or not valid_sha(pr['merge_commit_sha'])):
        return None
    if not (source == REPO and pr['user']['login'] == OWNER) and not approved(number, head):
        return None
    return pr['merge_commit_sha'], f'refs/pull/{number}/merge'


def waiting_sha(run_id, attempt, head):
    run = api(f'actions/runs/{run_id}')
    if (run['id'] != run_id or run['run_attempt'] != attempt or run['head_sha'] != head
            or run['path'] != '.github/workflows/ci.yml' or run['name'] != 'Hypervisor CI'
            or run['repository']['full_name'] != REPO or run['status'] != 'in_progress'):
        return None
    jobs = [job for job in pages(f'actions/runs/{run_id}/attempts/{attempt}/jobs', 'jobs')
            if job['name'] == 'Intel VMX (KVM)']
    if len(jobs) != 1:
        return None
    job = jobs[0]
    if (not positive(job['id']) or job['status'] != 'in_progress' or job['run_id'] != run_id
            or job['run_attempt'] != attempt or job['head_sha'] != head):
        return None
    result = target(run)
    if result:
        # For PRs the run/head SHA is not the event's synthetic merge SHA.
        sha, ref = result
        if any(step['status'] == 'in_progress' and step['name'] == f'Wait for D on {sha} ({ref})'
               for step in job['steps']):
            return sha
    return None


def run_vmx(sha):
    # No checkout, extraction, token or ref in the SSH command. Keep raw output local.
    with tempfile.TemporaryFile(dir=BASE) as archive:
        subprocess.run(['curl', '-q', '-fsS', '--proto', '=https', '--max-time', '90',
                        '--max-filesize', '67108864', f'https://codeload.github.com/{REPO}/tar.gz/{sha}'],
                       stdout=archive, check=True, timeout=100)
        if not archive.tell():
            raise OSError('Empty archive')
        archive.seek(0)
        with tempfile.NamedTemporaryFile(dir=BASE / 'accept', prefix=f'vmx-{sha}-',
                                         suffix='.log', delete=False) as log:
            print(f'D log: {log.name}', flush=True)
            return subprocess.run(['ssh', '-T', '-o', 'BatchMode=yes', '-o', 'ForwardAgent=no',
                                   'D', '~/Music/hv-artifacts/intel-vmx-ci/run-vmx'],
                                  stdin=archive, stdout=log, stderr=subprocess.STDOUT,
                                  timeout=660).returncode


def process_run(run):
    run_id, attempt, head = run['id'], run['run_attempt'], run['head_sha']
    if not positive(run_id) or not positive(attempt) or not valid_sha(head):
        return
    sha = waiting_sha(run_id, attempt, head)
    if not sha:
        return
    context = f'vmx-d/{run_id}/{attempt}'
    if any(status['context'] == context and status['creator']['login'] == OWNER
           and status['state'] in ('success', 'failure', 'error')
           for status in pages(f'commits/{sha}/statuses')):
        return
    print(f'{context}: {sha}', flush=True)
    try:
        rc = run_vmx(sha)
    except (OSError, subprocess.SubprocessError):
        rc = 255
    state = {0: 'success', 1: 'failure'}.get(rc, 'error')
    if state == 'success' and waiting_sha(run_id, attempt, head) != sha:
        return
    api(f'statuses/{sha}', state=state, context=context, description='D: Intel VMX (KVM) test-x86')


def main():
    # Serialize timer/manual invocations as well as sharing D with the other gates.
    with (BASE / 'vmx.lock').open('a') as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            return
        if subprocess.check_output(GH + ['/user', '--jq', '.login'], timeout=30).strip() != OWNER.encode():
            raise SystemExit('Expected the repository owner as gh operator')
        runs = list(pages('actions/workflows/ci.yml/runs?status=in_progress', 'workflow_runs'))
        for index in (0, 1):
            with (BASE / f'slot{index}.lock').open('a') as slot:
                try:
                    fcntl.flock(slot, fcntl.LOCK_EX | fcntl.LOCK_NB)
                except BlockingIOError:
                    continue
                for run in reversed(runs):
                    try:
                        process_run(run)
                    except (KeyError, TypeError, ValueError, OSError, subprocess.SubprocessError) as exc:
                        print(f'Skipped run: {type(exc).__name__}', flush=True)
                return


if __name__ == '__main__':
    main()
