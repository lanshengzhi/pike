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
import shutil
import subprocess
import sys
import time

from _common import ROOT, changed_paths, parallel_results, resolve_build_dir

_INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.MULTILINE)
_UNITY_INCLUDE_RE = re.compile(r'^\s*#\s*include\s*"([^"]+\.cpp)"\s*$', re.MULTILINE)
_CACHE_SCHEMA_VERSION = 'v1'
_AUTO_PROGRESS_THRESHOLD = 8


def _is_pch_header_arg(arg):
    base = pathlib.Path(arg).name
    return 'cmake_pch' in base or base.endswith('.pch') or base.endswith('.gch')


def _strip_pch_flags(tokens):
    """Remove compiler launcher wrappers and PCH flags for standalone clang-tidy."""
    out = []
    i = 0
    n = len(tokens)
    # Unwrap leading ccache/sccache (plus KEY=VALUE config args) so clang-tidy
    # always sees the real compiler driver at tokens[0].
    if i < n and pathlib.Path(tokens[i]).name in ('ccache', 'sccache'):
        i += 1
        while i < n and '=' in tokens[i] and not tokens[i].startswith('-'):
            i += 1
    while i < n:
        tok = tokens[i]
        if tok == '-Winvalid-pch' or tok.startswith('-fpch-'):
            i += 1
            continue
        if tok == '-Xclang' and i + 1 < n and tokens[i + 1] == '-fno-pch-timestamp':
            i += 2
            continue
        if tok == '-include-pch' and i + 1 < n:
            i += 2
            continue
        if tok == '-include' and i + 1 < n and _is_pch_header_arg(tokens[i + 1]):
            i += 2
            continue
        if (
            tok == '-Xclang'
            and i + 3 < n
            and tokens[i + 1] in ('-include-pch', '-include')
            and tokens[i + 2] == '-Xclang'
            and (tokens[i + 1] == '-include-pch' or _is_pch_header_arg(tokens[i + 3]))
        ):
            i += 4
            continue
        out.append(tok)
        i += 1
    return out


def _entry_tokens(entry):
    if isinstance(entry.get('arguments'), list) and entry['arguments']:
        return [str(a) for a in entry['arguments']]
    cmd = entry.get('command', '')
    return shlex.split(cmd) if cmd else []


def _is_unity_entry_file(raw_path):
    norm = raw_path.replace('\\', '/')
    return '/Unity/unity_' in norm and norm.endswith(('.cxx', '.cpp'))


def _prepare_tidy_compdb(build_dir, root=None):
    """Return a compdb directory with per-.cpp entries and no PCH flags.

    When CMake unity builds or precompiled headers are enabled, compile_commands.json
    lists generated unity_*.cxx wrappers and/or -include-pch flags pointing to .pch
    artifacts that may not be built yet (e.g. configure-only static-analysis CI).
    Expand unity files back to their underlying .cpp sources and strip PCH flags into
    <build_dir>/.clang-tidy-compdb/compile_commands.json so clang-tidy works
    identically in every configuration.
    """
    if build_dir is None:
        return None
    build_path = pathlib.Path(build_dir)
    cc_path = build_path / 'compile_commands.json'
    if not cc_path.is_file():
        return build_path
    try:
        entries = json.loads(cc_path.read_text(encoding='utf-8'))
    except (OSError, json.JSONDecodeError):
        return build_path

    needs_rewrite = any(
        _is_unity_entry_file(e.get('file', ''))
        or 'cmake_pch' in (e.get('file', '') + ' ' + e.get('command', ''))
        or '-include-pch' in e.get('command', '')
        for e in entries
    )
    if not needs_rewrite:
        return build_path

    base_root = (root or ROOT).resolve()
    expanded = []
    seen_files = set()
    for entry in entries:
        raw_file = entry.get('file', '')
        if not raw_file:
            continue
        file_name = pathlib.Path(raw_file).name
        if 'cmake_pch' in file_name or file_name == 'pike_pch_stub.cpp':
            continue
        tokens = _strip_pch_flags(_entry_tokens(entry))
        if not tokens:
            continue
        directory = entry.get('directory', str(base_root))
        if _is_unity_entry_file(raw_file):
            unity_path = pathlib.Path(raw_file)
            if not unity_path.is_absolute():
                unity_path = (pathlib.Path(directory) / unity_path).resolve()
            try:
                unity_text = unity_path.read_text(encoding='utf-8')
            except OSError:
                continue
            for m in _UNITY_INCLUDE_RE.finditer(unity_text):
                src_raw = m.group(1)
                src_path = pathlib.Path(src_raw)
                if not src_path.is_absolute():
                    src_path = (unity_path.parent / src_path).resolve()
                else:
                    src_path = src_path.resolve()
                src_str = str(src_path)
                if src_str in seen_files:
                    continue
                seen_files.add(src_str)
                per_tokens = [
                    src_str if (t == raw_file or t == str(unity_path)) else t
                    for t in tokens
                ]
                expanded.append({
                    'directory': directory,
                    'command': shlex.join(per_tokens),
                    'file': src_str,
                })
        else:
            src_path = pathlib.Path(raw_file)
            if not src_path.is_absolute():
                src_path = (pathlib.Path(directory) / src_path).resolve()
            else:
                src_path = src_path.resolve()
            src_str = str(src_path)
            if src_str in seen_files:
                continue
            seen_files.add(src_str)
            expanded.append({
                'directory': directory,
                'command': shlex.join(tokens),
                'file': src_str,
            })

    out_dir = build_path / '.clang-tidy-compdb'
    out_path = out_dir / 'compile_commands.json'
    serialized = json.dumps(expanded, indent=2) + '\n'
    try:
        if not out_path.is_file() or out_path.read_text(encoding='utf-8') != serialized:
            out_dir.mkdir(parents=True, exist_ok=True)
            tmp_path = out_path.with_suffix('.tmp')
            tmp_path.write_text(serialized, encoding='utf-8')
            tmp_path.replace(out_path)
    except OSError:
        return build_path
    return out_dir


def resolve_clang_tidy():
    env_bin = os.environ.get('PIKE_CLANG_TIDY', '').strip()
    if env_bin:
        return env_bin
    for candidate in ('clang-tidy-19', 'clang-tidy'):
        path = shutil.which(candidate)
        if path:
            return path
    return None


def _load_compile_commands(build_dir, root=None):
    """Return {resolved_src_path: normalized_command_str} for src/**/*.cpp TUs."""
    base_root = (root or ROOT).resolve()
    src_root = (base_root / 'src').resolve()
    entries_by_file = {}
    if build_dir is None:
        return entries_by_file
    cc_path = pathlib.Path(build_dir) / 'compile_commands.json'
    if not cc_path.is_file():
        return entries_by_file
    try:
        entries = json.loads(cc_path.read_text(encoding='utf-8'))
    except (OSError, json.JSONDecodeError):
        return entries_by_file
    for entry in entries:
        raw = entry.get('file', '')
        if not raw:
            continue
        p = pathlib.Path(raw)
        if not p.is_absolute():
            base = pathlib.Path(entry.get('directory', str(base_root)))
            p = (base / p).resolve()
        else:
            p = p.resolve()
        if p.suffix == '.cpp' and p.is_relative_to(src_root) and p.is_file():
            if p not in entries_by_file:
                cmd = entry.get('command')
                if not cmd and isinstance(entry.get('arguments'), list):
                    cmd = ' '.join(str(a) for a in entry['arguments'])
                entries_by_file[p] = (
                    entry.get('directory', ''),
                    cmd or '',
                )
    return entries_by_file


def _load_src_tus_from_compile_commands(build_dir, root=None):
    base_root = (root or ROOT).resolve()
    cc = _load_compile_commands(build_dir, root=base_root)
    if cc:
        return sorted(cc.keys())
    return sorted(p.resolve() for p in (base_root / 'src').rglob('*.cpp'))


def _resolve_include_path(including_file, inc_token, root=None):
    base_root = (root or ROOT).resolve()
    if inc_token.startswith('pike/'):
        cand = (base_root / 'include' / inc_token).resolve()
        if cand.is_file():
            return cand
    if inc_token.endswith('.hpp') or inc_token.endswith('.h'):
        cand = (including_file.parent / inc_token).resolve()
        if cand.is_file():
            return cand
        # Check same layer directory under src/ when a header includes a sibling.
        src_cand = (base_root / 'src' / inc_token).resolve()
        if src_cand.is_file():
            return src_cand
    return None


def _build_include_graphs(root=None):
    """Build forward (file -> included headers) and reverse (header -> includers) graphs."""
    base_root = (root or ROOT).resolve()
    forward = collections.defaultdict(list)
    reverse = collections.defaultdict(list)
    scan_files = sorted(
        p.resolve()
        for sub in ('include', 'src')
        if (base_root / sub).is_dir()
        for p in (base_root / sub).rglob('*')
        if p.suffix in ('.hpp', '.cpp') and p.is_file()
    )
    for fpath in scan_files:
        try:
            text = fpath.read_text(encoding='utf-8')
        except (OSError, UnicodeError):
            continue
        seen_targets = set()
        for m in _INCLUDE_RE.finditer(text):
            target = _resolve_include_path(fpath, m.group(1), root=base_root)
            if target is not None and target not in seen_targets:
                seen_targets.add(target)
                forward[fpath].append(target)
                reverse[target].append(fpath)
    return forward, reverse


def _map_headers_to_tus(changed_headers, direct_cpp_files, build_dir, root=None):
    if not changed_headers:
        return set()
    base_root = (root or ROOT).resolve()
    tus = _load_src_tus_from_compile_commands(build_dir, root=base_root)
    if not tus:
        return set()
    tu_set = set(tus)
    _, reverse_includes = _build_include_graphs(root=base_root)
    include_pike_root = (base_root / 'include' / 'pike').resolve()
    src_root = (base_root / 'src').resolve()

    def _same_stem_tu(header_path):
        if not header_path.is_relative_to(include_pike_root):
            return None
        rel_sub = header_path.relative_to(include_pike_root)
        cand = (src_root / rel_sub.with_suffix('.cpp')).resolve()
        return cand if cand in tu_set else None

    selected = set()

    for hdr in sorted(changed_headers):
        hdr = pathlib.Path(hdr).resolve()
        is_src_header = hdr.is_relative_to(src_root)

        # 1. For public headers under include/pike/ that have a same-stem .cpp,
        # prefer checking the owning TU directly to keep --changed fast on
        # widely-included headers with out-of-line implementations.
        same_stem_tu = _same_stem_tu(hdr) if not is_src_header else None
        if same_stem_tu is not None:
            selected.add(same_stem_tu)
            continue

        # 2. For internal shared headers under src/ (e.g. ConfigUtil.hpp,
        # PromptRunHost.hpp) and header-only public headers (e.g.
        # LifetimeGuard.hpp, BackgroundJob.hpp), traverse reverse include edges
        # to find dependent TUs. For public header-only headers, stop recursing
        # past any intermediate public header that has its own same-stem TU
        # (check that owning TU instead of fanning out through e.g. ReadModel.hpp
        # into the entire repo; CI runs full non---changed clang-tidy).
        visited = {hdr}
        queue = collections.deque([hdr])
        found_tus = set()
        while queue:
            cur = queue.popleft()
            for includer in reverse_includes.get(cur, ()):
                if includer in tu_set:
                    found_tus.add(includer)
                elif includer not in visited:
                    visited.add(includer)
                    includer_tu = _same_stem_tu(includer) if not is_src_header else None
                    if includer_tu is not None:
                        found_tus.add(includer_tu)
                    else:
                        queue.append(includer)
        selected.update(found_tus)

    return selected


def collect_changed_files(base_ref, build_dir=None, root=None):
    base_root = (root or ROOT).resolve()
    cpp_files = set()
    changed_headers = set()

    for rel in changed_paths(base_root, base_ref):
        p = base_root / rel
        if not p.is_file():
            continue
        if p.suffix == '.cpp' and rel.startswith('src/'):
            cpp_files.add(p.resolve())
        elif p.suffix == '.hpp' and rel.startswith(('include/', 'src/')):
            changed_headers.add(p.resolve())

    if changed_headers:
        cpp_files.update(
            _map_headers_to_tus(changed_headers, cpp_files, build_dir, root=base_root)
        )

    return sorted(cpp_files)


def collect_files(explicit_files, changed, base_ref, build_dir=None, root=None):
    base_root = (root or ROOT).resolve()
    if explicit_files:
        return [pathlib.Path(f).resolve() for f in explicit_files]
    if changed:
        return collect_changed_files(base_ref, build_dir, root=base_root)
    return sorted(p.resolve() for p in (base_root / 'src').rglob('*.cpp'))


def _file_sha256(path, memo):
    if path in memo:
        return memo[path]
    h = hashlib.sha256()
    try:
        h.update(path.read_bytes())
    except OSError:
        digest = 'MISSING'
    else:
        digest = h.hexdigest()
    memo[path] = digest
    return digest


def _transitive_headers(tu_path, forward_graph):
    visited = set()
    queue = collections.deque(forward_graph.get(tu_path, ()))
    while queue:
        cur = queue.popleft()
        if cur in visited:
            continue
        visited.add(cur)
        for nxt in forward_graph.get(cur, ()):
            if nxt not in visited:
                queue.append(nxt)
    return sorted(visited)


def compute_tu_cache_key(
    tu_path,
    *,
    tidy_version,
    tidy_config_hash,
    compile_entry,
    forward_graph,
    file_hash_memo,
    root=None,
):
    base_root = (root or ROOT).resolve()
    tu_path = pathlib.Path(tu_path).resolve()
    h = hashlib.sha256()
    h.update(_CACHE_SCHEMA_VERSION.encode('utf-8'))
    h.update(b'\0')
    h.update(tidy_version.encode('utf-8'))
    h.update(b'\0')
    h.update(tidy_config_hash.encode('utf-8'))
    h.update(b'\0')
    h.update(json.dumps(compile_entry, sort_keys=True).encode('utf-8'))
    h.update(b'\0')
    h.update(_file_sha256(tu_path, file_hash_memo).encode('utf-8'))
    for hdr in _transitive_headers(tu_path, forward_graph):
        try:
            rel = hdr.relative_to(base_root).as_posix()
        except ValueError:
            rel = str(hdr)
        h.update(b'\0')
        h.update(rel.encode('utf-8'))
        h.update(b'=')
        h.update(_file_sha256(hdr, file_hash_memo).encode('utf-8'))
    return h.hexdigest()


def _cache_stamp_path(cache_dir, tu_path, root=None):
    base_root = (root or ROOT).resolve()
    try:
        rel = tu_path.resolve().relative_to(base_root).as_posix()
    except ValueError:
        rel = str(tu_path.resolve())
    name_hash = hashlib.sha256(rel.encode('utf-8')).hexdigest()[:24]
    return cache_dir / f'{name_hash}.ok'


def _read_clang_tidy_version(clang_tidy):
    try:
        res = subprocess.run(
            [clang_tidy, '--version'], capture_output=True, text=True, check=False
        )
        return (res.stdout or res.stderr or clang_tidy).strip()
    except OSError:
        return clang_tidy


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        '-p',
        '--build-dir',
        help='Build directory containing compile_commands.json (default: build/dev).',
    )
    parser.add_argument(
        '-j',
        '--jobs',
        type=int,
        default=min(8, os.cpu_count() or 4),
        help='Parallel clang-tidy workers.',
    )
    parser.add_argument(
        '--changed',
        action='store_true',
        help='Only check modified/untracked src/**/*.cpp files (use --base to diff against a ref).',
    )
    parser.add_argument(
        '--base',
        default='HEAD',
        help='Git ref for --changed diff (default: HEAD).',
    )
    parser.add_argument(
        '--no-cache',
        action='store_true',
        help='Bypass the per-TU pass cache in <build-dir>/.clang-tidy-cache.',
    )
    parser.add_argument(
        '--progress',
        action='store_true',
        help='Print periodic progress lines to stderr while running.',
    )
    parser.add_argument(
        '--export-compdb',
        action='store_true',
        help='Materialize the expanded, PCH-stripped compile_commands.json and print its path.',
    )
    parser.add_argument('files', nargs='*', help='Optional specific .cpp files to check.')
    args = parser.parse_args()

    build_dir = resolve_build_dir(args.build_dir, 'PIKE_CLANG_TIDY_BUILD_DIR')
    if build_dir is None or not (build_dir / 'compile_commands.json').is_file():
        print(
            'FAIL: compile_commands.json not found — configure a Clang build first (e.g. `cmake --preset dev`)',
            file=sys.stderr,
        )
        return 1

    compdb_dir = _prepare_tidy_compdb(build_dir)
    if args.export_compdb:
        print(compdb_dir / 'compile_commands.json')
        return 0

    clang_tidy = resolve_clang_tidy()
    if clang_tidy is None:
        print(
            'FAIL: clang-tidy not found (set PIKE_CLANG_TIDY or install clang-tidy)',
            file=sys.stderr,
        )
        return 1

    files = collect_files(args.files, args.changed, args.base, compdb_dir)
    if not files:
        print('PASS: clang-tidy (0 files)')
        return 0

    use_cache = (
        not args.no_cache and os.environ.get('PIKE_TIDY_NO_CACHE', '0') != '1'
    )

    cache_dir = build_dir / '.clang-tidy-cache'
    to_run = []
    cache_keys = {}
    cached_hits = 0

    if use_cache:
        tidy_version = _read_clang_tidy_version(clang_tidy)
        file_hash_memo = {}
        tidy_cfg_path = ROOT / '.clang-tidy'
        tidy_cfg_hash = _file_sha256(tidy_cfg_path, file_hash_memo)
        cc_map = _load_compile_commands(compdb_dir)
        forward_graph, _ = _build_include_graphs()
        for path in files:
            resolved = path.resolve()
            key = compute_tu_cache_key(
                resolved,
                tidy_version=tidy_version,
                tidy_config_hash=tidy_cfg_hash,
                compile_entry=cc_map.get(resolved, ('', '')),
                forward_graph=forward_graph,
                file_hash_memo=file_hash_memo,
            )
            stamp = _cache_stamp_path(cache_dir, resolved)
            if stamp.is_file():
                try:
                    if stamp.read_text(encoding='utf-8').strip() == key:
                        cached_hits += 1
                        continue
                except OSError:
                    pass
            cache_keys[resolved] = (stamp, key)
            to_run.append(resolved)
    else:
        to_run = [p.resolve() for p in files]

    show_progress = (
        args.progress
        or os.environ.get('PIKE_PROGRESS', '0') == '1'
        or len(to_run) > _AUTO_PROGRESS_THRESHOLD
    )

    if show_progress:
        print(
            f'[tidy] {len(files)} files ({cached_hits} cached, {len(to_run)} to check)',
            file=sys.stderr,
            flush=True,
        )

    if use_cache and to_run:
        try:
            cache_dir.mkdir(parents=True, exist_ok=True)
        except OSError:
            use_cache = False

    def run_one(path):
        cmd = [clang_tidy, '-p', str(compdb_dir), '--quiet', str(path)]
        res = subprocess.run(cmd, capture_output=True, text=True)
        return path, res.returncode, res.stdout, res.stderr

    failed = 0
    completed = 0
    last_report = time.monotonic()
    for path, rc, stdout, stderr in parallel_results(run_one, to_run, args.jobs, ordered=False):
        completed += 1
        if rc != 0:
            failed += 1
            if use_cache and path in cache_keys:
                stamp, _ = cache_keys[path]
                try:
                    stamp.unlink(missing_ok=True)
                except OSError:
                    pass
            if stdout:
                print(stdout, end='', file=sys.stderr)
            if stderr:
                print(stderr, end='', file=sys.stderr)
        elif use_cache and path in cache_keys:
            stamp, key = cache_keys[path]
            try:
                tmp_stamp = stamp.with_suffix('.tmp')
                tmp_stamp.write_text(key + '\n', encoding='utf-8')
                tmp_stamp.replace(stamp)
            except OSError:
                pass
        if show_progress:
            now = time.monotonic()
            if completed == len(to_run) or now - last_report >= 15.0:
                print(
                    f'[tidy] progress {completed}/{len(to_run)} checked (failed={failed})',
                    file=sys.stderr,
                    flush=True,
                )
                last_report = now

    if failed:
        print(f'FAIL: clang-tidy ({failed}/{len(files)} files failed)', file=sys.stderr)
        return 1

    if cached_hits > 0:
        print(
            f'PASS: clang-tidy ({len(files)} files: {cached_hits} cached, {len(to_run)} checked)'
        )
    else:
        print(f'PASS: clang-tidy ({len(files)} files)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
