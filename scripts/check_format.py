#!/usr/bin/env python3
"""Check or apply clang-format across Pike's C++ source files."""
import argparse
import os
import subprocess
import sys

from _common import ROOT, changed_paths, collect_files as _collect_repo_files, git, parallel_results, resolve_tool

SCAN_DIRS = ('include', 'src', 'tests')
EXCLUDED_DIR_NAMES = frozenset({'fixtures'})


def _is_eligible(path):
    if not path.is_file() or path.suffix not in ('.cpp', '.hpp'):
        return False
    resolved, repo_root = path.resolve(), ROOT.resolve()
    if not resolved.is_relative_to(repo_root):
        return False
    parts = resolved.relative_to(repo_root).parts
    return bool(parts) and parts[0] in SCAN_DIRS and not (EXCLUDED_DIR_NAMES & set(parts))


def collect_files(changed, base_ref):
    if changed and git(ROOT, 'rev-parse', '--is-inside-work-tree').returncode == 0:
        return sorted({p.resolve() for rel in changed_paths(ROOT, base_ref) if _is_eligible(p := ROOT / rel)})
    return _collect_repo_files(ROOT, SCAN_DIRS, exclude_dirs=EXCLUDED_DIR_NAMES)


def _chunk_files(files, jobs):
    workers = max(1, min(jobs, (len(files) + 7) // 8))
    if workers == 1:
        return [[str(p) for p in files]]
    # Balance chunks by file size (LPT greedy) so large files don't cluster in one worker.
    sized = sorted(((p.stat().st_size, str(p)) for p in files), key=lambda x: (-x[0], x[1]))
    buckets = [[] for _ in range(workers)]
    loads = [0] * workers
    for size, path_str in sized:
        idx = min(range(workers), key=loads.__getitem__)
        buckets[idx].append(path_str)
        loads[idx] += size
    return [b for b in buckets if b]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--fix', action='store_true', help='Format files in-place instead of checking.')
    parser.add_argument('--changed', action='store_true', help='Only process git-modified/untracked C++ files.')
    parser.add_argument('--base', default='HEAD', help='Git ref for --changed diff (default: HEAD).')
    parser.add_argument('-j', '--jobs', type=int, default=os.cpu_count() or 4, help='Parallel clang-format workers.')
    args = parser.parse_args()

    clang_format = resolve_tool('PIKE_CLANG_FORMAT', 'clang-format-23', 'clang-format', pinned='clang-format')
    if clang_format is None:
        print('FAIL: clang-format not found (run scripts/install-lint-tools.sh, or set PIKE_CLANG_FORMAT)', file=sys.stderr)
        return 1

    files = collect_files(args.changed, args.base)
    if not files:
        print('PASS: clang-format (0 files)')
        return 0

    chunks = _chunk_files(files, args.jobs)
    if args.fix:
        def run_fix(batch):
            return subprocess.run([clang_format, '-i', '--style=file', *batch], capture_output=True, text=True)

        for res in parallel_results(run_fix, chunks, len(chunks)):
            if res.returncode != 0:
                if res.stderr:
                    print(res.stderr, end='', file=sys.stderr)
                return res.returncode
        print(f'FIXED: formatted {len(files)} files with {clang_format}')
        return 0

    def run_check(batch):
        return subprocess.run([clang_format, '--style=file', '--dry-run', '--Werror', *batch],
                              capture_output=True, text=True)

    failed = False
    for res in parallel_results(run_check, chunks, len(chunks)):
        if res.returncode != 0:
            failed = True
            if res.stderr:
                print(res.stderr, end='', file=sys.stderr)
    if failed:
        print('FAIL: formatting check failed — run `python3 scripts/check_format.py --fix`', file=sys.stderr)
        return 1
    print(f'PASS: clang-format ({len(files)} files)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
