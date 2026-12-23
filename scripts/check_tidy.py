#!/usr/bin/env python3
"""Run clang-tidy in parallel across Pike's C++ implementation files."""
import argparse
import collections
import hashlib
import json
import os
import pathlib
import re
import shlex
import subprocess
import sys
import time

from _common import (
    ROOT,
    atomic_write_text,
    build_include_graphs as _common_build_include_graphs,
    cache_stamp_path as _common_cache_stamp_path,
    changed_paths,
    entry_tokens,
    file_sha256 as _file_sha256,
    memory_bounded_jobs,
    normalize_cache_paths,
    parallel_results,
    read_compile_commands,
    read_tool_version as _read_clang_tidy_version,
    resolve_build_dir,
    resolve_include_path as _resolve_include_path,
    resolve_tool,
    transitive_headers as _transitive_headers,
    unwrap_launcher,
)

_UNITY_INCLUDE_RE = re.compile(r'^\s*#\s*include\s*"([^"]+\.cpp)"\s*$', re.MULTILINE)
_CACHE_SCHEMA_VERSION = 'v2'
_AUTO_PROGRESS_THRESHOLD = 8
# GCC-configured build trees carry GCC-only -W flags; let clang-tidy ignore
# them so any compile database works, not just a Clang one.
_TIDY_EXTRA_ARGS = ('--extra-arg=-Wno-unknown-warning-option',)


def _is_pch_header(arg):
    base = pathlib.Path(arg).name
    return 'cmake_pch' in base or base.endswith(('.pch', '.gch'))


def _strip_pch_flags(tokens):
    """Remove compiler launcher wrappers and PCH flags for standalone clang-tidy."""
    out, i, n = [], unwrap_launcher(tokens), len(tokens)
    while i < n:
        tok = tokens[i]
        if tok == '-Winvalid-pch' or tok.startswith('-fpch-'):
            i += 1
        elif tok == '-Xclang' and i + 1 < n and tokens[i + 1] == '-fno-pch-timestamp':
            i += 2
        elif (tok == '-include-pch' or (tok == '-include' and i + 1 < n and _is_pch_header(tokens[i + 1]))) and i + 1 < n:
            i += 2
        elif (tok == '-Xclang' and i + 3 < n and tokens[i + 1] in ('-include-pch', '-include')
              and tokens[i + 2] == '-Xclang'
              and (tokens[i + 1] == '-include-pch' or _is_pch_header(tokens[i + 3]))):
            i += 4
        else:
            out.append(tok)
            i += 1
    return out


def _is_unity_file(raw_path):
    norm = raw_path.replace('\\', '/')
    return '/Unity/unity_' in norm and norm.endswith(('.cxx', '.cpp'))


def _resolve_path(raw, base_dir):
    p = pathlib.Path(raw)
    return p.resolve() if p.is_absolute() else (pathlib.Path(base_dir) / p).resolve()


def _prepare_tidy_compdb(build_dir, root=None):
    """Expand CMake unity wrappers to per-.cpp entries and strip PCH flags."""
    if build_dir is None:
        return None
    build_path = pathlib.Path(build_dir)
    try:
        entries = read_compile_commands(build_path)
    except (OSError, json.JSONDecodeError):
        return build_path
    if not entries or not any(
        _is_unity_file(e.get('file', ''))
        or 'cmake_pch' in f"{e.get('file', '')} {e.get('command', '')}"
        or '-include-pch' in e.get('command', '')
        for e in entries
    ):
        return build_path

    base_root = (root or ROOT).resolve()
    expanded, seen = [], set()

    def add_entry(raw_src, base_dir, directory, cmd_tokens):
        src_str = str(_resolve_path(raw_src, base_dir))
        if src_str not in seen:
            seen.add(src_str)
            expanded.append({'directory': directory, 'command': shlex.join(cmd_tokens(src_str)), 'file': src_str})

    for entry in entries:
        raw_file = entry.get('file', '')
        file_name = pathlib.Path(raw_file).name if raw_file else ''
        if not raw_file or 'cmake_pch' in file_name or file_name == 'pike_pch_stub.cpp':
            continue
        tokens = _strip_pch_flags(entry_tokens(entry))
        if not tokens:
            continue
        directory = entry.get('directory', str(base_root))
        if _is_unity_file(raw_file):
            unity_path = _resolve_path(raw_file, directory)
            try:
                unity_text = unity_path.read_text(encoding='utf-8')
            except OSError:
                continue
            for m in _UNITY_INCLUDE_RE.finditer(unity_text):
                add_entry(m.group(1), unity_path.parent, directory,
                          lambda s, raw=raw_file, up=str(unity_path), toks=tokens: [s if t in (raw, up) else t for t in toks])
        else:
            add_entry(raw_file, directory, directory, lambda _s, toks=tokens: toks)

    out_dir = build_path / '.clang-tidy-compdb'
    out_path = out_dir / 'compile_commands.json'
    serialized = json.dumps(expanded, indent=2) + '\n'
    try:
        if not out_path.is_file() or out_path.read_text(encoding='utf-8') != serialized:
            atomic_write_text(out_path, serialized)
    except OSError:
        return build_path
    return out_dir


def resolve_clang_tidy():
    return resolve_tool('PIKE_CLANG_TIDY', 'clang-tidy-23', 'clang-tidy', pinned='clang-tidy')


def _load_compile_commands(build_dir, root=None):
    base_root = (root or ROOT).resolve()
    src_root = (base_root / 'src').resolve()
    entries_by_file = {}
    try:
        entries = read_compile_commands(build_dir)
    except (OSError, json.JSONDecodeError):
        return entries_by_file
    for entry in entries or ():
        raw = entry.get('file', '')
        if not raw:
            continue
        p = _resolve_path(raw, entry.get('directory', str(base_root)))
        if p.suffix == '.cpp' and p.is_relative_to(src_root) and p.is_file() and p not in entries_by_file:
            cmd = entry.get('command') or ' '.join(entry_tokens(entry))
            entries_by_file[p] = (entry.get('directory', ''), cmd)
    return entries_by_file


def _build_include_graphs(root=None):
    return _common_build_include_graphs(root=root or ROOT)


def _map_headers_to_tus(changed_headers, _direct_cpp_files, build_dir, root=None):
    if not changed_headers:
        return set()
    base_root = (root or ROOT).resolve()
    cc = _load_compile_commands(build_dir, root=base_root)
    tu_set = set(cc.keys()) if cc else {p.resolve() for p in (base_root / 'src').rglob('*.cpp')}
    if not tu_set:
        return set()
    _, reverse_includes = _build_include_graphs(root=base_root)
    include_pike_root = (base_root / 'include' / 'pike').resolve()
    src_root = (base_root / 'src').resolve()

    def same_stem_tu(header_path):
        if not header_path.is_relative_to(include_pike_root):
            return None
        cand = (src_root / header_path.relative_to(include_pike_root).with_suffix('.cpp')).resolve()
        return cand if cand in tu_set else None

    selected = set()
    for hdr in sorted(pathlib.Path(h).resolve() for h in changed_headers):
        is_src = hdr.is_relative_to(src_root)
        if not is_src and (owner := same_stem_tu(hdr)) is not None:
            selected.add(owner)
            continue
        visited, queue = {hdr}, collections.deque([hdr])
        while queue:
            for includer in reverse_includes.get(queue.popleft(), ()):
                if includer in tu_set:
                    selected.add(includer)
                elif includer not in visited:
                    visited.add(includer)
                    if not is_src and (owner := same_stem_tu(includer)) is not None:
                        selected.add(owner)
                    else:
                        queue.append(includer)
    return selected


def collect_files(explicit_files, changed, base_ref, build_dir=None, root=None):
    base_root = (root or ROOT).resolve()
    if explicit_files:
        return [pathlib.Path(f).resolve() for f in explicit_files]
    if not changed:
        return sorted(p.resolve() for p in (base_root / 'src').rglob('*.cpp'))
    cpp_files, changed_headers = set(), set()
    for rel in changed_paths(base_root, base_ref):
        p = base_root / rel
        if not p.is_file():
            continue
        if p.suffix == '.cpp' and rel.startswith('src/'):
            cpp_files.add(p.resolve())
        elif p.suffix == '.hpp' and rel.startswith(('include/', 'src/')):
            changed_headers.add(p.resolve())
    if changed_headers:
        cpp_files.update(_map_headers_to_tus(changed_headers, cpp_files, build_dir, root=base_root))
    return sorted(cpp_files)


def compute_tu_cache_key(tu_path, *, tidy_version, tidy_config_hash, compile_entry, forward_graph, file_hash_memo, root=None, build_dir=None):
    base_root = (root or ROOT).resolve()
    tu_path = pathlib.Path(tu_path).resolve()
    norm_entry = tuple(normalize_cache_paths(str(part), root=base_root, build_dir=build_dir) for part in compile_entry)
    parts = [
        _CACHE_SCHEMA_VERSION, tidy_version, tidy_config_hash,
        json.dumps(norm_entry, sort_keys=True), _file_sha256(tu_path, file_hash_memo),
    ]
    for hdr in _transitive_headers(tu_path, forward_graph):
        rel = hdr.relative_to(base_root).as_posix() if hdr.is_relative_to(base_root) else str(hdr)
        parts.append(f'{rel}={_file_sha256(hdr, file_hash_memo)}')
    return hashlib.sha256('\0'.join(parts).encode('utf-8')).hexdigest()


def _cache_stamp_path(cache_dir, tu_path, root=None):
    return _common_cache_stamp_path(cache_dir, tu_path, root=root or ROOT)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('-p', '--build-dir', help='Build directory containing compile_commands.json (default: build/dev).')
    parser.add_argument('-j', '--jobs', type=int, default=memory_bounded_jobs(per_job_mb=768), help='Parallel clang-tidy workers.')
    parser.add_argument('--changed', action='store_true', help='Only check modified/untracked src/**/*.cpp files.')
    parser.add_argument('--base', default='HEAD', help='Git ref for --changed diff (default: HEAD).')
    parser.add_argument('--no-cache', action='store_true', help='Bypass per-TU pass cache.')
    parser.add_argument('--progress', action='store_true', help='Print periodic progress lines to stderr.')
    parser.add_argument('--export-compdb', action='store_true', help='Materialize expanded, PCH-stripped compile_commands.json.')
    parser.add_argument('files', nargs='*', help='Optional specific .cpp files to check.')
    args = parser.parse_args()

    build_dir = resolve_build_dir(args.build_dir, 'PIKE_CLANG_TIDY_BUILD_DIR')
    if build_dir is None or not (build_dir / 'compile_commands.json').is_file():
        print('FAIL: compile_commands.json not found — configure a build first (e.g. `cmake --preset dev`)', file=sys.stderr)
        return 1

    compdb_dir = _prepare_tidy_compdb(build_dir)
    if args.export_compdb:
        print(compdb_dir / 'compile_commands.json')
        return 0

    clang_tidy = resolve_clang_tidy()
    if clang_tidy is None:
        print('FAIL: clang-tidy not found (run scripts/install-lint-tools.sh, or set PIKE_CLANG_TIDY)', file=sys.stderr)
        return 1

    files = collect_files(args.files, args.changed, args.base, compdb_dir)
    if not files:
        print('PASS: clang-tidy (0 files)')
        return 0

    use_cache = not args.no_cache and os.environ.get('PIKE_TIDY_NO_CACHE', '0') != '1'
    cache_dir_override = os.environ.get('PIKE_TIDY_CACHE_DIR', '').strip()
    cache_dir = pathlib.Path(cache_dir_override) if cache_dir_override else (build_dir / '.clang-tidy-cache')
    to_run, cache_keys, cached_hits = [], {}, 0

    if use_cache:
        tidy_version = _read_clang_tidy_version(clang_tidy)
        memo = {}
        cfg_hash = _file_sha256(ROOT / '.clang-tidy', memo)
        cc_map = _load_compile_commands(compdb_dir)
        forward_graph, _ = _build_include_graphs()
        for resolved in (p.resolve() for p in files):
            key = compute_tu_cache_key(
                resolved, tidy_version=tidy_version, tidy_config_hash=cfg_hash,
                compile_entry=cc_map.get(resolved, ('', '')), forward_graph=forward_graph,
                file_hash_memo=memo, build_dir=build_dir,
            )
            stamp = _cache_stamp_path(cache_dir, resolved)
            try:
                if stamp.is_file() and stamp.read_text(encoding='utf-8').strip() == key:
                    cached_hits += 1
                    continue
            except OSError:
                pass
            cache_keys[resolved] = (stamp, key)
            to_run.append(resolved)
    else:
        to_run = [p.resolve() for p in files]

    # Schedule largest TUs first (LPT) so slow analyzers like ToolRenderers/Json
    # start immediately instead of running solo at the tail.
    def _file_size_desc(path):
        try:
            return (-path.stat().st_size, str(path))
        except OSError:
            return (0, str(path))

    to_run.sort(key=_file_size_desc)

    show_progress = args.progress or os.environ.get('PIKE_PROGRESS', '0') == '1' or len(to_run) > _AUTO_PROGRESS_THRESHOLD
    if show_progress:
        print(f'[tidy] {len(files)} files ({cached_hits} cached, {len(to_run)} to check)', file=sys.stderr, flush=True)

    def run_one(path):
        res = subprocess.run([clang_tidy, '-p', str(compdb_dir), '--quiet', *_TIDY_EXTRA_ARGS, str(path)],
                             capture_output=True, text=True)
        return path, res.returncode, res.stdout, res.stderr

    failed, completed, last_report = 0, 0, time.monotonic()
    for path, rc, stdout, stderr in parallel_results(run_one, to_run, args.jobs, ordered=False):
        completed += 1
        if rc != 0:
            failed += 1
            if use_cache and path in cache_keys:
                try:
                    cache_keys[path][0].unlink(missing_ok=True)
                except OSError:
                    pass
            for stream in (stdout, stderr):
                if stream:
                    print(stream, end='', file=sys.stderr)
        elif use_cache and path in cache_keys:
            try:
                atomic_write_text(cache_keys[path][0], cache_keys[path][1] + '\n')
            except OSError:
                pass
        if show_progress and (completed == len(to_run) or time.monotonic() - last_report >= 15.0):
            print(f'[tidy] progress {completed}/{len(to_run)} checked (failed={failed})', file=sys.stderr, flush=True)
            last_report = time.monotonic()

    if failed:
        print(f'FAIL: clang-tidy ({failed}/{len(files)} files failed)', file=sys.stderr)
        return 1
    suffix = f': {cached_hits} cached, {len(to_run)} checked' if cached_hits > 0 else ''
    print(f'PASS: clang-tidy ({len(files)} files{suffix})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
