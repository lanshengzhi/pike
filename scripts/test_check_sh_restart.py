#!/usr/bin/env python3
"""Self-tests for check.sh process restarts and per-case status reporting."""
import os
from pathlib import Path
import random
import shutil
import signal
import subprocess
import tempfile
import time
import unittest

CHECK_SH = Path(__file__).resolve().with_name('check.sh')

# Stand-in for pike_tests with Pike's RunnerListener protocol: writes per-case
# journal records, stats at test_run_end, and case lists for query runs. Each
# case's scripted outcome comes from SIM_PLAN (P=pass, C=failed CHECK, R=failed
# REQUIRE exit 86, S=SIGSEGV mid-case after reportFatal bookkeeping, W=spawn
# setsid sleeper and wait for signal).
FAKE_SUITE = r'''#!/usr/bin/env python3
import os, signal, sys, time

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
            for name in names[first - 1:last]:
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
abort_after = max(0, opt_int('--abort-after', 0))
abort_after = max(abort_after, opt_int('-aa', 0))
spawn_setsid = os.environ.get('SIM_SPAWN_SETSID_FILE')
ro_dir_name = os.environ.get('SIM_CREATE_RO_DIR')
ro_dir_mode = int(os.environ.get('SIM_RO_DIR_MODE', '500'), 8)
ext_dir_path = os.environ.get('SIM_EXT_TEMP_DIR')
ext_symlink_path = os.environ.get('SIM_EXT_SYMLINK')
crash_zero_asserts = os.environ.get('SIM_CRASH_ZERO_ASSERTS') == '1'
wait_forever = os.environ.get('SIM_WAIT_FOREVER_FILE')

def spawn_setsid_sleeper():
    rfd, wfd = os.pipe()
    mid = os.fork()
    if mid == 0:
        os.close(rfd)
        gc = os.fork()
        if gc == 0:
            os.close(wfd)
            os.setsid()
            os.execl('/bin/sleep', 'sleep', '300')
            os._exit(127)
        os.write(wfd, f'{gc}\n'.encode('ascii'))
        os.close(wfd)
        os._exit(0)
    os.close(wfd)
    data = os.read(rfd, 64).decode('ascii').strip()
    os.close(rfd)
    os.waitpid(mid, 0)
    return data

def append_cleanup_dir(path):
    cf = os.environ.get('PIKE_TEST_CLEANUP_DIRS_FILE')
    if cf:
        with open(cf, 'a', encoding='utf-8') as clf:
            clf.write(path + '\n')

started, failed, asserts, failed_asserts = 0, 0, 0, 0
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
    if kind in ('R', 'S'):
        if spawn_setsid:
            data = spawn_setsid_sleeper()
            with open(spawn_setsid, 'w', encoding='utf-8') as gf:
                gf.write(data + '\n')
        if ro_dir_name:
            base = os.environ.get('PIKE_TEST_TMPDIR') or '/tmp'
            ro = os.path.join(base, ro_dir_name)
            os.makedirs(ro, exist_ok=True)
            with open(os.path.join(ro, 'locked.txt'), 'w', encoding='utf-8') as rf:
                rf.write('x')
            os.chmod(ro, ro_dir_mode)
        if ext_dir_path:
            os.makedirs(ext_dir_path, exist_ok=True)
            with open(os.path.join(ext_dir_path, 'item.txt'), 'w', encoding='utf-8') as ef:
                ef.write('x')
            append_cleanup_dir(ext_dir_path)
        if ext_symlink_path:
            append_cleanup_dir(ext_symlink_path)
    if kind == 'W' and wait_forever:
        if ext_dir_path:
            os.makedirs(ext_dir_path, exist_ok=True)
            with open(os.path.join(ext_dir_path, 'item.txt'), 'w', encoding='utf-8') as ef:
                ef.write('x')
            append_cleanup_dir(ext_dir_path)
        data = spawn_setsid_sleeper()
        tmp_wf = f'{wait_forever}.{os.getpid()}.tmp'
        with open(tmp_wf, 'w', encoding='utf-8') as wf:
            wf.write(f'{os.getpid()} {data}\n')
        os.replace(tmp_wf, wait_forever)
        time.sleep(300)
    if kind == 'R':
        failed_asserts += 1
        jwrite(f'require_fail\t{i}\t1')
        sys.stderr.write(f'FAKE REQUIRE failed in {names[i - 1]}\n')
        sys.stderr.flush()
        sys.stdout.flush()
        os._exit(86)
    if kind == 'S':
        jwrite(f'crash\t{i}\tSIGSEGV')
        if crash_zero_asserts:
            jwrite(f'end\t{i}\t0\t0')
        else:
            jwrite(f'end\t{i}\t0\t1')
            failed_asserts += 1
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
        failed_asserts += 2
        jwrite(f'end\t{i}\t0\t2')
    else:
        jwrite(f'end\t{i}\t1\t0')
    if abort_after > 0 and failed_asserts >= abort_after:
        break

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

    def _make_env(self, **overrides):
        return {
            k: v for k, v in os.environ.items()
            if k not in ('PIKE_TEST_STATS_FILE', 'PIKE_TEST_JOURNAL_FILE',
                         'PIKE_TEST_TMPDIR', 'PIKE_TEST_CASE_LIST_FILE',
                         'PIKE_TEST_CLEANUP_DIRS_FILE', 'TMPDIR')
        } | {
            'PATH': f"{self.bin_dir}:{os.environ['PATH']}",
            'PIKE_BUILD_DIR': str(self.build),
            'PIKE_SKIP_LINT': '1',
            'TMPDIR': str(self.tmp_dir),
        } | overrides

    @staticmethod
    def _is_alive(pid):
        stat_path = Path(f'/proc/{pid}/stat')
        if not stat_path.exists():
            return False
        text = stat_path.read_text(encoding='utf-8', errors='replace')
        rp = text.rfind(')')
        return rp >= 0 and rp + 2 < len(text) and text[rp + 2] != 'Z'

    def run_check(self, *args, **overrides):
        return subprocess.run(
            [self.scripts / 'check.sh', *args], cwd=self.repo,
            env=self._make_env(**overrides),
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

    def test_clean_suite_emits_no_per_case_status_lines(self):
        res = self.run_check(PIKE_TEST_JOBS='2', SIM_PLAN='P' * 24)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertIn('PASS: pike_tests (24/24 test cases, 48/48 assertions)', res.stdout)
        self.assertNotIn('Test case statuses:', res.stderr)
        self.assertNotIn('passed: case ', res.stderr)

    def test_first_last_failure_reports_only_selected_range_with_exact_names(self):
        plan = 'PPRPP'
        res = self.run_check('--first=2', '--last=4', PIKE_TEST_JOBS='1', SIM_PLAN=plan)
        out = res.stdout + '\n' + res.stderr
        self.assertNotEqual(res.returncode, 0, out)
        statuses = self.parse_statuses(out)
        self.assertEqual(
            statuses,
            {'case 02': 'passed', 'case 03': 'failed', 'case 04': 'passed'},
            out,
        )
        self.assertIn('cases: 3 (2 passed, 1 failed, 0 not run)', out)

    def test_abort_after_stops_restarting_and_marks_remaining_not_run(self):
        plan = 'PRPPP'
        res = self.run_check('--abort-after=1', PIKE_TEST_JOBS='1', SIM_PLAN=plan)
        out = res.stdout + '\n' + res.stderr
        self.assertNotEqual(res.returncode, 0, out)
        statuses = self.parse_statuses(out)
        self.assertEqual(
            statuses,
            {
                'case 01': 'passed',
                'case 02': 'failed',
                'case 03': 'not run',
                'case 04': 'not run',
                'case 05': 'not run',
            },
            out,
        )

    def test_crash_cleans_setsid_grandchild_readonly_dir_and_external_temp_dir(self):
        gc_file = self.repo / 'grandchild.pid'
        ext_dir = self.repo / 'external-temp'
        res = self.run_check(
            PIKE_TEST_JOBS='1',
            SIM_PLAN='PSPP',
            SIM_SPAWN_SETSID_FILE=str(gc_file),
            SIM_CREATE_RO_DIR='ro-subdir',
            SIM_EXT_TEMP_DIR=str(ext_dir),
        )
        out = res.stdout + '\n' + res.stderr
        self.assertNotEqual(res.returncode, 0, out)
        gc_pid = int(gc_file.read_text(encoding='utf-8').strip())
        alive = self._is_alive(gc_pid)
        if alive:
            try:
                os.kill(gc_pid, signal.SIGKILL)
            except OSError:
                pass
        self.assertFalse(alive, f'setsid grandchild {gc_pid} still alive after crash')
        self.assertEqual(list(self.tmp_dir.iterdir()), [], 'readonly temp dir not removed')
        self.assertFalse(ext_dir.exists(), 'external temp dir listed in sidecar not removed')

    def test_crash_before_first_case_reports_all_cases_not_run(self):
        res = self.run_check(PIKE_TEST_JOBS='1', SIM_PLAN='P' * 24, SIM_CRASH_FROM='1')
        out = res.stdout + '\n' + res.stderr
        self.assertNotEqual(res.returncode, 0, out)
        statuses = self.parse_statuses(out)
        for i in range(1, 25):
            self.assertEqual(statuses.get(f'case {i:02d}'), 'not run', out)
        self.assertIn('cases: 24 (0 passed, 0 failed, 24 not run)', out)

    def test_crash_cleans_unreadable_dir(self):
        res = self.run_check(
            PIKE_TEST_JOBS='1',
            SIM_PLAN='PRPPP',
            SIM_CREATE_RO_DIR='unreadable-subdir',
            SIM_RO_DIR_MODE='000',
        )
        out = res.stdout + '\n' + res.stderr
        self.assertNotEqual(res.returncode, 0, out)
        self.assertNotIn('TypeError', out)
        statuses = self.parse_statuses(out)
        self.assertEqual(
            statuses,
            {
                'case 01': 'passed',
                'case 02': 'failed',
                'case 03': 'passed',
                'case 04': 'passed',
                'case 05': 'passed',
            },
            out,
        )
        self.assertEqual(list(self.tmp_dir.iterdir()), [], 'unreadable temp dir not removed')

    def test_crash_unlinks_top_level_symlink_without_deleting_target(self):
        for suffix in ('', '/'):
            with self.subTest(suffix=suffix):
                target_dir = self.repo / f'symlink-target-{len(suffix)}'
                target_dir.mkdir()
                marker = target_dir / 'keep.txt'
                marker.write_text('keep', encoding='utf-8')
                symlink_path = self.repo / f'external-link-{len(suffix)}'
                symlink_path.symlink_to(target_dir)
                res = self.run_check(
                    PIKE_TEST_JOBS='1',
                    SIM_PLAN='PRPPP',
                    SIM_EXT_SYMLINK=str(symlink_path) + suffix,
                )
                out = res.stdout + '\n' + res.stderr
                self.assertNotEqual(res.returncode, 0, out)
                self.assertFalse(symlink_path.is_symlink(), 'top-level symlink not unlinked')
                self.assertTrue(marker.exists(), 'symlink target must not be deleted')

    def test_abort_after_stops_after_segfault_with_zero_prior_asserts(self):
        res = self.run_check(
            '--abort-after=1',
            PIKE_TEST_JOBS='1',
            SIM_PLAN='PSPPP',
            SIM_CRASH_ZERO_ASSERTS='1',
        )
        out = res.stdout + '\n' + res.stderr
        self.assertNotEqual(res.returncode, 0, out)
        statuses = self.parse_statuses(out)
        self.assertEqual(
            statuses,
            {
                'case 01': 'passed',
                'case 02': 'failed',
                'case 03': 'not run',
                'case 04': 'not run',
                'case 05': 'not run',
            },
            out,
        )

    def test_abort_after_counts_budget_across_restarts(self):
        # case 02 (R) spends 1 failed assertion and exits 86; case 03 (C) spends
        # 2 more (total 3 == --abort-after=3), so case 04..06 must stay not run.
        for flag in ('--abort-after=3', '-aa=3'):
            with self.subTest(flag=flag):
                res = self.run_check(flag, PIKE_TEST_JOBS='1', SIM_PLAN='PRCCPP')
                out = res.stdout + '\n' + res.stderr
                self.assertNotEqual(res.returncode, 0, out)
                statuses = self.parse_statuses(out)
                self.assertEqual(
                    statuses,
                    {
                        'case 01': 'passed',
                        'case 02': 'failed',
                        'case 03': 'failed',
                        'case 04': 'not run',
                        'case 05': 'not run',
                        'case 06': 'not run',
                    },
                    out,
                )

    def _verify_signal_cleanup(self, *, jobs, plan, send_fn, expected_rc):
        pid_file = self.repo / f'waiting-{jobs}-{expected_rc}.pids'
        ext_dir = self.repo / f'signal-ext-{jobs}-{expected_rc}'
        env = self._make_env(
            PIKE_TEST_JOBS=jobs,
            SIM_PLAN=plan,
            SIM_WAIT_FOREVER_FILE=str(pid_file),
            SIM_EXT_TEMP_DIR=str(ext_dir),
        )
        proc = subprocess.Popen(
            [self.scripts / 'check.sh'], cwd=self.repo, env=env,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            start_new_session=True,
        )
        test_pid, gc_pid = 0, 0
        try:
            deadline = time.monotonic() + 10
            while not pid_file.exists() and time.monotonic() < deadline:
                time.sleep(0.05)
            self.assertTrue(pid_file.exists(), 'fixture never started waiting')
            test_pid, gc_pid = (int(x) for x in pid_file.read_text(encoding='utf-8').split())
            send_fn(proc)
            rc = proc.wait(timeout=10)
            self.assertEqual(rc, expected_rc)

            cleanup_deadline = time.monotonic() + 5
            while (self._is_alive(test_pid) or self._is_alive(gc_pid)) and time.monotonic() < cleanup_deadline:
                time.sleep(0.05)
            self.assertFalse(self._is_alive(test_pid), f'test process {test_pid} survived signal')
            self.assertFalse(self._is_alive(gc_pid), f'setsid grandchild {gc_pid} survived signal')
            self.assertFalse(ext_dir.exists(), 'external temp dir leaked after signal')
            self.assertEqual(list(self.tmp_dir.iterdir()), [], 'temp dirs leaked after signal')
        finally:
            if proc.poll() is None:
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except OSError:
                    pass
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    pass
            for pid in (test_pid, gc_pid):
                if pid > 1:
                    try:
                        os.kill(pid, signal.SIGKILL)
                    except OSError:
                        pass

    def test_sigterm_to_check_sh_cleans_test_process_and_temp_dir(self):
        def send_double_term(p):
            p.send_signal(signal.SIGTERM)
            time.sleep(0.05)
            p.send_signal(signal.SIGTERM)

        self._verify_signal_cleanup(
            jobs='1', plan='W',
            send_fn=send_double_term,
            expected_rc=143,
        )

    def test_sigint_to_process_group_cleans_test_process_and_temp_dir(self):
        self._verify_signal_cleanup(
            jobs='1', plan='W',
            send_fn=lambda p: os.killpg(p.pid, signal.SIGINT),
            expected_rc=130,
        )

    def test_sharded_sigterm_cleans_test_process_and_temp_dir(self):
        self._verify_signal_cleanup(
            jobs='2', plan='W' + 'P' * 15,
            send_fn=lambda p: p.send_signal(signal.SIGTERM),
            expected_rc=143,
        )

    def test_sharded_sigterm_escalates_to_sigkill_for_hung_subreaper(self):
        pid_file = self.repo / 'waiting-hung-subreaper.pids'
        ext_dir = self.repo / 'signal-ext-hung-subreaper'
        env = self._make_env(
            PIKE_TEST_JOBS='2',
            SIM_PLAN='W' + 'P' * 15,
            SIM_WAIT_FOREVER_FILE=str(pid_file),
            SIM_EXT_TEMP_DIR=str(ext_dir),
        )
        proc = subprocess.Popen(
            [self.scripts / 'check.sh'], cwd=self.repo, env=env,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            start_new_session=True,
        )
        test_pid, gc_pid, subreaper_pid = 0, 0, 0
        try:
            deadline = time.monotonic() + 10
            while not pid_file.exists() and time.monotonic() < deadline:
                time.sleep(0.05)
            self.assertTrue(pid_file.exists(), 'fixture never started waiting')
            test_pid, gc_pid = (int(x) for x in pid_file.read_text(encoding='utf-8').split())
            stat_text = Path(f'/proc/{test_pid}/stat').read_text(encoding='utf-8')
            subreaper_pid = int(stat_text[stat_text.rfind(')') + 2:].split()[1])
            self.assertGreater(subreaper_pid, 1)

            # Freeze the subreaper so SIGTERM cannot be handled; sharded worker
            # must still wake on stop_requested and escalate to SIGKILL.
            os.kill(subreaper_pid, signal.SIGSTOP)
            proc.send_signal(signal.SIGTERM)
            rc = proc.wait(timeout=10)
            self.assertEqual(rc, 143)
            self.assertFalse(self._is_alive(subreaper_pid), 'hung subreaper survived SIGKILL escalation')
            self.assertFalse(ext_dir.exists(), 'external temp dir leaked after hung subreaper escalation')
            self.assertEqual(list(self.tmp_dir.iterdir()), [], 'temp dirs leaked after hung subreaper escalation')
        finally:
            if proc.poll() is None:
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except OSError:
                    pass
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    pass
            for pid in (subreaper_pid, test_pid, gc_pid):
                if pid > 1:
                    try:
                        os.kill(pid, signal.SIGKILL)
                    except OSError:
                        pass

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
