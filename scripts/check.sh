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
if [[ $# -eq 0 && "${PIKE_SKIP_LINT:-0}" != "1" ]]; then
  run_lint=1
fi

if [[ "${run_lint}" == "1" ]]; then
  if has_changed_paths "scripts"; then
    progress_log "script self-tests"
    run_quiet_on_pass python3 "${REPO_ROOT}/scripts/test_architecture_rules.py"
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

file_stamp() {
  stat -c '%i:%s:%y' "$1" 2>/dev/null || true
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

# Inspect which runtime binaries (pike, pike_fake_mcp_server,
# pike_fake_mcp_http_server) are needed by the test cases matched by "$@".
# Fails closed (returns all three targets) on any probe error or ambiguity.
detect_runtime_targets() {
  local bin="${BUILD_DIR}/pike_tests"
  if [[ ! -x "${bin}" ]]; then
    return 1
  fi
  if is_doctest_query_only "$@"; then
    return 0
  fi

  local probe_args=()
  local arg flag
  for arg in "$@"; do
    flag="${arg%%=*}"
    if ! flag="$(strip_doctest_flag_prefix "${flag}")"; then
      probe_args+=("${arg}")
      continue
    fi
    case "${flag}" in
      o|out|r|reporters) continue ;;
      *) probe_args+=("${arg}") ;;
    esac
  done
  probe_args+=(--list-test-cases --reporters=xml)

  local xml_out
  if ! xml_out="$("${bin}" "${probe_args[@]}" 2>/dev/null)"; then
    printf '%s\n' "${ALL_RUNTIME_TARGETS[*]}"
    return 0
  fi
  if [[ "${xml_out}" != *"<doctest "* ]]; then
    printf '%s\n' "${ALL_RUNTIME_TARGETS[*]}"
    return 0
  fi

  local test_headers=""
  if [[ -d "${REPO_ROOT}/tests" ]]; then
    test_headers="$(find "${REPO_ROOT}/tests" -type f \( -name '*.hpp' -o -name '*.h' \) 2>/dev/null || true)"
  fi

  PIKE_REPO_ROOT="${REPO_ROOT}" PIKE_TEST_HEADERS="${test_headers}" awk '
    function try_enqueue(cand,    dummy, rc) {
      if (cand in visited) return 1
      rc = (getline dummy < cand)
      if (rc >= 0) {
        close(cand)
        visited[cand] = 1
        queue[++q_tail] = cand
        return 1
      }
      return 0
    }
    function resolve_include(cur, inc,    dir, i, h) {
      dir = cur
      if (dir ~ /\//) {
        sub(/\/[^\/]*$/, "", dir)
      } else {
        dir = "."
      }
      if (try_enqueue(dir "/" inc)) return
      if (try_enqueue(repo_root "/tests/support/" inc)) return
      if (try_enqueue(repo_root "/tests/cli/" inc)) return
      if (try_enqueue(repo_root "/tests/" inc)) return
      for (i = 1; i <= header_count; i++) {
        h = headers[i]
        if (length(h) > length(inc) && substr(h, length(h) - length(inc)) == ("/" inc)) {
          try_enqueue(h)
        }
      }
    }
    function enqueue_cmake_helpers(cmake_path,    line, in_tests, n, i, tok, full, rc) {
      rc = (getline line < cmake_path)
      if (rc < 0) return
      in_tests = 0
      while (rc > 0) {
        sub(/#.*/, "", line)
        if (!in_tests && line ~ /add_executable[ \t]*\([ \t]*pike_tests([ \t]|$)/) {
          in_tests = 1
          sub(/.*add_executable[ \t]*\([ \t]*pike_tests/, "", line)
        }
        if (in_tests) {
          if (index(line, ")") > 0) {
            sub(/\).*/, "", line)
            in_tests = 0
          }
          n = split(line, toks, /[ \t]+/)
          for (i = 1; i <= n; i++) {
            tok = toks[i]
            if (tok ~ /\.cpp$/ && tok !~ /Test\.cpp$/) {
              full = (tok ~ /^\//) ? tok : (repo_root "/" tok)
              if (!(full in visited)) {
                visited[full] = 1
                queue[++q_tail] = full
              }
            }
          }
        }
        rc = (getline line < cmake_path)
      }
      close(cmake_path)
    }
    BEGIN {
      repo_root = ENVIRON["PIKE_REPO_ROOT"]
      header_count = split(ENVIRON["PIKE_TEST_HEADERS"], headers, /\n/)
      apos = sprintf("%c", 39)
      q_tail = 0
      fail_closed = 0
    }
    /<TestCase / {
      if (match($0, /filename="[^"]*"/)) {
        f = substr($0, RSTART + 10, RLENGTH - 11)
        gsub(/&quot;/, "\"", f)
        gsub(/&apos;/, apos, f)
        gsub(/&lt;/, "<", f)
        gsub(/&gt;/, ">", f)
        gsub(/&amp;/, "\\&", f)
        if (!(f in visited)) {
          visited[f] = 1
          queue[++q_tail] = f
        }
      } else {
        fail_closed = 1
      }
    }
    END {
      if (fail_closed) {
        print "pike pike_fake_mcp_server pike_fake_mcp_http_server"
        exit 0
      }
      if (q_tail == 0) {
        exit 0
      }
      enqueue_cmake_helpers(repo_root "/CMakeLists.txt")
      need_pike = 0
      need_mcp = 0
      need_mcp_http = 0
      for (q_head = 1; q_head <= q_tail; q_head++) {
        cur = queue[q_head]
        rc = (getline line < cur)
        if (rc < 0) {
          fail_closed = 1
          break
        }
        while (rc > 0) {
          if (index(line, "PIKE_E2E_PIKE_BIN") > 0) need_pike = 1
          if (index(line, "PIKE_FAKE_MCP_SERVER_BIN") > 0) need_mcp = 1
          if (index(line, "PIKE_FAKE_MCP_HTTP_SERVER_BIN") > 0) need_mcp_http = 1
          if (line ~ /^[ \t]*#[ \t]*include[ \t]*"[^"]+"/) {
            inc = line
            sub(/^[ \t]*#[ \t]*include[ \t]*"/, "", inc)
            sub(/".*/, "", inc)
            resolve_include(cur, inc)
          }
          rc = (getline line < cur)
        }
        close(cur)
        if (need_pike && need_mcp && need_mcp_http) break
      }
      if (fail_closed) {
        print "pike pike_fake_mcp_server pike_fake_mcp_http_server"
        exit 0
      }
      out = ""
      if (need_pike) out = (out == "" ? "pike" : out " pike")
      if (need_mcp) out = (out == "" ? "pike_fake_mcp_server" : out " pike_fake_mcp_server")
      if (need_mcp_http) out = (out == "" ? "pike_fake_mcp_http_server" : out " pike_fake_mcp_http_server")
      if (out != "") print out
    }
  ' <<<"${xml_out}"
}

# 1. Configure if build directory is clean (Clang-first unless CC/CXX are explicitly set).
if [[ ! -f "${BUILD_DIR}/build.ninja" ]]; then
  cmake_cfg_args=(-S "${REPO_ROOT}" -B "${BUILD_DIR}" -G Ninja "-DCMAKE_BUILD_TYPE=${BUILD_TYPE}")
  if [[ -z "${CC:-}" && -z "${CXX:-}" ]] && command -v clang >/dev/null 2>&1 && command -v clang++ >/dev/null 2>&1; then
    cmake_cfg_args+=("-DCMAKE_C_COMPILER=clang" "-DCMAKE_CXX_COMPILER=clang++")
  fi
  cmake "${cmake_cfg_args[@]}" >"${tmp_log}" 2>&1
  cfg_rc=$?
  if [[ ${cfg_rc} -ne 0 ]]; then
    strip_build_noise <"${tmp_log}" >&2
    exit "${cfg_rc}"
  fi
fi

# 2. Map positional filter args to doctest -tc / -sc flags before building so
#    targeted runs can avoid relinking `pike` when matched tests are unit-only.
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
  # Full finish gate / CI: build all targets (pike, pike_tests, fixture servers) in parallel.
  run_cmake_build
else
  pre_targets=()
  pre_detected=0
  pre_stamp=""
  if [[ -x "${BUILD_DIR}/pike_tests" ]]; then
    pre_stamp="$(file_stamp "${BUILD_DIR}/pike_tests")"
    if pre_out="$(detect_runtime_targets "${test_args[@]}")"; then
      pre_detected=1
      if [[ -n "${pre_out}" ]]; then
        read -r -a pre_targets <<<"${pre_out}"
      fi
    fi
  fi

  build_targets=(pike_tests)
  if [[ ${#pre_targets[@]} -gt 0 ]]; then
    build_targets+=("${pre_targets[@]}")
  fi
  run_cmake_build --target "${build_targets[@]}"

  # Re-check against the freshly built pike_tests whenever it was created or
  # rebuilt and not all runtime targets were already built, so newly added or
  # renamed E2E/MCP tests never run against a stale binary.
  post_stamp="$(file_stamp "${BUILD_DIR}/pike_tests")"
  if [[ "${pre_detected}" != "1" || "${post_stamp}" != "${pre_stamp}" ]] \
     && [[ ${#pre_targets[@]} -lt ${#ALL_RUNTIME_TARGETS[@]} ]]; then
    post_out="$(detect_runtime_targets "${test_args[@]}" || printf '%s\n' "${ALL_RUNTIME_TARGETS[*]}")"
    missing_targets=()
    if [[ -n "${post_out}" ]]; then
      read -r -a post_targets <<<"${post_out}"
      for target in "${post_targets[@]}"; do
        already=0
        if [[ ${#pre_targets[@]} -gt 0 ]]; then
          for prev in "${pre_targets[@]}"; do
            if [[ "${target}" == "${prev}" ]]; then
              already=1
              break
            fi
          done
        fi
        if [[ "${already}" == "0" ]]; then
          missing_targets+=("${target}")
        fi
      done
    fi
    if [[ ${#missing_targets[@]} -gt 0 ]]; then
      run_cmake_build --target "${missing_targets[@]}"
    fi
  fi
fi

# Export compile_commands.json to repo root for editor/agent tooling.
if [[ -f "${BUILD_DIR}/compile_commands.json" ]]; then
  ln -sfn "${BUILD_DIR}/compile_commands.json" "${REPO_ROOT}/compile_commands.json"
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
      if [[ "${PIKE_PROGRESS:-0}" == "1" ]]; then
        if ! python3 "${REPO_ROOT}/scripts/check_tidy.py" -p "${tidy_build_dir}" --changed --progress >"${tmp_log}"; then
          cat "${tmp_log}" >&2
          exit 1
        fi
      else
        run_quiet_on_pass python3 "${REPO_ROOT}/scripts/check_tidy.py" -p "${tidy_build_dir}" --changed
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
