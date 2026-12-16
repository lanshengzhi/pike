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
trap 'rm -f "${tmp_log}"' EXIT

run_quiet_on_pass() {
  if ! "$@" >"${tmp_log}" 2>&1; then
    cat "${tmp_log}" >&2
    exit 1
  fi
}

progress_log() {
  [[ "${PIKE_PROGRESS:-0}" == "1" ]] && printf '[check] %s\n' "$1" >&2 || true
}

has_changed_paths() {
  local p="$1"
  command -v git >/dev/null 2>&1 && git -C "${REPO_ROOT}" rev-parse --is-inside-work-tree >/dev/null 2>&1 || return 1
  [[ -n "$(git -C "${REPO_ROOT}" diff --name-only HEAD -- "${p}" 2>/dev/null || true)" ]] \
    || [[ -n "$(git -C "${REPO_ROOT}" status --porcelain -- "${p}" 2>/dev/null || true)" ]]
}

strip_build_noise() {
  local esc; esc="$(printf '\033')"
  sed -E "s/${esc}\[[0-9;]*[mK]//g" \
    | grep -v -E '^(\[[0-9]+/[0-9]+\] (Building|Linking|Generating|Running|Automatic|Re-running|Creating|Copying|Updating)|-- |(Configuring|Generating) done|Build files have been written to:|ninja: no work to do\.|ninja: nothing to do|ninja: build stopped:|ninja: [Ee]ntering directory)' \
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

build_dir_uses_clang() {
  local dir="$1"
  if [[ -f "${dir}/CMakeCache.txt" ]]; then
    grep -Eq '^CMAKE_CXX_COMPILER(:[A-Z]+)?=.*clang' "${dir}/CMakeCache.txt"
  elif [[ -f "${dir}/compile_commands.json" ]]; then
    grep -q 'clang' "${dir}/compile_commands.json"
  else
    return 1
  fi
}

# L2 local finish gate (no filter args, unless PIKE_SKIP_LINT=1 or --sanitize).
run_lint=0
[[ $# -eq 0 && "${PIKE_SKIP_LINT:-0}" != "1" && "${use_sanitize}" != "1" ]] && run_lint=1

if [[ "${run_lint}" == "1" ]]; then
  if has_changed_paths "scripts"; then
    progress_log "script self-tests"
    run_quiet_on_pass python3 -m unittest discover -s "${REPO_ROOT}/scripts" -p 'test_*.py'
  fi
  progress_log "architecture rules"
  run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_architecture_rules.py"
  if [[ "${PIKE_SKIP_FORMAT_CHECK:-0}" != "1" ]] && (command -v clang-format-23 >/dev/null 2>&1 || command -v clang-format >/dev/null 2>&1); then
    progress_log "clang-format"
    if [[ -n "${CI:-}" ]]; then
      run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_format.py"
    else
      run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_format.py" --fix --changed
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

# 4. Changed-file header self-containment and cached clang-tidy checks.
notes=()
if [[ "${run_lint}" == "1" ]]; then
  if [[ "${PIKE_SKIP_HEADERS_CHECK:-0}" != "1" ]]; then
    progress_log "headers --changed"
    run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_headers.py" -p "${BUILD_DIR}" --changed
  fi
  if [[ "${PIKE_SKIP_TIDY_CHECK:-0}" != "1" ]] && (has_changed_paths "src" || has_changed_paths "include"); then
    has_tidy_bin=0
    if [[ -n "${PIKE_CLANG_TIDY:-}" ]] || command -v clang-tidy-23 >/dev/null 2>&1 || command -v clang-tidy >/dev/null 2>&1; then
      has_tidy_bin=1
    fi
    tidy_build_dir=""
    if [[ -n "${PIKE_CLANG_TIDY_BUILD_DIR:-}" && -f "${PIKE_CLANG_TIDY_BUILD_DIR}/compile_commands.json" ]]; then
      tidy_build_dir="${PIKE_CLANG_TIDY_BUILD_DIR}"
    elif [[ -f "${BUILD_DIR}/compile_commands.json" ]] && build_dir_uses_clang "${BUILD_DIR}"; then
      tidy_build_dir="${BUILD_DIR}"
    elif [[ -f "${REPO_ROOT}/build/clang/compile_commands.json" ]]; then
      tidy_build_dir="${REPO_ROOT}/build/clang"
    fi
    if [[ "${has_tidy_bin}" == "1" && -n "${tidy_build_dir}" ]]; then
      progress_log "clang-tidy --changed"
      tidy_cmd=(python3 "${REPO_ROOT}/scripts/check_tidy.py" -p "${tidy_build_dir}" --changed)
      [[ "${PIKE_PROGRESS:-0}" == "1" ]] && tidy_cmd+=(--progress)
      if ! "${tidy_cmd[@]}" >"${tmp_log}"; then
        cat "${tmp_log}" >&2
        exit 1
      fi
    elif [[ "${has_tidy_bin}" == "0" ]]; then
      notes+=("NOTE: skipped clang-tidy --changed (clang-tidy not found)")
    else
      notes+=("NOTE: skipped clang-tidy --changed (${BUILD_DIR} is not a Clang build; recreate with: rm -rf build/dev && cmake --preset dev)")
    fi
  fi
fi

is_doctest_sharding_blocked() {
  local arg flag
  for arg in "$@"; do
    flag="${arg%%=*}"
    case "${flag}" in
      --dt-*) flag="${flag#--dt-}" ;;
      -dt-*)  flag="${flag#-dt-}" ;;
      --*)    flag="${flag#--}" ;;
      -*)     flag="${flag#-}" ;;
      *)      continue ;;
    esac
    case "${flag}" in
      f|first|l|last|o|out|r|reporters|d|duration|aa|abort-after|ob|order-by|ni|no-intro|nv|no-version)
        return 0 ;;
    esac
  done
  return 1
}

run_pike_tests_once() {
  local bin="$1" jobs="$2"
  shift 2
  if [[ "${jobs}" -le 1 ]] || ! command -v python3 >/dev/null 2>&1 \
     || is_doctest_query_only "$@" || is_doctest_sharding_blocked "$@"; then
    "${bin}" "$@" >"${tmp_log}" 2>&1
    return $?
  fi
  python3 - "${bin}" "${jobs}" "$@" >"${tmp_log}" 2>&1 <<'PY'
from concurrent.futures import ThreadPoolExecutor
import re, subprocess, sys

bin_path, jobs = sys.argv[1], max(1, int(sys.argv[2]))
extra = sys.argv[3:]
cnt = subprocess.run([bin_path, *extra, '--count'], capture_output=True, text=True)
m = re.search(r'unskipped test cases passing the current filters:\s*(\d+)', cnt.stdout) if cnt.returncode == 0 else None
total = int(m.group(1)) if m else 0
if total < 16:
    res = subprocess.run([bin_path, *extra])
    sys.exit(res.returncode)

n_chunks = min(total, jobs * 6)
chunk_size = (total + n_chunks - 1) // n_chunks
ranges = [(i + 1, min(total, i + chunk_size)) for i in range(0, total, chunk_size)]

def run_shard(rng):
    first, last = rng
    return subprocess.run([bin_path, *extra, f'--first={first}', f'--last={last}'], capture_output=True, text=True)

as_total = as_passed = 0
first_fail_rc = 0
with ThreadPoolExecutor(max_workers=jobs) as pool:
    for res in pool.map(run_shard, ranges):
        if res.returncode != 0:
            if first_fail_rc == 0:
                first_fail_rc = res.returncode
            if res.stdout:
                sys.stdout.write(res.stdout)
            if res.stderr:
                sys.stderr.write(res.stderr)
            continue
        ma = re.search(r'\[doctest\] assertions:\s*(\d+)\s*\|\s*(\d+)\s*passed', res.stdout)
        if ma:
            as_total += int(ma.group(1))
            as_passed += int(ma.group(2))

if first_fail_rc != 0:
    sys.exit(first_fail_rc)
print(f'[doctest] test cases: {total} | {total} passed | 0 failed | 0 skipped')
print(f'[doctest] assertions: {as_total} | {as_passed} passed | 0 failed |')
PY
}

# 5. Run single doctest executable (sharded across physical cores for large suites).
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

for ((iter = 1; iter <= repeat_count; ++iter)); do
  run_pike_tests_once "${BUILD_DIR}/pike_tests" "${test_jobs}" "${test_args[@]}"
  test_rc=$?
  if [[ ${test_rc} -ne 0 ]]; then
    [[ ${repeat_count} -gt 1 ]] && printf 'FAIL: pike_tests failed on repeat %d/%d\n' "${iter}" "${repeat_count}" >&2
    grep -v -E '^(\[doctest\] doctest version|\[doctest\] run with "--help")' "${tmp_log}" >&2 || cat "${tmp_log}" >&2
    exit "${test_rc}"
  fi
done

# 6. Single-line summary on success.
read -r tc_total tc_passed as_total as_passed < <(awk -F'[:|]' '
  /^\[doctest\] test cases:/ { gsub(/[^0-9]/,"",$2); gsub(/[^0-9]/,"",$3); tt=$2; tp=$3 }
  /^\[doctest\] assertions:/ { gsub(/[^0-9]/,"",$2); gsub(/[^0-9]/,"",$3); at=$2; ap=$3 }
  END { printf "%d %d %d %d\n", tt+0, tp+0, at+0, ap+0 }
' "${tmp_log}")

summary="PASS: pike_tests (${tc_passed}/${tc_total} test cases, ${as_passed}/${as_total} assertions)"
[[ "${use_sanitize}" == "1" ]] && summary+=" [sanitize]"
[[ ${repeat_count} -gt 1 ]] && summary+=" [${repeat_count}x]"
[[ $# -gt 0 ]] && summary+=" [filter: $*]"
printf '%s\n' "${summary}"
for note in "${notes[@]}"; do printf '%s\n' "${note}"; done
exit 0
