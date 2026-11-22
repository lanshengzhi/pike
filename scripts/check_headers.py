#!/usr/bin/env python3
"""Verify every public header under include/pike/**/*.hpp is self-contained."""
import argparse
import concurrent.futures
import json
import os
import pathlib
import shlex
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
INCLUDE_DIR = ROOT / 'include'
PIKE_INCLUDE_DIR = INCLUDE_DIR / 'pike'


def resolve_build_dir(explicit):
    if explicit:
        return pathlib.Path(explicit)
    env_dir = os.environ.get('PIKE_HEADERS_BUILD_DIR', '').strip()
    if env_dir:
        return pathlib.Path(env_dir)
    for candidate in (ROOT / 'build' / 'dev', ROOT / 'build' / 'clang'):
        if (candidate / 'compile_commands.json').is_file():
            return candidate
    return None


def _extract_command_tokens(entry):
    if 'arguments' in entry and entry['arguments']:
        return list(entry['arguments'])
    cmd = entry.get('command', '')
    return shlex.split(cmd) if cmd else []


def _extract_compiler(tokens):
    if not tokens:
        return None
    first = tokens[0]
    if pathlib.Path(first).name == 'ccache' and len(tokens) >= 2:
        return tokens[1]
    return first


def _extract_include_flags(tokens):
    flags = []
    i = 1
    while i < len(tokens):
        tok = tokens[i]
        if tok in ('-I', '-isystem') and i + 1 < len(tokens):
            flags.extend([tok, tokens[i + 1]])
            i += 2
            continue
        if tok.startswith('-I') and len(tok) > 2:
            flags.extend(['-I', tok[2:]])
        elif tok.startswith('-isystem') and len(tok) > 8:
            flags.extend(['-isystem', tok[8:]])
        i += 1
    return flags


def resolve_compiler_and_includes(build_dir, explicit_cxx):
    cxx = explicit_cxx or os.environ.get('PIKE_HEADERS_CXX', '').strip() or None
    include_flags = []

    if build_dir is not None:
        cc_path = build_dir / 'compile_commands.json'
        if cc_path.is_file():
            try:
                entries = json.loads(cc_path.read_text(encoding='utf-8'))
            except (OSError, json.JSONDecodeError) as exc:
                print(f'FAIL: unable to read {cc_path}: {exc}', file=sys.stderr)
                return None, None

            # Pick a pike_support TU (Result.cpp) so we get public include paths
            # (include/ + abseil) without leaking private third-party include dirs.
            chosen = None
            for entry in entries:
                file_path = entry.get('file', '').replace('\\', '/')
                if file_path.endswith('/src/support/Result.cpp'):
                    chosen = entry
                    break
            if chosen is None:
                for entry in entries:
                    file_path = entry.get('file', '').replace('\\', '/')
                    if '/src/support/' in file_path and file_path.endswith('.cpp'):
                        chosen = entry
                        break
            if chosen is None:
                for entry in entries:
                    file_path = entry.get('file', '').replace('\\', '/')
                    if '/src/' in file_path and file_path.endswith('.cpp'):
                        chosen = entry
                        break

            if chosen is not None:
                tokens = _extract_command_tokens(chosen)
                if cxx is None:
                    cxx = _extract_compiler(tokens)
                include_flags = _extract_include_flags(tokens)

    if cxx is None:
        env_cxx = os.environ.get('CXX', '').strip()
        if env_cxx:
            cxx = env_cxx
        else:
            for candidate in ('g++', 'clang++', 'c++'):
                found = shutil.which(candidate)
                if found:
                    cxx = found
                    break

    # Ensure -I <repo>/include is always present.
    include_str = str(INCLUDE_DIR)
    has_repo_include = any(
        include_flags[i] == '-I' and pathlib.Path(include_flags[i + 1]).resolve() == INCLUDE_DIR.resolve()
        for i in range(0, len(include_flags) - 1, 2)
    )
    if not has_repo_include:
        include_flags = ['-I', include_str] + include_flags

    # Fallback: if no abseil include path came from compile_commands.json, look in
    # the build tree or shared FetchContent cache.
    has_abseil = any('abseil' in include_flags[i + 1] for i in range(0, len(include_flags) - 1, 2))
    if not has_abseil:
        cache_roots = []
        if build_dir is not None:
            cache_roots.append(build_dir / '_deps')
        xdg = os.environ.get('XDG_CACHE_HOME', '').strip()
        base_cache = pathlib.Path(xdg) if xdg else (pathlib.Path.home() / '.cache')
        cache_roots.append(base_cache / 'pike-fetchcontent')
        for cache_root in cache_roots:
            if not cache_root.is_dir():
                continue
            matches = sorted(cache_root.glob('abseil*src'))
            if matches:
                include_flags.extend(['-isystem', str(matches[-1])])
                break

    return cxx, include_flags


def collect_changed_headers(base_ref):
    files = set()
    diff_cmd = ['git', '-C', str(ROOT), 'diff', '--name-only', '--diff-filter=ACMR']
    if base_ref:
        diff_cmd.append(base_ref)
    res = subprocess.run(diff_cmd, capture_output=True, text=True)
    if res.returncode == 0:
        for line in res.stdout.splitlines():
            rel = line.strip()
            p = ROOT / rel
            if rel.startswith('include/pike/') and p.suffix == '.hpp' and p.is_file():
                files.add(p.resolve())
    status = subprocess.run(
        ['git', '-C', str(ROOT), 'status', '--porcelain'],
        capture_output=True,
        text=True,
    )
    if status.returncode == 0:
        for line in status.stdout.splitlines():
            if len(line) < 4:
                continue
            rel = line[3:].split(' -> ')[-1].strip()
            p = ROOT / rel
            if rel.startswith('include/pike/') and p.suffix == '.hpp' and p.is_file():
                files.add(p.resolve())
    return sorted(files)


def collect_headers(explicit_headers, changed, base_ref):
    if explicit_headers:
        result = []
        for raw in explicit_headers:
            p = pathlib.Path(raw)
            if not p.is_absolute():
                p = (ROOT / p).resolve()
            result.append(p)
        return result
    if changed:
        return collect_changed_headers(base_ref)
    return sorted(PIKE_INCLUDE_DIR.rglob('*.hpp'))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        '-p',
        '--build-dir',
        help='Build directory containing compile_commands.json (default: build/dev or build/clang).',
    )
    parser.add_argument(
        '--cxx',
        help='C++ compiler executable override (default: compiler from compile_commands.json).',
    )
    parser.add_argument(
        '-j',
        '--jobs',
        type=int,
        default=os.cpu_count() or 4,
        help='Parallel compiler workers.',
    )
    parser.add_argument(
        '--changed',
        action='store_true',
        help='Only check modified/untracked include/pike/**/*.hpp files (use --base to diff against a ref).',
    )
    parser.add_argument(
        '--base',
        default='HEAD',
        help='Git ref for --changed diff (default: HEAD).',
    )
    parser.add_argument('headers', nargs='*', help='Optional specific public header files to check.')
    args = parser.parse_args()

    headers = collect_headers(args.headers, args.changed, args.base)
    if not headers:
        if args.changed:
            print('PASS: public headers self-contained (0 headers)')
            return 0
        print('FAIL: no public headers found under include/pike/', file=sys.stderr)
        return 1

    build_dir = resolve_build_dir(args.build_dir)
    if args.build_dir and (build_dir is None or not (build_dir / 'compile_commands.json').is_file()):
        print(
            f'FAIL: compile_commands.json not found in {args.build_dir}',
            file=sys.stderr,
        )
        return 1

    cxx, include_flags = resolve_compiler_and_includes(build_dir, args.cxx)
    if not cxx:
        print('FAIL: no C++ compiler found (pass --cxx or configure a build directory)', file=sys.stderr)
        return 1

    base_cmd = [
        cxx,
        '-x',
        'c++',
        '-',
        '-std=c++23',
        '-fno-exceptions',
        '-fno-rtti',
        '-Wall',
        '-Wextra',
        '-Werror',
        '-fsyntax-only',
        *include_flags,
    ]

    def check_one(header_path):
        try:
            rel_include = header_path.resolve().relative_to(INCLUDE_DIR.resolve()).as_posix()
        except ValueError:
            rel_include = header_path.as_posix()
        rel_repo = (
            header_path.resolve().relative_to(ROOT.resolve()).as_posix()
            if header_path.resolve().is_relative_to(ROOT.resolve())
            else header_path.as_posix()
        )
        tu_source = f'#include "{rel_include}"\n'
        res = subprocess.run(
            base_cmd,
            input=tu_source,
            capture_output=True,
            text=True,
        )
        return rel_repo, res.returncode, res.stdout, res.stderr

    failed = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as ex:
        for rel_repo, rc, stdout, stderr in ex.map(check_one, headers):
            if rc != 0:
                failed += 1
                print(f'FAIL: {rel_repo}', file=sys.stderr)
                if stdout:
                    print(stdout, end='', file=sys.stderr)
                if stderr:
                    print(stderr, end='', file=sys.stderr)

    if failed:
        print(
            f'FAIL: public headers self-contained ({failed}/{len(headers)} headers failed)',
            file=sys.stderr,
        )
        return 1

    print(f'PASS: public headers self-contained ({len(headers)} headers)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
