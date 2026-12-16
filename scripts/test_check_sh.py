#!/usr/bin/env python3
"""Verify check.sh's build, lint, and doctest entry points in a sandbox."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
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
        return result, self.log.read_text(encoding='utf-8').splitlines()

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

    def test_finish_gate_builds_all_and_checks_headers_before_tests(self):
        for name in ('check_architecture_rules.py', 'check_format.py', 'check_headers.py'):
            (self.scripts / name).write_text(
                f'from pathlib import Path\nwith Path({str(self.log)!r}).open("a") as log:\n'
                f'    print({name!r}, file=log)\n', encoding='utf-8',
            )
        result, calls = self.run_check(PIKE_SKIP_LINT='0', PIKE_SKIP_FORMAT_CHECK='1')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls, [
            'check_architecture_rules.py', f'cmake:--build {self.build}',
            'check_headers.py', 'pike_tests:',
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
printf '%s\n' '[doctest] test cases: 24 | 24 passed | 0 failed | 0 skipped' \
  '[doctest] assertions: 5 | 5 passed | 0 failed |'
''')
        res, calls = self.run_check(PIKE_TEST_JOBS='2')
        self.assertEqual(res.returncode, 0, res.stderr)
        shard_calls = [c for c in calls if '--first=' in c]
        self.assertEqual(len(shard_calls), 12)
        self.assertIn('PASS: pike_tests (24/24 test cases, 60/60 assertions)', res.stdout)

        # Shard failure propagates non-zero exit code and stderr.
        res_fail, _ = self.run_check(PIKE_TEST_JOBS='2', TEST_CHECK_FAIL_RANGE='--first=1 ')
        self.assertEqual(res_fail.returncode, 3)
        self.assertIn('sharded fixture failure', res_fail.stderr)


if __name__ == '__main__':
    unittest.main()
