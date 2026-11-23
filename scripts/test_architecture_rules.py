#!/usr/bin/env python3
"""Unit tests for scripts/check_architecture_rules.py."""
import sys

sys.dont_write_bytecode = True
import check_architecture_rules as rules

failed = False


def expect_pass(label, errors):
    global failed
    if errors:
        print(f"FAIL ({label}): expected pass, got {errors}", file=sys.stderr)
        failed = True


def expect_fail(label, errors, expected_substr):
    global failed
    if not errors:
        print(f"FAIL ({label}): expected failure containing {expected_substr!r}, got pass", file=sys.stderr)
        failed = True
    elif not any(expected_substr in err for err in errors):
        print(
            f"FAIL ({label}): expected {expected_substr!r} in errors, got {errors}",
            file=sys.stderr,
        )
        failed = True


# 1. Header hygiene (AGENTS.md rule 2 — allowlist on include/)
expect_pass(
    "public header with stdlib, POSIX, pike, and allowlisted public third-party headers",
    rules.check_header_hygiene(
        "include/pike/support/HttpClient.hpp",
        '#pragma once\n'
        '// #include <curl/curl.h>\n'
        '#include <string>\n'
        '#include <sys/types.h>\n'
        '#include <absl/container/inlined_vector.h>\n'
        '#include "pike/support/Result.hpp"\n',
    ),
)
expect_pass(
    "cpp file may include private third-party header",
    rules.check_header_hygiene(
        "src/support/CurlDriver.cpp",
        '#include <curl/curl.h>\n#include <utf8proc.h>\n',
    ),
)
expect_fail(
    "public header includes curl.h",
    rules.check_header_hygiene(
        "include/pike/support/HttpClient.hpp",
        '#pragma once\n#include <curl/curl.h>\n',
    ),
    "curl/curl.h",
)
expect_fail(
    "public header includes quickjs.h",
    rules.check_header_hygiene(
        "include/pike/tools/CodemodeSandbox.hpp",
        '#pragma once\n#include <quickjs.h>\n',
    ),
    "quickjs.h",
)
expect_fail(
    "public header includes any unallowlisted third-party header (future deps)",
    rules.check_header_hygiene(
        "include/pike/tui/TuiApp.hpp",
        '#pragma once\n#include <utf8proc.h>\n#include <glaze/glaze.hpp>\n',
    ),
    "utf8proc.h",
)

# 2. Single-threaded determinism (AGENTS.md rule 3)
expect_pass(
    "pthread_sigmask and comments/strings allowed",
    rules.check_single_threaded(
        "src/support/ProcDriver.cpp",
        '#include <pthread.h>\n'
        '// Never use #include <thread> or std::mutex\n'
        'const char* note = "pthread_create is forbidden";\n'
        'int f() { return ::pthread_sigmask(0, nullptr, nullptr); }\n',
    ),
)
expect_fail(
    "rejects <thread>",
    rules.check_single_threaded("src/session/PromptRun.cpp", '#include <thread>\n'),
    "<thread>",
)
expect_fail(
    "rejects <mutex>",
    rules.check_single_threaded("include/pike/ai/MagpieGateway.hpp", '#include <mutex>\n'),
    "<mutex>",
)
expect_fail(
    "rejects <condition_variable>",
    rules.check_single_threaded("src/tools/McpPeer.cpp", '#include <condition_variable>\n'),
    "<condition_variable>",
)
expect_fail(
    "rejects pthread_create",
    rules.check_single_threaded("src/support/EventLoop.cpp", 'int f() { return pthread_create(0, 0, 0, 0); }\n'),
    "pthread_create",
)
expect_fail(
    "rejects std::jthread",
    rules.check_single_threaded("src/support/HttpClient.cpp", 'void f() { std::jthread t; }\n'),
    "std::jthread",
)

# 3. Source-level layering (AGENTS.md rule 4)
expect_pass(
    "pike_session may include pike_ai, pike_config, and pike_tools",
    rules.check_source_layering(
        "src/session/PromptRun.cpp",
        '#include "pike/ai/ModelMessage.hpp"\n'
        '#include "pike/config/Settings.hpp"\n'
        '#include "pike/tools/ToolPipeline.hpp"\n',
    ),
)
expect_pass(
    "pike_config may include pike_support",
    rules.check_source_layering(
        "src/config/AgentPaths.cpp",
        '#include "pike/support/Result.hpp"\n',
    ),
)
expect_fail(
    "pike_config must not include pike_session or pike_ai",
    rules.check_source_layering(
        "src/config/ResourceLoader.cpp",
        '#include "pike/session/SessionCoordinator.hpp"\n',
    ),
    "pike_config must not include",
)
expect_fail(
    "pike_ai must not include pike_config",
    rules.check_source_layering(
        "src/ai/MagpieGateway.cpp",
        '#include "pike/config/AgentPaths.hpp"\n',
    ),
    "pike_ai must not include",
)
expect_fail(
    "pike_support must not include pike_config or pike_ai",
    rules.check_source_layering(
        "include/pike/support/EventLoop.hpp",
        '#include "pike/config/AgentPaths.hpp"\n',
    ),
    "pike_support must not include",
)
expect_fail(
    "pike_ai must not include pike_session",
    rules.check_source_layering(
        "src/ai/MagpieGateway.cpp",
        '#include "pike/session/ConversationRecord.hpp"\n',
    ),
    "pike_ai must not include",
)
expect_fail(
    "pike_tools must not include pike_session",
    rules.check_source_layering(
        "src/tools/ToolPipeline.cpp",
        '#include "pike/session/ReadModel.hpp"\n',
    ),
    "pike_tools must not include",
)
expect_fail(
    "pike_session must not include md4c or utf8proc",
    rules.check_source_layering(
        "src/session/ReadModel.cpp",
        '#include <md4c.h>\n',
    ),
    "pike_session must not include",
)
expect_pass(
    "frontend may include sanctioned session protocol headers",
    rules.check_source_layering(
        "src/frontend/tui/TuiApp.cpp",
        '#include "pike/session/SessionCoordinator.hpp"\n'
        '#include "pike/session/SessionCommand.hpp"\n'
        '#include "pike/session/ReadModel.hpp"\n'
        '#include "pike/session/SessionDirectory.hpp"\n'
        '#include "pike/session/ConversationRecord.hpp"\n',
    ),
)
expect_fail(
    "frontend header must not include JournalWriter",
    rules.check_source_layering(
        "include/pike/frontend/FrontendRuntime.hpp",
        '#include "pike/session/JournalWriter.hpp"\n',
    ),
    "JournalWriter.hpp",
)
expect_fail(
    "frontend must not include session-internal ContextCompaction or ContextCompiler",
    rules.check_source_layering(
        "src/frontend/cli/PrintMode.cpp",
        '#include "pike/session/ContextCompaction.hpp"\n'
        '#include "pike/session/ContextCompiler.hpp"\n',
    ),
    "ContextCompaction.hpp",
)
expect_fail(
    "frontend_cli must not include pike/tui or md4c",
    rules.check_source_layering(
        "src/frontend/cli/PrintMode.cpp",
        '#include "pike/tui/TuiApp.hpp"\n',
    ),
    "frontend_cli must not include",
)
expect_fail(
    "frontend_tui must not include pike/cli",
    rules.check_source_layering(
        "src/frontend/tui/TuiApp.cpp",
        '#include "pike/cli/CliApp.hpp"\n',
    ),
    "frontend_tui must not include",
)

# 4. Module dependency table sync (docs/module-dependencies.md)
SAMPLE_CMAKE = """
add_library(pike_support STATIC a.cpp)
target_link_libraries(pike_support
  PUBLIC absl::inlined_vector pike_compile_options
  PRIVATE CURL::libcurl
)
add_library(pike_frontend_tui STATIC b.cpp)
target_link_libraries(pike_frontend_tui
  PUBLIC pike_support pike_compile_options
  PRIVATE md4c utf8proc
)
add_executable(pike main.cpp)
target_link_libraries(pike PRIVATE pike_support pike_frontend_tui pike_compile_options)
"""
SAMPLE_DOC_OK = """
# Module Dependencies

| Module | Depends on | Third-party, kept private |
| --- | --- | --- |
| `pike_support` | Abseil (inlined_vector) | libcurl |
| `pike_frontend_tui` | `pike_support` | md4c, utf8proc |
| `pike` (executable) | `pike_support`, `pike_frontend_tui` | — |
"""
SAMPLE_DOC_DRIFT = """
# Module Dependencies

| Module | Depends on | Third-party, kept private |
| --- | --- | --- |
| `pike_support` | Abseil (inlined_vector) | — |
"""
expect_pass(
    "matching CMakeLists and doc table",
    rules.check_module_dependency_table(SAMPLE_CMAKE, SAMPLE_DOC_OK),
)
expect_fail(
    "missing module in doc table",
    rules.check_module_dependency_table(SAMPLE_CMAKE, SAMPLE_DOC_DRIFT),
    "missing module `pike`",
)
expect_fail(
    "private third-party mismatch in doc table",
    rules.check_module_dependency_table(SAMPLE_CMAKE, SAMPLE_DOC_DRIFT),
    "Third-party kept private mismatch",
)

# 5. Reactor-native async core: no RunUntil in src/support, src/config, src/ai, src/session, src/tools
#    (except CodemodeSandbox.cpp, EventLoop.{hpp,cpp}, and HttpClient.cpp)
expect_pass(
    "CodemodeSandbox.cpp may call RunUntil",
    rules.check_no_run_until(
        "src/tools/CodemodeSandbox.cpp",
        'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n',
    ),
)
expect_pass(
    "frontend, EventLoop, and HttpClient::Send may call RunUntil",
    rules.check_no_run_until(
        "src/frontend/cli/PrintMode.cpp",
        'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n',
    ) + rules.check_no_run_until(
        "src/support/HttpClient.cpp",
        'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n',
    ) + rules.check_no_run_until(
        "src/support/EventLoop.cpp",
        'Status EventLoop::RunUntil(OpId op, Deadline d) { return Ok(); }\n',
    ) + rules.check_no_run_until(
        "include/pike/support/EventLoop.hpp",
        'Status RunUntil(OpId target, Deadline deadline);\n',
    ),
)
expect_pass(
    "RunUntil in comments or string literals in core layers is ignored",
    rules.check_no_run_until(
        "src/ai/MagpieGateway.cpp",
        '// Never call RunUntil here\nconst char* msg = "RunUntil banned";\n',
    ),
)
expect_fail(
    "src/support/ProcDriver.cpp must not call RunUntil",
    rules.check_no_run_until(
        "src/support/ProcDriver.cpp",
        'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n',
    ),
    "forbidden EventLoop::RunUntil",
)
expect_fail(
    "include/pike/support (non-EventLoop) must not call RunUntil",
    rules.check_no_run_until(
        "include/pike/support/ProcDriver.hpp",
        'inline void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n',
    ),
    "forbidden EventLoop::RunUntil",
)
expect_fail(
    "src/ai must not call RunUntil",
    rules.check_no_run_until(
        "src/ai/MagpieGateway.cpp",
        'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n',
    ),
    "forbidden EventLoop::RunUntil",
)
expect_fail(
    "src/session must not call RunUntil",
    rules.check_no_run_until(
        "src/session/PromptRun.cpp",
        'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n',
    ),
    "forbidden EventLoop::RunUntil",
)
expect_fail(
    "src/tools (non-CodemodeSandbox) must not call RunUntil",
    rules.check_no_run_until(
        "src/tools/ToolPipeline.cpp",
        'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n',
    ),
    "forbidden EventLoop::RunUntil",
)

# 6. Headless Core must not contain terminal escape sequences (AGENTS.md rule 4)
expect_pass(
    "frontend tui may emit terminal escape sequences",
    rules.check_no_terminal_escapes(
        "src/frontend/tui/DifferentialRenderer.cpp",
        'const char* sync = "\\x1b[?2026h";\n',
    ),
)
expect_pass(
    "comments in pike_session mentioning escape codes are allowed",
    rules.check_no_terminal_escapes(
        "src/session/ReadModel.cpp",
        '// Never emit \\x1b[31m in pike_session\nconst char* ok = "plain";\n',
    ),
)
expect_fail(
    "pike_session rejects hex escape literal",
    rules.check_no_terminal_escapes(
        "src/session/ReadModel.cpp",
        'const char* bad = "\\x1b[31mred\\x1b[0m";\n',
    ),
    "forbidden terminal escape sequence",
)
expect_fail(
    "pike_session rejects octal escape literal",
    rules.check_no_terminal_escapes(
        "include/pike/session/ReadModel.hpp",
        'constexpr const char* kBad = "\\033[0m";\n',
    ),
    "forbidden terminal escape sequence",
)

# 7. Markdown relative link verification
expect_pass(
    "valid relative links, external urls, anchors, and code blocks pass",
    rules.check_markdown_links(
        "AGENTS.md",
        '[glossary](./GLOSSARY.md#language)\n'
        '[ext](https://example.com/does-not-exist)\n'
        '[anchor](#verification)\n'
        '`[inline](./nope.md)`\n'
        '```md\n[fenced](./also-nope.md)\n```\n',
    ),
)
expect_fail(
    "broken relative markdown link fails",
    rules.check_markdown_links(
        "AGENTS.md",
        'See [missing](./docs/does-not-exist.md).\n',
    ),
    "broken relative link",
)

# 8. No blocking process calls outside ProcDriver / TuiApp external editor
expect_pass(
    "ProcDriver may call fork and waitpid",
    rules.check_no_blocking_process_calls(
        "src/support/ProcDriver.cpp",
        'pid_t p = fork(); waitpid(p, nullptr, WNOHANG);\n',
    ),
)
expect_pass(
    "comments and literals mentioning fork/system are allowed",
    rules.check_no_blocking_process_calls(
        "src/frontend/tui/TerminalCapabilities.cpp",
        '// Never call fork() or waitpid()\nconst char* s = "popen() banned";\n',
    ),
)
expect_fail(
    "frontend helper must not call fork or waitpid",
    rules.check_no_blocking_process_calls(
        "src/frontend/tui/TerminalCapabilities.cpp",
        'void copy() { pid_t p = ::fork(); ::waitpid(p, nullptr, 0); }\n',
    ),
    "forbidden blocking process call",
)
expect_fail(
    "core layer must not call popen or system",
    rules.check_no_blocking_process_calls(
        "src/tools/ToolPipeline.cpp",
        'int run() { return std::system("ls"); }\n',
    ),
    "forbidden blocking process call",
)

# 9. No duplicate doctest TEST_CASE names
expect_pass(
    "unique TEST_CASE names including concatenated literals pass",
    rules.check_duplicate_test_cases([
        ("tests/a.cpp", 'TEST_CASE("first test") {}\nTEST_CASE("second " "test") {}\n'),
        ("tests/b.cpp", '// TEST_CASE("first test") {}\nTEST_CASE("third test") {}\n'),
    ]),
)
expect_fail(
    "duplicate TEST_CASE across files fails",
    rules.check_duplicate_test_cases([
        ("tests/a.cpp", 'TEST_CASE("same " "name") {}\n'),
        ("tests/b.cpp", 'TEST_CASE("same name") {}\n'),
    ]),
    "duplicate TEST_CASE name",
)

# 10. No blocking wait calls outside EventLoop
expect_pass(
    "EventLoop may call epoll_wait",
    rules.check_no_blocking_wait_calls(
        "src/support/EventLoop.cpp",
        'int n = epoll_wait(fd, events, 64, timeout);\n',
    ),
)
expect_pass(
    "member method named poll or select is allowed",
    rules.check_no_blocking_wait_calls(
        "src/frontend/tui/TuiApp.cpp",
        'driver.poll(); ptr->select(1); // sleep(1)\n',
    ),
)
expect_fail(
    "sleep outside EventLoop fails",
    rules.check_no_blocking_wait_calls(
        "src/tools/ToolPipeline.cpp",
        'void wait() { ::sleep(1); }\n',
    ),
    "forbidden blocking wait call",
)
expect_fail(
    "poll outside EventLoop fails",
    rules.check_no_blocking_wait_calls(
        "src/frontend/tui/TerminalInput.cpp",
        'int r = poll(&pfd, 1, 10);\n',
    ),
    "forbidden blocking wait call",
)

# 11. No throwing stdlib APIs under -fno-exceptions
expect_pass(
    "non-throwing filesystem overloads with error_code pass",
    rules.check_no_throwing_stdlib(
        "src/config/Settings.cpp",
        'std::error_code ec;\n'
        'bool ok = fs::exists(fs::path{p}, ec);\n'
        'fs::rename(a, b, ec);\n'
        'auto cwd = std::filesystem::current_path(ec);\n',
    ),
)
expect_fail(
    "rejects <regex> header",
    rules.check_no_throwing_stdlib(
        "src/tools/BuiltinSearchTools.cpp",
        '#include <regex>\n',
    ),
    "<regex>",
)
expect_fail(
    "rejects std::stoi",
    rules.check_no_throwing_stdlib(
        "src/config/Settings.cpp",
        'int n = std::stoi(s);\n',
    ),
    "std::stoi",
)
expect_fail(
    "rejects throwing fs::exists(path) without error_code",
    rules.check_no_throwing_stdlib(
        "src/config/Settings.cpp",
        'bool ok = fs::exists(fs::path{p});\n',
    ),
    "std::filesystem::exists()",
)
expect_fail(
    "rejects throwing std::filesystem::rename(a, b) without error_code",
    rules.check_no_throwing_stdlib(
        "src/config/Settings.cpp",
        'std::filesystem::rename(a, b);\n',
    ),
    "std::filesystem::rename()",
)

# 12. No bare NOLINT comments without explicit check names
expect_pass(
    "explicit NOLINT(check) and NOLINTEND pass",
    rules.check_no_bare_nolint(
        "include/pike/support/Result.hpp",
        '// NOLINT(cppcoreguidelines-explicit-constructor)\n'
        '// NOLINTNEXTLINE(readability-identifier-naming)\n'
        '// NOLINTBEGIN(bugprone-foo)\n'
        '// NOLINTEND\n'
        'const char* s = "NOLINT";\n',
    ),
)
expect_fail(
    "rejects bare NOLINT",
    rules.check_no_bare_nolint(
        "src/support/Result.cpp",
        'int x = 0; // NOLINT\n',
    ),
    'bare "NOLINT"',
)
expect_fail(
    "rejects bare NOLINTNEXTLINE",
    rules.check_no_bare_nolint(
        "src/support/Result.cpp",
        '// NOLINTNEXTLINE\nint x = 0;\n',
    ),
    'bare "NOLINTNEXTLINE"',
)

# 13. God-file line-count ceiling on src/**/*.cpp
expect_pass(
    "src/**/*.cpp at 2000 lines passes",
    rules.check_max_file_lines("src/session/SessionCoordinator.cpp", "int x = 0;\n" * 2000),
)
expect_pass(
    "non-src/.cpp files are unaffected by implementation line ceiling",
    rules.check_max_file_lines("tests/BigTest.cpp", "int x = 0;\n" * 2500)
    + rules.check_max_file_lines("include/pike/session/Big.hpp", "int x = 0;\n" * 2500),
)
expect_fail(
    "src/**/*.cpp exceeding 2000 lines fails",
    rules.check_max_file_lines("src/session/GodFile.cpp", "int x = 0;\n" * 2001),
    "exceeds maximum allowed 2000 lines",
)

# 14. No C assert() or <cassert>/<assert.h> in src/ or include/
expect_pass(
    "static_assert, custom assert helpers, comments, and literals pass",
    rules.check_no_c_assert(
        "src/support/Result.cpp",
        'static_assert(sizeof(int) >= 4);\n'
        'void check() { my_assert(true); obj.assert(1); ptr->assert(2); }\n'
        '// assert(false) and #include <cassert>\n'
        'const char* msg = "assert(false)";\n',
    ),
)
expect_fail(
    "rejects #include <cassert>",
    rules.check_no_c_assert(
        "src/session/PromptRun.cpp",
        '#include <cassert>\n',
    ),
    "<cassert>",
)
expect_fail(
    "rejects #include <assert.h>",
    rules.check_no_c_assert(
        "include/pike/support/Result.hpp",
        '#include <assert.h>\n',
    ),
    "<assert.h>",
)
expect_fail(
    "rejects bare assert(false)",
    rules.check_no_c_assert(
        "src/tools/ToolPipeline.cpp",
        'void f(bool ok) { assert(ok); }\n',
    ),
    "forbidden bare assert() call",
)

# 15. README.md CLI --flag drift guard
SAMPLE_README_CLI = """
# pike

## CLI reference

| Command | Description |
| --- | --- |
| `pike -p, --print "prompt"` | Run prompt |
| `--model <PATTERN>` | Select model |
| `-h, --help` | Help |
| `-v, --version` | Version |
| `--` | End options |

## Interactive TUI
"""
SAMPLE_CLI_SOURCES_OK = [
    (
        "src/app/main.cpp",
        'app.AddOption("--model", "", "PATTERN", "Model", &m)\n'
        '   .AddFlag("--print", "-p", "Print", &p);\n',
    ),
    (
        "src/frontend/cli/CliApp.cpp",
        'if (arg == "-h" || arg == "--help") {}\n'
        'if (arg == "-v" || arg == "--version") {}\n',
    ),
    (
        "src/frontend/cli/McpCommand.cpp",
        'if (arg == "--project") {}\n',
    ),
]
expect_pass(
    "matching README CLI table and CLI sources pass (subcommand flags do not trigger false positives)",
    rules.check_readme_cli_flags(SAMPLE_README_CLI, SAMPLE_CLI_SOURCES_OK),
)
expect_fail(
    "ghost/stale CLI flag in README.md fails",
    rules.check_readme_cli_flags(
        SAMPLE_README_CLI.replace("| `--` | End options |", "| `--ghost-flag` | Stale |\n| `--` | End options |"),
        SAMPLE_CLI_SOURCES_OK,
    ),
    'documented CLI flag "--ghost-flag"',
)
expect_fail(
    "undocumented top-level CLI flag in main.cpp fails",
    rules.check_readme_cli_flags(
        SAMPLE_README_CLI,
        [
            (
                "src/app/main.cpp",
                'app.AddOption("--model", "", "PATTERN", "Model", &m)\n'
                '   .AddFlag("--print", "-p", "Print", &p)\n'
                '   .AddFlag("--undocumented-flag", "", "Oops", &u);\n',
            ),
            SAMPLE_CLI_SOURCES_OK[1],
        ],
    ),
    'top-level CLI flag "--undocumented-flag"',
)
expect_fail(
    "commented-out flag in main.cpp does not satisfy README.md",
    rules.check_readme_cli_flags(
        SAMPLE_README_CLI,
        [
            (
                "src/app/main.cpp",
                'app.AddOption("--model", "", "PATTERN", "Model", &m);\n'
                '// .AddFlag("--print", "-p", "Print", &p);\n',
            ),
            SAMPLE_CLI_SOURCES_OK[1],
        ],
    ),
    'documented CLI flag "--print"',
)

if failed:
    sys.exit(1)
print("PASS: architecture rules tests")
