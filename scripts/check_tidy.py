#!/usr/bin/env python3
"""Run clang-tidy in parallel across Pike's C++ implementation files."""
import argparse
import collections
import concurrent.futures
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
_INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.MULTILINE)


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
    for candidate in (ROOT / 'build' / 'clang', ROOT / 'build' / 'dev'):
        if (candidate / 'compile_commands.json').is_file():
            return candidate
    return None


def _load_src_tus_from_compile_commands(build_dir):
    tus = []
    if build_dir is not None:
        cc_path = build_dir / 'compile_commands.json'
        if cc_path.is_file():
            try:
                entries = json.loads(cc_path.read_text(encoding='utf-8'))
                seen = set()
                src_root = (ROOT / 'src').resolve()
                for entry in entries:
                    raw = entry.get('file', '')
                    if not raw:
                        continue
                    p = pathlib.Path(raw)
                    if not p.is_absolute():
                        base = pathlib.Path(entry.get('directory', str(ROOT)))
                        p = (base / p).resolve()
                    else:
                        p = p.resolve()
                    if p.suffix == '.cpp' and p.is_relative_to(src_root) and p.is_file():
                        if p not in seen:
                            seen.add(p)
                            tus.append(p)
            except (OSError, json.JSONDecodeError):
                pass
    if not tus:
        tus = [p.resolve() for p in sorted((ROOT / 'src').rglob('*.cpp'))]
    return sorted(tus)


def _resolve_include_path(including_file, inc_token):
    if inc_token.startswith('pike/'):
        cand = (ROOT / 'include' / inc_token).resolve()
        if cand.is_file():
            return cand
    if inc_token.endswith('.hpp'):
        cand = (including_file.parent / inc_token).resolve()
        if cand.is_file():
            return cand
    return None


def _map_headers_to_tus(changed_headers, direct_cpp_files, build_dir):
    if not changed_headers:
        return set()
    tus = _load_src_tus_from_compile_commands(build_dir)
    if not tus:
        return set()
    tu_set = set(tus)

    # Build reverse include graph (resolved_header -> files that #include it)
    # across include/ and src/ so both direct and transitive header-only edits
    # resolve to a real translation unit in compile_commands.json.
    reverse_includes = collections.defaultdict(list)
    scan_files = sorted(
        p.resolve()
        for sub in ('include', 'src')
        for p in (ROOT / sub).rglob('*')
        if p.suffix in ('.hpp', '.cpp') and p.is_file()
    )
    for fpath in scan_files:
        try:
            text = fpath.read_text(encoding='utf-8')
        except (OSError, UnicodeError):
            continue
        for m in _INCLUDE_RE.finditer(text):
            target = _resolve_include_path(fpath, m.group(1))
            if target is not None:
                reverse_includes[target].append(fpath)

    selected = set()
    covered_pool = set(direct_cpp_files) | selected

    for hdr in sorted(changed_headers):
        # 1. Prefer same-stem .cpp if present in compile_commands.json.
        stem_candidates = []
        if hdr.is_relative_to((ROOT / 'include' / 'pike').resolve()):
            rel_sub = hdr.relative_to((ROOT / 'include' / 'pike').resolve())
            parts = rel_sub.parts
            if parts and parts[0] in ('cli', 'tui'):
                stem_candidates.append(
                    (ROOT / 'src' / 'frontend' / rel_sub.with_suffix('.cpp')).resolve()
                )
            stem_candidates.append(
                (ROOT / 'src' / rel_sub.with_suffix('.cpp')).resolve()
            )
        elif hdr.is_relative_to((ROOT / 'src').resolve()):
            stem_candidates.append(hdr.with_suffix('.cpp').resolve())

        matched = None
        for cand in stem_candidates:
            if cand in tu_set:
                matched = cand
                break

        # 2. Otherwise BFS reverse include edges to find an including TU.
        if matched is None:
            visited = {hdr}
            queue = collections.deque([hdr])
            found_tus = []
            while queue:
                cur = queue.popleft()
                for includer in reverse_includes.get(cur, ()):
                    if includer in tu_set:
                        found_tus.append(includer)
                    elif includer not in visited:
                        visited.add(includer)
                        queue.append(includer)
                if found_tus:
                    break
            if found_tus:
                already = [t for t in found_tus if t in covered_pool]
                matched = sorted(already)[0] if already else sorted(found_tus)[0]

        if matched is not None:
            selected.add(matched)
            covered_pool.add(matched)

    return selected


def collect_changed_files(base_ref, build_dir=None):
    cpp_files = set()
    changed_headers = set()

    def _record_rel(rel):
        rel = rel.strip()
        if not rel:
            return
        p = ROOT / rel
        if not p.is_file():
            return
        resolved = p.resolve()
        if p.suffix == '.cpp' and rel.startswith('src/'):
            cpp_files.add(resolved)
        elif p.suffix == '.hpp' and (rel.startswith('include/') or rel.startswith('src/')):
            changed_headers.add(resolved)

    diff_cmd = ['git', '-C', str(ROOT), 'diff', '--name-only', '--diff-filter=ACMR']
    if base_ref:
        diff_cmd.append(base_ref)
    res = subprocess.run(diff_cmd, capture_output=True, text=True)
    if res.returncode == 0:
        for line in res.stdout.splitlines():
            _record_rel(line)

    # Include staged and untracked src/ and include/ files too.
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
            _record_rel(rel)

    if changed_headers:
        cpp_files.update(_map_headers_to_tus(changed_headers, cpp_files, build_dir))

    return sorted(cpp_files)


def collect_files(explicit_files, changed, base_ref, build_dir=None):
    if explicit_files:
        return [pathlib.Path(f) for f in explicit_files]
    if changed:
        return collect_changed_files(base_ref, build_dir)
    return sorted((ROOT / 'src').rglob('*.cpp'))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        '-p',
        '--build-dir',
        help='Build directory containing compile_commands.json (default: build/clang or build/dev).',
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
            'FAIL: compile_commands.json not found — configure a Clang build first (e.g. build/clang)',
            file=sys.stderr,
        )
        return 1

    files = collect_files(args.files, args.changed, args.base, build_dir)
    if not files:
        print('PASS: clang-tidy (0 files)')
        return 0

    def run_one(path):
        cmd = [clang_tidy, '-p', str(build_dir), '--quiet', str(path)]
        res = subprocess.run(cmd, capture_output=True, text=True)
        return path, res.returncode, res.stdout, res.stderr

    failed = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as ex:
        for path, rc, stdout, stderr in ex.map(run_one, files):
            if rc != 0:
                failed += 1
                if stdout:
                    print(stdout, end='', file=sys.stderr)
                if stderr:
                    print(stderr, end='', file=sys.stderr)

    if failed:
        print(f'FAIL: clang-tidy ({failed}/{len(files)} files failed)', file=sys.stderr)
        return 1

    print(f'PASS: clang-tidy ({len(files)} files)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
