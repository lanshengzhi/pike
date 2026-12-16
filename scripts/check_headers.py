#!/usr/bin/env python3
"""Verify every public header under include/pike/**/*.hpp is self-contained."""
import argparse
import hashlib
import json
import os
import pathlib
import subprocess
import sys

from _common import (
    ROOT,
    atomic_write_text,
    build_include_graphs,
    cache_stamp_path,
    changed_paths,
    entry_tokens,
    file_sha256,
    normalize_cache_paths,
    parallel_results,
    read_compile_commands,
    read_tool_version,
    resolve_build_dir,
    resolve_tool,
    transitive_headers,
    unwrap_launcher,
)

INCLUDE_DIR = ROOT / 'include'
PIKE_INCLUDE_DIR = INCLUDE_DIR / 'pike'
_CACHE_SCHEMA_VERSION = 'v1'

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
    include_dir = ROOT / 'include'
    inc_resolved = include_dir.resolve()
    if not any(include_flags[i] == '-I' and pathlib.Path(include_flags[i + 1]).resolve() == inc_resolved
               for i in range(0, len(include_flags) - 1, 2)):
        include_flags = ['-I', str(include_dir), *include_flags]
    return cxx, include_flags


def collect_headers(explicit_headers, changed, base_ref):
    if explicit_headers:
        return [p if (p := pathlib.Path(raw)).is_absolute() else (ROOT / p).resolve()
                for raw in explicit_headers]
    if changed:
        return sorted({p.resolve() for rel in changed_paths(ROOT, base_ref)
                       if rel.startswith('include/pike/') and (p := ROOT / rel).suffix == '.hpp' and p.is_file()})
    return sorted((ROOT / 'include' / 'pike').rglob('*.hpp'))


def compute_header_cache_key(header_path, *, compiler_version, base_cmd, forward_graph, file_hash_memo, root=None, build_dir=None):
    base_root = pathlib.Path(root or ROOT).resolve()
    resolved = pathlib.Path(header_path).resolve()
    norm_cmd = [normalize_cache_paths(tok, root=base_root, build_dir=build_dir) for tok in base_cmd]
    parts = [
        _CACHE_SCHEMA_VERSION,
        compiler_version,
        json.dumps(norm_cmd),
        file_sha256(resolved, file_hash_memo),
    ]
    for hdr in transitive_headers(resolved, forward_graph):
        rel = hdr.relative_to(base_root).as_posix() if hdr.is_relative_to(base_root) else str(hdr)
        parts.append(f'{rel}={file_sha256(hdr, file_hash_memo)}')
    return hashlib.sha256('\0'.join(parts).encode('utf-8')).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('-p', '--build-dir', help='Build directory containing compile_commands.json (default: build/dev).')
    parser.add_argument('--cxx', help='C++ compiler executable override (default: compiler from compile_commands.json).')
    parser.add_argument('-j', '--jobs', type=int, default=os.cpu_count() or 4, help='Parallel compiler workers.')
    parser.add_argument('--changed', action='store_true', help='Only check modified/untracked include/pike/**/*.hpp files.')
    parser.add_argument('--base', default='HEAD', help='Git ref for --changed diff (default: HEAD).')
    parser.add_argument('--no-cache', action='store_true', help='Bypass per-header self-containment pass cache.')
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
    inc_root, repo_root = (ROOT / 'include').resolve(), ROOT.resolve()

    cache_dir_override = os.environ.get('PIKE_HEADERS_CACHE_DIR', '').strip()
    cache_dir = pathlib.Path(cache_dir_override) if cache_dir_override else (build_dir / '.headers-cache' if build_dir else None)
    use_cache = (cache_dir is not None and not args.no_cache and os.environ.get('PIKE_HEADERS_NO_CACHE', '0') != '1')

    forward_graph, _ = build_include_graphs(root=repo_root, dirs=('include',))
    to_run, cache_keys, cached_hits = [], {}, 0
    if use_cache:
        compiler_version = read_tool_version(cxx)
        memo = {}
        for hdr in headers:
            resolved = hdr.resolve()
            key = compute_header_cache_key(
                resolved, compiler_version=compiler_version, base_cmd=base_cmd,
                forward_graph=forward_graph, file_hash_memo=memo, root=repo_root, build_dir=build_dir,
            )
            stamp = cache_stamp_path(cache_dir, resolved, root=repo_root)
            try:
                if stamp.is_file() and stamp.read_text(encoding='utf-8').strip() == key:
                    cached_hits += 1
                    continue
            except OSError:
                pass
            cache_keys[resolved] = (stamp, key)
            to_run.append(resolved)
    else:
        to_run = [h.resolve() for h in headers]

    # Schedule heaviest headers first (LPT) to avoid a single-core straggler tail.
    def _weight(path):
        try:
            size = path.stat().st_size
        except OSError:
            size = 0
        return (-len(transitive_headers(path, forward_graph)), -size, str(path))

    to_run.sort(key=_weight)

    def check_one(header_path):
        resolved = header_path.resolve()
        rel_include = resolved.relative_to(inc_root).as_posix() if resolved.is_relative_to(inc_root) else header_path.as_posix()
        rel_repo = resolved.relative_to(repo_root).as_posix() if resolved.is_relative_to(repo_root) else header_path.as_posix()
        res = subprocess.run(base_cmd, input=f'#include "{rel_include}"\n', capture_output=True, text=True)
        return resolved, rel_repo, res.returncode, res.stdout, res.stderr

    failed = 0
    for resolved, rel_repo, rc, stdout, stderr in parallel_results(check_one, to_run, args.jobs, ordered=False):
        if rc != 0:
            failed += 1
            if use_cache and resolved in cache_keys:
                try:
                    cache_keys[resolved][0].unlink(missing_ok=True)
                except OSError:
                    pass
            print(f'FAIL: {rel_repo}', file=sys.stderr)
            for stream in (stdout, stderr):
                if stream:
                    print(stream, end='', file=sys.stderr)
        elif use_cache and resolved in cache_keys:
            try:
                atomic_write_text(cache_keys[resolved][0], cache_keys[resolved][1] + '\n')
            except OSError:
                pass

    if failed:
        print(f'FAIL: public headers self-contained ({failed}/{len(headers)} headers failed)', file=sys.stderr)
        return 1
    suffix = f': {cached_hits} cached, {len(to_run)} checked' if cached_hits > 0 else ''
    print(f'PASS: public headers self-contained ({len(headers)} headers{suffix})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
