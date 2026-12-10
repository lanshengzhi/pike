#!/usr/bin/env python3
"""Check or apply clang-format across Pike's C++ source files."""
import argparse
import subprocess
import sys

from _common import ROOT, changed_paths, collect_files as _collect_repo_files, git, resolve_tool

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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--fix', action='store_true', help='Format files in-place instead of checking.')
    parser.add_argument('--changed', action='store_true', help='Only process git-modified/untracked C++ files.')
    parser.add_argument('--base', default='HEAD', help='Git ref for --changed diff (default: HEAD).')
    args = parser.parse_args()

    clang_format = resolve_tool('PIKE_CLANG_FORMAT', 'clang-format-23', 'clang-format')
    if clang_format is None:
        print('FAIL: clang-format not found (set PIKE_CLANG_FORMAT or install clang-format)', file=sys.stderr)
        return 1

    files = collect_files(args.changed, args.base)
    if not files:
        print('PASS: clang-format (0 files)')
        return 0

    str_files = [str(p) for p in files]
    if args.fix:
        res = subprocess.run([clang_format, '-i', '--style=file', *str_files])
        if res.returncode != 0:
            return res.returncode
        print(f'FIXED: formatted {len(files)} files with {clang_format}')
        return 0

    res = subprocess.run([clang_format, '--style=file', '--dry-run', '--Werror', *str_files],
                         capture_output=True, text=True)
    if res.returncode != 0:
        if res.stderr:
            print(res.stderr, end='', file=sys.stderr)
        print('FAIL: formatting check failed — run `python3 scripts/check_format.py --fix`', file=sys.stderr)
        return 1
    print(f'PASS: clang-format ({len(files)} files)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
