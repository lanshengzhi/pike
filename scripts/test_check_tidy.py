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
    repo = tmp / 'repo'
    build = repo / 'build' / 'dev'
    build.mkdir(parents=True)

    _write(repo / '.clang-tidy', 'Checks: "-*,bugprone-*"\n')
    _write(repo / 'include' / 'pike' / 'support' / 'HeaderOnly.hpp', '#pragma once\ninline int H() { return 1; }\n')
    _write(repo / 'include' / 'pike' / 'support' / 'PodTypes.hpp', '#pragma once\nstruct Pod { int v{}; };\n')
    _write(repo / 'include' / 'pike' / 'support' / 'Owned.hpp', '#pragma once\n#include "pike/support/PodTypes.hpp"\nint OwnedFn();\n')
    _write(repo / 'src' / 'support' / 'Owned.cpp', '#include "pike/support/Owned.hpp"\nint OwnedFn() { return 1; }\n')
    _write(repo / 'src' / 'config' / 'SharedUtil.hpp', '#pragma once\n#include "pike/support/HeaderOnly.hpp"\ninline int U() { return H(); }\n')
    _write(repo / 'src' / 'config' / 'Alpha.cpp', '#include "SharedUtil.hpp"\n#include "pike/support/Owned.hpp"\nint A() { return U() + OwnedFn(); }\n')
    _write(repo / 'src' / 'config' / 'Beta.cpp', '#include "SharedUtil.hpp"\nint B() { return U(); }\n')

    tus = [
        repo / 'src' / 'support' / 'Owned.cpp',
        repo / 'src' / 'config' / 'Alpha.cpp',
        repo / 'src' / 'config' / 'Beta.cpp',
    ]
    cc = [
        {
            'directory': str(build),
            'command': f'clang++ -std=c++23 -c {tu}',
            'file': str(tu),
        }
        for tu in tus
    ]
    _write(build / 'compile_commands.json', json.dumps(cc))
    return repo, build, tus


def test_header_to_tu_mapping() -> None:
    with tempfile.TemporaryDirectory(prefix='pike-tidy-map-') as tmp_str:
        repo, build, tus = _make_fake_repo(pathlib.Path(tmp_str))
        owned_cpp, alpha_cpp, beta_cpp = [p.resolve() for p in tus]

        # 1. Public header with same-stem .cpp maps to its owning TU.
        mapped_owned = tidy._map_headers_to_tus(
            {repo / 'include' / 'pike' / 'support' / 'Owned.hpp'},
            set(),
            build,
            root=repo,
        )
        assert mapped_owned == {owned_cpp}, mapped_owned

        # 2. Internal shared src/ header maps to ALL dependent TUs (not just 1).
        mapped_shared = tidy._map_headers_to_tus(
            {repo / 'src' / 'config' / 'SharedUtil.hpp'},
            set(),
            build,
            root=repo,
        )
        assert mapped_shared == {alpha_cpp, beta_cpp}, mapped_shared

        # 3. Header-only public header maps transitively through src/ headers to ALL dependent TUs.
        mapped_ho = tidy._map_headers_to_tus(
            {repo / 'include' / 'pike' / 'support' / 'HeaderOnly.hpp'},
            set(),
            build,
            root=repo,
        )
        assert mapped_ho == {alpha_cpp, beta_cpp}, mapped_ho

        # 4. Header-only public header stops BFS at intermediate public headers
        #    with a same-stem TU instead of fanning out to their downstream users.
        mapped_pod = tidy._map_headers_to_tus(
            {repo / 'include' / 'pike' / 'support' / 'PodTypes.hpp'},
            set(),
            build,
            root=repo,
        )
        assert mapped_pod == {owned_cpp}, mapped_pod


def test_cache_hit_and_invalidation() -> None:
    with tempfile.TemporaryDirectory(prefix='pike-tidy-cache-') as tmp_str:
        tmp = pathlib.Path(tmp_str)
        repo, build, tus = _make_fake_repo(tmp)
        _, alpha_cpp, beta_cpp = [p.resolve() for p in tus]

        call_log = tmp / 'tidy_calls.log'
        fake_tidy = tmp / 'fake-clang-tidy'
        _write(
            fake_tidy,
            f"""#!/usr/bin/env python3
import pathlib, sys
if '--version' in sys.argv:
    print('LLVM version 19.1.0')
    sys.exit(0)
target = pathlib.Path(sys.argv[-1]).resolve()
with open({str(call_log)!r}, 'a', encoding='utf-8') as f:
    f.write(str(target) + '\\n')
if 'FAIL_TIDY' in target.read_text(encoding='utf-8'):
    print(f'{{target}}:1:1: error: simulated tidy failure', file=sys.stderr)
    sys.exit(1)
sys.exit(0)
""",
        )
        fake_tidy.chmod(fake_tidy.stat().st_mode | stat.S_IXUSR)

        # Point check_tidy's ROOT at the temp repo via a small runner invocation.
        env = os.environ.copy()
        env['PIKE_CLANG_TIDY'] = str(fake_tidy)

        def run_tidy(*extra_args: str) -> subprocess.CompletedProcess[str]:
            if call_log.exists():
                call_log.unlink()
            code = (
                f'import pathlib, sys; sys.path.insert(0, {str(pathlib.Path(__file__).resolve().parent)!r}); '
                f'import check_tidy as t; t.ROOT = pathlib.Path({str(repo)!r}); '
                f'sys.argv = ["check_tidy.py", "-p", {str(build)!r}, *{list(extra_args)!r}]; '
                f'sys.exit(t.main())'
            )
            return subprocess.run(
                [sys.executable, '-c', code],
                env=env,
                capture_output=True,
                text=True,
            )

        # 1. Cold run checks all 3 TUs.
        r1 = run_tidy()
        assert r1.returncode == 0, r1.stderr
        calls1 = sorted(call_log.read_text(encoding='utf-8').splitlines())
        assert len(calls1) == 3, calls1

        # 2. Warm repeat hits cache for all 3 TUs (0 invocations).
        r2 = run_tidy()
        assert r2.returncode == 0, r2.stderr
        assert '3 cached, 0 checked' in r2.stdout, r2.stdout
        assert not call_log.exists(), 'expected 0 clang-tidy invocations on cache hit'

        # 3. Editing one .cpp invalidates ONLY that TU.
        _write(alpha_cpp, alpha_cpp.read_text(encoding='utf-8') + '// tweak\n')
        r3 = run_tidy()
        assert r3.returncode == 0, r3.stderr
        calls3 = call_log.read_text(encoding='utf-8').splitlines()
        assert calls3 == [str(alpha_cpp)], calls3
        assert '2 cached, 1 checked' in r3.stdout, r3.stdout

        # 4. Editing transitive header invalidates Alpha and Beta, NOT Owned.
        ho = repo / 'include' / 'pike' / 'support' / 'HeaderOnly.hpp'
        _write(ho, ho.read_text(encoding='utf-8') + '// header tweak\n')
        r4 = run_tidy()
        assert r4.returncode == 0, r4.stderr
        calls4 = sorted(call_log.read_text(encoding='utf-8').splitlines())
        assert calls4 == sorted([str(alpha_cpp), str(beta_cpp)]), calls4

        # 5. Failing TU is NOT cached and re-runs until fixed.
        _write(beta_cpp, beta_cpp.read_text(encoding='utf-8') + '// FAIL_TIDY\n')
        r5 = run_tidy()
        assert r5.returncode == 1
        r6 = run_tidy()
        assert r6.returncode == 1
        assert call_log.read_text(encoding='utf-8').splitlines() == [str(beta_cpp)]

        # 6. --no-cache bypasses cache and checks all 3 TUs (quiet stderr below threshold).
        _write(beta_cpp, '#include "SharedUtil.hpp"\nint B() { return U(); }\n')
        r7 = run_tidy('--no-cache')
        assert r7.returncode == 0, r7.stderr
        assert len(call_log.read_text(encoding='utf-8').splitlines()) == 3
        assert '[tidy]' not in r7.stderr, r7.stderr

        # 7. Runs exceeding _AUTO_PROGRESS_THRESHOLD emit progress automatically.
        code_auto = (
            f'import pathlib, sys; sys.path.insert(0, {str(pathlib.Path(__file__).resolve().parent)!r}); '
            f'import check_tidy as t; t.ROOT = pathlib.Path({str(repo)!r}); '
            f't._AUTO_PROGRESS_THRESHOLD = 2; '
            f'sys.argv = ["check_tidy.py", "-p", {str(build)!r}, "--no-cache"]; '
            f'sys.exit(t.main())'
        )
        r8 = subprocess.run([sys.executable, '-c', code_auto], env=env, capture_output=True, text=True)
        assert r8.returncode == 0, r8.stderr
        assert '[tidy] 3 files (0 cached, 3 to check)' in r8.stderr, r8.stderr


def test_unity_and_pch_compdb_expansion() -> None:
    with tempfile.TemporaryDirectory(prefix='pike-tidy-unity-') as tmp_str:
        repo, build, tus = _make_fake_repo(pathlib.Path(tmp_str))
        owned_cpp, alpha_cpp, beta_cpp = [p.resolve() for p in tus]
        unity_file = build / 'CMakeFiles' / 'pike_config.dir' / 'Unity' / 'unity_0_cxx.cxx'
        _write(
            unity_file,
            f'/* generated by CMake */\n#include "{alpha_cpp}"\n#include "{beta_cpp}"\n',
        )
        cc = [
            {
                'directory': str(build),
                'command': (
                    f'/usr/bin/ccache sloppiness=pch_defines,time_macros hash_dir=false '
                    f'clang++ -std=c++23 -Winvalid-pch -Xclang -fno-pch-timestamp '
                    f'-Xclang -include-pch -Xclang {build}/cmake_pch.hxx.pch '
                    f'-Xclang -include -Xclang {build}/cmake_pch.hxx -c {owned_cpp}'
                ),
                'file': str(owned_cpp),
            },
            {
                'directory': str(build),
                'command': (
                    f'clang++ -std=c++23 -Winvalid-pch -include {build}/cmake_pch.hxx '
                    f'-c {unity_file}'
                ),
                'file': str(unity_file),
            },
            {
                'directory': str(build),
                'command': f'clang++ -std=c++23 -c {build}/generated/pike_pch_stub.cpp',
                'file': f'{build}/generated/pike_pch_stub.cpp',
            },
        ]
        _write(build / 'compile_commands.json', json.dumps(cc))

        compdb_dir = tidy._prepare_tidy_compdb(build, root=repo)
        assert compdb_dir == build / '.clang-tidy-compdb', compdb_dir
        loaded = tidy._load_compile_commands(compdb_dir, root=repo)
        assert sorted(loaded.keys()) == sorted([owned_cpp, alpha_cpp, beta_cpp]), loaded
        for src, (_, cmd) in loaded.items():
            assert str(src) in cmd, (src, cmd)
            assert 'cmake_pch' not in cmd, cmd
            assert '-include-pch' not in cmd, cmd
            assert '-Winvalid-pch' not in cmd, cmd
            assert '-fno-pch-timestamp' not in cmd, cmd
            assert 'ccache' not in cmd, cmd


class TidyTest(unittest.TestCase):
    def test_header_to_tu_mapping(self):
        test_header_to_tu_mapping()

    def test_cache_hit_and_invalidation(self):
        test_cache_hit_and_invalidation()

    def test_unity_and_pch_compdb_expansion(self):
        test_unity_and_pch_compdb_expansion()


if __name__ == '__main__':
    unittest.main()
