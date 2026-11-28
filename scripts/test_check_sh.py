#!/usr/bin/env python3
"""Self-tests for scripts/check.sh L1 targeted build-target selection."""
import os
import pathlib
import shutil
import stat
import subprocess
import sys
import tempfile

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
CHECK_SH = REPO_ROOT / "scripts" / "check.sh"


def _write_executable(path: pathlib.Path, content: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


def _setup_sandbox(tmp: pathlib.Path) -> tuple[pathlib.Path, pathlib.Path, pathlib.Path]:
    """Create a minimal fake repo + fake cmake + fake pike_tests in tmp."""
    repo = tmp / "repo"
    (repo / "scripts").mkdir(parents=True)
    shutil.copy2(CHECK_SH, repo / "scripts" / "check.sh")
    (repo / "build" / "dev").mkdir(parents=True)
    (repo / "build" / "dev" / "build.ninja").write_text("# fake\n", encoding="utf-8")

    # Minimal CMakeLists.txt matching pike's structure.
    (repo / "CMakeLists.txt").write_text(
        "add_executable(pike_tests\n"
        "  tests/test_main.cpp\n"
        "  tests/support/UnitTest.cpp\n"
        "  tests/cli/DirectE2ETest.cpp\n"
        "  tests/cli/HeaderE2ETest.cpp\n"
        "  tests/tools/McpOnlyTest.cpp\n"
        "  tests/cli/HttpMcpTest.cpp\n"
        ")\n",
        encoding="utf-8",
    )

    # Synthetic test sources + transitive headers.
    files = {
        "tests/test_main.cpp": "#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN\n",
        "tests/support/UnitTest.cpp": 'TEST_CASE("Unit: pure logic") {}\n',
        "tests/cli/PikeE2ERunner.hpp": "inline const char* kBin = PIKE_E2E_PIKE_BIN;\n",
        "tests/cli/DirectE2ETest.cpp": (
            'TEST_CASE("Direct E2E: spawns binary") { (void)PIKE_E2E_PIKE_BIN; }\n'
        ),
        "tests/cli/HeaderE2ETest.cpp": (
            '#include "PikeE2ERunner.hpp"\n'
            'TEST_CASE("--list-models without E2E in name") {}\n'
        ),
        "tests/tools/McpOnlyTest.cpp": (
            'TEST_CASE("McpHost: stdio only") { (void)PIKE_FAKE_MCP_SERVER_BIN; }\n'
        ),
        "tests/cli/HttpMcpTest.cpp": (
            '#include "PikeE2ERunner.hpp"\n'
            'TEST_CASE("Print HTTP MCP") { (void)PIKE_FAKE_MCP_HTTP_SERVER_BIN; }\n'
        ),
    }
    for rel, content in files.items():
        p = repo / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content, encoding="utf-8")

    bin_dir = tmp / "fake-bin"
    bin_dir.mkdir(parents=True)
    log_file = tmp / "calls.log"

    # Fake cmake records every `--build` invocation and can optionally swap
    # pike_tests when FAKE_CMAKE_REBUILD_SRC is set (simulating a rebuild that
    # adds a newly matched E2E test).
    _write_executable(
        bin_dir / "cmake",
        f"""#!/usr/bin/env bash
set -euo pipefail
printf 'cmake:%s\\n' "$*" >>"{log_file}"
if [[ "${{1:-}}" == "--build" ]]; then
  if [[ -n "${{FAKE_CMAKE_REBUILD_SRC:-}}" ]] && [[ " $* " == *" pike_tests "* || " $* " != *" --target "* ]]; then
    cp "${{FAKE_CMAKE_REBUILD_SRC}}" "{repo}/build/dev/pike_tests"
    chmod +x "{repo}/build/dev/pike_tests"
    # Bump mtime so stat stamp always changes even within fast sub-millisecond ops
    printf '\\n# rebuilt\\n' >>"{repo}/build/dev/pike_tests"
  fi
fi
""",
    )

    return repo, bin_dir, log_file


def _install_fake_pike_tests(
    path: pathlib.Path,
    log_file: pathlib.Path,
    cases_by_filter: dict[str, list[tuple[str, str]]],
    *,
    fail_probe: bool = False,
    non_xml_probe: bool = False,
) -> None:
    """Write a fake pike_tests executable implementing -ltc --reporters=xml."""
    import json

    cases_json = json.dumps(cases_by_filter)
    script = f"""#!/usr/bin/env python3
import json, pathlib, sys

log = pathlib.Path({str(log_file)!r})
args = sys.argv[1:]
with log.open("a", encoding="utf-8") as f:
    f.write("pike_tests:" + " ".join(args) + "\\n")

cases_by_filter = json.loads({cases_json!r})

if "--list-test-cases" in args and "--reporters=xml" in args:
    if {fail_probe!r}:
        sys.exit(2)
    if {non_xml_probe!r}:
        print("not xml output")
        sys.exit(0)
    # Fail loudly if probe leaked user --out=... flag!
    for a in args:
        if a.startswith("--out=") or a.startswith("-o="):
            sys.exit(99)
    tc = ""
    for a in args:
        if a.startswith("-tc="):
            tc = a[4:]
    matched = cases_by_filter.get(tc, cases_by_filter.get("*", []))
    print('<?xml version="1.0" encoding="UTF-8"?>')
    print('<doctest binary="./build/dev/pike_tests" version="2.5.3">')
    for name, filename in matched:
        print(f'  <TestCase name="{{name}}" filename="{{filename}}" line="1" skipped="false"/>')
    print('</doctest>')
    sys.exit(0)

# Simulated test run
print("[doctest] test cases: 1 | 1 passed | 0 failed | 0 skipped")
print("[doctest] assertions: 2 | 2 passed | 0 failed |")
sys.exit(0)
"""
    _write_executable(path, script)


def _run_check(
    repo: pathlib.Path,
    bin_dir: pathlib.Path,
    log_file: pathlib.Path,
    args: list[str],
    extra_env: dict[str, str] | None = None,
) -> tuple[subprocess.CompletedProcess[str], list[str]]:
    if log_file.exists():
        log_file.unlink()
    env = os.environ.copy()
    env["PATH"] = f"{bin_dir}:{env['PATH']}"
    env["PIKE_SKIP_LINT"] = "1"
    if extra_env:
        env.update(extra_env)
    proc = subprocess.run(
        [str(repo / "scripts" / "check.sh"), *args],
        cwd=repo,
        env=env,
        capture_output=True,
        text=True,
    )
    calls = log_file.read_text(encoding="utf-8").splitlines() if log_file.exists() else []
    return proc, calls


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="pike-check-sh-test-") as tmp_str:
        tmp = pathlib.Path(tmp_str)
        repo, bin_dir, log_file = _setup_sandbox(tmp)
        pike_tests = repo / "build" / "dev" / "pike_tests"

        cases = {
            "Unit*": [("Unit: pure logic", str(repo / "tests/support/UnitTest.cpp"))],
            "Direct*": [("Direct E2E: spawns binary", str(repo / "tests/cli/DirectE2ETest.cpp"))],
            "*list-models*": [
                ("--list-models without E2E in name", str(repo / "tests/cli/HeaderE2ETest.cpp"))
            ],
            "*McpHost*": [("McpHost: stdio only", str(repo / "tests/tools/McpOnlyTest.cpp"))],
            "*HttpMcp*": [("Print HTTP MCP", str(repo / "tests/cli/HttpMcpTest.cpp"))],
            "*Empty*": [],
            "*MissingFile*": [("Ghost", str(repo / "tests/cli/DoesNotExist.cpp"))],
            "*": [("Unit: pure logic", str(repo / "tests/support/UnitTest.cpp"))],
        }
        _install_fake_pike_tests(pike_tests, log_file, cases)

        # 1. Full finish gate (no args): builds default all targets without --target.
        proc, calls = _run_check(repo, bin_dir, log_file, [])
        assert proc.returncode == 0, proc.stderr
        cmake_calls = [c for c in calls if c.startswith("cmake:")]
        assert len(cmake_calls) == 1 and "--target" not in cmake_calls[0], cmake_calls

        # 2. Pure unit filter (warm no-op): builds ONLY pike_tests, probes once.
        proc, calls = _run_check(repo, bin_dir, log_file, ["Unit*"])
        assert proc.returncode == 0, proc.stderr
        cmake_calls = [c for c in calls if c.startswith("cmake:")]
        probe_calls = [c for c in calls if "--list-test-cases --reporters=xml" in c]
        assert cmake_calls == [f"cmake:--build {repo}/build/dev --target pike_tests"], cmake_calls
        assert len(probe_calls) == 1, f"warm no-op should probe once: {probe_calls}"

        # 3. Transitive header E2E test with NO 'E2E' in name: builds pike_tests + pike in parallel.
        proc, calls = _run_check(repo, bin_dir, log_file, ["*list-models*"])
        assert proc.returncode == 0, proc.stderr
        cmake_calls = [c for c in calls if c.startswith("cmake:")]
        assert cmake_calls == [
            f"cmake:--build {repo}/build/dev --target pike_tests pike"
        ], cmake_calls

        # 4. MCP-only test: builds pike_tests + pike_fake_mcp_server, skips pike & http server.
        proc, calls = _run_check(repo, bin_dir, log_file, ["*McpHost*"])
        assert proc.returncode == 0, proc.stderr
        cmake_calls = [c for c in calls if c.startswith("cmake:")]
        assert cmake_calls == [
            f"cmake:--build {repo}/build/dev --target pike_tests pike_fake_mcp_server"
        ], cmake_calls

        # 5. HTTP MCP + E2E test: builds pike_tests + pike + pike_fake_mcp_http_server.
        proc, calls = _run_check(repo, bin_dir, log_file, ["*HttpMcp*"])
        assert proc.returncode == 0, proc.stderr
        cmake_calls = [c for c in calls if c.startswith("cmake:")]
        assert cmake_calls == [
            f"cmake:--build {repo}/build/dev --target pike_tests pike pike_fake_mcp_http_server"
        ], cmake_calls

        # 6. Newly added E2E test after rebuild: pre-build matches 0, post-build catches E2E and builds pike!
        rebuilt_bin = tmp / "rebuilt_pike_tests"
        cases_after_add = dict(cases)
        cases_after_add["*BrandNewE2E*"] = [
            ("BrandNewE2E", str(repo / "tests/cli/HeaderE2ETest.cpp"))
        ]
        _install_fake_pike_tests(rebuilt_bin, log_file, cases_after_add)
        cases_before_add = dict(cases)
        cases_before_add["*BrandNewE2E*"] = []
        _install_fake_pike_tests(pike_tests, log_file, cases_before_add)
        proc, calls = _run_check(
            repo,
            bin_dir,
            log_file,
            ["*BrandNewE2E*"],
            extra_env={"FAKE_CMAKE_REBUILD_SRC": str(rebuilt_bin)},
        )
        assert proc.returncode == 0, proc.stderr
        cmake_calls = [c for c in calls if c.startswith("cmake:")]
        assert cmake_calls == [
            f"cmake:--build {repo}/build/dev --target pike_tests",
            f"cmake:--build {repo}/build/dev --target pike",
        ], cmake_calls

        # 7. Cold build (pike_tests absent before build): unit builds only pike_tests; E2E builds pike post-build.
        pike_tests.unlink()
        proc, calls = _run_check(
            repo,
            bin_dir,
            log_file,
            ["Unit*"],
            extra_env={"FAKE_CMAKE_REBUILD_SRC": str(rebuilt_bin)},
        )
        assert proc.returncode == 0, proc.stderr
        cmake_calls = [c for c in calls if c.startswith("cmake:")]
        assert cmake_calls == [f"cmake:--build {repo}/build/dev --target pike_tests"], cmake_calls

        pike_tests.unlink()
        proc, calls = _run_check(
            repo,
            bin_dir,
            log_file,
            ["*list-models*"],
            extra_env={"FAKE_CMAKE_REBUILD_SRC": str(rebuilt_bin)},
        )
        assert proc.returncode == 0, proc.stderr
        cmake_calls = [c for c in calls if c.startswith("cmake:")]
        assert cmake_calls == [
            f"cmake:--build {repo}/build/dev --target pike_tests",
            f"cmake:--build {repo}/build/dev --target pike",
        ], cmake_calls

        # 8. Query-only flags (--help, --dt-count, -ltc, --no-run=1): never run XML probe, only build pike_tests.
        _install_fake_pike_tests(pike_tests, log_file, cases)
        for qflag in (["--help"], ["--version"], ["-c", "-tc=*list-models*"], ["--dt-list-test-cases"], ["--no-run=1", "-tc=*list-models*"]):
            proc, calls = _run_check(repo, bin_dir, log_file, qflag)
            assert proc.returncode == 0, f"{qflag}: {proc.stderr}"
            cmake_calls = [c for c in calls if c.startswith("cmake:")]
            probe_calls = [c for c in calls if "--reporters=xml" in c]
            assert cmake_calls == [f"cmake:--build {repo}/build/dev --target pike_tests"], (qflag, cmake_calls)
            assert not probe_calls, (qflag, probe_calls)

        # 9. --no-run=false DOES run tests and builds pike for E2E.
        proc, calls = _run_check(repo, bin_dir, log_file, ["--no-run=false", "-tc=*list-models*"])
        assert proc.returncode == 0, proc.stderr
        cmake_calls = [c for c in calls if c.startswith("cmake:")]
        assert cmake_calls == [f"cmake:--build {repo}/build/dev --target pike_tests pike"], cmake_calls

        # 10. --out=/tmp/x and --reporters=console are stripped from probe args.
        proc, calls = _run_check(
            repo, bin_dir, log_file, ["--out=/tmp/should_not_leak", "--reporters=console", "-tc=*list-models*"]
        )
        assert proc.returncode == 0, proc.stderr
        cmake_calls = [c for c in calls if c.startswith("cmake:")]
        assert cmake_calls == [f"cmake:--build {repo}/build/dev --target pike_tests pike"], cmake_calls

        # 11. Fail closed on unreadable source file, failing probe, or non-XML probe.
        proc, calls = _run_check(repo, bin_dir, log_file, ["*MissingFile*"])
        assert proc.returncode == 0, proc.stderr
        cmake_calls = [c for c in calls if c.startswith("cmake:")]
        assert cmake_calls == [
            f"cmake:--build {repo}/build/dev --target pike_tests pike pike_fake_mcp_server pike_fake_mcp_http_server"
        ], cmake_calls

        _install_fake_pike_tests(pike_tests, log_file, cases, fail_probe=True)
        proc, calls = _run_check(repo, bin_dir, log_file, ["Unit*"])
        assert proc.returncode == 0, proc.stderr
        cmake_calls = [c for c in calls if c.startswith("cmake:")]
        assert cmake_calls == [
            f"cmake:--build {repo}/build/dev --target pike_tests pike pike_fake_mcp_server pike_fake_mcp_http_server"
        ], cmake_calls

        _install_fake_pike_tests(pike_tests, log_file, cases, non_xml_probe=True)
        proc, calls = _run_check(repo, bin_dir, log_file, ["Unit*"])
        assert proc.returncode == 0, proc.stderr
        cmake_calls = [c for c in calls if c.startswith("cmake:")]
        assert cmake_calls == [
            f"cmake:--build {repo}/build/dev --target pike_tests pike pike_fake_mcp_server pike_fake_mcp_http_server"
        ], cmake_calls

        # 12. Shared non-Test helper .cpp in CMakeLists.txt referencing PIKE_E2E_PIKE_BIN fails closed for pike.
        _install_fake_pike_tests(pike_tests, log_file, cases)
        (repo / "tests/cli/SharedHelper.cpp").write_text(
            "const char* GetBin() { return PIKE_E2E_PIKE_BIN; }\n", encoding="utf-8"
        )
        (repo / "CMakeLists.txt").write_text(
            (repo / "CMakeLists.txt").read_text(encoding="utf-8").replace(
                "tests/test_main.cpp\n",
                "tests/test_main.cpp\n  tests/cli/SharedHelper.cpp\n",
            ),
            encoding="utf-8",
        )
        proc, calls = _run_check(repo, bin_dir, log_file, ["Unit*"])
        assert proc.returncode == 0, proc.stderr
        cmake_calls = [c for c in calls if c.startswith("cmake:")]
        assert cmake_calls == [f"cmake:--build {repo}/build/dev --target pike_tests pike"], cmake_calls

        # 13. Clean configure prefers Clang when CC/CXX are unset, and respects explicit CC/CXX.
        _write_executable(bin_dir / "clang", "#!/usr/bin/env bash\nexit 0\n")
        _write_executable(bin_dir / "clang++", "#!/usr/bin/env bash\nexit 0\n")
        (repo / "build" / "dev" / "build.ninja").unlink()
        proc, calls = _run_check(
            repo,
            bin_dir,
            log_file,
            ["Unit*"],
            extra_env={"CC": "", "CXX": ""},
        )
        assert proc.returncode == 0, proc.stderr
        cmake_calls = [c for c in calls if c.startswith("cmake:")]
        assert len(cmake_calls) >= 1 and "-DCMAKE_CXX_COMPILER=clang++" in cmake_calls[0], cmake_calls

        proc, calls = _run_check(
            repo,
            bin_dir,
            log_file,
            ["Unit*"],
            extra_env={"CC": "gcc", "CXX": "g++"},
        )
        assert proc.returncode == 0, proc.stderr
        cmake_calls = [c for c in calls if c.startswith("cmake:")]
        assert len(cmake_calls) >= 1 and "-DCMAKE_CXX_COMPILER=clang++" not in cmake_calls[0], cmake_calls

        # 14. Full L2 finish gate runs headers --changed BEFORE pike_tests so static checks fail fast.
        (repo / "build" / "dev" / "build.ninja").write_text("# fake\n", encoding="utf-8")
        _install_fake_pike_tests(pike_tests, log_file, cases)
        for stub_name in ("check_architecture_rules.py", "check_format.py", "check_headers.py"):
            (repo / "scripts" / stub_name).write_text(
                f"import pathlib\nwith pathlib.Path({str(log_file)!r}).open('a', encoding='utf-8') as f:\n"
                f"    f.write({stub_name!r} + '\\n')\n",
                encoding="utf-8",
            )
        proc, calls = _run_check(
            repo,
            bin_dir,
            log_file,
            [],
            extra_env={"PIKE_SKIP_LINT": "0", "PIKE_SKIP_FORMAT_CHECK": "1", "PIKE_SKIP_TIDY_CHECK": "1"},
        )
        assert proc.returncode == 0, proc.stderr
        assert "check_headers.py" in calls, calls
        test_idx = next(i for i, c in enumerate(calls) if c.startswith("pike_tests:"))
        hdr_idx = calls.index("check_headers.py")
        assert hdr_idx < test_idx, f"expected headers check before tests: {calls}"

    print("PASS: test_check_sh (14 scenarios)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
