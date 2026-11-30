"""Shared repository and worker utilities for the check scripts."""
from concurrent.futures import ThreadPoolExecutor, as_completed
import os
import pathlib
import subprocess

ROOT = pathlib.Path(__file__).resolve().parent.parent


def resolve_build_dir(explicit, env_var):
    override = explicit or os.environ.get(env_var, '').strip()
    if override:
        return pathlib.Path(override)
    return next((path for path in (ROOT / 'build/dev', ROOT / 'build/clang')
                 if (path / 'compile_commands.json').is_file()), None)


def git(root, *args):
    return subprocess.run(['git', '-C', str(root), *args], capture_output=True)


def changed_paths(root, base_ref):
    base = [base_ref] if base_ref else []
    diff = git(root, 'diff', '-z', '--name-only', '--diff-filter=ACMR', *base)
    paths = set(os.fsdecode(diff.stdout).split('\0')) if diff.returncode == 0 else set()

    status = git(root, 'status', '--porcelain', '-z', '--untracked-files=all')
    if status.returncode == 0:
        entries = iter(os.fsdecode(status.stdout).split('\0'))
        for entry in entries:
            if len(entry) < 4:
                continue
            paths.add(entry[3:])
            # The destination is first in porcelain -z; skip the original path.
            if any(code in entry[:2] for code in 'RC'):
                next(entries, None)
    return sorted(paths - {''})


def parallel_results(worker, inputs, jobs, *, ordered=True):
    with ThreadPoolExecutor(max_workers=max(1, jobs)) as executor:
        if ordered:
            yield from executor.map(worker, inputs)
        else:
            for future in as_completed(executor.submit(worker, item) for item in inputs):
                yield future.result()
