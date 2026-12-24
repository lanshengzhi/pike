#!/usr/bin/env python3
"""Self-test for check_journeys.sh against a fake check.sh."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parent / 'check_journeys.sh'

FAKE_CHECK = '''#!/usr/bin/env bash
dir="$(dirname -- "$0")"
echo "$*" >>"$dir/calls"
if [[ "$*" == *branch_rollback* ]]; then
  [[ -f "$dir/fail" ]] && { echo 'fixture failure'; exit 3; }
  [[ -f "$dir/two" ]] && { echo 'PASS: pike_tests (2/2 test cases, 9/9 assertions)'; exit 0; }
fi
echo 'PASS: pike_tests (1/1 test cases, 2/2 assertions)'
'''


class CheckJourneysTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.dir = Path(self.tmp.name)
        shutil.copy(SCRIPT, self.dir / SCRIPT.name)
        fake = self.dir / 'check.sh'
        fake.write_text(FAKE_CHECK)
        fake.chmod(0o755)

    def run_journeys(self, *args):
        result = subprocess.run([str(self.dir / SCRIPT.name), *args],
                                capture_output=True, text=True)
        calls = self.dir / 'calls'
        return result, calls.read_text().splitlines() if calls.exists() else []

    def test_runs_each_listed_journey_separately(self):
        listed, calls = self.run_journeys('--list')
        self.assertEqual(listed.returncode, 0, listed.stderr)
        self.assertEqual(calls, [])
        total = listed.stdout.count('rerun:')
        self.assertGreater(total, 0)

        result, calls = self.run_journeys()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len(calls), total)
        self.assertIn(f'PASS: {total} core journeys', result.stdout)
        # A comma would turn one doctest filter into alternatives.
        self.assertNotIn(',', ''.join(calls))

    def test_failure_stops_and_names_the_journey(self):
        for marker, code, message in (('fail', 3, 'fixture failure'),
                                      ('two', 1, 'exactly one test case')):
            with self.subTest(marker=marker):
                (self.dir / marker).touch()
                result, calls = self.run_journeys()
                (self.dir / marker).unlink()
                self.assertEqual(result.returncode, code, result.stdout)
                self.assertIn(message, result.stderr)
                self.assertIn('FAIL: journey 5:', result.stderr)
                self.assertIn("rerun:  ./scripts/check.sh 'Host Protocol E2E: branch_rollback*'",
                              result.stderr)
                self.assertNotIn('core journeys', result.stdout)
                self.assertIn('branch_rollback', calls[-1])

    def test_unknown_argument_is_a_usage_error(self):
        result, calls = self.run_journeys('--lsit')
        self.assertEqual(result.returncode, 2)
        self.assertEqual(calls, [])


if __name__ == '__main__':
    unittest.main()
