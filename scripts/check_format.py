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
EXCLUDED_DIR_NAMES = frozenset({'variant_visitors', 'fixtures'})


def resolve_clang_format():
    env_bin = os.environ.get('PIKE_CLANG_FORMAT', '').strip()
    if env_bin:
        return env_bin
    for candidate in ('clang-format', 'clang-format-19'):
        path = shutil.which(candidate)
        if path:
            return path
    return None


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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        '--fix',
        action='store_true',
        help='Format files in-place instead of checking.',
    )
    args = parser.parse_args()

    clang_format = resolve_clang_format()
    if clang_format is None:
        print(
            'FAIL: clang-format not found (set PIKE_CLANG_FORMAT or install clang-format)',
            file=sys.stderr,
        )
        return 1

    files = collect_files()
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
