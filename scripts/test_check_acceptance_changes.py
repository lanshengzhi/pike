#!/usr/bin/env python3
"""Self-test for check_acceptance_changes.py."""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import check_acceptance_changes as acceptance

SCRIPT = Path(acceptance.__file__).resolve()
GOLDEN = 'tests/fixtures/host_protocol/01.jsonl'
E2E = 'tests/tui/TuiE2ETest.cpp'
CHECK = 'scripts/check.sh'
UNPROTECTED = 'tests/tui/CompletionTest.cpp'


class CheckAcceptanceChangesTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.repo = Path(self.tmp.name)
        exact = [p for p in acceptance.PROTECTED if '*' not in p]
        for name in [*exact, GOLDEN, E2E, CHECK, UNPROTECTED]:
            self.write(name, f'{name}\n')
        self.script = self.repo / 'scripts' / SCRIPT.name
        shutil.copy(SCRIPT, self.script)

    def write(self, name, content):
        path = self.repo / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding='utf-8')

    def run_script(self, *args, stdin='', env=None):
        return subprocess.run(
            [sys.executable, str(self.script), *args], input=stdin, capture_output=True, text=True,
            env=os.environ | {'CI': '', 'PIKE_CHANGED_BASE': '', 'PYTHONDONTWRITEBYTECODE': '1'} | (env or {}),
        )

    def git(self, *args):
        subprocess.run(['git', '-c', 'user.name=t', '-c', 'user.email=t@example.invalid', *args],
                       cwd=self.repo, check=True, capture_output=True)

    def test_local_mode_reports_committed_and_uncommitted_changes(self):
        self.git('init', '-q', '-b', 'main')
        self.git('add', '-A')
        self.git('commit', '-q', '-m', 'base')
        self.git('checkout', '-q', '-b', 'feature')
        clean = self.run_script()
        self.assertEqual((clean.returncode, clean.stdout), (0, ''), clean.stderr)

        self.write(GOLDEN, 'rewritten\n')
        self.git('commit', '-q', '-am', 'rewrite golden')
        self.git('mv', E2E, UNPROTECTED + '.moved')
        (self.repo / CHECK).unlink()
        self.write(UNPROTECTED, 'edited\n')
        self.write('tests/cli/NewE2ETest.cpp', 'untracked\n')
        self.write('scripts/check_new.py', 'staged\n')
        self.git('add', 'scripts/check_new.py')

        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('NOTE:', result.stdout)
        self.assertEqual(sorted(result.stdout.splitlines()[1:]), [
            f'  modified: {GOLDEN}',
            f'  removed: {CHECK}',
            f'  renamed: {E2E} -> {UNPROTECTED}.moved',
        ])

    def test_ci_mode_fails_on_findings_without_approval(self):
        pages = [
            [{'filename': GOLDEN, 'status': 'modified'}, {'filename': CHECK, 'status': 'removed'}],
            [{'filename': 'tests/old.cpp', 'previous_filename': E2E, 'status': 'renamed'},
             {'filename': UNPROTECTED, 'status': 'modified'},
             {'filename': 'tests/cli/NewE2ETest.cpp', 'status': 'added'}],
        ]
        # `gh api --jq '.[]'` emits one object per line; raw pages are arrays.
        streams = ('\n'.join(json.dumps(f) for page in pages for f in page),
                   ''.join(map(json.dumps, pages)))
        for stdin in streams:
            result = self.run_script('--ci', stdin=stdin)
            self.assertEqual(result.returncode, 1, result.stdout)
            for line in (f'modified: {GOLDEN}', f'removed: {CHECK}', f'renamed: {E2E} -> tests/old.cpp'):
                self.assertIn(line, result.stderr)
            self.assertNotIn(UNPROTECTED, result.stderr)
            self.assertNotIn('NewE2ETest', result.stderr)
            self.assertIn(acceptance.LABEL, result.stderr)

        approved = self.run_script('--ci', '--approved', stdin=streams[0])
        self.assertEqual(approved.returncode, 0, approved.stderr)
        self.assertIn(f'modified: {GOLDEN}', approved.stdout)

    def test_ci_mode_passes_unprotected_and_added_files(self):
        files = [{'filename': UNPROTECTED, 'status': 'removed'}, {'filename': GOLDEN, 'status': 'added'}]
        result = self.run_script('--ci', stdin=json.dumps(files))
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_ci_mode_fails_closed_on_unusable_input(self):
        truncated = json.dumps([{'filename': UNPROTECTED, 'status': 'modified'}] * acceptance.API_FILE_LIMIT)
        for stdin in ('not json', '{"message": "Not Found"}', truncated):
            with self.subTest(stdin=stdin[:20]):
                result = self.run_script('--ci', '--approved', stdin=stdin)
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn('FAIL: cannot list changed files', result.stderr)

    def test_stale_list_fails_in_both_modes(self):
        (self.repo / 'tests/test_main.cpp').unlink()
        for args in ((), ('--ci', '--approved')):
            result = self.run_script(*args, stdin='[]')
            self.assertEqual(result.returncode, 1, result.stdout)
            self.assertIn('no longer exist', result.stderr)
            self.assertIn('  tests/test_main.cpp', result.stderr)

    def test_repository_list_is_current(self):
        self.assertEqual(acceptance.missing_paths(acceptance.ROOT), [])


if __name__ == '__main__':
    unittest.main()
