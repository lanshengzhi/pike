#!/usr/bin/env python3
"""Self-test for agent_stop_hook.py with a fake check_journeys.sh."""

import fcntl
import json
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parent / 'agent_stop_hook.py'

# build/ is ignored, so the markers there do not change the fingerprint.
FAKE_JOURNEYS = '''#!/usr/bin/env bash
cd "$(dirname -- "$0")/.."
echo "depth=${PIKE_HOOK_DEPTH:-unset}" >>build/calls
[[ -f build/slow ]] && sleep 30
[[ -f build/edit ]] && echo 'int later;' >>src/a.cpp
if [[ -f build/fail ]]; then
  seq -f 'compiler line %g' 500
  printf "fatal error: x.h: No such file\\nFAIL: journey 5: x\\n  rerun:  ./scripts/check.sh 'x*'\\n" >&2
  exit 1
fi
'''


class AgentStopHookTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith(('PIKE_', 'GIT_'))}
        self.write('.gitignore', 'build/\n')
        self.write('src/a.cpp', 'int a;\n')
        self.write('README.md', 'readme\n')
        self.write('scripts/check_journeys.sh', FAKE_JOURNEYS)
        shutil.copy(SCRIPT, self.root / 'scripts' / SCRIPT.name)
        os.chmod(self.root / 'scripts' / 'check_journeys.sh', 0o755)
        self.git('init', '-q')
        self.git('add', '.')
        self.git('-c', 'user.name=t', '-c', 'user.email=t@t', '-c', 'commit.gpgsign=false',
                 'commit', '-qm', 'base')
        self.write('build/dev/build.ninja', '')
        self.write('build/dev/pike_tests', '')

    def write(self, name, text):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def git(self, *args):
        subprocess.run(['git', '-C', str(self.root), *args], check=True, env=self.env)

    def hook(self, event=None, stdin=None, **env):
        """Returns the hook's JSON output (None if silent) and the journey runs so far."""
        if stdin is None:
            stdin = json.dumps(event or {'hook_event_name': 'Stop', 'stop_hook_active': False})
        result = subprocess.run([str(self.root / 'scripts' / SCRIPT.name)], input=stdin, env={**self.env, **env},
                                capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, 0, result.stderr)
        calls = self.root / 'build' / 'calls'
        runs = len(calls.read_text().splitlines()) if calls.exists() else 0
        return json.loads(result.stdout) if result.stdout else None, runs

    def assert_not_run(self, output, text):
        self.assertEqual(list(output), ['systemMessage'])
        self.assertIn('did NOT run', output['systemMessage'])
        self.assertIn(text, output['systemMessage'])

    def test_clean_and_docs_only_trees_are_skipped(self):
        self.assertEqual(self.hook(), (None, 0))
        self.write('README.md', 'edited\n')
        self.write('docs/new.txt', 'new\n')
        self.assertEqual(self.hook(), (None, 0))

    def test_pass_is_cached_until_content_or_head_changes(self):
        self.write('src/new.cpp', 'one\n')
        self.assertEqual(self.hook(), (None, 1))
        self.assertEqual(self.hook(), (None, 1))
        self.write('src/new.cpp', 'two\n')
        self.assertEqual(self.hook(), (None, 2))
        self.git('-c', 'user.name=t', '-c', 'user.email=t@t', '-c', 'commit.gpgsign=false',
                 'commit', '-qm', 'next', '--allow-empty')
        self.assertEqual(self.hook(), (None, 3))

    def test_committed_changes_are_still_checked(self):
        self.git('branch', '-M', 'main')
        self.git('checkout', '-qb', 'feature')
        self.write('src/a.cpp', 'int b;\n')
        self.git('-c', 'user.name=t', '-c', 'user.email=t@t', '-c', 'commit.gpgsign=false',
                 'commit', '-qam', 'change')
        self.assertEqual(self.hook(), (None, 1))
        self.assertEqual(self.hook(), (None, 1))

    def test_edit_during_the_run_is_not_cached(self):
        self.write('src/a.cpp', 'int b;\n')
        self.write('build/edit', '')
        self.assertEqual(self.hook(), (None, 1))
        self.assertEqual(self.hook(), (None, 2))

    def test_failure_blocks_with_short_output(self):
        self.write('src/a.cpp', 'int b;\n')
        self.write('build/fail', '')
        output, _ = self.hook()
        self.assertEqual(output['decision'], 'block')
        for text in ('journey 5', "rerun:  ./scripts/check.sh 'x*'", 'compiler line 500',
                     './scripts/check.sh is still required'):
            self.assertIn(text, output['reason'])
        self.assertNotIn('compiler line 100\n', output['reason'])
        # A failure is never cached.
        self.assertEqual(self.hook()[1], 2)

    def test_pike_dialect_and_environment(self):
        self.write('src/a.cpp', 'int b;\n')
        self.write('build/fail', '')
        output, _ = self.hook({'event': 'stop', 'stop_hook_active': False}, PIKE_HOOK_DEPTH='1')
        self.assertEqual(sorted(output), ['decision', 'reason'])
        self.assertEqual(output['decision'], 'deny')
        self.assertEqual((self.root / 'build' / 'calls').read_text(), 'depth=unset\n')

    def test_stop_hook_active_and_opt_out_do_nothing(self):
        self.write('src/a.cpp', 'int b;\n')
        self.write('build/fail', '')
        self.assertEqual(self.hook({'hook_event_name': 'Stop', 'stop_hook_active': True}), (None, 0))
        self.assertEqual(self.hook(PIKE_STOP_HOOK='0'), (None, 0))

    def test_unreadable_input_does_not_block(self):
        self.write('src/a.cpp', 'int b;\n')
        output, runs = self.hook(stdin='not json')
        self.assert_not_run(output, 'Expecting value')
        self.assertEqual(runs, 0)

    def test_held_lock(self):
        self.write('src/a.cpp', 'int b;\n')
        with open(self.root / 'build' / 'agent_stop_hook.lock', 'w') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            output, runs = self.hook()
        self.assert_not_run(output, 'another run holds')
        self.assertEqual(runs, 0)

    def test_time_limit_kills_the_run(self):
        self.write('src/a.cpp', 'int b;\n')
        self.write('build/slow', '')
        # The 20 s subprocess timeout fails this if the 30 s sleep survives.
        output, _ = self.hook(PIKE_STOP_HOOK_TIMEOUT='0.5')
        self.assert_not_run(output, 'exceeded 0.5 s')
        self.assertFalse((self.root / 'build' / 'agent_stop_hook.passed').exists())

    def test_pike_reports_unavailable_verification_as_a_failed_check(self):
        self.write('src/a.cpp', 'int b;\n')
        shutil.rmtree(self.root / 'build')
        result = subprocess.run([str(self.root / 'scripts' / SCRIPT.name)],
                                input=json.dumps({'event': 'stop', 'stop_hook_active': False}),
                                env=self.env, capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, 1)
        self.assertIn('no existing build', result.stderr)
        self.assertEqual(result.stdout, '')

    def test_no_build_directory(self):
        self.write('src/a.cpp', 'int b;\n')
        shutil.rmtree(self.root / 'build')
        output, runs = self.hook()
        self.assert_not_run(output, 'no existing build')
        self.assertEqual(runs, 0)
        self.assertFalse((self.root / 'build').exists())


if __name__ == '__main__':
    unittest.main()
