#!/usr/bin/env bash
set -uo pipefail

REPO_ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
orig_args=("$@")
use_sanitize=0
[[ "${PIKE_SANITIZE:-0}" == "1" ]] && use_sanitize=1
if [[ $# -gt 0 && "$1" == "--sanitize" ]]; then
  use_sanitize=1
  shift
fi

# Serialize full local gates across worktrees on one host so concurrent builds
# do not thrash ccache or trigger load-sensitive timing flakes (issue #353).
# --close prevents orphaned child processes from holding the lock after exit;
# PIKE_CHECK_LOCK_HELD=1 prevents nested sandbox check.sh calls from deadlocking.
if [[ $# -eq 0 && -z "${CI:-}" && "${PIKE_CHECK_LOCK:-1}" != "0" && "${PIKE_CHECK_LOCK_HELD:-0}" != "1" && "${PIKE_SKIP_LINT:-0}" != "1" ]] && command -v flock >/dev/null 2>&1; then
  lock_file="${PIKE_CHECK_LOCK_FILE:-${XDG_RUNTIME_DIR:-/tmp}/pike-check-$(id -u).lock}"
  if ! flock -n "${lock_file}" true 2>/dev/null; then
    printf '[check] waiting for another ./scripts/check.sh run to finish (lock: %s)\n' "${lock_file}" >&2
  fi
  export PIKE_CHECK_LOCK_HELD=1
  exec flock --close -x "${lock_file}" "${REPO_ROOT}/scripts/check.sh" "${orig_args[@]}"
fi

BUILD_DIR="${PIKE_BUILD_DIR:-${REPO_ROOT}/build/$([[ "${use_sanitize}" == "1" ]] && echo sanitize || echo dev)}"
BUILD_TYPE="${PIKE_BUILD_TYPE:-Debug}"
TEST_REPEAT="${PIKE_TEST_REPEAT:-1}"
if [[ -z "${CMAKE_BUILD_PARALLEL_LEVEL:-}" && -r /proc/meminfo ]]; then
  mem_avail_kb="$(awk '/^MemAvailable:/ { print $2; exit }' /proc/meminfo)"
  if [[ "${mem_avail_kb:-0}" =~ ^[0-9]+$ && "${mem_avail_kb}" -gt 0 ]]; then
    cpu_count="$(nproc 2>/dev/null || echo 4)"
    mem_jobs="$((mem_avail_kb / 1572864))"
    (( mem_jobs < 1 )) && mem_jobs=1
    (( mem_jobs > cpu_count )) && mem_jobs="${cpu_count}"
    export CMAKE_BUILD_PARALLEL_LEVEL="${mem_jobs}"
  fi
fi
tmp_log="$(mktemp)"
stats_log="$(mktemp)"
cases_log="$(mktemp)"
trap 'rm -f "${tmp_log}" "${stats_log}" "${cases_log}"' EXIT

run_quiet_on_pass() {
  if ! "$@" >"${tmp_log}" 2>&1; then
    cat "${tmp_log}" >&2
    exit 1
  fi
}

progress_log() {
  [[ "${PIKE_PROGRESS:-0}" == "1" ]] && printf '[check] %s\n' "$1" >&2 || true
}

# "Changed" means changed since the merge-base with main, so work already
# committed on a branch is still linted. CI lints the whole tree in dedicated
# jobs, so there it stays HEAD. Override with PIKE_CHANGED_BASE=<ref>.
resolve_changed_base() {
  if [[ -n "${PIKE_CHANGED_BASE:-}" ]]; then
    printf '%s\n' "${PIKE_CHANGED_BASE}"
    return
  fi
  local ref base
  if [[ -z "${CI:-}" ]] && command -v git >/dev/null 2>&1; then
    for ref in origin/main main; do
      if base="$(git -C "${REPO_ROOT}" merge-base HEAD "${ref}" 2>/dev/null)" && [[ -n "${base}" ]]; then
        printf '%s\n' "${base}"
        return
      fi
    done
  fi
  printf 'HEAD\n'
}
CHANGED_BASE="$(resolve_changed_base)"

has_changed_paths() {
  local p="$1"
  command -v git >/dev/null 2>&1 && git -C "${REPO_ROOT}" rev-parse --is-inside-work-tree >/dev/null 2>&1 || return 1
  [[ -n "$(git -C "${REPO_ROOT}" diff --name-only "${CHANGED_BASE}" -- "${p}" 2>/dev/null || true)" ]] \
    || [[ -n "$(git -C "${REPO_ROOT}" status --porcelain -- "${p}" 2>/dev/null || true)" ]]
}

strip_build_noise() {
  local esc; esc="$(printf '\033')"
  sed -E "s/${esc}\[[0-9;]*[mK]//g" \
    | grep -v -E '^(\[[0-9]+/[0-9]+\] (Building|Linking|Generating|Running|Automatic|Re-running|Re-checking|Creating|Copying|Updating)|-- |(Configuring|Generating) done|Build files have been written to:|The following files were (added|removed):|  [+-]/|ninja: no work to do\.|ninja: nothing to do|ninja: build stopped:|ninja: [Ee]ntering directory)' \
    || true
}

run_cmake_build() {
  cmake --build "${BUILD_DIR}" "$@" >"${tmp_log}" 2>&1
  local rc=$? diag
  diag="$(strip_build_noise <"${tmp_log}")"
  if [[ ${rc} -ne 0 ]]; then
    [[ -n "${diag//[[:space:]]/}" ]] && printf '%s\n' "${diag}" >&2 || cat "${tmp_log}" >&2
    exit "${rc}"
  fi
  [[ -n "${diag//[[:space:]]/}" ]] && printf '%s\n' "${diag}" || true
}

is_doctest_query_only() {
  local arg flag val
  for arg in "$@"; do
    flag="${arg%%=*}"; val="${arg#*=}"
    case "${flag}" in
      --dt-*) flag="${flag#--dt-}" ;;
      -dt-*)  flag="${flag#-dt-}" ;;
      --*)    flag="${flag#--}" ;;
      -*)     flag="${flag#-}" ;;
      *)      continue ;;
    esac
    case "${flag}" in
      \?|h|help|v|version|c|count|ltc|list-test-cases|lts|list-test-suites|lr|list-reporters|nr|no-run)
        [[ "${arg}" != *=* || "${val}" =~ ^(1|[Tt][Rr][Uu][Ee]|[Oo][Nn]|[Yy][Ee][Ss])$ ]] && return 0 ;;
    esac
  done
  return 1
}

# L2 local finish gate (no filter args, unless PIKE_SKIP_LINT=1 or --sanitize).
# A missing lint tool fails the gate (install with scripts/install-lint-tools.sh);
# the only way to skip a lint step is its explicit PIKE_SKIP_* switch, which is
# reported in the summary.
run_lint=0
[[ $# -eq 0 && "${PIKE_SKIP_LINT:-0}" != "1" && "${use_sanitize}" != "1" ]] && run_lint=1
notes=()

if [[ "${run_lint}" == "1" ]]; then
  if has_changed_paths "scripts"; then
    progress_log "script self-tests"
    run_quiet_on_pass python3 -m unittest discover -s "${REPO_ROOT}/scripts" -p 'test_*.py'
  fi
  progress_log "acceptance changes"
  # Findings are only a note; a stale protected list still fails the gate.
  if ! acceptance="$(python3 "${REPO_ROOT}/scripts/check_acceptance_changes.py" --base "${CHANGED_BASE}" 2>"${tmp_log}")"; then
    cat "${tmp_log}" >&2
    exit 1
  fi
  [[ -n "${acceptance}" ]] && notes+=("${acceptance}")
  progress_log "architecture rules"
  run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_architecture_rules.py"
  if [[ "${PIKE_SKIP_FORMAT_CHECK:-0}" == "1" ]]; then
    notes+=("NOTE: skipped clang-format (PIKE_SKIP_FORMAT_CHECK=1)")
  else
    progress_log "clang-format"
    if [[ -n "${CI:-}" ]]; then
      run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_format.py"
    else
      run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_format.py" --fix --changed --base "${CHANGED_BASE}"
    fi
  fi
fi

# 1. Configure if build directory is clean (Clang-first unless CC/CXX are explicitly set).
if [[ ! -f "${BUILD_DIR}/build.ninja" ]]; then
  cmake_cfg_args=(-S "${REPO_ROOT}" -B "${BUILD_DIR}" -G Ninja "-DCMAKE_BUILD_TYPE=${BUILD_TYPE}")
  if [[ -z "${CC:-}" && -z "${CXX:-}" ]] && command -v clang >/dev/null 2>&1 && command -v clang++ >/dev/null 2>&1; then
    cmake_cfg_args+=("-DCMAKE_C_COMPILER=clang" "-DCMAKE_CXX_COMPILER=clang++")
  fi
  [[ "${use_sanitize}" == "1" ]] && cmake_cfg_args+=("-DPIKE_SANITIZE_ADDRESS=ON" "-DPIKE_SANITIZE_UNDEFINED=ON")
  cmake "${cmake_cfg_args[@]}" >"${tmp_log}" 2>&1
  cfg_rc=$?
  if [[ ${cfg_rc} -ne 0 ]]; then
    strip_build_noise <"${tmp_log}" >&2
    exit "${cfg_rc}"
  fi
fi

# 2. Map positional filters to doctest -tc / -sc flags.
test_args=()
if [[ $# -gt 0 ]]; then
  if [[ "$1" == -* ]]; then test_args=("$@")
  elif [[ $# -eq 1 ]]; then test_args=("-tc=$1")
  else test_args=("-tc=$1" "-sc=$2" "${@:3}")
  fi
fi

# 3. Incremental build.
ALL_RUNTIME_TARGETS=(pike pike_fake_mcp_server pike_fake_mcp_http_server)
progress_log "build (${BUILD_DIR##*/})"
if [[ $# -eq 0 ]]; then
  run_cmake_build
elif is_doctest_query_only "${test_args[@]}"; then
  run_cmake_build --target pike_tests
else
  run_cmake_build --target pike_tests "${ALL_RUNTIME_TARGETS[@]}"
fi

# Export per-file, PCH-stripped compile_commands.json to repo root for tooling.
if [[ "${use_sanitize}" != "1" && -f "${BUILD_DIR}/compile_commands.json" ]]; then
  compdb_src="${BUILD_DIR}/compile_commands.json"
  if [[ -f "${REPO_ROOT}/scripts/check_tidy.py" ]] && command -v python3 >/dev/null 2>&1; then
    prepared="$(python3 "${REPO_ROOT}/scripts/check_tidy.py" -p "${BUILD_DIR}" --export-compdb 2>/dev/null || true)"
    [[ -n "${prepared}" && -f "${prepared}" ]] && compdb_src="${prepared}"
  fi
  ln -sfn "${compdb_src}" "${REPO_ROOT}/compile_commands.json"
fi

# 4. Changed-file self-containment (public headers, test files) and cached clang-tidy checks.
if [[ "${run_lint}" == "1" ]]; then
  if [[ "${PIKE_SKIP_HEADERS_CHECK:-0}" == "1" ]]; then
    notes+=("NOTE: skipped header, test-file, and unity-batch self-containment (PIKE_SKIP_HEADERS_CHECK=1)")
  else
    progress_log "headers --changed"
    run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_headers.py" -p "${BUILD_DIR}" --changed --base "${CHANGED_BASE}"
    progress_log "test files standalone --changed"
    run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_test_tus.py" -p "${BUILD_DIR}" --changed --base "${CHANGED_BASE}"
    progress_log "unity batches under Clang"
    run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_unity_batches.py" -p "${BUILD_DIR}"
  fi
  if [[ "${PIKE_SKIP_GCC_CHECK:-0}" == "1" ]]; then
    notes+=("NOTE: skipped GCC Release check (PIKE_SKIP_GCC_CHECK=1)")
  else
    progress_log "changed files under GCC Release"
    run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_gcc_release.py" -p "${BUILD_DIR}" --changed --base "${CHANGED_BASE}"
  fi
  if [[ "${PIKE_SKIP_TIDY_CHECK:-0}" == "1" ]]; then
    notes+=("NOTE: skipped clang-tidy (PIKE_SKIP_TIDY_CHECK=1)")
  elif has_changed_paths "src" || has_changed_paths "include"; then
    tidy_build_dir="${BUILD_DIR}"
    if [[ -n "${PIKE_CLANG_TIDY_BUILD_DIR:-}" && -f "${PIKE_CLANG_TIDY_BUILD_DIR}/compile_commands.json" ]]; then
      tidy_build_dir="${PIKE_CLANG_TIDY_BUILD_DIR}"
    fi
    progress_log "clang-tidy --changed"
    tidy_cmd=(python3 "${REPO_ROOT}/scripts/check_tidy.py" -p "${tidy_build_dir}" --changed --base "${CHANGED_BASE}")
    [[ "${PIKE_PROGRESS:-0}" == "1" ]] && tidy_cmd+=(--progress)
    if ! "${tidy_cmd[@]}" >"${tmp_log}"; then
      cat "${tmp_log}" >&2
      exit 1
    fi
  fi
fi

# Supervise non-query test processes. Each test attempt runs under a dedicated
# PR_SET_CHILD_SUBREAPER wrapper in its own session with a fresh PIKE_TEST_TMPDIR
# and PIKE_TEST_CLEANUP_DIRS_FILE sidecar; when a process exits before its window
# completes (a failed REQUIRE exits with code 86 without unwinding, or a test
# crashes), kill its entire descendant tree (including setsid() grandchildren),
# remove its temp directory (even read-only subdirs) and registered external temp
# dirs, and rerun uncompleted cases in a new process. On failure, every selected
# case is reported by name as passed, failed, or not run in <report_path>; clean
# suites stay quiet on stderr.
run_pike_tests_once() {
  local bin="$1" jobs="$2"
  shift 2
  : >"${cases_log}"
  if ! command -v python3 >/dev/null 2>&1 || is_doctest_query_only "$@"; then
    "${bin}" "$@" >"${tmp_log}" 2>&1
    return $?
  fi
  local supervisor_pid=""
  _stop_supervisor() {
    local code="$1"
    trap '' TERM INT
    if [[ -n "${supervisor_pid}" ]]; then
      kill -TERM "${supervisor_pid}" 2>/dev/null || true
      wait "${supervisor_pid}" 2>/dev/null || true
    fi
    exit "${code}"
  }
  trap '_stop_supervisor 143' TERM
  trap '_stop_supervisor 130' INT
  python3 - "${bin}" "${jobs}" "${cases_log}" "$@" >"${tmp_log}" 2>&1 <<'PY' &
from concurrent.futures import ThreadPoolExecutor
import os, re, shutil, signal, subprocess, sys, tempfile, threading

bin_path = sys.argv[1]
jobs = max(1, int(sys.argv[2]))
report_path = sys.argv[3]
extra = sys.argv[4:]

SHARD_BLOCK_FLAGS = {
    'f', 'first', 'l', 'last', 'o', 'out', 'r', 'reporters', 'd', 'duration',
    'aa', 'abort-after', 'ob', 'order-by', 'ni', 'no-intro', 'nv', 'no-version',
}

# Per-attempt subreaper wrapper: because parallel shards run concurrently inside
# this process, each attempt needs its own PR_SET_CHILD_SUBREAPER parent so
# waitpid/descendant cleanup never touches a sibling shard's processes.
SUBREAPER_SCRIPT = r'''
import ctypes, os, signal, subprocess, sys, time

subreaper_ok = False
for lib_name in (None, 'libc.so.6'):
    try:
        lib = ctypes.CDLL(lib_name)
        lib.prctl.argtypes = [ctypes.c_int, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_ulong]
        lib.prctl.restype = ctypes.c_int
        if lib.prctl(36, 1, 0, 0, 0) == 0:  # PR_SET_CHILD_SUBREAPER
            subreaper_ok = True
            break
    except Exception:
        continue
if not subreaper_ok:
    sys.stderr.write('WARNING: PR_SET_CHILD_SUBREAPER failed; setsid() descendants may not be reaped\n')
    sys.stderr.flush()

_shutting_down = False
_in_wait = False
_pending_sig = 0

def _on_signal(signum, _frame):
    global _shutting_down, _pending_sig
    if _shutting_down:
        return
    if not _in_wait:
        _pending_sig = signum
        return
    _shutting_down = True
    raise SystemExit(128 + signum)

signal.signal(signal.SIGTERM, _on_signal)
signal.signal(signal.SIGINT, _on_signal)

cmd = sys.argv[1:]
my_pid = os.getpid()
my_pgrp = os.getpgrp()

def descendants_of(root_pid):
    children_by_ppid, pgrp_by_pid, state_by_pid = {}, {}, {}
    try:
        names = os.listdir('/proc')
    except OSError:
        return []
    for name in names:
        if not name.isdigit():
            continue
        pid = int(name)
        try:
            with open(f'/proc/{pid}/stat', 'rb') as f:
                data = f.read()
        except OSError:
            continue
        rparen = data.rfind(b')')
        if rparen < 0:
            continue
        fields = data[rparen + 2:].split()
        if len(fields) < 3:
            continue
        try:
            state = fields[0]
            ppid = int(fields[1])
            pgrp = int(fields[2])
        except ValueError:
            continue
        children_by_ppid.setdefault(ppid, []).append(pid)
        pgrp_by_pid[pid] = pgrp
        state_by_pid[pid] = state
    out, stack, seen = [], list(children_by_ppid.get(root_pid, ())), set()
    while stack:
        p = stack.pop()
        if p in seen or p == root_pid:
            continue
        seen.add(p)
        out.append((p, pgrp_by_pid.get(p, 0), state_by_pid.get(p, b'')))
        stack.extend(children_by_ppid.get(p, ()))
    return out

def kill_tree(child_pid):
    for _ in range(200):
        try:
            os.killpg(child_pid, signal.SIGKILL)
        except OSError:
            pass
        live = False
        for pid, pgrp, state in descendants_of(my_pid):
            if state != b'Z':
                live = True
            if pgrp > 1 and pgrp != my_pgrp:
                try:
                    os.killpg(pgrp, signal.SIGKILL)
                except OSError:
                    pass
            try:
                os.kill(pid, signal.SIGKILL)
            except OSError:
                pass
        reaped_all = False
        while True:
            try:
                wpid, _ = os.waitpid(-1, os.WNOHANG)
                if wpid == 0:
                    break
            except ChildProcessError:
                reaped_all = True
                break
        if not live and reaped_all:
            break
        time.sleep(0.01)

proc = None
rc = 1
try:
    if _pending_sig:
        _shutting_down = True
        raise SystemExit(128 + _pending_sig)
    proc = subprocess.Popen(cmd, start_new_session=True)
    _in_wait = True
    try:
        if _pending_sig:
            _in_wait = False
            _shutting_down = True
            raise SystemExit(128 + _pending_sig)
        rc = proc.wait()
    finally:
        _in_wait = False
        _shutting_down = True
finally:
    _shutting_down = True
    if proc is not None:
        kill_tree(proc.pid)

sys.exit((128 + (-rc)) if rc < 0 else rc)
'''

def flag_name(arg):
    flag = arg.split('=', 1)[0]
    for prefix in ('--dt-', '-dt-', '--', '-'):
        if flag.startswith(prefix):
            return flag[len(prefix):]
    return None

def sharding_blocked(args):
    return any(flag_name(a) in SHARD_BLOCK_FLAGS for a in args)

def strip_range_args(args):
    return [a for a in args if flag_name(a) not in ('f', 'first', 'l', 'last')]

def int_option(args, names, default):
    pattern = re.compile(r'^-+(?:dt-)?(?:' + '|'.join(names) + r')=(\d+)$')
    found = default
    for arg in args:
        m = pattern.match(arg)
        if m:
            found = int(m.group(1))
    return found

def unescape_field(text):
    out = []
    i = 0
    while i < len(text):
        ch = text[i]
        if ch == '\\' and i + 1 < len(text):
            nxt = text[i + 1]
            out.append({'t': '\t', 'n': '\n', 'r': '\r'}.get(nxt, nxt))
            i += 2
        else:
            out.append(ch)
            i += 1
    return ''.join(out)

def kill_group(pgid):
    try:
        os.killpg(pgid, signal.SIGKILL)
    except (ProcessLookupError, PermissionError):
        pass

def stop_subreaper(proc, timeout=3.0):
    if proc is None or proc.poll() is not None:
        return
    try:
        os.killpg(proc.pid, signal.SIGTERM)
    except (ProcessLookupError, PermissionError):
        try:
            proc.wait(timeout=1.0)
        except subprocess.TimeoutExpired:
            pass
        return
    try:
        proc.wait(timeout=timeout)
        return
    except subprocess.TimeoutExpired:
        pass
    kill_group(proc.pid)
    try:
        proc.wait(timeout=2.0)
    except subprocess.TimeoutExpired:
        pass

active_procs_lock = threading.Lock()
active_procs = set()
active_pgids = frozenset()
stop_requested = threading.Event()
supervisor_shutting_down = False

def _on_supervisor_signal(signum, _frame):
    global supervisor_shutting_down
    stop_requested.set()
    if supervisor_shutting_down:
        return
    supervisor_shutting_down = True
    for pgid in active_pgids:
        try:
            os.killpg(pgid, signal.SIGTERM)
        except (ProcessLookupError, PermissionError):
            pass
    raise SystemExit(128 + signum)

signal.signal(signal.SIGTERM, _on_supervisor_signal)
signal.signal(signal.SIGINT, _on_supervisor_signal)

def chmod_tree_writable(root):
    if os.path.islink(root):
        return
    try:
        os.chmod(root, 0o700)
    except OSError:
        return
    stack = [root]
    while stack:
        cur = stack.pop()
        try:
            with os.scandir(cur) as it:
                for entry in it:
                    try:
                        if entry.is_dir(follow_symlinks=False):
                            os.chmod(entry.path, 0o700)
                            stack.append(entry.path)
                        elif not entry.is_symlink():
                            os.chmod(entry.path, 0o600)
                    except OSError:
                        pass
        except OSError:
            pass

def rmtree_force(path):
    if not path:
        return
    path = path.rstrip(os.sep)
    if not path:
        return
    if os.path.islink(path):
        try:
            os.unlink(path)
        except OSError:
            pass
        return
    if not os.path.exists(path):
        return
    chmod_tree_writable(path)

    def handle_err(_func, p, _exc):
        try:
            parent = os.path.dirname(p)
            if p != path and parent and not os.path.islink(parent):
                os.chmod(parent, 0o700)
            if not os.path.islink(p):
                os.chmod(p, 0o700)
        except OSError:
            pass

    if sys.version_info >= (3, 12):
        shutil.rmtree(path, onexc=handle_err)
    else:
        shutil.rmtree(path, onerror=handle_err)
    if os.path.exists(path):
        chmod_tree_writable(path)
        shutil.rmtree(path, ignore_errors=True)

def cleanup_external_dirs(sidecar_path):
    for raw in read_text(sidecar_path).splitlines():
        target = raw.strip().rstrip(os.sep)
        if target and os.path.isabs(target) and os.path.dirname(target) != target:
            rmtree_force(target)

def read_text(path):
    try:
        with open(path, encoding='utf-8', errors='replace') as f:
            return f.read()
    except OSError:
        return ''

work_dir = None
base_extra = strip_range_args(extra)
user_first = max(1, int_option(extra, ('first', 'f'), 1))
user_last = int_option(extra, ('last', 'l'), 0)
abort_after = int_option(extra, ('abort-after', 'aa'), 0)

def parse_journal(path):
    starts, ends, crashes, run_ended = [], {}, set(), False
    end_failed_asserts, require_failed_asserts = {}, {}
    text = read_text(path)
    for raw in text.splitlines():
        parts = raw.split('\t')
        kind = parts[0]
        if kind == 'start' and len(parts) >= 3:
            starts.append((int(parts[1]), unescape_field(parts[2])))
        elif kind == 'end' and len(parts) >= 3:
            idx = int(parts[1])
            ok = (parts[2] == '1')
            ends[idx] = ok
            if len(parts) >= 4:
                end_failed_asserts[idx] = int(parts[3])
            elif not ok:
                end_failed_asserts[idx] = max(end_failed_asserts.get(idx, 0), 1)
        elif kind == 'require_fail' and len(parts) >= 2:
            idx = int(parts[1])
            count = int(parts[2]) if len(parts) >= 3 else 1
            require_failed_asserts[idx] = max(require_failed_asserts.get(idx, 0), count)
        elif kind == 'crash' and len(parts) >= 2:
            crashes.add(int(parts[1]))
        elif kind == 'run_end':
            run_ended = True
    has_journal = bool(starts or ends or crashes or run_ended or require_failed_asserts)
    started_set = {idx for idx, _ in starts}
    failed_ids = set(end_failed_asserts) | set(require_failed_asserts) | crashes | (started_set - set(ends))
    failed_asserts = 0
    for idx in failed_ids:
        count = max(end_failed_asserts.get(idx, 0), require_failed_asserts.get(idx, 0))
        if idx in crashes or idx not in ends:
            count = max(count, 1)
        failed_asserts += count
    return starts, ends, crashes, run_ended, has_journal, failed_asserts

def run_window(win_id, win_first, win_last, is_shard):
    global active_pgids
    # doctest v2.5.3 defaults --rand-seed to 0, so --order-by=rand is already
    # deterministic across resumed processes when base_extra preserves flags.
    last_bound = win_last if is_shard else (user_last if user_last > 0 else None)
    cursor = win_first
    completed, names, logs = {}, {}, []
    no_progress, attempt_no, total_failed_asserts = 0, 0, 0
    abnormal_seen, failed_seen, gave_up = False, False, False
    first_rc = 0

    while (last_bound is None or cursor <= last_bound) and not stop_requested.is_set():
        if is_shard:
            cmd = [bin_path, *base_extra, f'--first={cursor}', f'--last={win_last}']
        elif attempt_no == 0:
            cmd = [bin_path, *extra]
        else:
            restart_extra = base_extra
            if abort_after > 0:
                remaining_abort = max(1, abort_after - total_failed_asserts)
                restart_extra = [
                    a for a in base_extra if flag_name(a) not in ('aa', 'abort-after')
                ]
                restart_extra.append(f'--abort-after={remaining_abort}')
            cmd = [bin_path, *restart_extra, f'--first={cursor}']
            if last_bound is not None:
                cmd.append(f'--last={last_bound}')

        stem = os.path.join(work_dir, f'attempt-{win_id}-{attempt_no}')
        journal_path = stem + '.tsv'
        cleanup_dirs_path = stem + '.cleanup-dirs'
        out_path, err_path = stem + '.out', stem + '.err'
        proc_tmp = tempfile.mkdtemp(prefix='pike-test-proc-')
        env = dict(os.environ)
        env['PIKE_TEST_TMPDIR'] = proc_tmp
        env['PIKE_TEST_JOURNAL_FILE'] = journal_path
        env['PIKE_TEST_CLEANUP_DIRS_FILE'] = cleanup_dirs_path
        env.pop('PIKE_TEST_CASE_LIST_FILE', None)

        proc = None
        rc = 1
        try:
            with open(out_path, 'wb') as fout, open(err_path, 'wb') as ferr:
                proc = subprocess.Popen(
                    [sys.executable, '-c', SUBREAPER_SCRIPT, *cmd],
                    stdout=fout, stderr=ferr, env=env, start_new_session=True,
                )
                with active_procs_lock:
                    active_procs.add(proc)
                    active_pgids = frozenset(p.pid for p in active_procs)
                while not stop_requested.is_set():
                    try:
                        rc = proc.wait(timeout=0.1)
                        break
                    except subprocess.TimeoutExpired:
                        continue
        finally:
            if proc is not None:
                stop_subreaper(proc)
                with active_procs_lock:
                    active_procs.discard(proc)
                    active_pgids = frozenset(p.pid for p in active_procs)
            cleanup_external_dirs(cleanup_dirs_path)
            rmtree_force(proc_tmp)
        if stop_requested.is_set():
            break

        out_text, err_text = read_text(out_path), read_text(err_path)
        starts, ends, crashes, run_ended, has_journal, failed_asserts = parse_journal(journal_path)
        total_failed_asserts += failed_asserts
        for idx, name in starts:
            names[idx] = name
        for idx, ok in ends.items():
            if idx not in crashes:
                completed[idx] = ok
        # A case that started but never ended cleanly died with this process.
        for idx, _ in starts:
            if idx not in completed:
                completed[idx] = False

        normal = (rc in (0, 1)) and not crashes and (run_ended if has_journal else True)
        if normal:
            case_failed = any(not ok for ok in completed.values())
            if rc != 0 or case_failed:
                failed_seen = True
                if first_rc == 0:
                    first_rc = rc if rc != 0 else 1
                logs.append(out_text + err_text)
            break

        abnormal_seen = True
        if first_rc == 0:
            first_rc = rc if rc != 0 else 1
        logs.append(out_text + err_text)
        if abort_after > 0 and total_failed_asserts >= abort_after:
            break
        old_cursor = cursor
        while cursor in completed:
            cursor += 1
        if last_bound is not None and cursor > last_bound:
            break
        no_progress = no_progress + 1 if cursor == old_cursor else 0
        # Stop retrying if two consecutive launches made no progress (even if
        # no journal record was written before the process died).
        if no_progress >= 2 or attempt_no >= 20000:
            gave_up = True
            break
        attempt_no += 1

    failed = failed_seen or abnormal_seen or gave_up or any(not ok for ok in completed.values())
    return {
        'completed': completed, 'names': names, 'logs': logs,
        'first_rc': first_rc, 'failed': failed,
    }

try:
    work_dir = tempfile.mkdtemp(prefix='pike-test-supervisor-')
    shards = jobs > 1 and not sharding_blocked(extra)
    ranges = []
    if shards:
        cnt = subprocess.run([bin_path, *extra, '--count'], capture_output=True, text=True)
        m = re.search(r'unskipped test cases passing the current filters:\s*(\d+)', cnt.stdout) if cnt.returncode == 0 else None
        total = int(m.group(1)) if m else 0
        if total >= 16:
            n_chunks = min(total, jobs * 6)
            chunk_size = (total + n_chunks - 1) // n_chunks
            ranges = [(i + 1, min(total, i + chunk_size)) for i in range(0, total, chunk_size)]

    if ranges:
        with ThreadPoolExecutor(max_workers=min(jobs, len(ranges))) as pool:
            results = list(pool.map(
                lambda item: run_window(*item),
                [(i, first, last, True) for i, (first, last) in enumerate(ranges)],
            ))
    else:
        results = [run_window(0, user_first, None, False)]

    all_completed, all_names = {}, {}
    for res in results:
        all_completed.update(res['completed'])
        all_names.update(res['names'])
        for chunk in res['logs']:
            if chunk and not chunk.endswith('\n'):
                chunk += '\n'
            sys.stdout.write(chunk)

    suite_failed = any(r['failed'] for r in results)
    overall_rc = 0
    if suite_failed:
        overall_rc = next((r['first_rc'] for r in results if r['first_rc'] != 0), 1)

    report_lines = []
    if suite_failed:
        list_names = []
        list_file = os.path.join(work_dir, 'case-list.txt')
        list_tmp = tempfile.mkdtemp(prefix='pike-test-proc-')
        list_cleanup = os.path.join(work_dir, 'case-list.cleanup-dirs')
        lenv = dict(os.environ)
        lenv['PIKE_TEST_TMPDIR'] = list_tmp
        lenv['PIKE_TEST_CASE_LIST_FILE'] = list_file
        lenv['PIKE_TEST_CLEANUP_DIRS_FILE'] = list_cleanup
        lenv.pop('PIKE_TEST_JOURNAL_FILE', None)
        lp = None
        try:
            lp = subprocess.Popen([bin_path, *base_extra, '--dt-list-test-cases'], env=lenv,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                  start_new_session=True)
            lp.wait(timeout=60)
        except Exception:
            # Best-effort name lookup for cases that never started; never mask
            # the test failure that brought us here.
            pass
        finally:
            if lp is not None:
                kill_group(lp.pid)
                lp.wait()
            cleanup_external_dirs(list_cleanup)
            rmtree_force(list_tmp)
        if os.path.exists(list_file):
            list_names = [unescape_field(line) for line in read_text(list_file).splitlines()]
        max_completed = max([0, *all_completed.keys()])
        if user_last > 0:
            report_last = min(len(list_names), user_last) if list_names else max(user_last, max_completed)
        else:
            report_last = max(len(list_names), max_completed)
        for i in range(user_first, report_last + 1):
            name = list_names[i - 1] if i <= len(list_names) else all_names.get(i, f'case {i}')
            if i in all_completed:
                status = 'passed' if all_completed[i] else 'failed'
            else:
                status = 'not run'
            report_lines.append(f'{status}: {name}')

    if report_lines:
        passed_n = sum(1 for line in report_lines if line.startswith('passed: '))
        failed_n = sum(1 for line in report_lines if line.startswith('failed: '))
        notrun_n = len(report_lines) - passed_n - failed_n
        report_lines.append(f'cases: {len(report_lines)} ({passed_n} passed, {failed_n} failed, {notrun_n} not run)')
    with open(report_path, 'w', encoding='utf-8') as f:
        if report_lines:
            f.write('\n'.join(report_lines) + '\n')
finally:
    supervisor_shutting_down = True
    with active_procs_lock:
        remaining = list(active_procs)
    for p in remaining:
        stop_subreaper(p)
    if work_dir:
        rmtree_force(work_dir)

sys.exit(overall_rc)
PY
  supervisor_pid=$!
  wait "${supervisor_pid}"
  local py_rc=$?
  supervisor_pid=""
  trap - TERM INT
  return "${py_rc}"
}

# 5. Run supervised test executable (sharded across cores for large suites,
#    restarting remaining cases in new processes after REQUIRE/crash exits).
progress_log "tests"
if [[ "${use_sanitize}" == "1" && -z "${ASAN_OPTIONS:-}" ]]; then
  export ASAN_OPTIONS="detect_stack_use_after_return=1:strict_string_checks=1:detect_leaks=1"
fi
repeat_count=1
[[ "${TEST_REPEAT}" =~ ^[1-9][0-9]*$ ]] && repeat_count="${TEST_REPEAT}"

if [[ -n "${PIKE_TEST_JOBS:-}" && "${PIKE_TEST_JOBS}" =~ ^[1-9][0-9]*$ ]]; then
  test_jobs="${PIKE_TEST_JOBS}"
else
  cpu_count="$(nproc 2>/dev/null || echo 4)"
  max_test_jobs="$([[ "${use_sanitize}" == "1" ]] && echo 2 || echo 4)"
  test_jobs="$(( cpu_count / 2 ))"
  (( test_jobs < 1 )) && test_jobs=1
  (( test_jobs > max_test_jobs )) && test_jobs="${max_test_jobs}"
fi

query_only=0
is_doctest_query_only "${test_args[@]}" && query_only=1

print_cases_report() {
  if [[ -s "${cases_log}" ]]; then
    printf 'Test case statuses:\n' >&2
    cat "${cases_log}" >&2
  fi
}

fail_run() {
  [[ ${repeat_count} -gt 1 ]] && printf 'FAIL: pike_tests failed on repeat %d/%d\n' "${iter}" "${repeat_count}" >&2
  print_cases_report
  if [[ $# -gt 1 ]]; then
    printf 'FAIL: %s%s\n' "$2" "${filter_label}" >&2
  else
    grep -v -E '^(\[doctest\] doctest version|\[doctest\] run with "--help")' "${tmp_log}" >&2 || cat "${tmp_log}" >&2
  fi
  exit "$1"
}

filter_label="${1:+ [filter: $*]}"
tc_total=0 tc_passed=0 as_total=0 as_passed=0
for ((iter = 1; iter <= repeat_count; ++iter)); do
  : >"${stats_log}"
  PIKE_TEST_STATS_FILE="${stats_log}" run_pike_tests_once "${BUILD_DIR}/pike_tests" "${test_jobs}" "${test_args[@]}"
  test_rc=$?
  [[ ${test_rc} -ne 0 ]] && fail_run "${test_rc}"
  [[ ${query_only} -eq 1 ]] && continue

  # One "<cases> <cases failed> <assertions> <assertions failed>" line per test
  # process. Each shard reports only cases it started.
  read -r reports tc_total tc_failed as_total as_failed < <(awk '
    { n++; tc += $1; tf += $2; at += $3; af += $4 }
    END { printf "%d %d %d %d %d\n", n, tc, tf, at, af }
  ' "${stats_log}")
  zero=""
  if [[ ${reports} -eq 0 ]]; then zero="pike_tests reported no run statistics"
  elif [[ ${tc_total} -eq 0 ]]; then zero="no test cases matched; check the test pattern and --first/--last"
  elif [[ ${as_total} -eq 0 ]]; then
    zero="no assertions ran in ${tc_total} matched test case(s); check the subcase pattern"
  fi
  if [[ -n "${zero}" ]]; then
    fail_run 1 "${zero}"
  fi
  tc_passed=$((tc_total - tc_failed))
  as_passed=$((as_total - as_failed))
done

# Queries (--count, --list-*, --help, ...) run no tests: show what was asked for.
if [[ ${query_only} -eq 1 ]]; then
  cat "${tmp_log}"
  exit 0
fi

# 6. Single-line summary on success.
summary="PASS: pike_tests (${tc_passed}/${tc_total} test cases, ${as_passed}/${as_total} assertions)"
[[ "${use_sanitize}" == "1" ]] && summary+=" [sanitize]"
[[ ${repeat_count} -gt 1 ]] && summary+=" [${repeat_count}x]"
summary+="${filter_label}"
printf '%s\n' "${summary}"
for note in "${notes[@]}"; do printf '%s\n' "${note}"; done
exit 0
