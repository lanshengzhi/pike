#!/usr/bin/env python3
"""Verify every tests/**/*.cpp translation unit compiles standalone.

pike_tests is built in unity batches with a shared PCH, so a test file can
silently borrow includes, using-declarations, and helpers from whichever files
share its batch. This check compiles each test file alone (no unity wrapper, no
PCH) with -fsyntax-only, so adding or renaming a test never breaks its
neighbours.
"""
import argparse
import hashlib
import json
import os
import pathlib
import shlex
import subprocess
import sys

from _common import (
    ROOT,
    atomic_write_text,
    cache_stamp_path,
    changed_paths,
    collect_files,
    file_sha256,
    iter_includes,
    memory_bounded_jobs,
    normalize_cache_paths,
    parallel_results,
    read_compile_commands,
    read_tool_version,
    resolve_build_dir,
    transitive_headers,
)
from check_tidy import _prepare_tidy_compdb, _resolve_path

_CACHE_SCHEMA_VERSION = 'v1'
_DROP_WITH_VALUE = frozenset({'-o', '-MF', '-MT', '-MQ'})
_DROP_FLAGS = frozenset({'-c', '-MD', '-MMD', '-MP'})


def standalone_command(tokens):
    """Turn a compile command into a syntax-only command with no outputs."""
    out, i = [], 0
    while i < len(tokens):
        tok = tokens[i]
        if tok in _DROP_WITH_VALUE:
            i += 2
            continue
        if tok not in _DROP_FLAGS:
            out.append(tok)
        i += 1
    return [*out, '-fsyntax-only']


def load_test_entries(compdb_dir, root=None):
    """Map each tests/**/*.cpp file in the compile database to (directory, tokens)."""
    base_root = pathlib.Path(root or ROOT).resolve()
    tests_root = (base_root / 'tests').resolve()
    entries = {}
    for entry in read_compile_commands(compdb_dir) or ():
        raw = entry.get('file', '')
        if not raw:
            continue
        directory = entry.get('directory', str(base_root))
        path = _resolve_path(raw, directory)
        if path.suffix == '.cpp' and path.is_relative_to(tests_root) and path not in entries:
            cmd = entry.get('command', '')
            tokens = [str(a) for a in entry['arguments']] if entry.get('arguments') else shlex.split(cmd)
            entries[path] = (directory, tokens)
    return entries


def _include_dirs(tokens, directory):
    dirs, i = [], 0
    while i < len(tokens):
        tok = tokens[i]
        if tok == '-I' and i + 1 < len(tokens):
            dirs.append(_resolve_path(tokens[i + 1], directory))
            i += 2
            continue
        if tok.startswith('-I') and len(tok) > 2:
            dirs.append(_resolve_path(tok[2:], directory))
        i += 1
    return dirs


def build_test_include_graph(include_dirs, root=None):
    """Forward include graph over tests/ and include/, resolved like the compiler does."""
    base_root = pathlib.Path(root or ROOT).resolve()
    forward = {}
    for fpath in collect_files(base_root, ('include', 'tests')):
        try:
            text = fpath.read_text(encoding='utf-8')
        except (OSError, UnicodeError):
            continue
        targets = []
        for _, inc in iter_includes(text):
            for base in (fpath.parent, *include_dirs):
                cand = (base / inc).resolve()
                if cand.is_file() and cand.is_relative_to(base_root):
                    if cand not in targets:
                        targets.append(cand)
                    break
        forward[fpath.resolve()] = targets
    return forward


def select_changed(entries, forward_graph, base_ref, root=None):
    """Test files that changed, or that include a changed header, since base_ref."""
    base_root = pathlib.Path(root or ROOT).resolve()
    changed = {(base_root / rel).resolve() for rel in changed_paths(base_root, base_ref)
               if rel.startswith(('tests/', 'include/'))}
    if not changed:
        return []
    return sorted(
        path for path in entries
        if path in changed or not changed.isdisjoint(transitive_headers(path, forward_graph))
    )


def compute_cache_key(path, *, compiler_version, command, forward_graph, file_hash_memo, root=None, build_dir=None):
    base_root = pathlib.Path(root or ROOT).resolve()
    norm_cmd = [normalize_cache_paths(tok, root=base_root, build_dir=build_dir) for tok in command]
    parts = [_CACHE_SCHEMA_VERSION, compiler_version, json.dumps(norm_cmd), file_sha256(path, file_hash_memo)]
    for hdr in transitive_headers(path, forward_graph):
        rel = hdr.relative_to(base_root).as_posix() if hdr.is_relative_to(base_root) else str(hdr)
        parts.append(f'{rel}={file_sha256(hdr, file_hash_memo)}')
    return hashlib.sha256('\0'.join(parts).encode('utf-8')).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('-p', '--build-dir', help='Build directory containing compile_commands.json (default: build/dev).')
    parser.add_argument('-j', '--jobs', type=int, default=memory_bounded_jobs(per_job_mb=1024), help='Parallel compiler workers.')
    parser.add_argument('--changed', action='store_true', help='Only check test files affected by modified/untracked files.')
    parser.add_argument('--base', default='HEAD', help='Git ref for --changed diff (default: HEAD).')
    parser.add_argument('--no-cache', action='store_true', help='Bypass the per-file pass cache.')
    parser.add_argument('files', nargs='*', help='Optional specific test .cpp files to check.')
    args = parser.parse_args()

    build_dir = resolve_build_dir(args.build_dir, 'PIKE_TEST_TUS_BUILD_DIR')
    if build_dir is None or not (build_dir / 'compile_commands.json').is_file():
        print('FAIL: compile_commands.json not found — configure a build first (e.g. `cmake --preset dev`)', file=sys.stderr)
        return 1
    repo_root = ROOT.resolve()
    entries = load_test_entries(_prepare_tidy_compdb(build_dir, root=repo_root), root=repo_root)
    if not entries:
        print(f'FAIL: no tests/**/*.cpp entries in {build_dir / "compile_commands.json"}', file=sys.stderr)
        return 1

    directory, tokens = next(iter(entries.values()))
    forward_graph = build_test_include_graph(_include_dirs(tokens, directory), root=repo_root)

    if args.files:
        files = [pathlib.Path(f).resolve() for f in args.files]
        unknown = [f for f in files if f not in entries]
        if unknown:
            for f in unknown:
                print(f'FAIL: {f} has no compile command (not a pike_tests source?)', file=sys.stderr)
            return 1
    elif args.changed:
        files = select_changed(entries, forward_graph, args.base, root=repo_root)
    else:
        files = sorted(entries)
    if not files:
        print('PASS: test files compile standalone (0 files)')
        return 0

    commands = {path: standalone_command(entries[path][1]) for path in files}
    cache_dir_override = os.environ.get('PIKE_TEST_TUS_CACHE_DIR', '').strip()
    cache_dir = pathlib.Path(cache_dir_override) if cache_dir_override else build_dir / '.test-tus-cache'
    use_cache = not args.no_cache and os.environ.get('PIKE_TEST_TUS_NO_CACHE', '0') != '1'

    to_run, cache_keys, cached_hits = [], {}, 0
    if use_cache:
        memo, versions = {}, {}
        for path in files:
            compiler = commands[path][0]
            if compiler not in versions:
                versions[compiler] = read_tool_version(compiler)
            key = compute_cache_key(
                path, compiler_version=versions[compiler], command=commands[path],
                forward_graph=forward_graph, file_hash_memo=memo, root=repo_root, build_dir=build_dir,
            )
            stamp = cache_stamp_path(cache_dir, path, root=repo_root)
            try:
                if stamp.is_file() and stamp.read_text(encoding='utf-8').strip() == key:
                    cached_hits += 1
                    continue
            except OSError:
                pass
            cache_keys[path] = (stamp, key)
            to_run.append(path)
    else:
        to_run = list(files)

    # Largest files first so the slowest compile never runs alone at the tail.
    to_run.sort(key=lambda p: (-p.stat().st_size, str(p)))

    def check_one(path):
        res = subprocess.run(commands[path], cwd=entries[path][0], capture_output=True, text=True)
        return path, res.returncode, res.stdout, res.stderr

    failed = 0
    for path, rc, stdout, stderr in parallel_results(check_one, to_run, args.jobs, ordered=False):
        if rc != 0:
            failed += 1
            if path in cache_keys:
                try:
                    cache_keys[path][0].unlink(missing_ok=True)
                except OSError:
                    pass
            print(f'FAIL: {path.relative_to(repo_root).as_posix()} does not compile standalone '
                  '(include what it uses; do not rely on unity-batch neighbours or the PCH)', file=sys.stderr)
            for stream in (stdout, stderr):
                if stream:
                    print(stream, end='', file=sys.stderr)
        elif path in cache_keys:
            try:
                atomic_write_text(cache_keys[path][0], cache_keys[path][1] + '\n')
            except OSError:
                pass

    if failed:
        print(f'FAIL: test files compile standalone ({failed}/{len(files)} files failed)', file=sys.stderr)
        return 1
    suffix = f': {cached_hits} cached, {len(to_run)} checked' if cached_hits > 0 else ''
    print(f'PASS: test files compile standalone ({len(files)} files{suffix})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
