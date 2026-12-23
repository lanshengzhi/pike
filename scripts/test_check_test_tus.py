#!/usr/bin/env python3
"""Unit tests for scripts/check_test_tus.py (standalone test-file compilation)."""
import json
import os
import pathlib
import stat
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True

import check_test_tus as tus


def _write(path: pathlib.Path, content: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding='utf-8')


class StandaloneCommandTest(unittest.TestCase):
    def test_drops_outputs_and_dependency_flags(self):
        cmd = ['g++', '-DX=1', '-I', '/inc', '-MD', '-MT', 'a.o', '-MF', 'a.o.d', '-o', 'a.o', '-c', 'tests/ATest.cpp']
        self.assertEqual(tus.standalone_command(cmd),
                         ['g++', '-DX=1', '-I', '/inc', 'tests/ATest.cpp', '-fsyntax-only'])


class TestTusCheckTest(unittest.TestCase):
    def test_selection_cache_invalidation_and_failure(self):
        with tempfile.TemporaryDirectory(prefix='pike-test-tus-') as tmp_str:
            tmp = pathlib.Path(tmp_str)
            repo, build = tmp / 'repo', tmp / 'repo' / 'build' / 'dev'
            build.mkdir(parents=True)
            _write(repo / 'include/pike/support/Base.hpp', '#pragma once\nstruct Base {};\n')
            _write(repo / 'tests/support/TestDsl.hpp', '#pragma once\n#include "pike/support/Base.hpp"\n')
            _write(repo / 'tests/support/BaseTest.cpp', '#include "TestDsl.hpp"\n')
            _write(repo / 'tests/cli/CliTest.cpp', '#include "CliHelpers.hpp"\n')
            _write(repo / 'tests/cli/CliHelpers.hpp', '#pragma once\n')
            _write(repo / 'src/support/Base.cpp', '#include "pike/support/Base.hpp"\n')

            def entry(rel):
                return {
                    'directory': str(build),
                    'command': f'{fake_cxx} -I{repo / "include"} -I {repo / "tests/support"} '
                               f'-o {rel}.o -c {repo / rel}',
                    'file': str(repo / rel),
                }

            call_log, fake_cxx = tmp / 'cxx_calls.log', tmp / 'fake-cxx'
            _write(fake_cxx, (
                '#!/usr/bin/env python3\nimport pathlib, sys\n'
                'if "--version" in sys.argv: print("g++ 15.2.0"); sys.exit(0)\n'
                'src = pathlib.Path(next(a for a in sys.argv[1:] if a.endswith(".cpp")))\n'
                f'with open({str(call_log)!r}, "a", encoding="utf-8") as f: f.write(src.name + " " + " ".join(sys.argv[1:]) + "\\n")\n'
                'if "FAIL_TU" in src.read_text(encoding="utf-8"):\n'
                '    print(f"{src.name}:1:1: error: simulated missing include", file=sys.stderr); sys.exit(1)\n'
            ))
            fake_cxx.chmod(fake_cxx.stat().st_mode | stat.S_IXUSR)
            _write(build / 'compile_commands.json', json.dumps(
                [entry('tests/support/BaseTest.cpp'), entry('tests/cli/CliTest.cpp'), entry('src/support/Base.cpp')]))

            env = {k: v for k, v in os.environ.items() if k not in ('PIKE_TEST_TUS_NO_CACHE', 'PIKE_TEST_TUS_CACHE_DIR')}
            scripts_dir = str(pathlib.Path(__file__).resolve().parent)

            def run(*extra_args, changed=None):
                call_log.unlink(missing_ok=True)
                patch = '' if changed is None else f't.changed_paths = lambda root, base: {list(changed)!r}; '
                code = (
                    f'import pathlib, sys; sys.path.insert(0, {scripts_dir!r}); '
                    f'import check_test_tus as t; t.ROOT = pathlib.Path({str(repo)!r}); {patch}'
                    f'sys.argv = ["check_test_tus.py", "-p", {str(build)!r}, *{list(extra_args)!r}]; '
                    'sys.exit(t.main())'
                )
                res = subprocess.run([sys.executable, '-c', code], env=env, capture_output=True, text=True)
                calls = call_log.read_text(encoding='utf-8').splitlines() if call_log.is_file() else []
                return res, sorted(c.split()[0] for c in calls), calls

            # Only tests/**/*.cpp entries are compiled, syntax-only and without outputs.
            res, names, calls = run()
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(names, ['BaseTest.cpp', 'CliTest.cpp'])
            self.assertIn('PASS: test files compile standalone (2 files)', res.stdout)
            for call in calls:
                self.assertIn('-fsyntax-only', call)
                self.assertNotIn(' -o ', call)
                self.assertNotIn(' -c ', call)

            # Unchanged files hit the pass cache.
            res, names, _ = run()
            self.assertEqual(names, [])
            self.assertIn('2 cached, 0 checked', res.stdout)

            # A header change invalidates exactly the test files that reach it.
            _write(repo / 'include/pike/support/Base.hpp', '#pragma once\nstruct Base { int x; };\n')
            res, names, _ = run()
            self.assertEqual(names, ['BaseTest.cpp'])
            self.assertIn('1 cached, 1 checked', res.stdout)

            # --changed selects test files by their own change or a changed header they include.
            res, names, _ = run('--changed', '--no-cache', changed=['tests/cli/CliHelpers.hpp'])
            self.assertEqual(names, ['CliTest.cpp'])
            res, names, _ = run('--changed', '--no-cache', changed=['include/pike/support/Base.hpp'])
            self.assertEqual(names, ['BaseTest.cpp'])
            res, names, _ = run('--changed', '--no-cache', changed=['src/support/Base.cpp'])
            self.assertEqual(names, [])
            self.assertIn('PASS: test files compile standalone (0 files)', res.stdout)

            # A file that needs its unity neighbours fails, names itself, and is not cached.
            _write(repo / 'tests/cli/CliTest.cpp', '#include "CliHelpers.hpp"\n// FAIL_TU\n')
            for _ in range(2):
                res, names, _ = run()
                self.assertEqual(res.returncode, 1)
                self.assertEqual(names, ['CliTest.cpp'])
                self.assertIn('FAIL: tests/cli/CliTest.cpp does not compile standalone', res.stderr)
                self.assertIn('simulated missing include', res.stderr)
                self.assertIn('(1/2 files failed)', res.stderr)


class UnityBatchesTest(unittest.TestCase):
    def test_frontend_command_targets_clang_and_drops_gcc_only_flags(self):
        import check_unity_batches as ub
        unity = pathlib.Path('/b/CMakeFiles/pike_tests.dir/Unity/unity_0_cxx.cxx')
        toks = ['/usr/bin/c++', '-DX', '-Wno-dangling-reference', '-include', '/b/cmake_pch.hxx',
                '-o', 'u.o', '-c', str(unity)]
        self.assertEqual(ub.frontend_command(toks, unity, '/usr/bin/clang++', None),
                         ['/usr/bin/clang++', '-Wno-unknown-warning-option', '-DX', '-fsyntax-only', str(unity)])
        self.assertEqual(ub.frontend_command(toks, unity, None, '/t/clang-tidy'),
                         ['/t/clang-tidy', '--checks=-*', '--allow-no-checks', '--quiet', str(unity), '--',
                          '-Wno-unknown-warning-option', '-DX', '-fsyntax-only'])
        self.assertTrue(ub.is_clang_command(['/usr/bin/ccache', '/usr/bin/clang++-23', '-c']))
        self.assertFalse(ub.is_clang_command(['/usr/bin/c++', '-c']))


if __name__ == '__main__':
    unittest.main()
