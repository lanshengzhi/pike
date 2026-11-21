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


# 1. Header hygiene (AGENTS.md rule 2)
expect_pass(
    "public header without third-party heavy headers",
    rules.check_header_hygiene(
        "include/pike/support/CurlDriver.hpp",
        '#pragma once\n// #include <curl/curl.h>\n#include <string>\n',
    ),
)
expect_pass(
    "cpp file may include private third-party header",
    rules.check_header_hygiene(
        "src/support/CurlDriver.cpp",
        '#include <curl/curl.h>\n',
    ),
)
expect_fail(
    "public header includes curl.h",
    rules.check_header_hygiene(
        "include/pike/support/CurlDriver.hpp",
        '#pragma once\n#include <curl/curl.h>\n',
    ),
    "curl/curl.h",
)
expect_fail(
    "public header includes sqlite3.h",
    rules.check_header_hygiene(
        "include/pike/session/JournalWriter.hpp",
        '#pragma once\n#include "sqlite3.h"\n',
    ),
    "sqlite3.h",
)
expect_fail(
    "public header includes quickjs.h",
    rules.check_header_hygiene(
        "include/pike/tools/CodemodeSandbox.hpp",
        '#pragma once\n#include <quickjs.h>\n',
    ),
    "quickjs.h",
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
    "pike_session may include pike_ai and pike_tools",
    rules.check_source_layering(
        "src/session/PromptRun.cpp",
        '#include "pike/ai/ModelMessage.hpp"\n#include "pike/tools/ToolPipeline.hpp"\n',
    ),
)
expect_fail(
    "pike_support must not include pike_ai",
    rules.check_source_layering(
        "include/pike/support/EventLoop.hpp",
        '#include "pike/ai/MagpieGateway.hpp"\n',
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
    "pike_session must not include ftxui",
    rules.check_source_layering(
        "src/session/ReadModel.cpp",
        '#include <ftxui/dom/elements.hpp>\n',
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
    "frontend_cli must not include ftxui or pike/tui",
    rules.check_source_layering(
        "src/frontend/cli/PrintMode.cpp",
        '#include <ftxui/dom/elements.hpp>\n',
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
  PUBLIC pike_support ftxui::dom pike_compile_options
)
add_executable(pike main.cpp)
target_link_libraries(pike PRIVATE pike_support pike_frontend_tui pike_compile_options)
"""
SAMPLE_DOC_OK = """
# Module Dependencies

| Module | Depends on | Third-party, kept private |
| --- | --- | --- |
| `pike_support` | Abseil (inlined_vector) | libcurl |
| `pike_frontend_tui` | `pike_support`, ftxui (a pure rasterizer, [ADR-0003](./adr/0003.md)) | — |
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

# 5. Reactor-native async core: no RunUntil in src/ai, src/session, src/tools (except CodemodeSandbox.cpp)
expect_pass(
    "CodemodeSandbox.cpp may call RunUntil",
    rules.check_no_run_until(
        "src/tools/CodemodeSandbox.cpp",
        'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n',
    ),
)
expect_pass(
    "frontend and support may call RunUntil",
    rules.check_no_run_until(
        "src/frontend/cli/PrintMode.cpp",
        'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n',
    ) + rules.check_no_run_until(
        "src/support/HttpClient.cpp",
        'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n',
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

if failed:
    sys.exit(1)
print("PASS: architecture rules tests")
