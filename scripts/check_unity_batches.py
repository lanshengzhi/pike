#!/usr/bin/env python3
"""Compile pike_tests unity batches with Clang diagnostics on a non-Clang build.

Unity batching puts several test files into one translation unit, so a name in
one file's anonymous namespace can collide with a name in a neighbour. GCC and
Clang warn about different collisions (e.g. Clang's -Wshadow covers type
aliases), and CI builds with both. On a GCC build tree this check runs the
batches through Clang's frontend (clang++ when available, else the pinned
clang-tidy with no checks) so those errors show up locally.
"""
import argparse
import hashlib
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys

from _common import (
    ROOT,
    atomic_write_text,
    cache_stamp_path,
    entry_tokens,
    file_sha256,
    memory_bounded_jobs,
    normalize_cache_paths,
    parallel_results,
    read_compile_commands,
    read_tool_version,
    resolve_build_dir,
    resolve_tool,
    transitive_headers,
)
from check_test_tus import _include_dirs, build_test_include_graph, standalone_command
from check_tidy import _UNITY_INCLUDE_RE, _resolve_path, _strip_pch_flags, resolve_clang_tidy

_CACHE_SCHEMA_VERSION = 'v1'
_GCC_ONLY_FLAGS = frozenset({'-Wno-subobject-linkage', '-Wno-dangling-reference', '-Wno-dangling-pointer'})
_UNITY_DIR = 'pike_tests.dir/Unity/'


def is_clang_command(tokens):
    return any('clang' in pathlib.Path(tok).name for tok in tokens[:3])


def load_unity_batches(build_dir):
    """[(unity_path, directory, tokens, [member .cpp paths])] for pike_tests."""
    batches = []
    for entry in read_compile_commands(build_dir) or ():
        raw = entry.get('file', '')
        if _UNITY_DIR not in raw.replace('\\', '/'):
            continue
        directory = entry.get('directory', str(build_dir))
        unity = _resolve_path(raw, directory)
        try:
            text = unity.read_text(encoding='utf-8')
        except OSError:
            continue
        members = [_resolve_path(m, unity.parent) for m in _UNITY_INCLUDE_RE.findall(text)]
        batches.append((unity, directory, entry_tokens(entry), members))
    return batches


def frontend_command(tokens, unity, clang_cxx, clang_tidy):
    cmd = [t for t in standalone_command(_strip_pch_flags(tokens)) if t not in _GCC_ONLY_FLAGS]
    flags = [t for t in cmd[1:] if t != str(unity) and not t.endswith(unity.name)]
    if clang_cxx:
        return [clang_cxx, '-Wno-unknown-warning-option', *flags, str(unity)]
    return [clang_tidy, '--checks=-*', '--allow-no-checks', '--quiet', str(unity), '--',
            '-Wno-unknown-warning-option', *flags]


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('-p', '--build-dir', help='Build directory containing compile_commands.json (default: build/dev).')
    parser.add_argument('-j', '--jobs', type=int, default=memory_bounded_jobs(per_job_mb=2048), help='Parallel workers.')
    parser.add_argument('--no-cache', action='store_true', help='Bypass the per-batch pass cache.')
    args = parser.parse_args()

    build_dir = resolve_build_dir(args.build_dir, 'PIKE_UNITY_BUILD_DIR')
    if build_dir is None or not (build_dir / 'compile_commands.json').is_file():
        print('FAIL: compile_commands.json not found — configure a build first (e.g. `cmake --preset dev`)', file=sys.stderr)
        return 1
    batches = load_unity_batches(build_dir)
    if not batches:
        print('PASS: unity batches compile under Clang (unity build disabled)')
        return 0
    if is_clang_command(batches[0][2]):
        print('PASS: unity batches compile under Clang (Clang build tree compiles them itself)')
        return 0

    clang_cxx = resolve_tool('PIKE_UNITY_CLANG', 'clang++-23', 'clang++')
    clang_tidy = None if clang_cxx else resolve_clang_tidy()
    if not clang_cxx and not clang_tidy:
        print('FAIL: no Clang frontend found (run scripts/install-lint-tools.sh, or install clang++)', file=sys.stderr)
        return 1
    if clang_cxx:
        clang_cxx = shutil.which(clang_cxx) or clang_cxx

    repo_root = ROOT.resolve()
    _, directory, tokens, _ = batches[0]
    forward_graph = build_test_include_graph(_include_dirs(tokens, directory), root=repo_root)
    tool_version = read_tool_version(clang_cxx or clang_tidy)
    cache_dir = build_dir / '.unity-clang-cache'
    use_cache = not args.no_cache and os.environ.get('PIKE_UNITY_NO_CACHE', '0') != '1'

    commands, to_run, keys, cached = {}, [], {}, 0
    memo = {}
    for unity, directory, toks, members in batches:
        cmd = frontend_command(toks, unity, clang_cxx, clang_tidy)
        commands[unity] = (directory, cmd, members)
        parts = [_CACHE_SCHEMA_VERSION, tool_version,
                 json.dumps([normalize_cache_paths(t, root=repo_root, build_dir=build_dir) for t in cmd])]
        deps = set()
        for member in members:
            deps.add(member)
            deps.update(transitive_headers(member, forward_graph))
        for dep in sorted(deps):
            rel = dep.relative_to(repo_root).as_posix() if dep.is_relative_to(repo_root) else str(dep)
            parts.append(f'{rel}={file_sha256(dep, memo)}')
        key = hashlib.sha256('\0'.join(parts).encode('utf-8')).hexdigest()
        stamp = cache_stamp_path(cache_dir, unity, root=build_dir.resolve())
        if use_cache and stamp.is_file() and stamp.read_text(encoding='utf-8').strip() == key:
            cached += 1
            continue
        keys[unity] = (stamp, key)
        to_run.append(unity)

    def check_one(unity):
        directory, cmd, _ = commands[unity]
        res = subprocess.run(cmd, cwd=directory, capture_output=True, text=True)
        out = res.stdout + res.stderr
        failed = res.returncode != 0 or re.search(r'\berror:', out) is not None
        return unity, failed, out

    failed = 0
    for unity, bad, out in parallel_results(check_one, to_run, args.jobs, ordered=False):
        if bad:
            failed += 1
            members = ', '.join(m.relative_to(repo_root).as_posix() for m in commands[unity][2])
            print(f'FAIL: unity batch {unity.name} does not compile under Clang (members: {members})\n'
                  '  names in one test file\'s anonymous namespace collide with a neighbour\'s; '
                  'rename the local one or scope it inside its TEST_CASE', file=sys.stderr)
            print('\n'.join(l for l in out.splitlines() if 'error:' in l or 'note:' in l), file=sys.stderr)
        elif use_cache:
            stamp, key = keys[unity]
            try:
                atomic_write_text(stamp, key + '\n')
            except OSError:
                pass

    if failed:
        print(f'FAIL: unity batches compile under Clang ({failed}/{len(batches)} batches failed)', file=sys.stderr)
        return 1
    suffix = f': {cached} cached, {len(to_run)} checked' if cached else ''
    print(f'PASS: unity batches compile under Clang ({len(batches)} batches{suffix})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
