#!/usr/bin/env python3
"""Unit tests for scripts/check_tidy.py (header-to-TU mapping and pass cache)."""
import json
import os
import pathlib
import stat
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
import check_tidy as tidy


def _write(path: pathlib.Path, content: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding='utf-8')


def _make_fake_repo(tmp: pathlib.Path):
    repo, build = tmp / 'repo', tmp / 'repo' / 'build' / 'dev'
    build.mkdir(parents=True)
    files = {
        '.clang-tidy': 'Checks: "-*,bugprone-*"\n',
        'include/pike/support/HeaderOnly.hpp': '#pragma once\ninline int H() { return 1; }\n',
        'include/pike/support/PodTypes.hpp': '#pragma once\nstruct Pod { int v{}; };\n',
        'include/pike/support/Owned.hpp': '#pragma once\n#include "pike/support/PodTypes.hpp"\nint OwnedFn();\n',
        'src/support/Owned.cpp': '#include "pike/support/Owned.hpp"\nint OwnedFn() { return 1; }\n',
        'src/config/SharedUtil.hpp': '#pragma once\n#include "pike/support/HeaderOnly.hpp"\ninline int U() { return H(); }\n',
        'src/config/Alpha.cpp': '#include "SharedUtil.hpp"\n#include "pike/support/Owned.hpp"\nint A() { return U() + OwnedFn(); }\n',
        'src/config/Beta.cpp': '#include "SharedUtil.hpp"\nint B() { return U(); }\n',
    }
    for rel, content in files.items():
        _write(repo / rel, content)
    tus = [repo / p for p in ('src/support/Owned.cpp', 'src/config/Alpha.cpp', 'src/config/Beta.cpp')]
    cc = [{'directory': str(build), 'command': f'clang++ -std=c++23 -c {tu}', 'file': str(tu)} for tu in tus]
    _write(build / 'compile_commands.json', json.dumps(cc))
    return repo, build, [p.resolve() for p in tus]


class TidyTest(unittest.TestCase):
    def test_header_to_tu_mapping(self):
        with tempfile.TemporaryDirectory(prefix='pike-tidy-map-') as tmp_str:
            repo, build, (owned_cpp, alpha_cpp, beta_cpp) = _make_fake_repo(pathlib.Path(tmp_str))
            cases = (
                ('include/pike/support/Owned.hpp', {owned_cpp}),
                ('src/config/SharedUtil.hpp', {alpha_cpp, beta_cpp}),
                ('include/pike/support/HeaderOnly.hpp', {alpha_cpp, beta_cpp}),
                ('include/pike/support/PodTypes.hpp', {owned_cpp}),
            )
            for rel, expected in cases:
                with self.subTest(header=rel):
                    self.assertEqual(tidy._map_headers_to_tus({repo / rel}, set(), build, root=repo), expected)

    def test_cache_hit_and_invalidation(self):
        with tempfile.TemporaryDirectory(prefix='pike-tidy-cache-') as tmp_str:
            tmp = pathlib.Path(tmp_str)
            repo, build, (_, alpha_cpp, beta_cpp) = _make_fake_repo(tmp)
            call_log, fake_tidy = tmp / 'tidy_calls.log', tmp / 'fake-clang-tidy'
            _write(fake_tidy, (
                '#!/usr/bin/env python3\nimport pathlib, sys\n'
                'if "--version" in sys.argv: print("LLVM version 19.1.0"); sys.exit(0)\n'
                'target = pathlib.Path(sys.argv[-1]).resolve()\n'
                f'with open({str(call_log)!r}, "a", encoding="utf-8") as f: f.write(str(target) + "\\n")\n'
                'if "FAIL_TIDY" in target.read_text(encoding="utf-8"):\n'
                '    print(f"{target}:1:1: error: simulated tidy failure", file=sys.stderr); sys.exit(1)\n'
            ))
            fake_tidy.chmod(fake_tidy.stat().st_mode | stat.S_IXUSR)
            env = {k: v for k, v in os.environ.items() if k not in ('PIKE_PROGRESS', 'PIKE_TIDY_NO_CACHE')}
            env['PIKE_CLANG_TIDY'] = str(fake_tidy)
            scripts_dir = str(pathlib.Path(__file__).resolve().parent)

            def run_tidy(*extra_args, threshold=None):
                call_log.unlink(missing_ok=True)
                tweak = f't._AUTO_PROGRESS_THRESHOLD = {threshold}; ' if threshold is not None else ''
                code = (
                    f'import pathlib, sys; sys.path.insert(0, {scripts_dir!r}); '
                    f'import check_tidy as t; t.ROOT = pathlib.Path({str(repo)!r}); {tweak}'
                    f'sys.argv = ["check_tidy.py", "-p", {str(build)!r}, *{list(extra_args)!r}]; sys.exit(t.main())'
                )
                return subprocess.run([sys.executable, '-c', code], env=env, capture_output=True, text=True)

            # 1. Cold run checks all 3 TUs.
            r1 = run_tidy()
            self.assertEqual(r1.returncode, 0, r1.stderr)
            self.assertEqual(len(call_log.read_text(encoding='utf-8').splitlines()), 3)

            # 2. Warm repeat hits cache for all 3 TUs (0 invocations).
            r2 = run_tidy()
            self.assertEqual(r2.returncode, 0, r2.stderr)
            self.assertIn('3 cached, 0 checked', r2.stdout)
            self.assertFalse(call_log.exists())

            # 3. Editing one .cpp invalidates ONLY that TU.
            _write(alpha_cpp, alpha_cpp.read_text(encoding='utf-8') + '// tweak\n')
            r3 = run_tidy()
            self.assertEqual(r3.returncode, 0, r3.stderr)
            self.assertEqual(call_log.read_text(encoding='utf-8').splitlines(), [str(alpha_cpp)])
            self.assertIn('2 cached, 1 checked', r3.stdout)

            # 4. Editing transitive header invalidates Alpha and Beta, NOT Owned.
            ho = repo / 'include/pike/support/HeaderOnly.hpp'
            _write(ho, ho.read_text(encoding='utf-8') + '// header tweak\n')
            r4 = run_tidy()
            self.assertEqual(r4.returncode, 0, r4.stderr)
            self.assertEqual(sorted(call_log.read_text(encoding='utf-8').splitlines()),
                             sorted([str(alpha_cpp), str(beta_cpp)]))

            # 5. Failing TU is NOT cached and re-runs until fixed.
            _write(beta_cpp, beta_cpp.read_text(encoding='utf-8') + '// FAIL_TIDY\n')
            self.assertEqual(run_tidy().returncode, 1)
            self.assertEqual(run_tidy().returncode, 1)
            self.assertEqual(call_log.read_text(encoding='utf-8').splitlines(), [str(beta_cpp)])

            # 6. --no-cache bypasses cache and stays quiet below threshold.
            _write(beta_cpp, '#include "SharedUtil.hpp"\nint B() { return U(); }\n')
            r7 = run_tidy('--no-cache')
            self.assertEqual(r7.returncode, 0, r7.stderr)
            self.assertEqual(len(call_log.read_text(encoding='utf-8').splitlines()), 3)
            self.assertNotIn('[tidy]', r7.stderr)

            # 7. Exceeding _AUTO_PROGRESS_THRESHOLD emits progress automatically.
            r8 = run_tidy('--no-cache', threshold=2)
            self.assertEqual(r8.returncode, 0, r8.stderr)
            self.assertIn('[tidy] 3 files (0 cached, 3 to check)', r8.stderr)

    def test_unity_and_pch_compdb_expansion(self):
        with tempfile.TemporaryDirectory(prefix='pike-tidy-unity-') as tmp_str:
            repo, build, (owned_cpp, alpha_cpp, beta_cpp) = _make_fake_repo(pathlib.Path(tmp_str))
            unity_file = build / 'CMakeFiles/pike_config.dir/Unity/unity_0_cxx.cxx'
            _write(unity_file, f'/* generated by CMake */\n#include "{alpha_cpp}"\n#include "{beta_cpp}"\n')
            cc = [
                {'directory': str(build), 'file': str(owned_cpp),
                 'command': (f'/usr/bin/ccache sloppiness=pch_defines,time_macros hash_dir=false '
                             f'clang++ -std=c++23 -Winvalid-pch -Xclang -fno-pch-timestamp '
                             f'-Xclang -include-pch -Xclang {build}/cmake_pch.hxx.pch '
                             f'-Xclang -include -Xclang {build}/cmake_pch.hxx -c {owned_cpp}')},
                {'directory': str(build), 'file': str(unity_file),
                 'command': f'clang++ -std=c++23 -Winvalid-pch -include {build}/cmake_pch.hxx -c {unity_file}'},
                {'directory': str(build), 'file': f'{build}/generated/pike_pch_stub.cpp',
                 'command': f'clang++ -std=c++23 -c {build}/generated/pike_pch_stub.cpp'},
            ]
            _write(build / 'compile_commands.json', json.dumps(cc))
            compdb_dir = tidy._prepare_tidy_compdb(build, root=repo)
            self.assertEqual(compdb_dir, build / '.clang-tidy-compdb')
            loaded = tidy._load_compile_commands(compdb_dir, root=repo)
            self.assertEqual(sorted(loaded.keys()), sorted([owned_cpp, alpha_cpp, beta_cpp]))
            for src, (_, cmd) in loaded.items():
                self.assertIn(str(src), cmd)
                for banned in ('cmake_pch', '-include-pch', '-Winvalid-pch', '-fno-pch-timestamp', 'ccache'):
                    self.assertNotIn(banned, cmd)

    def test_cache_key_is_portable_across_build_directories(self):
        with tempfile.TemporaryDirectory(prefix='pike-tidy-portable-') as tmp_str:
            tmp = pathlib.Path(tmp_str)
            repo1, build1, (owned1, _, _) = _make_fake_repo(tmp / 'wt1')
            repo2, build2, (owned2, _, _) = _make_fake_repo(tmp / 'wt2')
            fg1, _ = tidy._build_include_graphs(root=repo1)
            fg2, _ = tidy._build_include_graphs(root=repo2)
            cc1 = tidy._load_compile_commands(build1, root=repo1)
            cc2 = tidy._load_compile_commands(build2, root=repo2)
            key1 = tidy.compute_tu_cache_key(
                owned1, tidy_version='LLVM 23', tidy_config_hash='cfg',
                compile_entry=cc1[owned1], forward_graph=fg1, file_hash_memo={}, root=repo1, build_dir=build1,
            )
            key2 = tidy.compute_tu_cache_key(
                owned2, tidy_version='LLVM 23', tidy_config_hash='cfg',
                compile_entry=cc2[owned2], forward_graph=fg2, file_hash_memo={}, root=repo2, build_dir=build2,
            )
            self.assertEqual(key1, key2)


if __name__ == '__main__':
    unittest.main()
