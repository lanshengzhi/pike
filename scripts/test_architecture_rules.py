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


# 1. Header hygiene (AGENTS.md Header Hygiene — allowlist on include/)
expect_pass(
    "public header with stdlib (<coroutine>), POSIX, pike, and allowlisted public third-party headers",
    rules.check_header_hygiene(
        "include/pike/support/Task.hpp",
        '#pragma once\n'
        '// #include <curl/curl.h>\n'
        '#include <coroutine>\n'
        '#include <string>\n'
        '#include <sys/eventfd.h>\n'
        '#include <sys/types.h>\n'
        '#include <absl/container/inlined_vector.h>\n'
        '#include "pike/support/Result.hpp"\n',
    ),
)
expect_pass(
    "cpp file may include private third-party header",
    rules.check_header_hygiene(
        "src/support/CurlDriver.cpp",
        '#include <curl/curl.h>\n#include <md4c.h>\n#include <utf8proc.h>\n',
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
    "public header includes md4c.h",
    rules.check_header_hygiene(
        "include/pike/session/SessionDirectory.hpp",
        '#pragma once\n#include <md4c.h>\n',
    ),
    "md4c.h",
)
expect_fail(
    "public header includes any unallowlisted third-party header (future deps)",
    rules.check_header_hygiene(
        "include/pike/tui/TuiApp.hpp",
        '#pragma once\n#include <utf8proc.h>\n#include <glaze/glaze.hpp>\n',
    ),
    "utf8proc.h",
)
expect_fail(
    "public header rejects third-party C headers",
    rules.check_header_hygiene(
        "include/pike/tools/ToolPipeline.hpp",
        '#pragma once\n#include <md4c.h>\n',
    ),
    "md4c.h",
)
expect_fail(
    "public support header rejects linux/landlock.h",
    rules.check_header_hygiene(
        "include/pike/support/PathUtils.hpp",
        '#pragma once\n#include <linux/landlock.h>\n',
    ),
    "linux/landlock.h",
)

# 2. Single-threaded determinism (AGENTS.md Single-Threaded Determinism; OffloadPool.cpp exception)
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
expect_pass(
    "OffloadPool.cpp may use <thread>, <mutex>, and <condition_variable>",
    rules.check_single_threaded(
        "src/support/OffloadPool.cpp",
        '#include <condition_variable>\n'
        '#include <mutex>\n'
        '#include <thread>\n'
        'void f() { std::mutex m; std::condition_variable cv; std::thread t; }\n',
    ),
)
expect_fail(
    "OffloadPool.hpp public header must NOT include <thread> or <mutex>",
    rules.check_single_threaded(
        "include/pike/support/OffloadPool.hpp",
        '#pragma once\n#include <mutex>\n',
    ),
    "<mutex>",
)
expect_fail(
    "OffloadPool.cpp still rejects <future> and std::async",
    rules.check_single_threaded(
        "src/support/OffloadPool.cpp",
        '#include <future>\nvoid f() { (void)std::async([]{}); }\n',
    ),
    "<future>",
)
expect_fail(
    "rejects <thread>",
    rules.check_single_threaded("src/session/PromptRun.cpp", '#include <thread>\n'),
    "<thread>",
)
expect_fail(
    "rejects <mutex>",
    rules.check_single_threaded("include/pike/ai/AnthropicAdapter.hpp", '#include <mutex>\n'),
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

# 3. Source-level layering (AGENTS.md Strict Layering)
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
        "src/ai/AnthropicAdapter.cpp",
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
        "src/ai/AnthropicAdapter.cpp",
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
expect_pass(
    "ArchitectureBoundary.cmake layer DAG matches LAYER_ALLOWED_PIKE_SUBDIRS",
    rules.check_cmake_layer_dag_sync(
        "cmake/ArchitectureBoundary.cmake",
        (rules.ROOT / "cmake" / "ArchitectureBoundary.cmake").read_text(encoding="utf-8"),
    ),
)
expect_fail(
    "drifted ArchitectureBoundary.cmake layer DAG is rejected",
    rules.check_cmake_layer_dag_sync(
        "cmake/ArchitectureBoundary.cmake",
        "\n".join(
            [
                'set(_allowed_pike_support "")',
                "set(_allowed_pike_config pike_support)",
                "set(_allowed_pike_ai pike_support)",
                "set(_allowed_pike_tools pike_support pike_config pike_ai pike_session)",
                "set(_allowed_pike_session pike_support pike_config pike_ai pike_tools)",
                "set(_allowed_pike_frontend pike_support pike_config pike_ai pike_tools pike_session)",
                "set(_allowed_pike_cli pike_support pike_config pike_ai pike_tools pike_session pike_frontend)",
                "set(_allowed_pike_tui pike_support pike_config pike_ai pike_tools pike_session pike_frontend)",
            ]
        ),
    ),
    "drifted from",
)
expect_pass(
    "commented-out _allowed_pike_* lines in ArchitectureBoundary.cmake are ignored",
    rules.check_cmake_layer_dag_sync(
        "cmake/ArchitectureBoundary.cmake",
        "\n".join(
            [
                "# set(_allowed_pike_tools pike_support pike_session)",
                'set(_allowed_pike_support "")  # root layer',
                "set(_allowed_pike_config pike_support)",
                "set(_allowed_pike_ai pike_support)",
                "set(_allowed_pike_tools pike_support pike_config pike_ai)",
                "set(_allowed_pike_session pike_support pike_config pike_ai pike_tools)",
                "set(_allowed_pike_frontend pike_support pike_config pike_ai pike_tools pike_session)",
                "set(_allowed_pike_cli pike_support pike_config pike_ai pike_tools pike_session pike_frontend)",
                "set(_allowed_pike_tui pike_support pike_config pike_ai pike_tools pike_session pike_frontend)",
            ]
        ),
    ),
)
expect_fail(
    "duplicate _allowed_pike_* definition in ArchitectureBoundary.cmake is rejected",
    rules.check_cmake_layer_dag_sync(
        "cmake/ArchitectureBoundary.cmake",
        "\n".join(
            [
                'set(_allowed_pike_support "")',
                "set(_allowed_pike_config pike_support)",
                "set(_allowed_pike_ai pike_support)",
                "set(_allowed_pike_tools pike_support pike_config pike_ai)",
                "set(_allowed_pike_session pike_support pike_config pike_ai pike_tools)",
                "set(_allowed_pike_session pike_support pike_config pike_ai pike_tools)",
                "set(_allowed_pike_frontend pike_support pike_config pike_ai pike_tools pike_session)",
                "set(_allowed_pike_cli pike_support pike_config pike_ai pike_tools pike_session pike_frontend)",
                "set(_allowed_pike_tui pike_support pike_config pike_ai pike_tools pike_session pike_frontend)",
            ]
        ),
    ),
    "duplicate _allowed_pike_session",
)
expect_fail(
    "src/tools must not call RunUntil",
    rules.check_no_run_until(
        "src/tools/ToolPipeline.cpp",
        'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n',
    ),
    "forbidden EventLoop::RunUntil",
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
        "src/tui/TuiApp.cpp",
        '#include "pike/session/SessionCoordinator.hpp"\n'
        '#include "pike/session/SessionCommand.hpp"\n'
        '#include "pike/session/ReadModel.hpp"\n'
        '#include "pike/session/SessionDirectory.hpp"\n'
        '#include "pike/session/ConversationRecord.hpp"\n',
    ),
)
expect_pass(
    "FrontendRuntime composition root may include SessionMcpAttachment",
    rules.check_source_layering(
        "src/frontend/FrontendRuntime.cpp",
        '#include "pike/session/SessionMcpAttachment.hpp"\n',
    ),
)
expect_fail(
    "frontend header must not include non-existent session header",
    rules.check_source_layering(
        "include/pike/frontend/FrontendRuntime.hpp",
        '#include "pike/session/NonExistentHeader.hpp"\n',
    ),
    "NonExistentHeader.hpp",
)
expect_fail(
    "frontend must not include session-internal ContextCompaction or ContextCompiler",
    rules.check_source_layering(
        "src/cli/PrintMode.cpp",
        '#include "pike/session/ContextCompaction.hpp"\n'
        '#include "pike/session/ContextCompiler.hpp"\n',
    ),
    "ContextCompaction.hpp",
)
expect_fail(
    "pike_frontend must not include pike/cli or pike/tui",
    rules.check_source_layering(
        "src/frontend/FrontendRuntime.cpp",
        '#include "pike/cli/CliApp.hpp"\n',
    ),
    "pike_frontend must not include",
)
expect_fail(
    "pike_cli must not include pike/tui or md4c",
    rules.check_source_layering(
        "src/cli/PrintMode.cpp",
        '#include "pike/tui/TuiApp.hpp"\n',
    ),
    "pike_cli must not include",
)
expect_fail(
    "pike_tui must not include pike/cli",
    rules.check_source_layering(
        "src/tui/TuiApp.cpp",
        '#include "pike/cli/CliApp.hpp"\n',
    ),
    "pike_tui must not include",
)

# 5. Reactor-native async core: no RunUntil in src/support, src/config, src/ai, src/session, src/tools
#    (except EventLoop.{hpp,cpp})
expect_pass(
    "frontend and EventLoop may call RunUntil",
    rules.check_no_run_until(
        "src/cli/PrintMode.cpp",
        'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n',
    ) + rules.check_no_run_until(
        "src/support/EventLoop.cpp",
        'Status EventLoop::RunUntil(OpId op, Deadline d) { return Ok(); }\n',
    ) + rules.check_no_run_until(
        "include/pike/support/EventLoop.hpp",
        'Status RunUntil(OpId target, Deadline deadline);\n',
    ),
)
expect_fail(
    "src/support/HttpClient.cpp must not call RunUntil",
    rules.check_no_run_until(
        "src/support/HttpClient.cpp",
        'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n',
    ),
    "forbidden EventLoop::RunUntil",
)
expect_pass(
    "RunUntil in comments or string literals in core layers is ignored",
    rules.check_no_run_until(
        "src/ai/AnthropicAdapter.cpp",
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
        "src/ai/AnthropicAdapter.cpp",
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
    "src/tools must not call RunUntil",
    rules.check_no_run_until(
        "src/tools/ToolPipeline.cpp",
        'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n',
    ),
    "forbidden EventLoop::RunUntil",
)

# 6. Headless Core must not contain terminal escape sequences (AGENTS.md Strict Layering)
expect_pass(
    "frontend tui may emit terminal escape sequences",
    rules.check_no_terminal_escapes(
        "src/tui/DifferentialRenderer.cpp",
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
        "src/tui/TerminalCapabilities.cpp",
        '// Never call fork() or waitpid()\nconst char* s = "popen() banned";\n',
    ),
)
expect_fail(
    "frontend helper must not call fork or waitpid",
    rules.check_no_blocking_process_calls(
        "src/tui/TerminalCapabilities.cpp",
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
        "src/tui/TuiApp.cpp",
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
        "src/tui/TerminalInput.cpp",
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
        'auto cwd = std::filesystem::current_path(ec);\n'
        'fs::directory_iterator it{p, fs::directory_options::skip_permission_denied, ec};\n'
        'const fs::directory_iterator end{};\n'
        'for (fs::recursive_directory_iterator rit(p, ec), rend; rit != rend; rit.increment(ec)) {}\n',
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
expect_fail(
    "rejects 1-argument throwing fs::directory_iterator(p)",
    rules.check_no_throwing_stdlib(
        "src/support/PathUtils.cpp",
        'for (const auto& entry : fs::directory_iterator(p)) { (void)entry; }\n',
    ),
    "std::filesystem::directory_iterator",
)
expect_fail(
    "rejects 1-argument throwing std::filesystem::recursive_directory_iterator(p)",
    rules.check_no_throwing_stdlib(
        "src/tools/BuiltinSearchTools.cpp",
        'std::filesystem::recursive_directory_iterator it{p};\n',
    ),
    "std::filesystem::recursive_directory_iterator",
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

# 13. No C assert() or <cassert>/<assert.h> in src/ or include/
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

# CP.51: no capturing lambda coroutines
expect_pass(
    "allows captureless [] lambda coroutine with explicit parameters",
    rules.check_no_capturing_coroutine_lambdas(
        "src/session/PromptRun.cpp",
        'auto fn = [](int x) -> pike::Task<int> { co_return x + 1; };\n',
    ),
)
expect_fail(
    "rejects capturing [&] lambda coroutine",
    rules.check_no_capturing_coroutine_lambdas(
        "tests/ai/AnthropicAdapterTest.cpp",
        'auto op = pike::StartTask(loop, [&]() -> pike::Task<void> { co_return; }());\n',
    ),
    "CP.51",
)

# 15. Version macro SSoT and relative traversal / private header boundaries
expect_pass(
    "Version.hpp is allowed to reference PIKE_VERSION_STRING",
    rules.check_version_macro_ssot(
        "include/pike/support/Version.hpp",
        '#ifndef PIKE_VERSION_STRING\n#define PIKE_VERSION_STRING "0.1.0"\n#endif\n'
        'inline constexpr std::string_view kVersion = PIKE_VERSION_STRING;\n',
    ),
)
expect_fail(
    "other files must not reference PIKE_VERSION_STRING directly",
    rules.check_version_macro_ssot(
        "src/cli/CliApp.cpp",
        'const char* v = PIKE_VERSION_STRING;\n',
    ),
    "PIKE_VERSION_STRING",
)
expect_fail(
    "parent path traversal in #include is rejected",
    rules.check_source_layering(
        "src/frontend/FrontendRuntime.cpp",
        '#include "../session/JsonlSessionStore.hpp"\n',
    ),
    "forbidden parent/src traversal",
)
expect_fail(
    "cross-directory private header in #include is rejected",
    rules.check_source_layering(
        "src/frontend/FrontendRuntime.cpp",
        '#include "JsonlSessionStore.hpp"\n',
    ),
    "private header",
)

# 16. ADR document & reference integrity and zero historical debt guards
import pathlib
import tempfile

with tempfile.TemporaryDirectory() as tmp:
    tmp_root = pathlib.Path(tmp)
    adr_dir = tmp_root / "docs" / "adr"
    adr_dir.mkdir(parents=True)
    (adr_dir / "0001-reactor.md").write_text(
        "# ADR-0001: Reactor\n\n- Status: accepted\n", encoding="utf-8"
    )
    ids, errs = rules.collect_accepted_adrs(tmp_root)
    expect_pass("accepted ADR directory passes", errs)
    if ids != frozenset({"0001"}):
        print(f"FAIL (accepted ADR ids): got {ids}", file=sys.stderr)
        failed = True

    (adr_dir / "0009-legacy.md").write_text(
        "# ADR-0009: Old\n\n- Status: superseded\n", encoding="utf-8"
    )
    _, sup_errs = rules.collect_accepted_adrs(tmp_root)
    expect_fail(
        "superseded ADR file in docs/adr is rejected",
        sup_errs,
        'must have "Status: accepted"',
    )

expect_pass(
    "valid ADR reference passes",
    rules.check_adr_references(
        "src/session/PromptRun.cpp",
        "// Enforced per ADR-0001 and ADR-0003.\n",
        frozenset({"0001", "0003"}),
    ),
)
expect_fail(
    "stale ADR reference fails",
    rules.check_adr_references(
        "src/session/PromptRun.cpp",
        "// Legacy ADR-0014 reference.\n",
        frozenset({"0001", "0003"}),
    ),
    "ADR-0014",
)
expect_pass(
    "clean source/docs text passes historical debt check",
    rules.check_no_legacy_debt_tokens(
        "src/session/PromptRun.cpp",
        "// SliceView slice_data{}; FormatStopReason();\n",
    ),
)
for bad_snippet, expected_tok in (
    ("// FTXUI leftover", "FTXUI"),
    ("// MagpieGateway leftover", "MagpieGateway"),
    ("// Codemode leftover", "Codemode"),
    ("// QuickJS leftover", "QuickJS"),
    ("// pi parity check", "pi parity"),
    ("// JSONL v3 format", "JSONL v3"),
    ("// Slice 13 rollout", "Slice 13"),
):
    expect_fail(
        f"historical debt token rejected: {expected_tok}",
        rules.check_no_legacy_debt_tokens("src/session/PromptRun.cpp", bad_snippet),
        expected_tok,
    )

# 17. Modern C++ RAII & memory-safety guards (no raw new/delete/malloc/close/fopen)
expect_pass(
    "deleted special members, smart pointers, and digit separators pass",
    rules.check_no_raw_heap_management(
        "src/tui/SessionOverlay.cpp",
        'constexpr int kMs = 1\'000\'000;\n'
        'struct S { S(const S&) = delete; S& operator=(const S&) = delete; };\n'
        'const char* label = "+ new session";\n'
        'const char* key = "app.session.delete";\n'
        'auto p = std::make_unique<int>(42);\n',
    ),
)
expect_fail(
    "rejects raw new expression",
    rules.check_no_raw_heap_management(
        "src/support/CurlDriver.cpp",
        'auto* ctx = new int(1);\n',
    ),
    'forbidden raw "new"',
)
expect_fail(
    "rejects raw delete expression",
    rules.check_no_raw_heap_management(
        "src/support/CurlDriver.cpp",
        'void cleanup(int* p) { delete p; }\n',
    ),
    'forbidden raw "delete"',
)
expect_fail(
    "rejects std::malloc and free",
    rules.check_no_raw_heap_management(
        "src/support/CurlDriver.cpp",
        'void* p = std::malloc(16); free(p);\n',
    ),
    'forbidden C heap allocator',
)
expect_pass(
    "UniqueFd.hpp and ProcDriver.cpp are allowlisted for raw close/fopen",
    rules.check_no_raw_fd_or_file_handles(
        "include/pike/support/UniqueFd.hpp",
        'int r = ::close(fd); FILE* f = std::fopen(p, "rb"); std::fclose(f);\n',
    ) + rules.check_no_raw_fd_or_file_handles(
        "src/support/ProcDriver.cpp",
        'close(fd);\n',
    ) + rules.check_no_raw_fd_or_file_handles(
        "src/tools/BuiltinFileTools.cpp",
        'fd.Close(); obj.close(); ptr->close();\n',
    ),
)
expect_fail(
    "rejects raw ::close outside allowlist",
    rules.check_no_raw_fd_or_file_handles(
        "src/tools/BuiltinFileTools.cpp",
        'void f(int fd) { ::close(fd); }\n',
    ),
    "forbidden raw close() call",
)
expect_fail(
    "rejects parenthesized (::close)(fd) outside allowlist",
    rules.check_no_raw_fd_or_file_handles(
        "src/tools/BuiltinFileTools.cpp",
        'void f(int fd) { (::close)(fd); }\n',
    ),
    "forbidden raw close() call",
)
expect_fail(
    "rejects raw std::fopen outside allowlist",
    rules.check_no_raw_fd_or_file_handles(
        "src/config/Settings.cpp",
        'FILE* f = std::fopen(p, "rb");\n',
    ),
    "forbidden raw",
)
expect_fail(
    "rejects parenthesized (std::fopen) and (free)",
    rules.check_no_raw_fd_or_file_handles(
        "src/config/Settings.cpp",
        'FILE* f = (std::fopen)(p, "rb");\n',
    ) + rules.check_no_raw_heap_management(
        "src/config/Settings.cpp",
        'void g(void* p) { (free)(p); }\n',
    ),
    "forbidden",
)

# 18. No ignored chmod/fchmod errors and no hand-rolled shared_ptr<bool> alive guards
expect_pass(
    "checked chmod/fchmod and operation-scoped shared_ptr<bool> flags pass",
    rules.check_no_ignored_permission_syscalls(
        "src/support/FileLock.cpp",
        'if (::fchmod(fd, 0600) != 0) { return Fail(ErrorCode::kIoError, "bad"); }\n'
        'if (::chmod(p, 0700) != 0) { return Fail(ErrorCode::kIoError, "bad"); }\n',
    ) + rules.check_no_shared_bool_liveness_guard(
        "src/frontend/SessionChannel.cpp",
        'std::shared_ptr<bool> done = std::make_shared<bool>(false);\n'
        'std::shared_ptr<bool> cancelled{};\n',
    ),
)
expect_fail(
    "rejects (void)::fchmod silent permission failure",
    rules.check_no_ignored_permission_syscalls(
        "src/support/FileLock.cpp",
        '(void)::fchmod(fd.Get(), 0600);\n',
    ),
    "ignored chmod()/fchmod()",
)
expect_fail(
    "rejects static_cast<void>(::chmod(...)) silent permission failure",
    rules.check_no_ignored_permission_syscalls(
        "src/frontend/ProviderManager.cpp",
        'static_cast<void>(::chmod(path.c_str(), 0600));\n',
    ),
    "ignored chmod()/fchmod()",
)
expect_fail(
    "rejects std::shared_ptr<bool> alive_ liveness guard",
    rules.check_no_shared_bool_liveness_guard(
        "src/tui/TuiController.cpp",
        'std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};\n',
    ),
    "LifetimeOwner",
)

# 19. No ignored RegisterFd / reactor fcntl(F_SETFL), no unredacted glz::format_error, no orphan headers
expect_pass(
    "checked RegisterFd and fcntl(F_SETFL) pass",
    rules.check_no_ignored_io_setup(
        "src/cli/RpcMode.cpp",
        'if (::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) { return Fail(ErrorCode::kIoError, "bad"); }\n'
        'const Status reg = loop.RegisterFd(fd, EPOLLIN, cb);\n',
    ) + rules.check_no_unredacted_parse_errors(
        "src/cli/RpcMode.cpp",
        'EmitError(std::nullopt, "parse", "Failed to parse command: invalid JSON");\n',
    ),
)
expect_fail(
    "rejects ignored RegisterFd return value",
    rules.check_no_ignored_io_setup(
        "src/cli/RpcMode.cpp",
        '(void)loop.RegisterFd(fd, EPOLLOUT, cb);\n',
    ),
    "ignored RegisterFd()",
)
expect_fail(
    "rejects ignored fcntl(F_SETFL) in reactor I/O layer",
    rules.check_no_ignored_io_setup(
        "src/cli/HeadlessRuntime.hpp",
        '(void)::fcntl(fd_, F_SETFL, flags | O_NONBLOCK);\n',
    ),
    "ignored fcntl(..., F_SETFL, ...)",
)
expect_fail(
    "rejects glz::format_error in CLI wire boundary",
    rules.check_no_unredacted_parse_errors(
        "src/cli/RpcMode.cpp",
        'EmitError(std::nullopt, "parse", glz::format_error(ec, trimmed));\n',
    ),
    "forbidden glz::format_error()",
)
expect_pass(
    "public header included by src/ and allowlisted Overloaded.hpp pass",
    rules.check_no_orphan_public_headers([
        ("include/pike/support/Overloaded.hpp", "#pragma once\n"),
        ("include/pike/cli/RpcMode.hpp", "#pragma once\n"),
        ("src/cli/RpcMode.cpp", '#include "pike/cli/RpcMode.hpp"\n'),
    ]),
)
expect_fail(
    "rejects orphan public header with zero production includes",
    rules.check_no_orphan_public_headers([
        ("include/pike/frontend/DeadCodec.hpp", "#pragma once\n"),
        ("src/frontend/FrontendRuntime.cpp", '#include "pike/frontend/FrontendRuntime.hpp"\n'),
    ]),
    "orphan public header",
)

if failed:
    sys.exit(1)
print("PASS: architecture rules tests")
