#!/usr/bin/env bash
set -uo pipefail

REPO_ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
use_sanitize=0
[[ "${PIKE_SANITIZE:-0}" == "1" ]] && use_sanitize=1
if [[ $# -gt 0 && "$1" == "--sanitize" ]]; then
  use_sanitize=1
  shift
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

# Supervise non-query test processes. Each process runs in its own session with
# a fresh PIKE_TEST_TMPDIR; when one exits before its window completes (a failed
# REQUIRE exits with code 86 without unwinding, or a test crashes), kill any
# remaining processes in its process group, remove its temp directory, and
# rerun the uncompleted cases in a new process. Every selected case is reported
# by name as passed, failed, or not run in <report_path>.
run_pike_tests_once() {
  local bin="$1" jobs="$2"
  shift 2
  : >"${cases_log}"
  if ! command -v python3 >/dev/null 2>&1 || is_doctest_query_only "$@"; then
    "${bin}" "$@" >"${tmp_log}" 2>&1
    return $?
  fi
  python3 - "${bin}" "${jobs}" "${cases_log}" "$@" >"${tmp_log}" 2>&1 <<'PY'
from concurrent.futures import ThreadPoolExecutor
import os, re, shutil, signal, subprocess, sys, tempfile

bin_path = sys.argv[1]
jobs = max(1, int(sys.argv[2]))
report_path = sys.argv[3]
extra = sys.argv[4:]

SHARD_BLOCK_FLAGS = {
    'f', 'first', 'l', 'last', 'o', 'out', 'r', 'reporters', 'd', 'duration',
    'aa', 'abort-after', 'ob', 'order-by', 'ni', 'no-intro', 'nv', 'no-version',
}

def flag_name(arg):
    flag = arg.split('=', 1)[0]
    for prefix in ('--dt-', '-dt-', '--', '-'):
        if flag.startswith(prefix):
            return flag[len(prefix):]
    return None

def sharding_blocked(args):
    return any(flag_name(a) in SHARD_BLOCK_FLAGS for a in args)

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

def read_text(path):
    try:
        with open(path, encoding='utf-8', errors='replace') as f:
            return f.read()
    except OSError:
        return ''

work_dir = tempfile.mkdtemp(prefix='pike-test-supervisor-')

def parse_journal(path):
    starts, ends, crashes, run_ended = [], {}, set(), False
    text = read_text(path)
    for raw in text.splitlines():
        parts = raw.split('\t')
        kind = parts[0]
        if kind == 'start' and len(parts) >= 3:
            starts.append((int(parts[1]), unescape_field(parts[2])))
        elif kind == 'end' and len(parts) >= 3:
            ends[int(parts[1])] = (parts[2] == '1')
        elif kind == 'crash' and len(parts) >= 2:
            crashes.add(int(parts[1]))
        elif kind == 'run_end':
            run_ended = True
    has_journal = bool(starts or ends or crashes or run_ended)
    return starts, ends, crashes, run_ended, has_journal

def run_window(win_id, win_first, win_last, is_shard):
    user_last = int_option(extra, ('last', 'l'), 0)
    last_bound = win_last if is_shard else (user_last if user_last > 0 else None)
    cursor = win_first
    completed, names, logs = {}, {}, []
    no_progress, attempt_no = 0, 0
    abnormal_seen, failed_seen, gave_up = False, False, False
    first_rc = 0

    while last_bound is None or cursor <= last_bound:
        if is_shard:
            cmd = [bin_path, *extra, f'--first={cursor}', f'--last={win_last}']
        elif attempt_no == 0:
            cmd = [bin_path, *extra]
        else:
            cmd = [bin_path, *extra, f'--first={cursor}']
            if last_bound is not None:
                cmd.append(f'--last={last_bound}')

        stem = os.path.join(work_dir, f'attempt-{win_id}-{attempt_no}')
        journal_path = stem + '.tsv'
        out_path, err_path = stem + '.out', stem + '.err'
        proc_tmp = tempfile.mkdtemp(prefix='pike-test-proc-')
        env = dict(os.environ)
        env['PIKE_TEST_TMPDIR'] = proc_tmp
        env['PIKE_TEST_JOURNAL_FILE'] = journal_path
        env.pop('PIKE_TEST_CASE_LIST_FILE', None)

        proc = None
        try:
            with open(out_path, 'wb') as fout, open(err_path, 'wb') as ferr:
                proc = subprocess.Popen(cmd, stdout=fout, stderr=ferr, env=env,
                                        start_new_session=True)
                rc = proc.wait()
        finally:
            if proc is not None and proc.returncode is None:
                kill_group(proc.pid)
                proc.wait()
            elif proc is not None:
                kill_group(proc.pid)
            shutil.rmtree(proc_tmp, ignore_errors=True)

        out_text, err_text = read_text(out_path), read_text(err_path)
        starts, ends, crashes, run_ended, has_journal = parse_journal(journal_path)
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
        old_cursor = cursor
        while cursor in completed:
            cursor += 1
        if last_bound is not None and cursor > last_bound:
            break
        no_progress = no_progress + 1 if cursor == old_cursor else 0
        # Without a journal we cannot tell what ran; with one, stop retrying if
        # two consecutive launches died before reaching any new test case.
        if not has_journal or no_progress >= 2 or attempt_no >= 20000:
            gave_up = True
            break
        attempt_no += 1

    failed = failed_seen or abnormal_seen or gave_up or any(not ok for ok in completed.values())
    return {
        'completed': completed, 'names': names, 'logs': logs,
        'first_rc': first_rc, 'failed': failed,
    }

try:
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
        results = [run_window(0, max(1, int_option(extra, ('first', 'f'), 1)), None, False)]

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
    if all_names and suite_failed:
        list_names = []
        list_file = os.path.join(work_dir, 'case-list.txt')
        list_tmp = tempfile.mkdtemp(prefix='pike-test-proc-')
        lenv = dict(os.environ)
        lenv['PIKE_TEST_TMPDIR'] = list_tmp
        lenv['PIKE_TEST_CASE_LIST_FILE'] = list_file
        lenv.pop('PIKE_TEST_JOURNAL_FILE', None)
        lp = None
        try:
            lp = subprocess.Popen([bin_path, *extra, '--dt-list-test-cases'], env=lenv,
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
            shutil.rmtree(list_tmp, ignore_errors=True)
        if os.path.exists(list_file):
            list_names = [unescape_field(line) for line in read_text(list_file).splitlines()]
        max_idx = max([0, len(list_names), *all_completed.keys()])
        for i in range(1, max_idx + 1):
            name = list_names[i - 1] if i <= len(list_names) else all_names.get(i, f'case {i}')
            if i in all_completed:
                status = 'passed' if all_completed[i] else 'failed'
            else:
                status = 'not run'
            report_lines.append(f'{status}: {name}')
    elif all_names:
        for i in sorted(all_names):
            status = 'passed' if all_completed.get(i, False) else 'failed'
            report_lines.append(f'{status}: {all_names[i]}')

    if report_lines:
        passed_n = sum(1 for line in report_lines if line.startswith('passed: '))
        failed_n = sum(1 for line in report_lines if line.startswith('failed: '))
        notrun_n = len(report_lines) - passed_n - failed_n
        report_lines.append(f'cases: {len(report_lines)} ({passed_n} passed, {failed_n} failed, {notrun_n} not run)')
    with open(report_path, 'w', encoding='utf-8') as f:
        if report_lines:
            f.write('\n'.join(report_lines) + '\n')
finally:
    shutil.rmtree(work_dir, ignore_errors=True)

sys.exit(overall_rc)
PY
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
print_cases_report
exit 0
