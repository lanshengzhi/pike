#!/usr/bin/env python3
"""Self-tests for check.sh process restarts and per-case status reporting."""
import os
from pathlib import Path
import random
import shutil
import subprocess
import tempfile
import unittest

CHECK_SH = Path(__file__).resolve().with_name('check.sh')

# Stand-in for pike_tests with Pike's RunnerListener protocol: writes per-case
# journal records, stats at test_run_end, and case lists for query runs. Each
# case's scripted outcome comes from SIM_PLAN (P=pass, C=failed CHECK, R=failed
# REQUIRE exit 86, S=SIGSEGV mid-case after reportFatal bookkeeping).
FAKE_SUITE = r'''#!/usr/bin/env python3
import os, signal, sys

args = sys.argv[1:]
plan = list(os.environ.get('SIM_PLAN', 'P' * 24))
names = [f'case {i + 1:02d}' for i in range(len(plan))]

def opt_int(flag, default):
    found = default
    for a in args:
        if a.startswith(flag + '='):
            found = int(a.split('=', 1)[1])
    return found

first = max(1, opt_int('--first', 1))
last = min(len(plan), opt_int('--last', len(plan)))

if '--count' in args:
    print(f'[doctest] unskipped test cases passing the current filters: {len(plan)}')
    sys.exit(0)

if '--dt-list-test-cases' in args:
    list_file = os.environ.get('PIKE_TEST_CASE_LIST_FILE')
    if list_file:
        with open(list_file, 'w', encoding='utf-8') as f:
            for name in names:
                f.write(name + '\n')
    sys.exit(0)

journal_path = os.environ.get('PIKE_TEST_JOURNAL_FILE')
journal = open(journal_path, 'a', encoding='utf-8') if journal_path else None

def jwrite(line):
    if journal:
        journal.write(line + '\n')
        journal.flush()

start_log = os.environ.get('SIM_START_LOG')
crash_from = int(os.environ.get('SIM_CRASH_FROM', '0') or '0')

started, failed, asserts = 0, 0, 0
for i in range(first, last + 1):
    if crash_from and i >= crash_from:
        sys.stdout.flush()
        sys.stderr.flush()
        os.kill(os.getpid(), signal.SIGSEGV)
    if start_log:
        with open(start_log, 'a', encoding='utf-8') as lf:
            lf.write(f'{i} {os.getpid()}\n')
    started += 1
    jwrite(f'start\t{i}\t{names[i - 1]}')
    asserts += 2
    kind = plan[i - 1]
    if kind == 'R':
        jwrite(f'require_fail\t{i}')
        sys.stderr.write(f'FAKE REQUIRE failed in {names[i - 1]}\n')
        sys.stderr.flush()
        sys.stdout.flush()
        os._exit(86)
    if kind == 'S':
        jwrite(f'crash\t{i}\tSIGSEGV')
        jwrite(f'end\t{i}\t0')
        failed += 1
        jwrite(f'run_end\t{started}')
        if journal:
            journal.close()
        stats = os.environ.get('PIKE_TEST_STATS_FILE')
        if stats:
            with open(stats, 'a', encoding='utf-8') as sf:
                sf.write(f'{started} {failed} {asserts} {2 * failed}\n')
        sys.stdout.flush()
        sys.stderr.flush()
        os.kill(os.getpid(), signal.SIGSEGV)
    if kind == 'C':
        failed += 1
        jwrite(f'end\t{i}\t0')
    else:
        jwrite(f'end\t{i}\t1')

jwrite(f'run_end\t{started}')
stats = os.environ.get('PIKE_TEST_STATS_FILE')
if stats:
    with open(stats, 'a', encoding='utf-8') as sf:
        sf.write(f'{started} {failed} {asserts} {failed * 2}\n')
sys.exit(1 if failed else 0)
'''


def write_executable(path, content):
    path.write_text(content, encoding='utf-8')
    path.chmod(0o755)


class CheckRestartTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='pike-check-restart-test-')
        self.addCleanup(self.tmp.cleanup)
        self.repo = Path(self.tmp.name)
        self.scripts = self.repo / 'scripts'
        self.scripts.mkdir()
        shutil.copy2(CHECK_SH, self.scripts / 'check.sh')
        self.build = self.repo / 'build'
        self.build.mkdir()
        (self.build / 'build.ninja').touch()
        self.bin_dir = self.repo / 'bin'
        self.bin_dir.mkdir()
        self.tmp_dir = self.repo / 'tmp'
        self.tmp_dir.mkdir()
        write_executable(self.bin_dir / 'cmake', '#!/usr/bin/env bash\nexit 0\n')
        write_executable(self.build / 'pike_tests', FAKE_SUITE)

    def run_check(self, *args, **overrides):
        env = {
            k: v for k, v in os.environ.items()
            if k not in ('PIKE_TEST_STATS_FILE', 'PIKE_TEST_JOURNAL_FILE',
                         'PIKE_TEST_TMPDIR', 'PIKE_TEST_CASE_LIST_FILE', 'TMPDIR')
        } | {
            'PATH': f"{self.bin_dir}:{os.environ['PATH']}",
            'PIKE_BUILD_DIR': str(self.build),
            'PIKE_SKIP_LINT': '1',
            'TMPDIR': str(self.tmp_dir),
        } | overrides
        return subprocess.run(
            [self.scripts / 'check.sh', *args], cwd=self.repo, env=env,
            capture_output=True, text=True, timeout=60,
        )

    @staticmethod
    def parse_statuses(output):
        statuses = {}
        for line in output.splitlines():
            for status in ('passed', 'failed', 'not run'):
                if line.startswith(f'{status}: case '):
                    case_name = line.split(': ', 1)[1]
                    if case_name in statuses:
                        raise AssertionError(f'duplicate case line: {line}')
                    statuses[case_name] = status
        return statuses

    def test_sharded_multiple_require_failures_run_remaining_cases_once(self):
        plan = ['P'] * 24
        plan[4], plan[11] = 'R', 'R'
        start_log = self.repo / 'starts.log'
        res = self.run_check(
            PIKE_TEST_JOBS='2', SIM_PLAN=''.join(plan),
            SIM_START_LOG=str(start_log),
        )
        out = res.stdout + '\n' + res.stderr
        self.assertNotEqual(res.returncode, 0, out)
        statuses = self.parse_statuses(out)
        for i in range(1, 25):
            expected = 'failed' if i in (5, 12) else 'passed'
            self.assertEqual(statuses.get(f'case {i:02d}'), expected, out)
        self.assertIn('cases: 24 (22 passed, 2 failed, 0 not run)', out)
        self.assertIn('FAKE REQUIRE failed in case 05', out)
        starts = [int(line.split()[0]) for line in start_log.read_text().splitlines()]
        self.assertEqual(sorted(starts), list(range(1, 25)), 'each case started once')
        self.assertEqual([p for p in self.tmp_dir.iterdir()], [], 'leftover temp entries')

    def test_crashing_case_is_failed_and_later_cases_still_run(self):
        plan = ['P'] * 24
        plan[3] = 'S'
        res = self.run_check(PIKE_TEST_JOBS='3', SIM_PLAN=''.join(plan))
        out = res.stdout + '\n' + res.stderr
        self.assertNotEqual(res.returncode, 0, out)
        statuses = self.parse_statuses(out)
        self.assertEqual(statuses['case 04'], 'failed')
        self.assertEqual(statuses['case 05'], 'passed')
        self.assertEqual(statuses['case 24'], 'passed')
        self.assertIn('cases: 24 (23 passed, 1 failed, 0 not run)', out)

    def test_cases_that_cannot_start_are_named_not_run_without_looping(self):
        res = self.run_check(PIKE_TEST_JOBS='1', SIM_PLAN='P' * 24, SIM_CRASH_FROM='20')
        out = res.stdout + '\n' + res.stderr
        self.assertNotEqual(res.returncode, 0, out)
        statuses = self.parse_statuses(out)
        for i in range(1, 20):
            self.assertEqual(statuses.get(f'case {i:02d}'), 'passed', out)
        for i in range(20, 25):
            self.assertEqual(statuses.get(f'case {i:02d}'), 'not run', out)
        self.assertIn('cases: 24 (19 passed, 0 failed, 5 not run)', out)

    def test_property_random_failure_sequences_match_model_and_start_once(self):
        seed = int(os.environ.get('PIKE_PROPERTY_SEED', '255139'))
        runs = int(os.environ.get('PIKE_PROPERTY_RUNS', '5'))
        rng = random.Random(seed)
        for trial in range(runs):
            with self.subTest(seed=seed, trial=trial):
                size = rng.choice([8, 24, 40])
                alphabet = ['P'] * 5 + ['C', 'R', 'S']
                plan = [rng.choice(alphabet) for _ in range(size)]
                jobs = str(rng.choice([1, 2, 3, 4]))
                start_log = self.repo / f'starts-{trial}.log'
                res = self.run_check(
                    PIKE_TEST_JOBS=jobs, SIM_PLAN=''.join(plan),
                    SIM_START_LOG=str(start_log),
                )
                out = res.stdout + '\n' + res.stderr
                expected = {}
                for i, kind in enumerate(plan, start=1):
                    expected[f'case {i:02d}'] = 'passed' if kind == 'P' else 'failed'
                statuses = self.parse_statuses(out)
                self.assertEqual(statuses, expected, f'seed={seed} plan={plan}\n{out}')
                starts = [int(line.split()[0]) for line in start_log.read_text().splitlines()]
                self.assertEqual(
                    sorted(starts), list(range(1, size + 1)),
                    f'seed={seed} plan={plan} starts={starts}',
                )
                any_failed = any(kind != 'P' for kind in plan)
                self.assertEqual(res.returncode != 0, any_failed, out)
                self.assertEqual(list(self.tmp_dir.iterdir()), [], 'temp dirs not removed')


if __name__ == '__main__':
    unittest.main()
