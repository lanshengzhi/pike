#!/usr/bin/env python3
"""Run clang-tidy in parallel across Pike's C++ implementation files."""
import argparse
import concurrent.futures
import os
import pathlib
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent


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


def collect_files(explicit_files):
    if explicit_files:
        return [pathlib.Path(f) for f in explicit_files]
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

    files = collect_files(args.files)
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
