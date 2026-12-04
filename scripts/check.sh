#!/usr/bin/env bash
set -uo pipefail

REPO_ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
use_sanitize=0
if [[ "${PIKE_SANITIZE:-0}" == "1" ]]; then
  use_sanitize=1
fi
if [[ $# -gt 0 && "$1" == "--sanitize" ]]; then
  use_sanitize=1
  shift
fi

if [[ -n "${PIKE_BUILD_DIR:-}" ]]; then
  BUILD_DIR="${PIKE_BUILD_DIR}"
elif [[ "${use_sanitize}" == "1" ]]; then
  BUILD_DIR="${REPO_ROOT}/build/sanitize"
else
  BUILD_DIR="${REPO_ROOT}/build/dev"
fi
BUILD_TYPE="${PIKE_BUILD_TYPE:-Debug}"
TEST_REPEAT="${PIKE_TEST_REPEAT:-1}"

tmp_log="$(mktemp)"
cleanup() {
  rm -f "${tmp_log}"
}
trap cleanup EXIT

run_quiet_on_pass() {
  if ! "$@" >"${tmp_log}" 2>&1; then
    cat "${tmp_log}" >&2
    exit 1
  fi
}

progress_log() {
  if [[ "${PIKE_PROGRESS:-0}" == "1" ]]; then
    printf '[check] %s\n' "$1" >&2
  fi
}

has_changed_paths() {
  local pathspec="$1"
  if ! command -v git >/dev/null 2>&1 || ! git -C "${REPO_ROOT}" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    return 1
  fi
  if [[ -n "$(git -C "${REPO_ROOT}" diff --name-only HEAD -- "${pathspec}" 2>/dev/null || true)" ]]; then
    return 0
  fi
  if [[ -n "$(git -C "${REPO_ROOT}" status --porcelain -- "${pathspec}" 2>/dev/null || true)" ]]; then
    return 0
  fi
  return 1
}

# L2 local finish gate (no filter args, unless PIKE_SKIP_LINT=1 in CI build/test
# legs): run fail-fast static checks first, then build + changed-only header
# self-containment and cached clang-tidy, then full test suite. Targeted filter
# runs (L1 inner loop) skip full-repo lint sweeps for fast edit-build-test loops.
run_lint=0
if [[ $# -eq 0 && "${PIKE_SKIP_LINT:-0}" != "1" && "${use_sanitize}" != "1" ]]; then
  run_lint=1
fi

if [[ "${run_lint}" == "1" ]]; then
  if has_changed_paths "scripts"; then
    progress_log "script self-tests"
    run_quiet_on_pass python3 "${REPO_ROOT}/scripts/test_architecture_rules.py"
    run_quiet_on_pass python3 "${REPO_ROOT}/scripts/test_bench_live.py"
    run_quiet_on_pass python3 "${REPO_ROOT}/scripts/test_bench_offline.py"
    run_quiet_on_pass python3 "${REPO_ROOT}/scripts/test_check_sh.py"
    run_quiet_on_pass python3 "${REPO_ROOT}/scripts/test_check_tidy.py"
  fi
  progress_log "architecture rules"
  run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_architecture_rules.py"
  if [[ "${PIKE_SKIP_FORMAT_CHECK:-0}" != "1" ]] && (command -v clang-format-19 >/dev/null 2>&1 || command -v clang-format >/dev/null 2>&1); then
    progress_log "clang-format"
    if [[ -n "${CI:-}" ]]; then
      run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_format.py"
    else
      run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_format.py" --fix --changed
    fi
  fi
fi

strip_build_noise() {
  local esc
  esc="$(printf '\033')"
  sed -E "s/${esc}\[[0-9;]*[mK]//g" \
    | grep -v -E '^(\[[0-9]+/[0-9]+\] (Building|Linking|Generating|Running|Automatic|Re-running|Creating|Copying|Updating)|-- |(Configuring|Generating) done|Build files have been written to:|ninja: no work to do\.|ninja: nothing to do|ninja: build stopped:|ninja: [Ee]ntering directory)' \
    || true
}

ALL_RUNTIME_TARGETS=(pike pike_fake_mcp_server pike_fake_mcp_http_server)

run_cmake_build() {
  cmake --build "${BUILD_DIR}" "$@" >"${tmp_log}" 2>&1
  local build_rc=$?
  local build_diag
  build_diag="$(strip_build_noise <"${tmp_log}")"
  if [[ ${build_rc} -ne 0 ]]; then
    if [[ -n "${build_diag//[[:space:]]/}" ]]; then
      printf '%s\n' "${build_diag}" >&2
    else
      cat "${tmp_log}" >&2
    fi
    exit "${build_rc}"
  fi
  if [[ -n "${build_diag//[[:space:]]/}" ]]; then
    printf '%s\n' "${build_diag}"
  fi
}

strip_doctest_flag_prefix() {
  local flag="$1"
  case "${flag}" in
    --dt-*) printf '%s\n' "${flag#--dt-}" ;;
    -dt-*)  printf '%s\n' "${flag#-dt-}" ;;
    --*)    printf '%s\n' "${flag#--}" ;;
    -*)     printf '%s\n' "${flag#-}" ;;
    *)      return 1 ;;
  esac
}

is_doctest_query_only() {
  local arg flag val
  for arg in "$@"; do
    flag="${arg%%=*}"
    val="${arg#*=}"
    if ! flag="$(strip_doctest_flag_prefix "${flag}")"; then
      continue
    fi
    case "${flag}" in
      \?|h|help|v|version|c|count|ltc|list-test-cases|lts|list-test-suites|lr|list-reporters|nr|no-run)
        if [[ "${arg}" != *=* ]]; then
          return 0
        fi
        case "${val}" in
          1|[Tt][Rr][Uu][Ee]|[Oo][Nn]|[Yy][Ee][Ss]) return 0 ;;
        esac
        ;;
    esac
  done
  return 1
}

# 1. Configure if build directory is clean (Clang-first unless CC/CXX are explicitly set).
if [[ ! -f "${BUILD_DIR}/build.ninja" ]]; then
  cmake_cfg_args=(-S "${REPO_ROOT}" -B "${BUILD_DIR}" -G Ninja "-DCMAKE_BUILD_TYPE=${BUILD_TYPE}")
  if [[ -z "${CC:-}" && -z "${CXX:-}" ]] && command -v clang >/dev/null 2>&1 && command -v clang++ >/dev/null 2>&1; then
    cmake_cfg_args+=("-DCMAKE_C_COMPILER=clang" "-DCMAKE_CXX_COMPILER=clang++")
  fi
  if [[ "${use_sanitize}" == "1" ]]; then
    cmake_cfg_args+=("-DPIKE_SANITIZE_ADDRESS=ON" "-DPIKE_SANITIZE_UNDEFINED=ON")
  fi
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
  if [[ "$1" == -* ]]; then
    test_args=("$@")
  elif [[ $# -eq 1 ]]; then
    test_args=("-tc=$1")
  else
    test_args=("-tc=$1" "-sc=$2" "${@:3}")
  fi
fi

# 3. Incremental build (relay warnings on success, noise-stripped errors on failure).
progress_log "build (${BUILD_DIR##*/})"
if [[ $# -eq 0 ]]; then
  run_cmake_build
elif is_doctest_query_only "${test_args[@]}"; then
  run_cmake_build --target pike_tests
else
  # Ninja refreshes the runtime fixtures even when a filtered run matches newly
  # compiled test cases or reaches a fixture through a shared helper.
  run_cmake_build --target pike_tests "${ALL_RUNTIME_TARGETS[@]}"
fi

# Export per-file, PCH-stripped compile_commands.json to repo root for editor/agent tooling.
if [[ "${use_sanitize}" != "1" && -f "${BUILD_DIR}/compile_commands.json" ]]; then
  compdb_src="${BUILD_DIR}/compile_commands.json"
  if [[ -f "${REPO_ROOT}/scripts/check_tidy.py" ]] && command -v python3 >/dev/null 2>&1; then
    if prepared_compdb="$(python3 "${REPO_ROOT}/scripts/check_tidy.py" -p "${BUILD_DIR}" --export-compdb 2>/dev/null)" && [[ -f "${prepared_compdb}" ]]; then
      compdb_src="${prepared_compdb}"
    fi
  fi
  ln -sfn "${compdb_src}" "${REPO_ROOT}/compile_commands.json"
fi

build_dir_uses_clang() {
  local dir="$1"
  if [[ -f "${dir}/CMakeCache.txt" ]]; then
    grep -Eq '^CMAKE_CXX_COMPILER(:[A-Z]+)?=.*clang' "${dir}/CMakeCache.txt"
    return $?
  fi
  if [[ -f "${dir}/compile_commands.json" ]]; then
    grep -q 'clang' "${dir}/compile_commands.json"
    return $?
  fi
  return 1
}

# 4. Changed-file header self-containment and cached clang-tidy checks before
#    the full test suite so lint/complexity regressions fail fast (5-10s).
notes=()
if [[ "${run_lint}" == "1" ]]; then
  if [[ "${PIKE_SKIP_HEADERS_CHECK:-0}" != "1" ]]; then
    progress_log "headers --changed"
    run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_headers.py" -p "${BUILD_DIR}" --changed
  fi
  if [[ "${PIKE_SKIP_TIDY_CHECK:-0}" != "1" ]] && (has_changed_paths "src" || has_changed_paths "include"); then
    has_tidy_bin=0
    if [[ -n "${PIKE_CLANG_TIDY:-}" ]] || command -v clang-tidy-19 >/dev/null 2>&1 || command -v clang-tidy >/dev/null 2>&1; then
      has_tidy_bin=1
    fi
    tidy_build_dir=""
    if [[ -n "${PIKE_CLANG_TIDY_BUILD_DIR:-}" ]]; then
      if [[ -f "${PIKE_CLANG_TIDY_BUILD_DIR}/compile_commands.json" ]]; then
        tidy_build_dir="${PIKE_CLANG_TIDY_BUILD_DIR}"
      fi
    elif [[ -f "${BUILD_DIR}/compile_commands.json" ]] && build_dir_uses_clang "${BUILD_DIR}"; then
      tidy_build_dir="${BUILD_DIR}"
    elif [[ -f "${REPO_ROOT}/build/clang/compile_commands.json" ]]; then
      tidy_build_dir="${REPO_ROOT}/build/clang"
    fi
    if [[ "${has_tidy_bin}" == "1" && -n "${tidy_build_dir}" ]]; then
      progress_log "clang-tidy --changed"
      tidy_cmd=(python3 "${REPO_ROOT}/scripts/check_tidy.py" -p "${tidy_build_dir}" --changed)
      if [[ "${PIKE_PROGRESS:-0}" == "1" ]]; then
        tidy_cmd+=(--progress)
      fi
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

# 5. Run single doctest executable (repeated PIKE_TEST_REPEAT times when set).
progress_log "tests"
if [[ "${use_sanitize}" == "1" && -z "${ASAN_OPTIONS:-}" ]]; then
  export ASAN_OPTIONS="detect_stack_use_after_return=1:strict_string_checks=1:detect_leaks=1"
fi
repeat_count=1
if [[ "${TEST_REPEAT}" =~ ^[1-9][0-9]*$ ]]; then
  repeat_count="${TEST_REPEAT}"
fi

for ((iter = 1; iter <= repeat_count; ++iter)); do
  "${BUILD_DIR}/pike_tests" "${test_args[@]}" >"${tmp_log}" 2>&1
  test_rc=$?
  if [[ ${test_rc} -ne 0 ]]; then
    if [[ ${repeat_count} -gt 1 ]]; then
      printf 'FAIL: pike_tests failed on repeat %d/%d\n' "${iter}" "${repeat_count}" >&2
    fi
    grep -v -E '^(\[doctest\] doctest version|\[doctest\] run with "--help")' "${tmp_log}" >&2 || cat "${tmp_log}" >&2
    exit "${test_rc}"
  fi
done

tc_line="$(grep -E '^\[doctest\] test cases:' "${tmp_log}" | tail -n 1 || true)"
as_line="$(grep -E '^\[doctest\] assertions:' "${tmp_log}" | tail -n 1 || true)"

# 6. Single-line summary on success.
tc_total="$(awk -F: '{print $2}' <<<"${tc_line}" | awk -F'|' '{gsub(/[^0-9]/, "", $1); print $1}')"
tc_passed="$(awk -F'|' '{gsub(/[^0-9]/, "", $2); print $2}' <<<"${tc_line}")"
as_total="$(awk -F: '{print $2}' <<<"${as_line}" | awk -F'|' '{gsub(/[^0-9]/, "", $1); print $1}')"
as_passed="$(awk -F'|' '{gsub(/[^0-9]/, "", $2); print $2}' <<<"${as_line}")"

summary="PASS: pike_tests (${tc_passed:-0}/${tc_total:-0} test cases, ${as_passed:-0}/${as_total:-0} assertions)"
if [[ "${use_sanitize}" == "1" ]]; then
  summary="${summary} [sanitize]"
fi
if [[ ${repeat_count} -gt 1 ]]; then
  summary="${summary} [${repeat_count}x]"
fi
if [[ $# -gt 0 ]]; then
  summary="${summary} [filter: $*]"
fi
printf '%s\n' "${summary}"
for note in "${notes[@]}"; do
  printf '%s\n' "${note}"
done
exit 0
