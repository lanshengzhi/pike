#!/usr/bin/env bash
set -uo pipefail

REPO_ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${PIKE_BUILD_DIR:-${REPO_ROOT}/build/dev}"
BUILD_TYPE="${PIKE_BUILD_TYPE:-Debug}"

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

# Full verification mode (no filter args, including CI): run all self-tests and
# full-repo variant, architecture, and formatting gates. Targeted filter runs
# skip full-repo lint sweeps to keep edit-build-test latency sub-second.
if [[ $# -eq 0 ]]; then
  run_quiet_on_pass python3 "${REPO_ROOT}/scripts/test_variant_visitors.py"
  run_quiet_on_pass python3 "${REPO_ROOT}/scripts/test_architecture_rules.py"
  run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_variant_visitors.py"
  run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_architecture_rules.py"
  if [[ "${PIKE_SKIP_FORMAT_CHECK:-0}" != "1" ]] && (command -v clang-format-19 >/dev/null 2>&1 || command -v clang-format >/dev/null 2>&1); then
    run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_format.py"
  fi
fi

strip_build_noise() {
  grep -v -E '^(\[[0-9]+/[0-9]+\] (Building|Linking|Generating|Running|Automatic|Re-running)|-- |ninja: no work to do\.|ninja: build stopped:|ninja: Entering directory)' || true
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

# 2. Incremental build (quiet on success, noise-stripped errors on failure).
cmake --build "${BUILD_DIR}" >"${tmp_log}" 2>&1
build_rc=$?
if [[ ${build_rc} -ne 0 ]]; then
  filtered="$(strip_build_noise <"${tmp_log}")"
  if [[ -n "${filtered}" ]]; then
    printf '%s\n' "${filtered}" >&2
  else
    cat "${tmp_log}" >&2
  fi
  exit "${build_rc}"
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

# 4. Run single doctest executable.
"${BUILD_DIR}/pike_tests" "${test_args[@]}" >"${tmp_log}" 2>&1
test_rc=$?

if [[ ${test_rc} -ne 0 ]]; then
  grep -v -E '^(\[doctest\] doctest version|\[doctest\] run with "--help")' "${tmp_log}" >&2 || cat "${tmp_log}" >&2
  exit "${test_rc}"
fi

# 5. Single-line summary on success.
tc_line="$(grep -E '^\[doctest\] test cases:' "${tmp_log}" | tail -n 1 || true)"
as_line="$(grep -E '^\[doctest\] assertions:' "${tmp_log}" | tail -n 1 || true)"

tc_total="$(awk -F: '{print $2}' <<<"${tc_line}" | awk -F'|' '{gsub(/[^0-9]/, "", $1); print $1}')"
tc_passed="$(awk -F'|' '{gsub(/[^0-9]/, "", $2); print $2}' <<<"${tc_line}")"
as_total="$(awk -F: '{print $2}' <<<"${as_line}" | awk -F'|' '{gsub(/[^0-9]/, "", $1); print $1}')"
as_passed="$(awk -F'|' '{gsub(/[^0-9]/, "", $2); print $2}' <<<"${as_line}")"

summary="PASS: pike_tests (${tc_passed:-0}/${tc_total:-0} test cases, ${as_passed:-0}/${as_total:-0} assertions)"
if [[ $# -gt 0 ]]; then
  summary="${summary} [filter: $*]"
fi
printf '%s\n' "${summary}"
exit 0
