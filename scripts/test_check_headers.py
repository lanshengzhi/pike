#!/usr/bin/env python3
"""Unit tests for scripts/check_headers.py (self-containment pass cache and invalidation)."""
import json
import os
import pathlib
import stat
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True


def _write(path: pathlib.Path, content: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding='utf-8')


class HeadersCacheTest(unittest.TestCase):
    def test_cache_hit_transitive_invalidation_and_failure(self):
        with tempfile.TemporaryDirectory(prefix='pike-headers-cache-') as tmp_str:
            tmp = pathlib.Path(tmp_str)
            repo, build = tmp / 'repo', tmp / 'repo' / 'build' / 'dev'
            build.mkdir(parents=True)
            _write(repo / 'include/pike/support/Base.hpp', '#pragma once\nstruct Base {};\n')
            _write(repo / 'include/pike/support/Derived.hpp',
                   '#pragma once\n#include "pike/support/Base.hpp"\nstruct Derived : Base {};\n')
            _write(repo / 'include/pike/support/Standalone.hpp', '#pragma once\nstruct Standalone {};\n')
            _write(build / 'compile_commands.json', json.dumps([{
                'directory': str(build),
                'command': f'clang++ -I {repo / "include"} -c {repo / "src/support/Result.cpp"}',
                'file': str(repo / 'src/support/Result.cpp'),
            }]))

            call_log, fake_cxx = tmp / 'cxx_calls.log', tmp / 'fake-cxx'
            _write(fake_cxx, (
                '#!/usr/bin/env python3\nimport pathlib, re, sys\n'
                'if "--version" in sys.argv: print("clang version 23.1.5"); sys.exit(0)\n'
                'src = sys.stdin.read()\n'
                'm = re.search(r\'#include\\s+"([^"]+)"\', src)\n'
                'inc = m.group(1) if m else ""\n'
                f'with open({str(call_log)!r}, "a", encoding="utf-8") as f: f.write(inc + "\\n")\n'
                f'hdr = pathlib.Path({str(repo / "include")!r}) / inc\n'
                'if hdr.is_file() and "FAIL_HEADER" in hdr.read_text(encoding="utf-8"):\n'
                '    print(f"{inc}:1:1: error: simulated header failure", file=sys.stderr); sys.exit(1)\n'
            ))
            fake_cxx.chmod(fake_cxx.stat().st_mode | stat.S_IXUSR)

            env = {k: v for k, v in os.environ.items() if k not in ('PIKE_HEADERS_NO_CACHE', 'PIKE_HEADERS_CACHE_DIR')}
            scripts_dir = str(pathlib.Path(__file__).resolve().parent)

            def run_headers(*extra_args):
                call_log.unlink(missing_ok=True)
                code = (
                    f'import pathlib, sys; sys.path.insert(0, {scripts_dir!r}); '
                    f'import check_headers as h; h.ROOT = pathlib.Path({str(repo)!r}); '
                    f'sys.argv = ["check_headers.py", "-p", {str(build)!r}, "--cxx", {str(fake_cxx)!r}, *{list(extra_args)!r}]; '
                    'sys.exit(h.main())'
                )
                return subprocess.run([sys.executable, '-c', code], env=env, capture_output=True, text=True)

            # 1. Cold run checks all 3 headers.
            r1 = run_headers()
            self.assertEqual(r1.returncode, 0, r1.stderr)
            self.assertEqual(len(call_log.read_text(encoding='utf-8').splitlines()), 3)

            # 2. Warm repeat hits cache for all 3 headers (0 compiler invocations).
            r2 = run_headers()
            self.assertEqual(r2.returncode, 0, r2.stderr)
            self.assertIn('3 cached, 0 checked', r2.stdout)
            self.assertFalse(call_log.exists())

            # 3. Editing Base.hpp invalidates Base.hpp and Derived.hpp, NOT Standalone.hpp.
            _write(repo / 'include/pike/support/Base.hpp', '#pragma once\nstruct Base { int x{}; };\n')
            r3 = run_headers()
            self.assertEqual(r3.returncode, 0, r3.stderr)
            self.assertEqual(sorted(call_log.read_text(encoding='utf-8').splitlines()),
                             ['pike/support/Base.hpp', 'pike/support/Derived.hpp'])
            self.assertIn('1 cached, 2 checked', r3.stdout)

            # 4. Failing header is not cached and re-runs until fixed.
            _write(repo / 'include/pike/support/Standalone.hpp', '#pragma once\n// FAIL_HEADER\n')
            self.assertEqual(run_headers().returncode, 1)
            self.assertEqual(run_headers().returncode, 1)
            self.assertEqual(call_log.read_text(encoding='utf-8').splitlines(), ['pike/support/Standalone.hpp'])

            # 5. --no-cache bypasses cache completely.
            _write(repo / 'include/pike/support/Standalone.hpp', '#pragma once\nstruct Standalone {};\n')
            r5 = run_headers('--no-cache')
            self.assertEqual(r5.returncode, 0, r5.stderr)
            self.assertEqual(len(call_log.read_text(encoding='utf-8').splitlines()), 3)


if __name__ == '__main__':
    unittest.main()
