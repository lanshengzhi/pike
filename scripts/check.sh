#!/usr/bin/env bash
set -uo pipefail

REPO_ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${PIKE_BUILD_DIR:-${REPO_ROOT}/build/dev}"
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
# legs): run fail-fast static checks first, then build + test, then changed-only
# header self-containment and clang-tidy. Targeted filter runs (L1 inner loop)
# skip full-repo lint sweeps to keep edit-build-test latency sub-second.
run_lint=0
if [[ $# -eq 0 && "${PIKE_SKIP_LINT:-0}" != "1" ]]; then
  run_lint=1
fi

if [[ "${run_lint}" == "1" ]]; then
  if has_changed_paths "scripts"; then
    run_quiet_on_pass python3 "${REPO_ROOT}/scripts/test_variant_visitors.py"
    run_quiet_on_pass python3 "${REPO_ROOT}/scripts/test_architecture_rules.py"
    run_quiet_on_pass python3 "${REPO_ROOT}/scripts/test_pi_parity.py"
  fi
  run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_variant_visitors.py"
  run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_architecture_rules.py"
  run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_pi_parity.py"
  if [[ "${PIKE_SKIP_FORMAT_CHECK:-0}" != "1" ]] && (command -v clang-format-19 >/dev/null 2>&1 || command -v clang-format >/dev/null 2>&1); then
    run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_format.py"
  fi
fi

strip_build_noise() {
  local esc
  esc="$(printf '\033')"
  sed -E "s/${esc}\[[0-9;]*[mK]//g" \
    | grep -v -E '^(\[[0-9]+/[0-9]+\] (Building|Linking|Generating|Running|Automatic|Re-running|Creating|Copying|Updating)|-- |(Configuring|Generating) done|Build files have been written to:|ninja: no work to do\.|ninja: nothing to do|ninja: build stopped:|ninja: [Ee]ntering directory)' \
    || true
}

# 1. Configure if build directory is clean.
if [[ ! -f "${BUILD_DIR}/build.ninja" ]]; then
  cmake -S "${REPO_ROOT}" -B "${BUILD_DIR}" -G Ninja \
    -DCMAKE_BUILD_TYPE="${BUILD_TYPE}" >"${tmp_log}" 2>&1
  cfg_rc=$?
  if [[ ${cfg_rc} -ne 0 ]]; then
    strip_build_noise <"${tmp_log}" >&2
    exit "${cfg_rc}"
  fi
fi

# 2. Incremental build (relay warnings on success, noise-stripped errors on failure).
cmake --build "${BUILD_DIR}" >"${tmp_log}" 2>&1
build_rc=$?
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

# Export compile_commands.json to repo root for editor/agent tooling.
if [[ -f "${BUILD_DIR}/compile_commands.json" ]]; then
  ln -sfn "${BUILD_DIR}/compile_commands.json" "${REPO_ROOT}/compile_commands.json"
fi

# 3. Map positional filter args to doctest -tc / -sc flags.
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

# 4. Run single doctest executable (repeated PIKE_TEST_REPEAT times when set).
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

# 5. Changed-file header self-containment and clang-tidy checks (L2 finish).
notes=()
if [[ "${run_lint}" == "1" ]]; then
  if [[ "${PIKE_SKIP_HEADERS_CHECK:-0}" != "1" ]]; then
    run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_headers.py" -p "${BUILD_DIR}" --changed
  fi
  if [[ "${PIKE_SKIP_TIDY_CHECK:-0}" != "1" ]] && has_changed_paths "src"; then
    tidy_build_dir="${PIKE_CLANG_TIDY_BUILD_DIR:-${REPO_ROOT}/build/clang}"
    has_tidy_bin=0
    if [[ -n "${PIKE_CLANG_TIDY:-}" ]] || command -v clang-tidy-19 >/dev/null 2>&1 || command -v clang-tidy >/dev/null 2>&1; then
      has_tidy_bin=1
    fi
    if [[ "${has_tidy_bin}" == "1" && -f "${tidy_build_dir}/compile_commands.json" ]]; then
      run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_tidy.py" -p "${tidy_build_dir}" --changed
    elif [[ "${has_tidy_bin}" == "0" ]]; then
      notes+=("NOTE: skipped clang-tidy --changed (clang-tidy not found)")
    else
      notes+=("NOTE: skipped clang-tidy --changed (configure ${tidy_build_dir} with CC=clang CXX=clang++ cmake -S . -B build/clang -G Ninja -DCMAKE_BUILD_TYPE=Debug)")
    fi
  fi
fi

# 6. Single-line summary on success.
tc_total="$(awk -F: '{print $2}' <<<"${tc_line}" | awk -F'|' '{gsub(/[^0-9]/, "", $1); print $1}')"
tc_passed="$(awk -F'|' '{gsub(/[^0-9]/, "", $2); print $2}' <<<"${tc_line}")"
as_total="$(awk -F: '{print $2}' <<<"${as_line}" | awk -F'|' '{gsub(/[^0-9]/, "", $1); print $1}')"
as_passed="$(awk -F'|' '{gsub(/[^0-9]/, "", $2); print $2}' <<<"${as_line}")"

summary="PASS: pike_tests (${tc_passed:-0}/${tc_total:-0} test cases, ${as_passed:-0}/${as_total:-0} assertions)"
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
