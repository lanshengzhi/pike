#!/usr/bin/env python3
"""Check or apply clang-format across Pike's C++ source files."""
import argparse
import os
import pathlib
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
SCAN_DIRS = ('include', 'src', 'tests')
EXCLUDED_DIR_NAMES = frozenset({'fixtures'})


def resolve_clang_format():
    env_bin = os.environ.get('PIKE_CLANG_FORMAT', '').strip()
    if env_bin:
        return env_bin
    for candidate in ('clang-format-19', 'clang-format'):
        path = shutil.which(candidate)
        if path:
            return path
    return None


def _is_eligible_path(path):
    if not path.is_file() or path.suffix not in ('.cpp', '.hpp'):
        return False
    try:
        rel = path.resolve().relative_to(ROOT.resolve())
    except ValueError:
        return False
    if not rel.parts or rel.parts[0] not in SCAN_DIRS:
        return False
    if any(part in EXCLUDED_DIR_NAMES for part in rel.parts):
        return False
    return True


def collect_files():
    files = []
    for directory in SCAN_DIRS:
        base = ROOT / directory
        if not base.is_dir():
            continue
        for path in sorted(base.rglob('*')):
            if path.suffix not in ('.cpp', '.hpp'):
                continue
            if any(part in EXCLUDED_DIR_NAMES for part in path.relative_to(ROOT).parts):
                continue
            files.append(path)
    return files


def collect_changed_files(base_ref):
    git_check = subprocess.run(
        ['git', '-C', str(ROOT), 'rev-parse', '--is-inside-work-tree'],
        capture_output=True,
        text=True,
    )
    if git_check.returncode != 0:
        return collect_files()

    files = set()

    def _record(rel):
        rel = rel.strip()
        if not rel:
            return
        p = ROOT / rel
        if _is_eligible_path(p):
            files.add(p.resolve())

    diff_cmd = ['git', '-C', str(ROOT), 'diff', '--name-only', '--diff-filter=ACMR']
    if base_ref:
        diff_cmd.append(base_ref)
    res = subprocess.run(diff_cmd, capture_output=True, text=True)
    if res.returncode == 0:
        for line in res.stdout.splitlines():
            _record(line)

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
            _record(rel)

    return sorted(files)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        '--fix',
        action='store_true',
        help='Format files in-place instead of checking.',
    )
    parser.add_argument(
        '--changed',
        action='store_true',
        help='Only process git-modified/untracked C++ files (use --base to diff against a ref).',
    )
    parser.add_argument(
        '--base',
        default='HEAD',
        help='Git ref for --changed diff (default: HEAD).',
    )
    args = parser.parse_args()

    clang_format = resolve_clang_format()
    if clang_format is None:
        print(
            'FAIL: clang-format not found (set PIKE_CLANG_FORMAT or install clang-format)',
            file=sys.stderr,
        )
        return 1

    files = collect_changed_files(args.base) if args.changed else collect_files()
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

    res = subprocess.run(
        [clang_format, '--style=file', '--dry-run', '--Werror', *str_files],
        capture_output=True,
        text=True,
    )
    if res.returncode != 0:
        if res.stderr:
            print(res.stderr, end='', file=sys.stderr)
        print(
            'FAIL: formatting check failed — run `python3 scripts/check_format.py --fix`',
            file=sys.stderr,
        )
        return 1

    print(f'PASS: clang-format ({len(files)} files)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
