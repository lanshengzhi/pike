#!/usr/bin/env python3
"""Unit and integration tests for scripts/check_gcc_release.py."""
import contextlib
import io
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_gcc_release as cgr


class CheckGccReleaseTest(unittest.TestCase):
    def test_gcc_release_command_strips_clang_and_debug_flags(self):
        tokens = [
            'ccache', 'sloppiness=pch_defines', '/usr/bin/clang++',
            '-D_GLIBCXX_ASSERTIONS', '-D_FORTIFY_SOURCE=2', '-U_FORTIFY_SOURCE',
            '-O0', '-g', '-g1', '-std=c++23', '-fno-exceptions', '-fno-rtti',
            '-fpch-instantiate-templates', '-Xclang', '-fno-pch-timestamp',
            '-Wno-unknown-warning-option', '-fcolor-diagnostics',
            '-Wall', '-Werror', '-o', 'out.o', '-c', 'tests/foo.cpp',
        ]
        cmd = cgr.gcc_release_command(tokens, '/usr/bin/g++')
        self.assertEqual(cmd[0], '/usr/bin/g++')
        self.assertEqual(cmd[-3:], ['-c', '-o', '/dev/null'])
        for forbidden in (
            'ccache', '/usr/bin/clang++', '-D_GLIBCXX_ASSERTIONS', '-D_FORTIFY_SOURCE=2',
            '-O0', '-g', '-g1', '-fpch-instantiate-templates', '-Xclang',
            '-fno-pch-timestamp', '-Wno-unknown-warning-option', '-fcolor-diagnostics',
            'out.o', '-fsyntax-only',
        ):
            self.assertNotIn(forbidden, cmd)
        for required in (
            '-std=c++23', '-fno-exceptions', '-fno-rtti', '-Wall', '-Werror',
            '-O3', '-DNDEBUG', '-U_FORTIFY_SOURCE', '-D_FORTIFY_SOURCE=3',
            '-Wno-dangling-reference', '-Wno-dangling-pointer', 'tests/foo.cpp',
        ):
            self.assertIn(required, cmd)

    def test_is_gcc_release_command_detects_only_gcc_release(self):
        self.assertTrue(cgr.is_gcc_release_command(['/usr/bin/g++', '-O3', '-D_FORTIFY_SOURCE=3', '-c', 'a.cpp']))
        self.assertTrue(cgr.is_gcc_release_command(['ccache', 'g++-15', '-Oz', '-D_FORTIFY_SOURCE=3', '-c', 'a.cpp']))
        self.assertFalse(cgr.is_gcc_release_command(['/usr/bin/clang++', '-O3', '-D_FORTIFY_SOURCE=3', '-c', 'a.cpp']))
        self.assertFalse(cgr.is_gcc_release_command(['/usr/bin/g++', '-O0', '-g', '-c', 'a.cpp']))

    def test_select_changed_follows_headers_in_include_src_and_tests(self):
        with tempfile.TemporaryDirectory(prefix='pike-gcc-check-graph-') as td:
            root = Path(td).resolve()
            (root / 'include').mkdir()
            (root / 'src').mkdir()
            (root / 'tests').mkdir()
            (root / 'include' / 'pub.hpp').write_text('#pragma once\n', encoding='utf-8')
            (root / 'src' / 'priv.hpp').write_text('#pragma once\n#include "pub.hpp"\n', encoding='utf-8')
            src_cpp = root / 'src' / 'impl.cpp'
            src_cpp.write_text('#include "priv.hpp"\n', encoding='utf-8')
            test_cpp = root / 'tests' / 't.cpp'
            test_cpp.write_text('#include "pub.hpp"\n', encoding='utf-8')
            other_cpp = root / 'tests' / 'other.cpp'
            other_cpp.write_text('int x;\n', encoding='utf-8')

            graph = cgr.build_include_graph([root / 'include', root / 'src'], root=root)
            entries = {
                src_cpp: (str(root), ['/usr/bin/clang++', str(src_cpp)]),
                test_cpp: (str(root), ['/usr/bin/clang++', str(test_cpp)]),
                other_cpp: (str(root), ['/usr/bin/clang++', str(other_cpp)]),
            }

            orig_changed = cgr.changed_paths
            try:
                cgr.changed_paths = lambda _root, _base: ['include/pub.hpp']
                selected = cgr.select_changed(entries, graph, 'HEAD', root=root)
                self.assertEqual(selected, sorted([src_cpp, test_cpp]))

                cgr.changed_paths = lambda _root, _base: ['src/priv.hpp']
                selected = cgr.select_changed(entries, graph, 'HEAD', root=root)
                self.assertEqual(selected, [src_cpp])
            finally:
                cgr.changed_paths = orig_changed

    @unittest.skipUnless(shutil.which('g++'), 'g++ not installed')
    def test_catches_void_write_under_fortify_source_3_and_passes_when_checked(self):
        with tempfile.TemporaryDirectory(prefix='pike-gcc-check-e2e-') as td:
            root = Path(td).resolve()
            (root / 'src').mkdir()
            build = root / 'build'
            build.mkdir()
            bad = root / 'src' / 'bad.cpp'
            bad.write_text(
                '#include <unistd.h>\n'
                'void f() { (void)::write(1, "x", 1); }\n',
                encoding='utf-8',
            )
            good = root / 'src' / 'good.cpp'
            good.write_text(
                '#include <unistd.h>\n'
                'int f() { return ::write(1, "x", 1) >= 0 ? 0 : 1; }\n',
                encoding='utf-8',
            )
            compdb = [
                {
                    'directory': str(root),
                    'command': f'/usr/bin/clang++ -std=c++23 -O0 -g -Wall -Wextra -Werror -c {bad}',
                    'file': str(bad),
                },
                {
                    'directory': str(root),
                    'command': f'/usr/bin/clang++ -std=c++23 -O0 -g -Wall -Wextra -Werror -c {good}',
                    'file': str(good),
                },
            ]
            (build / 'compile_commands.json').write_text(json.dumps(compdb), encoding='utf-8')

            orig_root = cgr.ROOT
            orig_argv = sys.argv
            try:
                cgr.ROOT = root
                out_bad, err_bad = io.StringIO(), io.StringIO()
                sys.argv = ['check_gcc_release.py', '-p', str(build), '--no-cache', str(bad)]
                with contextlib.redirect_stdout(out_bad), contextlib.redirect_stderr(err_bad):
                    rc_bad = cgr.main()

                out_good, err_good = io.StringIO(), io.StringIO()
                sys.argv = ['check_gcc_release.py', '-p', str(build), '--no-cache', str(good)]
                with contextlib.redirect_stdout(out_good), contextlib.redirect_stderr(err_good):
                    rc_good = cgr.main()
            finally:
                cgr.ROOT = orig_root
                sys.argv = orig_argv
            self.assertNotEqual(rc_bad, 0, out_bad.getvalue() + err_bad.getvalue())
            self.assertIn('unused-result', err_bad.getvalue())
            self.assertEqual(rc_good, 0, out_good.getvalue() + err_good.getvalue())
            self.assertIn('PASS: changed files compile under GCC Release', out_good.getvalue())


if __name__ == '__main__':
    unittest.main()
