#!/usr/bin/env python3
"""Run clang-tidy in parallel across Pike's C++ implementation files."""
import argparse
import collections
import concurrent.futures
import hashlib
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
_INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.MULTILINE)
_CACHE_SCHEMA_VERSION = 'v1'


def resolve_clang_tidy():
    env_bin = os.environ.get('PIKE_CLANG_TIDY', '').strip()
    if env_bin:
        return env_bin
    for candidate in ('clang-tidy-19', 'clang-tidy'):
        path = shutil.which(candidate)
        if path:
            return path
    return None


def resolve_build_dir(explicit):
    if explicit:
        return pathlib.Path(explicit)
    env_dir = os.environ.get('PIKE_CLANG_TIDY_BUILD_DIR', '').strip()
    if env_dir:
        return pathlib.Path(env_dir)
    for candidate in (ROOT / 'build' / 'dev', ROOT / 'build' / 'clang'):
        if (candidate / 'compile_commands.json').is_file():
            return candidate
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

    selected = set()

    for hdr in sorted(changed_headers):
        hdr = pathlib.Path(hdr).resolve()
        is_src_header = hdr.is_relative_to(src_root)

        # 1. For public headers under include/pike/ that have a same-stem .cpp,
        # prefer checking the owning TU directly to keep --changed fast on
        # widely-included headers with out-of-line implementations.
        same_stem_tu = None
        if hdr.is_relative_to(include_pike_root):
            rel_sub = hdr.relative_to(include_pike_root)
            cand = (src_root / rel_sub.with_suffix('.cpp')).resolve()
            if cand in tu_set:
                same_stem_tu = cand

        if same_stem_tu is not None and not is_src_header:
            selected.add(same_stem_tu)
            continue

        # 2. For internal shared headers under src/ (e.g. ConfigUtil.hpp,
        # PromptRunHost.hpp) and header-only public headers (e.g.
        # LifetimeGuard.hpp), traverse all reverse include edges so EVERY
        # dependent TU is validated rather than sampling only one.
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
                    queue.append(includer)
        selected.update(found_tus)

    return selected


def collect_changed_files(base_ref, build_dir=None, root=None):
    base_root = (root or ROOT).resolve()
    cpp_files = set()
    changed_headers = set()

    def _record_rel(rel):
        rel = rel.strip()
        if not rel:
            return
        p = base_root / rel
        if not p.is_file():
            return
        resolved = p.resolve()
        if p.suffix == '.cpp' and rel.startswith('src/'):
            cpp_files.add(resolved)
        elif p.suffix == '.hpp' and (rel.startswith('include/') or rel.startswith('src/')):
            changed_headers.add(resolved)

    diff_cmd = ['git', '-C', str(base_root), 'diff', '--name-only', '--diff-filter=ACMR']
    if base_ref:
        diff_cmd.append(base_ref)
    res = subprocess.run(diff_cmd, capture_output=True, text=True)
    if res.returncode == 0:
        for line in res.stdout.splitlines():
            _record_rel(line)

    # Include staged and untracked src/ and include/ files too.
    status = subprocess.run(
        ['git', '-C', str(base_root), 'status', '--porcelain'],
        capture_output=True,
        text=True,
    )
    if status.returncode == 0:
        for line in status.stdout.splitlines():
            if len(line) < 4:
                continue
            rel = line[3:].split(' -> ')[-1].strip()
            _record_rel(rel)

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
    parser.add_argument('files', nargs='*', help='Optional specific .cpp files to check.')
    args = parser.parse_args()

    clang_tidy = resolve_clang_tidy()
    if clang_tidy is None:
        print(
            'FAIL: clang-tidy not found (set PIKE_CLANG_TIDY or install clang-tidy)',
            file=sys.stderr,
        )
        return 1

    build_dir = resolve_build_dir(args.build_dir)
    if build_dir is None or not (build_dir / 'compile_commands.json').is_file():
        print(
            'FAIL: compile_commands.json not found — configure a Clang build first (e.g. `cmake --preset dev`)',
            file=sys.stderr,
        )
        return 1

    files = collect_files(args.files, args.changed, args.base, build_dir)
    if not files:
        print('PASS: clang-tidy (0 files)')
        return 0

    use_cache = (
        not args.no_cache and os.environ.get('PIKE_TIDY_NO_CACHE', '0') != '1'
    )
    show_progress = (
        args.progress or os.environ.get('PIKE_PROGRESS', '0') == '1'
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
        cc_map = _load_compile_commands(build_dir)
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
        cmd = [clang_tidy, '-p', str(build_dir), '--quiet', str(path)]
        res = subprocess.run(cmd, capture_output=True, text=True)
        return path, res.returncode, res.stdout, res.stderr

    failed = 0
    completed = 0
    last_report = time.monotonic()
    if to_run:
        with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as ex:
            future_map = {ex.submit(run_one, p): p for p in to_run}
            for fut in concurrent.futures.as_completed(future_map):
                path, rc, stdout, stderr = fut.result()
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
