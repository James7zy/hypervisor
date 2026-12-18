#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""离线验证 VMX 调度和状态绑定；不访问 GitHub 或 D。"""
import re
import sys
import unittest
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts/ci'))
OWNER = {'login': 'James7zy'}
REPO = {'full_name': 'James7zy/hypervisor'}
HEAD, MERGE = 'a' * 40, 'b' * 40
CONTEXT = 'vmx-d/42/2'


class WorkflowTest(unittest.TestCase):
    def test_vmx_is_unconditional(self):
        workflow = (ROOT / '.github/workflows/ci.yml').read_text()
        job = re.split(r'\n  \S', workflow.split('\n  vmx:\n', 1)[1], 1)[0]
        self.assertIn('name: Intel VMX (KVM)', job)
        self.assertNotRegex(job, r'(?m)^    (if|needs|environment):')
        self.assertIn('runs-on: ubuntu-24.04', job)
        self.assertIn('statuses: read', job)
        self.assertNotIn('actions/checkout', job)


class ControllerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        import vmx_controller
        cls.controller = vmx_controller

    def setUp(self):
        self.run_data = dict(id=42, run_attempt=2, event='push', status='in_progress',
                             path='.github/workflows/ci.yml', name='Hypervisor CI',
                             head_branch='develop', head_sha=HEAD, repository=REPO,
                             head_repository=REPO, pull_requests=[])
        self.step = dict(name=f'Wait for D on {HEAD} (refs/heads/develop)', status='in_progress')
        self.job = dict(id=99, name='Intel VMX (KVM)', status='in_progress',
                        head_sha=HEAD, run_id=42, run_attempt=2, steps=[self.step])
        self.responses = {
            'actions/runs/42': self.run_data,
            'actions/runs/42/attempts/2/jobs': {'jobs': [self.job], 'total_count': 1},
            f'commits/{HEAD}/statuses': [],
        }
        self.posts = []

    def api(self, path, **fields):
        if fields:
            self.posts.append((path, fields['context'], fields['state']))
        else:
            return self.responses[path.split('?')[0]]

    def process(self, rc=0):
        with patch.object(self.controller, 'api', self.api), \
             patch.object(self.controller, 'run_vmx', return_value=rc) as vmx:
            self.controller.process_run(self.run_data)
        return vmx

    def assert_blocked(self):
        self.process().assert_not_called()
        self.assertNotIn('success', [state for _, _, state in self.posts])

    def test_old_attempt_and_wrong_creator_do_not_count(self):
        self.responses[f'commits/{HEAD}/statuses'] = [
            dict(context='vmx-d/42/1', creator=OWNER, state='success'),
            dict(context=CONTEXT, creator={'login': 'other'}, state='success'),
        ]
        self.process().assert_called_once_with(HEAD)
        self.assertEqual(self.posts, [(f'statuses/{HEAD}', CONTEXT, 'success')])

    def test_completed_attempt_is_not_repeated(self):
        self.responses[f'commits/{HEAD}/statuses'] = [
            dict(context=CONTEXT, creator=OWNER, state='failure')]
        self.assert_blocked()

    def test_wrong_job_attempt(self):
        self.job['run_attempt'] = 1
        self.assert_blocked()

    def test_completed_job(self):
        self.job['status'] = 'completed'
        self.assert_blocked()

    def test_dispatch_on_other_branch(self):
        self.run_data.update(event='workflow_dispatch', head_branch='feature')
        self.assert_blocked()

    def test_dispatch_requires_branch_not_tag(self):
        self.run_data.update(event='workflow_dispatch')
        self.responses['git/ref/heads/develop'] = {'object': {'sha': HEAD}}
        self.step['name'] = f'Wait for D on {HEAD} (refs/tags/develop)'
        self.assert_blocked()
        self.step['name'] = f'Wait for D on {HEAD} (refs/heads/develop)'
        self.process().assert_called_once_with(HEAD)

    def test_invalid_identifiers(self):
        for key, value in [('id', -42), ('run_attempt', 0), ('head_sha', 'a' * 39)]:
            with self.subTest(key=key), patch.dict(self.run_data, {key: value}):
                self.assert_blocked()

    def pull_request(self, author=OWNER, repo=REPO):
        pr = dict(number=7, state='open', user=author,
                  base=dict(ref='develop', repo=REPO), head=dict(sha=HEAD, repo=repo),
                  merge_commit_sha=MERGE)
        self.run_data.update(event='pull_request', head_branch='feature', head_repository=repo,
                             pull_requests=[pr])
        self.step['name'] = f'Wait for D on {MERGE} (refs/pull/7/merge)'
        del self.responses[f'commits/{HEAD}/statuses']
        self.responses.update({'pulls/7': pr, f'commits/{MERGE}/statuses': []})
        return pr

    def test_owner_pr_requires_exact_merge_and_current_head(self):
        pr = self.pull_request()
        with patch.dict(pr, merge_commit_sha='c' * 40):
            self.assert_blocked()
        with patch.dict(pr['head'], sha='c' * 40):
            self.assert_blocked()
        self.process().assert_called_once_with(MERGE)

    def test_fork_needs_approval_and_unambiguous_association(self):
        pr = self.pull_request(repo={'full_name': 'other/hypervisor'})
        self.run_data['pull_requests'] = []
        self.responses[f'commits/{HEAD}/pulls'] = [pr]
        reviews = self.responses['pulls/7/reviews'] = []
        self.assert_blocked()
        reviews.append(dict(user=OWNER, state='APPROVED', commit_id=HEAD))
        self.responses[f'commits/{HEAD}/pulls'] = [pr, dict(pr, number=8)]
        self.assert_blocked()
        self.responses[f'commits/{HEAD}/pulls'] = [pr]
        self.process().assert_called_once_with(MERGE)

    def test_review_must_approve_current_head_but_test_merge(self):
        self.pull_request(author={'login': 'contributor'})
        review = dict(user=OWNER, state='APPROVED', commit_id='c' * 40)
        self.responses['pulls/7/reviews'] = [review]
        self.assert_blocked()
        self.posts.clear()
        review['commit_id'] = HEAD
        self.process().assert_called_once_with(MERGE)
        self.assertEqual(self.posts, [(f'statuses/{MERGE}', CONTEXT, 'success')])

    def test_failed_gate_or_unreachable_host(self):
        for rc, state in [(1, 'failure'), (255, 'error')]:
            with self.subTest(rc=rc):
                self.posts.clear()
                self.process(rc).assert_called_once_with(HEAD)
                self.assertEqual(self.posts, [(f'statuses/{HEAD}', CONTEXT, state)])


if __name__ == '__main__':
    unittest.main()
