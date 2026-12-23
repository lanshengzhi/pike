#!/usr/bin/env python3
"""Stop hook for coding agents: run the core journeys before a turn ends.

One script for Claude Code (.claude/settings.json), Codex (.codex/hooks.json)
and Pike (.pike/hooks.json); the hook's JSON arrives on stdin. It blocks the
stop only for a journey failure, and never twice in a row. When it cannot
verify, it allows the stop and says verification did NOT run.

Opt out with PIKE_STOP_HOOK=0.
"""
import fcntl
import hashlib
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
# Below the 600 s the three wirings give the hook.
TIME_LIMIT_S = 540
# Under the model-visible limits of the three agents.
OUTPUT_LIMIT_LINES, OUTPUT_LIMIT_CHARS = 60, 4000
# Changes here cannot alter what the build or the tests do.
IGNORED_DIRS = ('docs/', '.github/', '.agents/', '.agent/', '.gemini/', '.claude/', '.codex/', '.pike/')
IGNORED_FILES = ('.gitignore', '.git-blame-ignore-revs', 'LICENSE')
# Markdown under these may be a fixture or compiled in.
CODE_DIRS = ('src/', 'include/', 'tests/', 'cmake/', 'scripts/')
# Pike sets these for its hooks; inherited, they would disable hooks inside the
# pike processes under test.
PIKE_HOOK_ENV = ('PIKE_EVENT', 'PIKE_SESSION_ID', 'PIKE_TURN_ID', 'PIKE_CWD', 'PIKE_HOOK_SOURCE',
                 'PIKE_HOOK_DEPTH', 'PIKE_TOOL_NAME')


def git(*args):
    env = dict(os.environ, GIT_OPTIONAL_LOCKS='0')
    return subprocess.run(['git', '-C', str(ROOT), *args], check=True, capture_output=True, env=env).stdout


def affects_build(path):
    if path.startswith(IGNORED_DIRS) or path in IGNORED_FILES:
        return False
    return not path.endswith('.md') or path.startswith(CODE_DIRS)


def change_base():
    """The merge-base with main, so committing before the turn ends does not skip the check."""
    for ref in ('origin/main', 'main'):
        try:
            return git('merge-base', 'HEAD', ref).decode().strip()
        except subprocess.CalledProcessError:
            pass
    return 'HEAD'


def fingerprint():
    """Hash of HEAD plus the content of every relevant change since main; None if there is none."""
    changed = (git('diff', '--name-only', '--no-renames', '-z', change_base(), '--')
               + git('ls-files', '--others', '--exclude-standard', '-z'))
    paths = sorted(p for p in map(os.fsdecode, filter(None, changed.split(b'\0'))) if affects_build(p))
    if not paths:
        return None
    digest = hashlib.sha256(git('rev-parse', 'HEAD'))
    for name in paths:
        path = ROOT / name
        if path.is_symlink():
            kind, data = 'link', os.fsencode(os.readlink(path))
        elif path.is_file():
            kind, data = f'file {path.stat().st_mode & 0o111}', path.read_bytes()
        else:
            kind, data = 'absent', b''
        digest.update(os.fsencode(f'\0{name}\0{kind}\0') + hashlib.sha256(data).digest())
    return digest.hexdigest()


class NotVerified(Exception):
    """An infrastructure problem: nothing is known about the change."""


def run_journeys(lock_fd, build_dir):
    env = {k: v for k, v in os.environ.items() if k not in PIKE_HOOK_ENV}
    # Verify the build directory that was checked for, not a cold sanitizer one.
    env.update(PIKE_BUILD_DIR=str(build_dir), PIKE_SANITIZE='0')
    limit = float(os.environ.get('PIKE_STOP_HOOK_TIMEOUT') or TIME_LIMIT_S)
    with tempfile.TemporaryFile() as log:
        # The children keep the lock, so it stays held if this process is killed.
        child = subprocess.Popen([str(ROOT / 'scripts' / 'check_journeys.sh')], stdin=subprocess.DEVNULL,
                                 stdout=log, stderr=subprocess.STDOUT, env=env, pass_fds=(lock_fd,),
                                 start_new_session=True)

        def kill_group():
            try:
                os.killpg(child.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass

        def cancelled(signum, _frame):
            kill_group()
            sys.exit(128 + signum)

        for signum in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
            signal.signal(signum, cancelled)
        try:
            code = child.wait(timeout=limit)
        except subprocess.TimeoutExpired:
            kill_group()
            child.wait()
            raise NotVerified(f'the core journeys exceeded {limit:g} s') from None
        log.seek(0)
        output = log.read().decode(errors='replace')
    # Not found, not executable, or killed from outside (137: out of memory).
    if code < 0 or code in (126, 127, 137):
        raise NotVerified(f'check_journeys.sh could not run (exit {code}):\n{tail(output)}')
    return code, output


def tail(output):
    return '\n'.join(output.rstrip().splitlines()[-OUTPUT_LIMIT_LINES:])[-OUTPUT_LIMIT_CHARS:]


def verify():
    """None when there is nothing to report, else the failure text."""
    current = fingerprint()
    if current is None:
        return None
    passed = ROOT / 'build' / 'agent_stop_hook.passed'
    if passed.is_file() and passed.read_text() == current:
        return None
    build_dir = Path(os.environ.get('PIKE_BUILD_DIR') or ROOT / 'build' / 'dev').resolve()
    if not ((build_dir / 'build.ninja').is_file() and (build_dir / 'pike_tests').is_file()):
        raise NotVerified(f'no existing build in {build_dir}, and a cold build is too slow for a hook')
    missing = [tool for tool in ('bash', 'cmake', 'ninja', 'python3') if not shutil.which(tool)]
    if missing:
        raise NotVerified(f'missing tools: {", ".join(missing)}')
    passed.parent.mkdir(exist_ok=True)
    with open(passed.with_name('agent_stop_hook.lock'), 'w') as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise NotVerified(f'another run holds {lock.name}') from None
        code, output = run_journeys(lock.fileno(), build_dir)
        if code != 0:
            return tail(output)
        # An edit made during the run has not been verified.
        if fingerprint() == current:
            passed.write_text(current)
    return None


def main():
    if os.environ.get('PIKE_STOP_HOOK') == '0':
        return 0
    # Pike names its fields in snake_case and rejects unknown ones.
    pike = False
    try:
        event = json.load(sys.stdin)
        pike = 'hook_event_name' not in event and event.get('event') == 'stop'
        if event.get('stop_hook_active'):
            return 0
        failure = verify()
    except Exception as error:  # Never trap the agent on a broken hook.
        message = (f'Stop hook: verification did NOT run: {error}\n'
                   'Run ./scripts/check.sh before treating this work as complete.')
        print(json.dumps({'system_message' if pike else 'systemMessage': message}))
        return 0
    if failure is not None:
        # JSON rather than exit 2: Claude Code ignores an exit 2 whose stderr
        # mentions "No such file", which compiler output often does.
        reason = ('Stop hook: the core journeys FAILED. Fix this, then run the rerun command below; '
                  'the hook does not check again this turn. Passing journeys is not completion: '
                  f'the finish gate ./scripts/check.sh is still required.\n\n{failure}')
        print(json.dumps({'decision': 'deny' if pike else 'block', 'reason': reason}))
    return 0


if __name__ == '__main__':
    sys.exit(main())
