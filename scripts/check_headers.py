#!/usr/bin/env python3
"""Verify every public header under include/pike/**/*.hpp is self-contained."""
import argparse
import json
import os
import pathlib
import subprocess
import sys

from _common import (
    ROOT,
    changed_paths,
    entry_tokens,
    parallel_results,
    read_compile_commands,
    resolve_build_dir,
    resolve_tool,
    unwrap_launcher,
)

INCLUDE_DIR = ROOT / 'include'
PIKE_INCLUDE_DIR = INCLUDE_DIR / 'pike'

_TU_PRIORITIES = (
    lambda p: p.endswith('/src/support/Result.cpp'),
    lambda p: '/src/support/' in p and p.endswith('.cpp'),
    lambda p: 'pike_support.dir/Unity/' in p,
    lambda p: '/src/' in p and p.endswith('.cpp'),
)


def _extract_include_flags(tokens):
    flags, i = [], 1
    while i < len(tokens):
        tok = tokens[i]
        if tok in ('-I', '-isystem') and i + 1 < len(tokens):
            flags.extend((tok, tokens[i + 1]))
            i += 2
            continue
        if tok.startswith('-I') and len(tok) > 2:
            flags.extend(('-I', tok[2:]))
        elif tok.startswith('-isystem') and len(tok) > 8:
            flags.extend(('-isystem', tok[8:]))
        i += 1
    return flags


def resolve_compiler_and_includes(build_dir, explicit_cxx):
    cxx = explicit_cxx or os.environ.get('PIKE_HEADERS_CXX', '').strip() or None
    include_flags = []
    if build_dir is not None:
        try:
            entries = read_compile_commands(build_dir)
        except (OSError, json.JSONDecodeError) as exc:
            print(f'FAIL: unable to read {build_dir / "compile_commands.json"}: {exc}', file=sys.stderr)
            return None, None
        if entries:
            norm = [(e.get('file', '').replace('\\', '/'), e) for e in entries]
            chosen = next((e for pred in _TU_PRIORITIES for p, e in norm if pred(p)), None)
            if chosen is not None:
                tokens = entry_tokens(chosen)
                if cxx is None and tokens:
                    idx = unwrap_launcher(tokens)
                    cxx = tokens[idx] if idx < len(tokens) else tokens[0]
                include_flags = _extract_include_flags(tokens)

    cxx = cxx or resolve_tool('CXX', 'g++', 'clang++', 'c++')
    inc_resolved = INCLUDE_DIR.resolve()
    if not any(include_flags[i] == '-I' and pathlib.Path(include_flags[i + 1]).resolve() == inc_resolved
               for i in range(0, len(include_flags) - 1, 2)):
        include_flags = ['-I', str(INCLUDE_DIR), *include_flags]
    return cxx, include_flags


def collect_headers(explicit_headers, changed, base_ref):
    if explicit_headers:
        return [p if (p := pathlib.Path(raw)).is_absolute() else (ROOT / p).resolve()
                for raw in explicit_headers]
    if changed:
        return sorted({p.resolve() for rel in changed_paths(ROOT, base_ref)
                       if rel.startswith('include/pike/') and (p := ROOT / rel).suffix == '.hpp' and p.is_file()})
    return sorted(PIKE_INCLUDE_DIR.rglob('*.hpp'))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('-p', '--build-dir', help='Build directory containing compile_commands.json (default: build/dev).')
    parser.add_argument('--cxx', help='C++ compiler executable override (default: compiler from compile_commands.json).')
    parser.add_argument('-j', '--jobs', type=int, default=os.cpu_count() or 4, help='Parallel compiler workers.')
    parser.add_argument('--changed', action='store_true', help='Only check modified/untracked include/pike/**/*.hpp files.')
    parser.add_argument('--base', default='HEAD', help='Git ref for --changed diff (default: HEAD).')
    parser.add_argument('headers', nargs='*', help='Optional specific public header files to check.')
    args = parser.parse_args()

    headers = collect_headers(args.headers, args.changed, args.base)
    if not headers:
        if args.changed:
            print('PASS: public headers self-contained (0 headers)')
            return 0
        print('FAIL: no public headers found under include/pike/', file=sys.stderr)
        return 1

    build_dir = resolve_build_dir(args.build_dir, 'PIKE_HEADERS_BUILD_DIR')
    if args.build_dir and (build_dir is None or not (build_dir / 'compile_commands.json').is_file()):
        print(f'FAIL: compile_commands.json not found in {args.build_dir}', file=sys.stderr)
        return 1

    cxx, include_flags = resolve_compiler_and_includes(build_dir, args.cxx)
    if not cxx:
        print('FAIL: no C++ compiler found (pass --cxx or configure a build directory)', file=sys.stderr)
        return 1

    base_cmd = [cxx, '-x', 'c++', '-', '-std=c++23', '-fno-exceptions', '-fno-rtti',
                '-Wall', '-Wextra', '-Werror', '-fsyntax-only', *include_flags]
    inc_root, repo_root = INCLUDE_DIR.resolve(), ROOT.resolve()

    def check_one(header_path):
        resolved = header_path.resolve()
        rel_include = resolved.relative_to(inc_root).as_posix() if resolved.is_relative_to(inc_root) else header_path.as_posix()
        rel_repo = resolved.relative_to(repo_root).as_posix() if resolved.is_relative_to(repo_root) else header_path.as_posix()
        res = subprocess.run(base_cmd, input=f'#include "{rel_include}"\n', capture_output=True, text=True)
        return rel_repo, res.returncode, res.stdout, res.stderr

    failed = 0
    for rel_repo, rc, stdout, stderr in parallel_results(check_one, headers, args.jobs):
        if rc != 0:
            failed += 1
            print(f'FAIL: {rel_repo}', file=sys.stderr)
            for stream in (stdout, stderr):
                if stream:
                    print(stream, end='', file=sys.stderr)

    if failed:
        print(f'FAIL: public headers self-contained ({failed}/{len(headers)} headers failed)', file=sys.stderr)
        return 1
    print(f'PASS: public headers self-contained ({len(headers)} headers)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
