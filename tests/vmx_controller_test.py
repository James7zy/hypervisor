#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""离线验证 VMX 调度、JIT 请求与一次性 runner；不访问 GitHub 或 D。"""
import contextlib
import fcntl
import io
import json
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch
from urllib.parse import parse_qs

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts/ci'))
import vmx_controller as controller

OWNER = {'login': 'James7zy'}
OTHER = {'login': 'contributor'}
REPO = {'full_name': 'James7zy/hypervisor'}
FORK = {'full_name': 'other/hypervisor'}
HEAD = 'a' * 40
TOKEN = 'JITSECRET+/=token'


def make_run(**overrides):
    run = dict(id=42, run_attempt=2, event='push', status='in_progress',
               path='.github/workflows/ci.yml', name='Hypervisor CI',
               head_branch='develop', head_sha=HEAD, actor=OWNER,
               repository=REPO, head_repository=REPO, pull_requests=[])
    run.update(overrides)
    return run


def make_job(run, **overrides):
    job = dict(id=99, name='Intel VMX (KVM)', status='queued', head_sha=run['head_sha'],
               run_id=run['id'], run_attempt=run['run_attempt'],
               labels=['self-hosted', 'linux', 'x64', 'intel-vmx'])
    job.update(overrides)
    return job


class WorkflowTest(unittest.TestCase):
    def test_vmx_job_runs_on_isolated_runner(self):
        workflow = (ROOT / '.github/workflows/ci.yml').read_text()
        job = re.split(r'\n  \S', workflow.split('\n  vmx:\n', 1)[1], 1)[0]
        self.assertIn('name: Intel VMX (KVM)', job)
        self.assertIn('runs-on: [self-hosted, linux, x64, intel-vmx]', job)
        self.assertIn('timeout-minutes: 30', job)
        self.assertIn('X86: vmx', job)
        self.assertIn("github.event_name == 'push' && github.ref == 'refs/heads/develop'", job)
        self.assertIn("github.event_name == 'workflow_dispatch' && github.actor == 'James7zy'", job)
        self.assertNotRegex(job, r'(?m)^    (environment|permissions):')
        self.assertIn('steps: *x86_steps', job)
        self.assertNotIn('vmx-d/', workflow)
        self.assertNotIn('gh api', workflow)

    def test_shared_x86_steps_keep_backends_separate(self):
        workflow = (ROOT / '.github/workflows/ci.yml').read_text()
        self.assertIn('steps: &x86_steps', workflow)
        self.assertIn("if: env.X86 == 'vmx'", workflow)
        self.assertIn("if: env.X86 == 'svm'", workflow)
        self.assertIn('persist-credentials: false', workflow)
        self.assertIn('if [[ "$X86" == vmx && -f "/opt/ci-sources/$archive" ]]; then', workflow)
        self.assertIn('/opt/ci-sources/$archive', workflow)
        self.assertIn('curl --retry 3 -fsSLO "https://download.qemu.org/$archive"', workflow)
        self.assertIn('echo "$QEMU_SHA256  $archive" | sha256sum -c -', workflow)
        self.assertIn('git apply "$GITHUB_WORKSPACE/.github/patches/qemu-$QEMU_VERSION-x86.patch"', workflow)
        self.assertIn('make ARCH=x86 CONFIG=hypervisor/arch/x86/configs/qemu_pc_defconfig X86="$X86" test-x86', workflow)
        self.assertNotIn('X86=svm test-x86', workflow)
        self.assertNotIn('X86=vmx test-x86', workflow)

    def test_isolated_runner_reads_jit_from_stdin(self):
        script = (ROOT / 'scripts/ci/isolated-runner').read_text()
        self.assertIn('ACTIONS_RUNNER_INPUT_JITCONFIG="$jit"', script)
        self.assertIn('IFS= read -r jit', script)
        self.assertNotIn('--jitconfig', script)
        self.assertIn("--unshare-all --share-net", script)
        self.assertIn('unshare -Urn', script)
        self.assertIn('--clearenv', script)
        self.assertIn('--ro-bind root/usr /usr --ro-bind root/etc /etc', script)
        self.assertIn('--ro-bind "$job/passwd" /etc/passwd', script)
        self.assertIn('--ro-bind "$job/group" /etc/group', script)
        self.assertIn('--dev-bind /dev/kvm /dev/kvm', script)
        self.assertIn('/opt/ci-sources/qemu-11.1.4.tar.xz', script)
        self.assertIn('./bin/Runner.Listener run', script)
        self.assertIn('--disable-host-loopback --enable-sandbox --enable-seccomp', script)
        self.assertIn('meta nfproto ipv4 tcp dport 443 accept', script)
        self.assertIn("ci:x:1000:1000::/home/ci:/bin/bash", script)


class FakeGh:
    def __init__(self):
        self.runs = {status: [] for status in controller.RUN_STATUSES}
        self.jobs = {}
        self.calls = []
        self.jit_error = None
        self.jit_response = {'runner': {'id': 1}, 'encoded_jit_config': TOKEN}
        self.user = 'James7zy'

    def __call__(self, args, timeout=None):
        self.calls.append(list(args))
        endpoint = args[4]
        if endpoint == '/user':
            return (self.user + '\n').encode()
        prefix = f'/repos/{controller.REPO}/'
        if not endpoint.startswith(prefix):
            raise AssertionError(f'Unexpected endpoint {endpoint}')
        path, _, query = endpoint[len(prefix):].partition('?')
        params = parse_qs(query)
        page = int(params.get('page', ['1'])[0])
        if path == 'actions/runs':
            status = params['status'][0]
            items = self.runs.get(status, []) if page == 1 else []
            return json.dumps({'workflow_runs': items}).encode()
        match = re.fullmatch(r'actions/runs/(\d+)/attempts/(\d+)/jobs', path)
        if match:
            run_id, attempt = int(match.group(1)), int(match.group(2))
            items = self.jobs.get((run_id, attempt), []) if page == 1 else []
            return json.dumps({'jobs': items}).encode()
        if path == 'actions/runners/generate-jitconfig':
            if self.jit_error:
                raise self.jit_error
            return json.dumps(self.jit_response).encode()
        if 'statuses' in path:
            return b'[]'
        raise AssertionError(f'Unexpected endpoint {endpoint}')


class ControllerSelectionTest(unittest.TestCase):
    def setUp(self):
        self.fake = FakeGh()
        self.patcher = patch.object(controller.subprocess, 'check_output', self.fake)
        self.patcher.start()
        self.addCleanup(self.patcher.stop)

    def tearDown(self):
        self.assertFalse([call for call in self.fake.calls if 'statuses' in call[4]],
                         'controller must not post or read commit statuses')

    def add(self, run, jobs=None, status='in_progress'):
        self.fake.runs[status].append(run)
        self.fake.jobs[(run['id'], run['run_attempt'])] = jobs or [make_job(run)]

    def test_accepts_push_to_develop(self):
        run = make_run()
        job = make_job(run)
        self.add(run, [job])
        self.assertEqual(controller.find_queued(), (run, job))

    def test_accepts_owner_dispatch_on_any_branch(self):
        run = make_run(event='workflow_dispatch', head_branch='feature/manual', status='queued')
        job = make_job(run)
        self.add(run, [job], status='queued')
        self.assertEqual(controller.find_queued(), (run, job))

    def test_accepts_labels_case_insensitively(self):
        run = make_run()
        job = make_job(run, labels=['SELF-HOSTED', 'Linux', 'X64', 'Intel-VMX'])
        self.add(run, [job])
        self.assertEqual(controller.find_queued(), (run, job))

    def test_rejects_pull_request_and_fork_and_nonowner(self):
        cases = [
            ('pr', make_run(event='pull_request')),
            ('push-other-branch', make_run(head_branch='feature')),
            ('push-fork', make_run(head_repository=FORK)),
            ('dispatch-nonowner', make_run(event='workflow_dispatch', actor=OTHER)),
            ('dispatch-fork', make_run(event='workflow_dispatch', head_repository=FORK)),
            ('untrusted-repo', make_run(repository=FORK)),
            ('other-event', make_run(event='workflow_run')),
            ('dispatch-no-branch', make_run(event='workflow_dispatch', head_branch='')),
        ]
        for name, run in cases:
            with self.subTest(name=name):
                self.fake.runs = {status: [] for status in controller.RUN_STATUSES}
                self.fake.jobs.clear()
                self.add(run)
                self.assertIsNone(controller.find_queued())

    def test_rejects_wrong_job_name_status_or_labels(self):
        variants = [
            dict(name='Other job'),
            dict(status='in_progress'),
            dict(labels=['self-hosted', 'linux', 'x64']),
            dict(labels=['self-hosted', 'linux', 'x64', 'intel-vmx', 'extra']),
            dict(head_sha='b' * 40),
            dict(run_id=43),
            dict(run_attempt=1),
            dict(id=-99),
        ]
        for override in variants:
            with self.subTest(override=override):
                self.fake.runs = {status: [] for status in controller.RUN_STATUSES}
                self.fake.jobs.clear()
                run = make_run()
                self.add(run, [make_job(run, **override)])
                self.assertIsNone(controller.find_queued())

    def test_rejects_wrong_run_fields(self):
        variants = [
            dict(path='.github/workflows/other.yml'),
            dict(name='Other workflow'),
            dict(status='completed'),
            dict(id=0),
            dict(id='42'),
            dict(run_attempt=0),
            dict(head_sha='a' * 39),
        ]
        for override in variants:
            with self.subTest(override=override):
                self.fake.runs = {status: [] for status in controller.RUN_STATUSES}
                self.fake.jobs.clear()
                self.add(make_run(**override))
                self.assertIsNone(controller.find_queued())

    def test_rejects_duplicate_and_invalid_ids(self):
        run = make_run()
        job = make_job(run)
        self.fake.runs['in_progress'] = [run, run]
        self.fake.jobs[(run['id'], run['run_attempt'])] = [job]
        self.assertIsNone(controller.find_queued())
        self.fake.runs['in_progress'] = [run]
        self.fake.jobs[(run['id'], run['run_attempt'])] = [job, job]
        self.assertIsNone(controller.find_queued())
        self.fake.jobs[(run['id'], run['run_attempt'])] = [job, make_job(run, id=0)]
        self.assertEqual(controller.find_queued(), (run, job))

    def test_chooses_oldest_trusted_candidate_but_blocks_untrusted_label(self):
        first = make_run(id=42)
        second = make_run(id=43)
        self.add(first, [make_job(first)])
        self.add(second, [make_job(second)])
        self.assertEqual(controller.find_queued(), (first, make_job(first)))
        self.fake.jobs[(first['id'], first['run_attempt'])] = []
        self.fake.jobs[(second['id'], second['run_attempt'])] = [make_job(second)]
        self.assertEqual(controller.find_queued(), (second, make_job(second)))
        pr = make_run(id=44, event='pull_request')
        self.add(pr, [make_job(pr, id=100)])
        self.assertIsNone(controller.find_queued())

    def test_blocks_any_nonempty_subset_of_runner_labels(self):
        for labels in (['self-hosted'], ['linux', 'x64'], ['SELF-HOSTED'],
                       ['self-hosted', 'linux', 'x64']):
            with self.subTest(labels=labels):
                self.fake.runs = {status: [] for status in controller.RUN_STATUSES}
                self.fake.jobs.clear()
                run = make_run()
                self.add(run, [make_job(run, labels=labels)])
                self.assertIsNone(controller.find_queued())

    def test_blocks_subset_job_in_other_workflow(self):
        candidate = make_run(id=42)
        job = make_job(candidate)
        self.add(candidate, [job], status='in_progress')
        other = make_run(id=43, path='.github/workflows/other.yml', name='Other workflow')
        self.add(other, [make_job(other, id=100, labels=['self-hosted'])], status='queued')
        self.assertIsNone(controller.find_queued())

    def test_blocks_matching_jobs_in_all_active_statuses(self):
        for status in controller.RUN_STATUSES:
            with self.subTest(status=status):
                self.fake.runs = {status: [] for status in controller.RUN_STATUSES}
                self.fake.jobs.clear()
                candidate = make_run(id=42)
                self.add(candidate, [make_job(candidate)], status='in_progress')
                other = make_run(id=43, path='.github/workflows/other.yml', name='Other workflow')
                self.add(other, [make_job(other, id=100, labels=['self-hosted'])], status=status)
                self.assertIsNone(controller.find_queued())

    def test_trusted_candidate_is_unaffected_by_nonmatching_jobs(self):
        run = make_run()
        job = make_job(run)
        self.add(run, [job], status='in_progress')
        other = make_run(id=43, path='.github/workflows/other.yml', name='Other workflow',
                         status='waiting')
        self.add(other, [
            make_job(other, id=100, labels=['windows']),
            make_job(other, id=101, status='in_progress', labels=['self-hosted']),
        ], status='waiting')
        self.assertEqual(controller.find_queued(), (run, job))

    def test_blocks_run_seen_in_multiple_statuses_even_with_candidate(self):
        candidate = make_run(id=42)
        job = make_job(candidate)
        self.add(candidate, [job], status='in_progress')
        duplicate = make_run(id=43)
        self.fake.runs['queued'].append(duplicate)
        self.fake.runs['pending'].append(duplicate)
        self.fake.jobs[(duplicate['id'], duplicate['run_attempt'])] = [make_job(duplicate, id=100)]
        self.assertIsNone(controller.find_queued())


class ControllerProcessTest(unittest.TestCase):
    def setUp(self):
        self.fake = FakeGh()
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.base = Path(self.tmp.name)
        self.patchers = [
            patch.object(controller.subprocess, 'check_output', self.fake),
            patch.object(controller, 'BASE', self.base),
        ]
        for patcher in self.patchers:
            patcher.start()
            self.addCleanup(patcher.stop)
        self.run = make_run()
        self.job = make_job(self.run)
        self.fake.runs['in_progress'] = [self.run]
        self.fake.jobs[(self.run['id'], self.run['run_attempt'])] = [self.job]

    def output(self, func, *args):
        stream = io.StringIO()
        with contextlib.redirect_stdout(stream):
            result = func(*args)
        return result, stream.getvalue()

    def test_jit_request_uses_stdin_and_posts_no_status(self):
        with patch.object(controller.subprocess, 'run') as run:
            run.return_value = subprocess.CompletedProcess([], 0)
            _, out = self.output(controller.process_selected, self.run, self.job)
        self.assertNotIn(TOKEN, out)
        jit_calls = [call[4] for call in self.fake.calls
                     if call[4].endswith('/actions/runners/generate-jitconfig')]
        self.assertEqual(len(jit_calls), 1)
        args = next(call for call in self.fake.calls if call[4].endswith('/generate-jitconfig'))
        self.assertIn('--method', args)
        self.assertEqual(args[args.index('--method') + 1], 'POST')
        self.assertEqual(args[args.index('-F') + 1], 'runner_group_id=1')
        for label in controller.RUNNER_LABELS:
            self.assertIn(f'labels[]={label}', args)
        self.assertIn('work_folder=_work', args)
        self.assertRegex(' '.join(args), r'name=vmx-42-2-aaaaaaaaaaaa-[0-9a-f]{8}')
        self.assertNotIn(TOKEN, ' '.join(args))
        self.assertFalse([call for call in self.fake.calls if 'statuses' in call[4]])
        run.assert_called_once()
        command = run.call_args.args[0]
        self.assertEqual(command, [str(self.base / 'isolated-runner'), 'run'])
        self.assertEqual(run.call_args.kwargs['cwd'], self.base)
        self.assertEqual(run.call_args.kwargs['input'], (TOKEN + '\n').encode())
        self.assertEqual(run.call_args.kwargs['timeout'], 1700)
        self.assertNotIn(TOKEN, ' '.join(command))
        logs = list((self.base / 'logs').glob(f'vmx-{HEAD}-42-2.log'))
        self.assertEqual(len(logs), 1)
        self.assertNotIn(TOKEN, logs[0].read_text())
        self.assertIn('still queued; retry next tick', out)

    def test_jit_names_are_unique(self):
        with patch.object(controller.subprocess, 'run') as run:
            run.return_value = subprocess.CompletedProcess([], 0)
            _, _ = self.output(controller.process_selected, self.run, self.job)
            _, _ = self.output(controller.process_selected, self.run, self.job)
        names = [args[args.index('-f') + 1] for args in self.fake.calls
                 if args[4].endswith('/generate-jitconfig')]
        self.assertEqual(len(names), 2)
        self.assertNotEqual(names[0], names[1])

    def test_still_queued_allows_retry_without_marker(self):
        self.fake.jobs[(self.run['id'], self.run['run_attempt'])] = [self.job]
        with patch.object(controller.subprocess, 'run') as run:
            run.return_value = subprocess.CompletedProcess([], 0)
            _, out = self.output(controller.process_selected, self.run, self.job)
        self.assertIn('still queued; retry next tick', out)
        self.assertEqual(controller.find_queued(), (self.run, self.job))
        top_level = sorted(path.name for path in self.base.iterdir())
        self.assertEqual(top_level, ['logs'])

    def test_recheck_skips_when_unsafe_job_appears(self):
        other = make_run(id=43)
        self.fake.runs['in_progress'].append(other)
        self.fake.jobs[(43, 2)] = [make_job(other, id=100, labels=['self-hosted'])]
        with patch.object(controller.subprocess, 'run') as run:
            _, out = self.output(controller.process_selected, self.run, self.job)
        run.assert_not_called()
        self.assertIn('Queue changed; skip launch', out)
        self.assertFalse([call for call in self.fake.calls if 'generate-jitconfig' in call[4]])

    def test_recheck_skips_when_selected_run_changes(self):
        other = make_run(id=41)
        self.fake.runs['in_progress'].append(other)
        self.fake.jobs[(41, 2)] = [make_job(other, id=90)]
        with patch.object(controller.subprocess, 'run') as run:
            _, out = self.output(controller.process_selected, self.run, self.job)
        run.assert_not_called()
        self.assertIn('Queue changed; skip launch', out)
        self.assertFalse([call for call in self.fake.calls if 'generate-jitconfig' in call[4]])

    def test_recheck_skips_when_scan_raises(self):
        with patch.object(controller, 'find_queued', side_effect=OSError('api down')):
            with patch.object(controller.subprocess, 'run') as run:
                _, out = self.output(controller.process_selected, self.run, self.job)
        run.assert_not_called()
        self.assertIn('Queue recheck failed: OSError', out)

    def test_recheck_allows_same_selection_with_updated_metadata(self):
        selected = (dict(self.run, updated_at='later'), dict(self.job, updated_at='later'))
        with patch.object(controller, 'find_queued', return_value=selected):
            with patch.object(controller.subprocess, 'run') as run:
                run.return_value = subprocess.CompletedProcess([], 0)
                _, _ = self.output(controller.process_selected, self.run, self.job)
        run.assert_called_once()

    def test_runner_failure_and_verify_error_are_safe(self):
        def finish_runner(*args, **kwargs):
            self.fake.jobs[(self.run['id'], self.run['run_attempt'])] = [
                dict(self.job, status='completed')]
            return subprocess.CompletedProcess([], 1)

        with patch.object(controller.subprocess, 'run', side_effect=finish_runner):
            _, out = self.output(controller.process_selected, self.run, self.job)
        self.assertIn('Runner exited with rc=1', out)
        self.assertIn('VMX job status: completed', out)

        self.fake.jobs[(self.run['id'], self.run['run_attempt'])] = [self.job]
        real_fetch = controller.fetch_jobs
        fetch_calls = []

        def flaky_fetch(run_id, attempt):
            fetch_calls.append((run_id, attempt))
            if len(fetch_calls) > 1:
                raise OSError('api down')
            return real_fetch(run_id, attempt)

        with patch.object(controller.subprocess, 'run') as run:
            run.side_effect = OSError('runner unavailable')
            with patch.object(controller, 'fetch_jobs', side_effect=flaky_fetch):
                _, out = self.output(controller.process_selected, self.run, self.job)
        self.assertIn('Runner failed: OSError', out)
        self.assertIn('Job verify failed: OSError', out)

        with patch.object(controller.subprocess, 'run') as run:
            run.side_effect = subprocess.TimeoutExpired(
                [str(self.base / 'isolated-runner'), 'run'], 1700)
            _, out = self.output(controller.process_selected, self.run, self.job)
        self.assertIn('Runner exited with rc=124', out)

    def test_jit_errors_are_caught_without_token_or_status(self):
        errors = [
            subprocess.CalledProcessError(1, ['gh', 'api']),
            ValueError('Invalid JIT config'),
        ]
        for error in errors:
            with self.subTest(error=type(error).__name__):
                self.fake.jit_error = error
                with patch.object(controller.subprocess, 'run') as run:
                    _, out = self.output(controller.process_selected, self.run, self.job)
                run.assert_not_called()
                self.assertIn('JIT config failed:', out)
                self.assertNotIn(TOKEN, out)
        self.fake.jit_error = None
        for response in ({}, {'encoded_jit_config': ''}, {'encoded_jit_config': 'a\nb'}):
            with self.subTest(response=response):
                self.fake.jit_response = response
                with patch.object(controller.subprocess, 'run') as run:
                    _, out = self.output(controller.process_selected, self.run, self.job)
                run.assert_not_called()
                self.assertIn('JIT config failed: ValueError', out)
        self.assertEqual(controller.find_queued(), (self.run, self.job))


class ControllerMainTest(unittest.TestCase):
    def setUp(self):
        self.fake = FakeGh()
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.base = Path(self.tmp.name)
        for patcher in (
            patch.object(controller.subprocess, 'check_output', self.fake),
            patch.object(controller, 'BASE', self.base),
        ):
            patcher.start()
            self.addCleanup(patcher.stop)

    def test_main_requires_owner_and_launches_one_tick(self):
        run = make_run()
        job = make_job(run)
        self.fake.runs['in_progress'] = [run]
        self.fake.jobs[(run['id'], run['run_attempt'])] = [job]
        with patch.object(controller.subprocess, 'run') as runner:
            runner.return_value = subprocess.CompletedProcess([], 0)
            with contextlib.redirect_stdout(io.StringIO()):
                controller.main()
        runner.assert_called_once()
        self.assertFalse([call for call in self.fake.calls if 'statuses' in call[4]])
        top_level = sorted(path.name for path in self.base.iterdir())
        self.assertEqual(top_level, ['logs', 'vmx.lock'])

    def test_main_returns_while_vmx_lock_held(self):
        with (self.base / 'vmx.lock').open('a') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            with patch.object(controller.subprocess, 'run') as runner:
                controller.main()
        runner.assert_not_called()
        self.assertEqual(self.fake.calls, [])

    def test_main_rejects_nonowner_operator(self):
        self.fake.user = 'contributor'
        with self.assertRaises(SystemExit):
            controller.main()
        self.assertEqual([call[4] for call in self.fake.calls], ['/user'])


if __name__ == '__main__':
    unittest.main()
