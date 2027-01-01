#!/usr/bin/env python3
"""Verify check.sh's build, lint, and doctest entry points in a sandbox."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
import unittest

CHECK_SH = Path(__file__).resolve().with_name('check.sh')
RUNTIME_TARGETS = 'pike pike_fake_mcp_server pike_fake_mcp_http_server'


def write_executable(path, content):
    path.write_text(content, encoding='utf-8')
    path.chmod(0o755)


class CheckShellTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='pike-check-sh-test-')
        self.addCleanup(self.tmp.cleanup)
        self.repo = Path(self.tmp.name)
        self.scripts = self.repo / 'scripts'
        self.scripts.mkdir()
        shutil.copy2(CHECK_SH, self.scripts / 'check.sh')
        self.build = self.repo / 'custom-build'
        self.build.mkdir()
        self.ninja = self.build / 'build.ninja'
        self.ninja.touch()
        self.bin = self.repo / 'bin'
        self.bin.mkdir()
        self.log = self.repo / 'calls.log'
        self.suite = self.repo / 'suite'
        write_executable(self.suite, '''#!/usr/bin/env bash
printf 'pike_tests:%s\n' "$*" >>"$TEST_CHECK_LOG"
if [[ -n "${TEST_CHECK_FAIL:-}" ]]; then
  echo 'fixture test failure'
  exit "$TEST_CHECK_FAIL"
fi
for arg in "$@"; do
  case "$arg" in
    --help|--version|-c|--count|--dt-list-test-cases|--no-run|--no-run=1)
      echo 'fixture query output'
      exit 0 ;;
  esac
done
# Mirrors the run-stats listener in tests/test_main.cpp:
# "<cases> <cases failed> <assertions> <assertions failed>".
runs="$(grep -c '^pike_tests:' "$TEST_CHECK_LOG")"
stats="${TEST_CHECK_STATS-1 0 2 0}"
[[ "$runs" -ge 2 ]] && stats="${TEST_CHECK_LATER_STATS-$stats}"
[[ -n "$stats" ]] && echo "$stats" >>"${PIKE_TEST_STATS_FILE:-/dev/null}"
[[ -n "${TEST_CHECK_SILENT:-}" ]] && exit 0
echo '[doctest] Status: SUCCESS!'
printf '%s\n' '[doctest] test cases: 1 | 1 passed | 0 failed | 0 skipped' \
  '[doctest] assertions: 2 | 2 passed | 0 failed |'
''')
        write_executable(self.bin / 'cmake', '''#!/usr/bin/env bash
printf 'cmake:%s\n' "$*" >>"$TEST_CHECK_LOG"
if [[ $1 == --build ]]; then
  for target in "${@:3}"; do
    if [[ $target != --target ]]; then
      touch "$2/$target"
    fi
  done
  install "$TEST_CHECK_SUITE" "$2/pike_tests"
else
  while [[ $# -gt 1 ]]; do
    if [[ $1 == -B ]]; then
      mkdir -p "$2"
      shift 2
      continue
    fi
    shift
  done
fi
''')

    def run_check(self, *args, **overrides):
        self.log.unlink(missing_ok=True)
        env = os.environ | {
            'PATH': f"{self.bin}:{os.environ['PATH']}", 'PIKE_BUILD_DIR': str(self.build),
            'TEST_CHECK_LOG': str(self.log), 'TEST_CHECK_SUITE': str(self.suite),
            'PIKE_SKIP_LINT': '1', 'PIKE_TEST_JOBS': '1',
        } | overrides
        result = subprocess.run(
            [self.scripts / 'check.sh', *args], cwd=self.repo, env=env, capture_output=True, text=True,
        )
        calls = self.log.read_text(encoding='utf-8').splitlines() if self.log.exists() else []
        return result, calls

    def test_filtered_runs_build_runtime_fixtures_before_running(self):
        cases = (
            (('Unit*',), '-tc=Unit*'),
            (('Direct*',), '-tc=Direct*'),
            (('*list-models*',), '-tc=*list-models*'),
            (('*McpHost*',), '-tc=*McpHost*'),
            (('*HttpMcp*',), '-tc=*HttpMcp*'),
            (('*BrandNewE2E*', 'session*'), '-tc=*BrandNewE2E* -sc=session*'),
            (('--no-run=false', '-tc=*list-models*'), '--no-run=false -tc=*list-models*'),
            (('--out=/tmp/output', '--reporters=console'), '--out=/tmp/output --reporters=console'),
            (('*MissingFile*',), '-tc=*MissingFile*'),
        )
        for args, doctest_args in cases:
            with self.subTest(args=args):
                for name in ('pike_tests pike pike_fake_mcp_server pike_fake_mcp_http_server').split():
                    (self.build / name).unlink(missing_ok=True)
                result, calls = self.run_check(*args, PIKE_PROGRESS='1')
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn('PASS: pike_tests (1/1 test cases, 2/2 assertions)', result.stdout)
                self.assertIn('[check] tests', result.stderr)
                self.assertEqual(calls, [
                    f'cmake:--build {self.build} --target pike_tests {RUNTIME_TARGETS}',
                    f'pike_tests:{doctest_args}',
                ])
                self.assertTrue(all((self.build / name).is_file() for name in RUNTIME_TARGETS.split()))

    def test_query_builds_only_doctest(self):
        for args in (('--help',), ('--version',), ('-c', '-tc=Unit*'),
                     ('--dt-list-test-cases',), ('--no-run=1', '-tc=Unit*')):
            with self.subTest(args=args):
                result, calls = self.run_check(*args)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(calls, [
                    f'cmake:--build {self.build} --target pike_tests', f'pike_tests:{" ".join(args)}',
                ])
                self.assertEqual(result.stdout.splitlines(), ['fixture query output'])

    def test_run_that_verifies_nothing_fails(self):
        cases = (
            ('0 0 0 0', 'no test cases matched'),
            ('1 0 0 0', 'no assertions ran'),
            ('', 'pike_tests reported no run statistics'),
        )
        for stats, message in cases:
            with self.subTest(stats=stats):
                result, _ = self.run_check('Unit*', 'Sub*', TEST_CHECK_STATS=stats)
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn(f'FAIL: {message}', result.stderr)
                self.assertIn('[filter: Unit* Sub*]', result.stderr)
                self.assertNotIn('PASS', result.stdout)
                self.assertNotIn('SUCCESS!', result.stderr)

    def test_every_repeat_must_run_assertions(self):
        result, calls = self.run_check('Unit*', PIKE_TEST_REPEAT='3', TEST_CHECK_LATER_STATS='1 0 0 0')
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn('on repeat 2/3', result.stderr)
        self.assertEqual(len(calls), 3)

    def test_summary_does_not_depend_on_reporter_output(self):
        for args in (('-tc=Unit*', '-q'), ('-tc=Unit*', '--reporters=xml')):
            with self.subTest(args=args):
                result, _ = self.run_check(*args, TEST_CHECK_SILENT='1')
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn('PASS: pike_tests (1/1 test cases, 2/2 assertions)', result.stdout)

    def test_configure_prefers_clang_and_respects_explicit_compilers(self):
        self.ninja.unlink()
        for name in ('clang', 'clang++'):
            write_executable(self.bin / name, '#!/usr/bin/env bash\nexit 0\n')
        for cc, cxx in (('', ''), ('gcc', 'g++')):
            with self.subTest(cxx=cxx):
                result, calls = self.run_check('Unit*', CC=cc, CXX=cxx, PIKE_BUILD_TYPE='Release')
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn('-DCMAKE_BUILD_TYPE=Release', calls[0])
                self.assertEqual('-DCMAKE_CXX_COMPILER=clang++' in calls[0], not cxx)

    def stub_lint_scripts(self, *, log_args=False):
        logged = "' '.join([{name!r}, *sys.argv[1:]])" if log_args else '{name!r}'
        for name in ('check_architecture_rules.py', 'check_format.py', 'check_headers.py',
                     'check_test_tus.py', 'check_tidy.py', 'check_unity_batches.py',
                     'check_gcc_release.py', 'check_acceptance_changes.py'):
            (self.scripts / name).write_text(
                f'import sys\nfrom pathlib import Path\nwith Path({str(self.log)!r}).open("a") as log:\n'
                f'    print({logged.format(name=name)}, file=log)\n', encoding='utf-8',
            )

    def test_finish_gate_builds_all_and_checks_self_containment_before_tests(self):
        self.stub_lint_scripts()
        result, calls = self.run_check(PIKE_SKIP_LINT='0')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls, [
            'check_acceptance_changes.py', 'check_architecture_rules.py', 'check_format.py', f'cmake:--build {self.build}',
            'check_headers.py', 'check_test_tus.py', 'check_unity_batches.py', 'check_gcc_release.py', 'pike_tests:',
        ])
        self.assertNotIn('NOTE:', result.stdout)

    def test_acceptance_note_is_reported_by_the_finish_gate_only(self):
        self.stub_lint_scripts()
        stub = self.scripts / 'check_acceptance_changes.py'
        stub.write_text('print("NOTE: protected fixture")\n', encoding='utf-8')
        result, _ = self.run_check(PIKE_SKIP_LINT='0')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.splitlines()[-1], 'NOTE: protected fixture')
        result, _ = self.run_check('Unit*', PIKE_SKIP_LINT='0')
        self.assertNotIn('NOTE:', result.stdout)

        stub.write_text('import sys\nsys.exit("FAIL: stale list")\n', encoding='utf-8')
        result, _ = self.run_check(PIKE_SKIP_LINT='0')
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn('FAIL: stale list', result.stderr)

    def test_lint_steps_are_skipped_only_explicitly_and_reported(self):
        self.stub_lint_scripts()
        result, calls = self.run_check(
            PIKE_SKIP_LINT='0', PIKE_SKIP_FORMAT_CHECK='1', PIKE_SKIP_HEADERS_CHECK='1',
            PIKE_SKIP_GCC_CHECK='1', PIKE_SKIP_TIDY_CHECK='1',
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls, [
            'check_acceptance_changes.py', 'check_architecture_rules.py', f'cmake:--build {self.build}', 'pike_tests:',
        ])
        for step in ('clang-format (PIKE_SKIP_FORMAT_CHECK=1)',
                     'header, test-file, and unity-batch self-containment (PIKE_SKIP_HEADERS_CHECK=1)',
                     'GCC Release check (PIKE_SKIP_GCC_CHECK=1)',
                     'clang-tidy (PIKE_SKIP_TIDY_CHECK=1)'):
            self.assertIn(f'NOTE: skipped {step}', result.stdout)

    def test_failing_lint_tool_fails_the_gate(self):
        self.stub_lint_scripts()
        (self.scripts / 'check_format.py').write_text(
            'import sys\nprint("FAIL: clang-format not found", file=sys.stderr)\nsys.exit(1)\n', encoding='utf-8')
        result, calls = self.run_check(PIKE_SKIP_LINT='0')
        self.assertEqual(result.returncode, 1)
        self.assertIn('FAIL: clang-format not found', result.stderr)
        self.assertEqual(calls, ['check_acceptance_changes.py', 'check_architecture_rules.py'])

    def test_changed_files_are_diffed_against_merge_base_with_main(self):
        self.stub_lint_scripts(log_args=True)

        def git(*args):
            return subprocess.run(
                ['git', '-c', 'user.name=t', '-c', 'user.email=t@example.invalid', *args],
                cwd=self.repo, check=True, capture_output=True, text=True,
            ).stdout.strip()

        git('init', '-q', '-b', 'main')
        (self.repo / '.gitignore').write_text('custom-build/\nbin/\ncalls.log\nsuite\n', encoding='utf-8')
        git('add', '-A')
        git('commit', '-q', '-m', 'base')
        base = git('rev-parse', 'HEAD')
        git('checkout', '-q', '-b', 'feature')
        (self.repo / 'src').mkdir()
        (self.repo / 'src' / 'Committed.cpp').write_text('int x;\n', encoding='utf-8')
        git('add', '-A')
        git('commit', '-q', '-m', 'committed work')

        # Committed-only work on a branch is still linted against main.
        result, calls = self.run_check(PIKE_SKIP_LINT='0', CI='')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(f'check_format.py --fix --changed --base {base}', calls)
        self.assertIn(f'check_headers.py -p {self.build} --changed --base {base}', calls)
        self.assertIn(f'check_test_tus.py -p {self.build} --changed --base {base}', calls)
        self.assertIn(f'check_gcc_release.py -p {self.build} --changed --base {base}', calls)
        self.assertIn(f'check_tidy.py -p {self.build} --changed --base {base}', calls)

        # CI lints the whole tree in dedicated jobs; an explicit base still wins.
        result, calls = self.run_check(PIKE_SKIP_LINT='0', CI='true')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('check_format.py', calls)
        self.assertIn(f'check_headers.py -p {self.build} --changed --base HEAD', calls)
        self.assertFalse(any(c.startswith('check_tidy.py') for c in calls))
        result, calls = self.run_check(PIKE_SKIP_LINT='0', CI='true', PIKE_CHANGED_BASE=base)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(f'check_tidy.py -p {self.build} --changed --base {base}', calls)

    def test_passing_build_hides_cmake_glob_recheck_noise(self):
        write_executable(self.bin / 'cmake', '''#!/usr/bin/env bash
printf 'cmake:%s\n' "$*" >>"$TEST_CHECK_LOG"
printf '%s\n' '[0/2] Re-checking globbed directories...' 'The following files were added:' \
  '  +/repo/tests/NewTest.cpp' 'The following files were removed:' '  -/repo/tests/OldTest.cpp' \
  '[1/2] Building CXX object a.o' 'src/a.cpp:1:1: warning: kept diagnostic'
install "$TEST_CHECK_SUITE" "$2/pike_tests"
''')
        result, _ = self.run_check('Unit*')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.splitlines(), [
            'src/a.cpp:1:1: warning: kept diagnostic',
            'PASS: pike_tests (1/1 test cases, 2/2 assertions) [filter: Unit*]',
        ])

    def test_repeat_and_exit_status(self):
        result, calls = self.run_check('Unit*', PIKE_TEST_REPEAT='2')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls[1:], ['pike_tests:-tc=Unit*'] * 2)
        self.assertIn('[2x]', result.stdout)
        result, _ = self.run_check('Unit*', PIKE_TEST_REPEAT='2', TEST_CHECK_FAIL='7')
        self.assertEqual(result.returncode, 7)
        self.assertIn('FAIL: pike_tests failed on repeat 1/2', result.stderr)
        self.assertIn('fixture test failure', result.stderr)

    def test_sanitize_flag_configures_and_runs_isolated_build(self):
        sanitize_build = self.repo / 'build' / 'sanitize'
        (self.repo / 'compile_commands.json').write_text('dev-db', encoding='utf-8')
        result, calls = self.run_check(
            '--sanitize', '*Bash*', PIKE_BUILD_DIR='', PIKE_SKIP_LINT='0',
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('[sanitize]', result.stdout)
        self.assertIn('[filter: *Bash*]', result.stdout)
        self.assertIn(f'-B {sanitize_build}', calls[0])
        self.assertIn('-DPIKE_SANITIZE_ADDRESS=ON', calls[0])
        self.assertIn('-DPIKE_SANITIZE_UNDEFINED=ON', calls[0])
        self.assertEqual(calls[1], f'cmake:--build {sanitize_build} --target pike_tests {RUNTIME_TARGETS}')
        self.assertEqual(calls[2], 'pike_tests:-tc=*Bash*')
        self.assertEqual((self.repo / 'compile_commands.json').read_text(encoding='utf-8'), 'dev-db')

    def test_parallel_level_defaults_from_memory_and_respects_override(self):
        write_executable(self.bin / 'cmake', '''#!/usr/bin/env bash
printf 'cmake:jobs=%s:%s\n' "${CMAKE_BUILD_PARALLEL_LEVEL:-}" "$*" >>"$TEST_CHECK_LOG"
install "$TEST_CHECK_SUITE" "$2/pike_tests"
''')
        env_unset = {k: v for k, v in os.environ.items() if k != 'CMAKE_BUILD_PARALLEL_LEVEL'}
        env_unset |= {
            'PATH': f"{self.bin}:{os.environ['PATH']}", 'PIKE_BUILD_DIR': str(self.build),
            'TEST_CHECK_LOG': str(self.log), 'TEST_CHECK_SUITE': str(self.suite),
            'PIKE_SKIP_LINT': '1',
        }
        self.log.unlink(missing_ok=True)
        res = subprocess.run([self.scripts / 'check.sh', 'Unit*'], cwd=self.repo,
                             env=env_unset, capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stderr)
        calls = self.log.read_text(encoding='utf-8').splitlines()
        self.assertRegex(calls[0], r'^cmake:jobs=[1-9][0-9]*:')

        res2, calls2 = self.run_check('Unit*', CMAKE_BUILD_PARALLEL_LEVEL='3')
        self.assertEqual(res2.returncode, 0, res2.stderr)
        self.assertTrue(calls2[0].startswith('cmake:jobs=3:'), calls2[0])

    def test_parallel_sharding_splits_large_suite_and_aggregates_counts(self):
        write_executable(self.suite, '''#!/usr/bin/env bash
printf 'pike_tests:%s\n' "$*" >>"$TEST_CHECK_LOG"
for arg in "$@"; do
  if [[ "$arg" == "--count" ]]; then
    echo '[doctest] unskipped test cases passing the current filters: 24'
    exit 0
  fi
done
if [[ -n "${TEST_CHECK_FAIL_RANGE:-}" && "$*" == *"${TEST_CHECK_FAIL_RANGE}"* ]]; then
  echo 'sharded fixture failure' >&2
  exit 3
fi
# Each shard starts two of the 24 matching cases.
if [[ -n "${TEST_CHECK_EMPTY_RANGE:-}" && "$*" != *"${TEST_CHECK_EMPTY_RANGE}"* ]]; then
  echo '2 0 0 0' >>"${PIKE_TEST_STATS_FILE:-/dev/null}"
else
  echo "2 0 ${TEST_CHECK_SHARD_ASSERTS:-5} 0" >>"${PIKE_TEST_STATS_FILE:-/dev/null}"
fi
printf '%s\n' '[doctest] test cases: 24 | 24 passed | 0 failed | 0 skipped' \
  '[doctest] assertions: 5 | 5 passed | 0 failed |'
''')
        res, calls = self.run_check(PIKE_TEST_JOBS='2')
        self.assertEqual(res.returncode, 0, res.stderr)
        shard_calls = [c for c in calls if '--first=' in c]
        self.assertEqual(len(shard_calls), 12)
        self.assertIn('PASS: pike_tests (24/24 test cases, 60/60 assertions)', res.stdout)

        # Only the aggregate has to be non-zero, not each shard.
        res_one, _ = self.run_check(PIKE_TEST_JOBS='2', TEST_CHECK_EMPTY_RANGE='--first=1 ')
        self.assertEqual(res_one.returncode, 0, res_one.stderr)
        self.assertIn('24/24 test cases, 5/5 assertions', res_one.stdout)
        res_none, _ = self.run_check(PIKE_TEST_JOBS='2', TEST_CHECK_SHARD_ASSERTS='0')
        self.assertEqual(res_none.returncode, 1, res_none.stdout)
        self.assertIn('FAIL: no assertions ran', res_none.stderr)

        # Shard failure propagates non-zero exit code and stderr.
        res_fail, _ = self.run_check(PIKE_TEST_JOBS='2', TEST_CHECK_FAIL_RANGE='--first=1 ')
        self.assertEqual(res_fail.returncode, 3)
        self.assertIn('sharded fixture failure', res_fail.stderr)

    @unittest.skipUnless(shutil.which('flock'), 'flock not installed')
    def test_full_local_run_serializes_with_flock_and_avoids_nested_deadlock(self):
        self.stub_lint_scripts()
        lock_file = self.repo / 'gate.lock'
        ready_file = self.repo / 'holder.ready'
        release_file = self.repo / 'holder.release'
        holder = subprocess.Popen(
            [
                'flock', '-x', str(lock_file), 'bash', '-c',
                f'touch "{ready_file}"; while [ ! -e "{release_file}" ]; do sleep 0.05; done',
            ],
        )
        try:
            for _ in range(100):
                if ready_file.exists():
                    break
                time.sleep(0.02)
            self.assertTrue(ready_file.exists(), 'lock holder did not acquire lock')

            # Nested call inheriting PIKE_CHECK_LOCK_HELD=1 must not deadlock while held.
            res_nested, _ = self.run_check(
                PIKE_SKIP_LINT='0', PIKE_CHECK_LOCK_FILE=str(lock_file),
                PIKE_CHECK_LOCK_HELD='1', CI='',
            )
            self.assertEqual(res_nested.returncode, 0, res_nested.stderr)
            self.assertNotIn('waiting for another', res_nested.stderr)

            # Start full check.sh; it should block until holder releases the lock.
            env = {k: v for k, v in os.environ.items() if k != 'PIKE_CHECK_LOCK_HELD'} | {
                'PATH': f"{self.bin}:{os.environ['PATH']}",
                'PIKE_BUILD_DIR': str(self.build),
                'TEST_CHECK_LOG': str(self.log),
                'TEST_CHECK_SUITE': str(self.suite),
                'PIKE_SKIP_LINT': '0',
                'PIKE_TEST_JOBS': '1',
                'PIKE_CHECK_LOCK_FILE': str(lock_file),
                'CI': '',
            }
            waiter = subprocess.Popen(
                [self.scripts / 'check.sh'], cwd=self.repo, env=env,
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            )
            time.sleep(0.2)
            self.assertIsNone(waiter.poll(), 'full check.sh bypassed held flock')

            # Release holder and confirm waiter finishes cleanly with notice.
            release_file.touch()
            out, err = waiter.communicate(timeout=30)
            self.assertEqual(waiter.returncode, 0, out + err)
            self.assertIn('[check] waiting for another ./scripts/check.sh run to finish', err)
            self.assertIn('PASS: pike_tests (1/1 test cases, 2/2 assertions)', out)
        finally:
            release_file.touch()
            holder.wait(timeout=10)

    @unittest.skipUnless(shutil.which('flock'), 'flock not installed')
    def test_flock_is_skipped_for_filtered_runs_and_when_disabled(self):
        self.stub_lint_scripts()
        lock_file = self.repo / 'gate.lock'
        ready_file = self.repo / 'holder.ready'
        release_file = self.repo / 'holder.release'
        holder = subprocess.Popen(
            [
                'flock', '-x', str(lock_file), 'bash', '-c',
                f'touch "{ready_file}"; while [ ! -e "{release_file}" ]; do sleep 0.05; done',
            ],
        )
        try:
            for _ in range(100):
                if ready_file.exists():
                    break
                time.sleep(0.02)
            self.assertTrue(ready_file.exists(), 'lock holder did not acquire lock')

            res_filtered, _ = self.run_check(
                'Unit*', PIKE_SKIP_LINT='0', PIKE_CHECK_LOCK_FILE=str(lock_file),
                PIKE_CHECK_LOCK_HELD='0', CI='',
            )
            self.assertEqual(res_filtered.returncode, 0, res_filtered.stderr)
            self.assertNotIn('waiting for another', res_filtered.stderr)

            res_disabled, _ = self.run_check(
                PIKE_SKIP_LINT='0', PIKE_CHECK_LOCK='0',
                PIKE_CHECK_LOCK_FILE=str(lock_file), PIKE_CHECK_LOCK_HELD='0', CI='',
            )
            self.assertEqual(res_disabled.returncode, 0, res_disabled.stderr)
            self.assertNotIn('waiting for another', res_disabled.stderr)
        finally:
            release_file.touch()
            holder.wait(timeout=10)


if __name__ == '__main__':
    unittest.main()
