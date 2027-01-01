#!/usr/bin/env python3
"""Check changed C++ translation units under GCC Release (-O3 -D_FORTIFY_SOURCE=3).

Local check.sh defaults to Clang Debug, where -D_FORTIFY_SOURCE=3 is disabled
and Clang accepts (void) casts on warn_unused_result functions such as write().
CI also builds GCC Release with -Werror, so this check compiles changed files
with g++ -O3 -D_FORTIFY_SOURCE=3 -c -o /dev/null (middle-end warnings do not
run under -fsyntax-only) without maintaining a second build tree.
"""
import argparse
import hashlib
import json
import os
import pathlib
import shlex
import shutil
import subprocess
import sys

from _common import (
    ROOT,
    atomic_write_text,
    cache_stamp_path,
    changed_paths,
    collect_files,
    entry_tokens,
    file_sha256,
    iter_includes,
    memory_bounded_jobs,
    normalize_cache_paths,
    parallel_results,
    read_compile_commands,
    read_tool_version,
    resolve_build_dir,
    resolve_tool,
    transitive_headers,
)
from check_test_tus import _include_dirs, standalone_command
from check_tidy import _prepare_tidy_compdb, _resolve_path, _strip_pch_flags

_CACHE_SCHEMA_VERSION = 'v1'
_SOURCE_DIRS = ('src', 'tests')
_HEADER_DIRS = ('include', 'src', 'tests')
_DROP_WITH_VALUE = frozenset({'-Xclang'})
_DROP_EXACT = frozenset({
    '-fpch-instantiate-templates',
    '-Wno-unknown-warning-option',
    '-fcolor-diagnostics',
    '-fno-caret-diagnostics',
    '-D_GLIBCXX_ASSERTIONS',
    '-U_FORTIFY_SOURCE',
    '-Wno-dangling-reference',
    '-Wno-dangling-pointer',
})
_DROP_PREFIXES = ('-O', '-g', '-D_FORTIFY_SOURCE=')
_GCC_RELEASE_OPT_FLAGS = frozenset({'-O3', '-Os', '-Oz'})
_GCC_RELEASE_FLAGS = (
    '-O3',
    '-DNDEBUG',
    '-U_FORTIFY_SOURCE',
    '-D_FORTIFY_SOURCE=3',
    '-Wno-dangling-reference',
    '-Wno-dangling-pointer',
)


def _strip_compiler_prefix(tokens):
    """Drop env-var assignments and ccache wrappers, returning tokens from the compiler."""
    i = 0
    while i < len(tokens):
        tok = tokens[i]
        name = pathlib.Path(tok).name
        if name == 'ccache' or ('=' in tok and not tok.startswith('-') and '/' not in tok):
            i += 1
            continue
        return tokens[i:]
    return tokens


def is_gcc_release_command(tokens):
    """True when the compile command already uses g++ with Release _FORTIFY_SOURCE=3."""
    trimmed = _strip_compiler_prefix(tokens)
    if not trimmed:
        return False
    compiler_name = pathlib.Path(trimmed[0]).name
    is_gxx = compiler_name == 'g++' or compiler_name.startswith('g++-')
    has_fortify = '-D_FORTIFY_SOURCE=3' in trimmed
    has_opt = any(tok in _GCC_RELEASE_OPT_FLAGS for tok in trimmed)
    return is_gxx and has_fortify and has_opt


def gcc_release_command(tokens, gcc_cxx):
    """Convert a compile_commands entry into a GCC Release -c -o /dev/null command."""
    trimmed = _strip_compiler_prefix(_strip_pch_flags(tokens))
    args = trimmed[1:] if trimmed else []
    cleaned, i = [], 0
    while i < len(args):
        tok = args[i]
        if tok in _DROP_WITH_VALUE:
            i += 2
            continue
        if tok in _DROP_EXACT or tok.startswith(_DROP_PREFIXES):
            i += 1
            continue
        cleaned.append(tok)
        i += 1
    # Drop output/depfile flags and trailing -fsyntax-only; emit to /dev/null so
    # GCC runs middle-end passes (warn_unused_result under _FORTIFY_SOURCE=3,
    # -Wmaybe-uninitialized, etc.) without writing object files.
    base = standalone_command([gcc_cxx, *cleaned])[:-1]
    return [*base, *_GCC_RELEASE_FLAGS, '-c', '-o', os.devnull]


def load_cpp_entries(compdb_dir, root=None):
    """Map each src/**/*.cpp and tests/**/*.cpp entry to (directory, tokens)."""
    base_root = pathlib.Path(root or ROOT).resolve()
    allowed_roots = tuple((base_root / d).resolve() for d in _SOURCE_DIRS)
    entries = {}
    for entry in read_compile_commands(compdb_dir) or ():
        raw = entry.get('file', '')
        if not raw:
            continue
        directory = entry.get('directory', str(base_root))
        path = _resolve_path(raw, directory)
        if path.suffix != '.cpp' or path in entries:
            continue
        if not any(path.is_relative_to(r) for r in allowed_roots):
            continue
        tokens = entry_tokens(entry) if entry.get('arguments') else shlex.split(entry.get('command', ''))
        if tokens:
            entries[path] = (directory, tokens)
    return entries


def build_include_graph(include_dirs, root=None):
    """Forward include graph over include/, src/, and tests/."""
    base_root = pathlib.Path(root or ROOT).resolve()
    forward = {}
    for fpath in collect_files(base_root, _HEADER_DIRS):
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
    """C++ files changed, or transitively including a changed header, since base_ref."""
    base_root = pathlib.Path(root or ROOT).resolve()
    changed = {
        (base_root / rel).resolve()
        for rel in changed_paths(base_root, base_ref)
        if rel.startswith(('include/', 'src/', 'tests/'))
    }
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
    parser.add_argument('--changed', action='store_true', help='Only check C++ files affected by modified/untracked files.')
    parser.add_argument('--base', default='HEAD', help='Git ref for --changed diff (default: HEAD).')
    parser.add_argument('--no-cache', action='store_true', help='Bypass the per-file pass cache.')
    parser.add_argument('files', nargs='*', help='Optional specific .cpp files to check.')
    args = parser.parse_args()

    build_dir = resolve_build_dir(args.build_dir, 'PIKE_GCC_CHECK_BUILD_DIR')
    if build_dir is None or not (build_dir / 'compile_commands.json').is_file():
        print('FAIL: compile_commands.json not found — configure a build first (e.g. `cmake --preset dev`)', file=sys.stderr)
        return 1

    repo_root = ROOT.resolve()
    entries = load_cpp_entries(_prepare_tidy_compdb(build_dir, root=repo_root), root=repo_root)
    if not entries:
        print(f'FAIL: no src/**/*.cpp or tests/**/*.cpp entries in {build_dir / "compile_commands.json"}', file=sys.stderr)
        return 1

    sample_dir, sample_tokens = next(iter(entries.values()))
    forward_graph = build_include_graph(_include_dirs(sample_tokens, sample_dir), root=repo_root)

    if args.files:
        files = [pathlib.Path(f).resolve() for f in args.files]
        unknown = [f for f in files if f not in entries]
        if unknown:
            for f in unknown:
                print(f'FAIL: {f} has no compile command in {build_dir / "compile_commands.json"}', file=sys.stderr)
            return 1
    elif args.changed:
        files = select_changed(entries, forward_graph, args.base, root=repo_root)
    else:
        files = sorted(entries)

    if not files:
        print('PASS: changed files compile under GCC Release (0 files)')
        return 0

    files = [path for path in files if not is_gcc_release_command(entries[path][1])]
    if not files:
        print('PASS: changed files compile under GCC Release (GCC Release build tree compiles them itself)')
        return 0

    gcc_cxx = resolve_tool('PIKE_GCC_CHECK_CXX', 'g++')
    if not gcc_cxx:
        print('FAIL: g++ not found (install g++, or set PIKE_SKIP_GCC_CHECK=1)', file=sys.stderr)
        return 1
    gcc_cxx = shutil.which(gcc_cxx) or gcc_cxx

    commands = {path: gcc_release_command(entries[path][1], gcc_cxx) for path in files}
    cache_dir = build_dir / '.gcc-release-cache'
    use_cache = not args.no_cache and os.environ.get('PIKE_GCC_CHECK_NO_CACHE', '0') != '1'

    to_run, cache_keys, cached_hits = [], {}, 0
    if use_cache:
        memo = {}
        gcc_version = read_tool_version(gcc_cxx)
        for path in files:
            key = compute_cache_key(
                path, compiler_version=gcc_version, command=commands[path],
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
            rel = path.relative_to(repo_root).as_posix() if path.is_relative_to(repo_root) else str(path)
            print(f'FAIL: {rel} does not compile under GCC Release (-O3 -D_FORTIFY_SOURCE=3)', file=sys.stderr)
            for stream in (stdout, stderr):
                if stream:
                    print(stream, end='', file=sys.stderr)
        elif path in cache_keys:
            try:
                atomic_write_text(cache_keys[path][0], cache_keys[path][1] + '\n')
            except OSError:
                pass

    if failed:
        print(f'FAIL: changed files compile under GCC Release ({failed}/{len(files)} files failed)', file=sys.stderr)
        return 1
    suffix = f': {cached_hits} cached, {len(to_run)} checked' if cached_hits > 0 else ''
    print(f'PASS: changed files compile under GCC Release ({len(files)} files{suffix})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
