#!/usr/bin/env python3
"""Report changes to the files that decide whether a change is acceptable.

Default: compare the working tree with the merge-base with main and print a
NOTE; findings do not fail. --ci: read the PR's changed files (GitHub API
objects) from stdin and fail on findings unless --approved.
"""
import argparse
import json
import os
import subprocess
import sys
from fnmatch import fnmatchcase
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LABEL = 'acceptance-change-approved'

# The only copy of the protected list. `*` also matches `/`. Entries without it
# must exist, so a rename cannot silently drop a file out of protection.
PROTECTED = (
    # Expectations: goldens, end-to-end cases, and the harnesses they run on.
    'tests/fixtures/host_protocol/*',
    'tests/*E2ETest.cpp',
    'tests/cli/DaemonCommandTest.cpp',
    'tests/cli/HostProtocolGoldenTest.cpp',
    'tests/cli/HostClient.hpp',
    'tests/cli/PikeE2ERunner.hpp',
    'tests/support/PtyHarness.hpp',
    'tests/test_main.cpp',
    # Verification scripts, their self-tests, lint config, and CI.
    'scripts/check*.sh',
    'scripts/check*.py',
    'scripts/test_check*.py',
    'scripts/test_architecture_rules.py',
    'scripts/audit_worker_syscalls.py',
    'scripts/test_audit_worker_syscalls.py',
    'scripts/_common.py',
    'scripts/update_host_golden.sh',
    'scripts/install-lint-tools.sh',
    'scripts/lint-requirements.txt',
    'cmake/ArchitectureBoundary.cmake',
    '.clang-format',
    '.clang-tidy',
    '.github/workflows/*',
    # The agent stop hook, its self-test, and each agent's wiring of it.
    'scripts/agent_stop_hook.py',
    'scripts/test_agent_stop_hook.py',
    '.claude/settings.json',
    '.codex/hooks.json',
    '.pike/hooks.json',
)

# The pull request files API stops listing here.
API_FILE_LIMIT = 3000


def is_protected(path):
    return any(fnmatchcase(path, pattern) for pattern in PROTECTED)


def missing_paths(root):
    return [p for p in PROTECTED if '*' not in p and not (root / p).is_file()]


def find(changes):
    """changes: (status, path, previous path or None), in GitHub API statuses."""
    findings = []
    for status, path, previous in changes:
        if status in ('added', 'copied', 'unchanged'):
            continue
        old = previous if status == 'renamed' else path
        if is_protected(old):
            findings.append((status, old, path if old != path else None))
    return findings


def git(*args):
    return subprocess.run(['git', '-C', str(ROOT), *args], check=True, capture_output=True, text=True).stdout


def default_base():
    """Same order as resolve_changed_base in check.sh, which passes --base itself."""
    if os.environ.get('PIKE_CHANGED_BASE'):
        return os.environ['PIKE_CHANGED_BASE']
    if not os.environ.get('CI'):
        for ref in ('origin/main', 'main'):
            try:
                return git('merge-base', 'HEAD', ref).strip()
            except subprocess.CalledProcessError:
                pass
    return 'HEAD'


def local_changes(base):
    # Untracked files are additions, which are never findings.
    fields = iter(git('diff', '--name-status', '-M', '-z', base, '--').split('\0'))
    names = {'A': 'added', 'D': 'removed', 'R': 'renamed'}
    for code in filter(None, fields):
        path, previous = next(fields), None
        if code[0] == 'R':
            previous, path = path, next(fields)
        yield names.get(code[0], 'modified'), path, previous


def api_changes(text):
    """Parse a stream of file objects, or arrays of them (one per API page)."""
    decoder, files, text = json.JSONDecoder(), [], text.strip()
    while text:
        value, end = decoder.raw_decode(text)
        files += value if isinstance(value, list) else [value]
        text = text[end:].lstrip()
    if len(files) >= API_FILE_LIMIT:
        raise ValueError(f'{len(files)} changed files: the API list may be truncated')
    return [(f['status'], f['filename'], f.get('previous_filename')) for f in files]


def describe(finding):
    status, path, new_path = finding
    # A newline in a PR-chosen name must not start a log line of its own.
    shown = [p if p.isprintable() else repr(p) for p in (path, new_path) if p]
    return f'  {status}: {" -> ".join(shown)}'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--ci', action='store_true', help='Read changed files from stdin and enforce approval.')
    parser.add_argument('--approved', action='store_true', help='A maintainer approved these changes (--ci).')
    parser.add_argument('--base', help='Git ref to compare with (default: merge-base with main).')
    args = parser.parse_args()

    missing = missing_paths(ROOT)
    if missing:
        print('FAIL: protected paths no longer exist; update PROTECTED in scripts/check_acceptance_changes.py:\n'
              + '\n'.join(f'  {p}' for p in missing), file=sys.stderr)
        return 1

    try:
        changes = api_changes(sys.stdin.read()) if args.ci else local_changes(args.base or default_base())
        findings = find(changes)
    except (ValueError, KeyError, TypeError, subprocess.CalledProcessError) as error:
        print(f'FAIL: cannot list changed files: {error}', file=sys.stderr)
        return 1

    listing = '\n'.join(map(describe, findings))
    if not args.ci:
        if findings:
            print('NOTE: protected acceptance files changed; justify each one in the PR '
                  f'(a maintainer must approve):\n{listing}')
        return 0
    if not findings:
        print('PASS: no protected acceptance files changed')
    elif args.approved:
        print(f'PASS: approved acceptance changes:\n{listing}')
    else:
        print(f'FAIL: protected acceptance files changed:\n{listing}\n'
              f'A maintainer approves the current head by adding the label "{LABEL}" '
              '(if it is already on the PR, remove and re-add it).', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
