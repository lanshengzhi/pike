#!/usr/bin/env python3
"""Regression cases for the mechanical architecture rules."""
import pathlib
import tempfile
import unittest

import check_architecture_rules as rules


# Each row contains a scenario label, checker arguments, and an optional diagnostic.
CMAKE_PATH = 'cmake/ArchitectureBoundary.cmake'
CMAKE_BASE = '\n'.join((
    'set(_allowed_pike_support "")',
    'set(_allowed_pike_config pike_support)',
    'set(_allowed_pike_ai pike_support pike_config)',
    'set(_allowed_pike_tools pike_support pike_config pike_ai)',
    'set(_allowed_pike_session pike_support pike_config pike_ai pike_tools)',
    'set(_allowed_pike_frontend pike_support pike_config pike_ai pike_tools pike_session)',
    'set(_allowed_pike_cli pike_support pike_config pike_ai pike_tools pike_session pike_frontend)',
    'set(_allowed_pike_tui pike_support pike_config pike_ai pike_tools pike_session pike_frontend)',
))


RULE_CASES = (
    ('header_hygiene', (
        ('public header with stdlib (<coroutine>), POSIX, and pike headers', 'include/pike/support/Task.hpp',
         '#pragma once\n'
         '// #include <curl/curl.h>\n'
         '#include <coroutine>\n'
         '#include <string>\n'
         '#include <sys/eventfd.h>\n'
         '#include <sys/types.h>\n'
         '#include "pike/support/Result.hpp"\n', None),
        ('cpp file may include private third-party header', 'src/support/CurlDriver.cpp',
         '#include <curl/curl.h>\n#include <md4c.h>\n#include <utf8proc.h>\n', None),
        ('public header includes curl.h', 'include/pike/support/HttpClient.hpp',
         '#pragma once\n#include <curl/curl.h>\n', 'curl/curl.h'),
        ('public header includes md4c.h', 'include/pike/session/SessionDirectory.hpp',
         '#pragma once\n#include <md4c.h>\n', 'md4c.h'),
        ('public header includes any unallowlisted third-party header (future deps)', 'include/pike/tui/TuiApp.hpp',
         '#pragma once\n#include <utf8proc.h>\n#include <glaze/glaze.hpp>\n', 'utf8proc.h'),
        ('public header rejects third-party C headers', 'include/pike/tools/ToolPipeline.hpp',
         '#pragma once\n#include <md4c.h>\n', 'md4c.h'),
        ('public support header rejects linux/landlock.h', 'include/pike/support/PathUtils.hpp',
         '#pragma once\n#include <linux/landlock.h>\n', 'linux/landlock.h'),
    )),
    ('single_threaded', (
        ('pthread_sigmask and comments/strings allowed', 'src/support/ProcDriver.cpp',
         '#include <pthread.h>\n'
         '// Never use #include <thread> or std::mutex\n'
         'const char* note = "pthread_create is forbidden";\n'
         'int f() { return ::pthread_sigmask(0, nullptr, nullptr); }\n', None),
        ('OffloadPool.cpp may use <thread>, <mutex>, and <condition_variable>', 'src/support/OffloadPool.cpp',
         '#include <condition_variable>\n'
         '#include <mutex>\n'
         '#include <thread>\n'
         'void f() { std::mutex m; std::condition_variable cv; std::thread t; }\n', None),
        ('OffloadPool.hpp public header must NOT include <thread> or <mutex>', 'include/pike/support/OffloadPool.hpp',
         '#pragma once\n#include <mutex>\n', '<mutex>'),
        ('OffloadPool.cpp still rejects <future> and std::async', 'src/support/OffloadPool.cpp',
         '#include <future>\nvoid f() { (void)std::async([]{}); }\n', '<future>'),
        ('rejects <thread>', 'src/session/PromptRun.cpp', '#include <thread>\n', '<thread>'),
        ('rejects <mutex>', 'include/pike/ai/ModelRuntime.hpp', '#include <mutex>\n', '<mutex>'),
        ('rejects <condition_variable>', 'src/tools/McpPeer.cpp',
         '#include <condition_variable>\n', '<condition_variable>'),
        ('rejects pthread_create', 'src/support/EventLoop.cpp',
         'int f() { return pthread_create(0, 0, 0, 0); }\n', 'pthread_create'),
        ('rejects std::jthread', 'src/support/HttpClient.cpp', 'void f() { std::jthread t; }\n', 'std::jthread'),
    )),
    ('source_layering', (
        ('pike_session may include pike_ai, pike_config, and pike_tools', 'src/session/PromptRun.cpp',
         '#include "pike/ai/ModelMessage.hpp"\n'
         '#include "pike/config/Settings.hpp"\n'
         '#include "pike/tools/ToolPipeline.hpp"\n', None),
        ('pike_config may include pike_support', 'src/config/AgentPaths.cpp',
         '#include "pike/support/Result.hpp"\n', None),
        ('pike_config must not include pike_session or pike_ai', 'src/config/ResourceLoader.cpp',
         '#include "pike/session/SessionCoordinator.hpp"\n', 'pike_config must not include'),
        ('src/ai may include pike_config privately', 'src/ai/ModelRuntime.cpp',
         '#include "pike/config/AgentPaths.hpp"\n', None),
        ('include/pike/ai public header must not include pike_config', 'include/pike/ai/ModelRuntime.hpp',
         '#include "pike/config/Settings.hpp"\n', 'public header in pike_ai must not include'),
        ('pike_support must not include pike_config or pike_ai', 'include/pike/support/EventLoop.hpp',
         '#include "pike/config/AgentPaths.hpp"\n', 'pike_support must not include'),
        ('pike_ai must not include pike_session', 'src/ai/AnthropicProtocolAdapter.cpp',
         '#include "pike/session/ConversationRecord.hpp"\n', 'pike_ai must not include'),
        ('pike_tools must not include pike_session', 'src/tools/ToolPipeline.cpp',
         '#include "pike/session/ReadModel.hpp"\n', 'pike_tools must not include'),
    )),
    ('cmake_layer_dag_sync', (
        ('ArchitectureBoundary.cmake layer DAG matches LAYER_ALLOWED_PIKE_SUBDIRS', CMAKE_PATH,
         (rules.ROOT / CMAKE_PATH).read_text(encoding='utf-8'), None),
        ('drifted ArchitectureBoundary.cmake layer DAG is rejected', CMAKE_PATH,
         CMAKE_BASE.replace('set(_allowed_pike_tools pike_support pike_config pike_ai)',
                                'set(_allowed_pike_tools pike_support pike_config pike_ai pike_session)'), 'drifted from'),
        ('commented-out _allowed_pike_* lines in ArchitectureBoundary.cmake are ignored', CMAKE_PATH,
         '# set(_allowed_pike_tools pike_support pike_session)\n'
             + CMAKE_BASE.replace('set(_allowed_pike_support "")', 'set(_allowed_pike_support "")  # root layer'), None),
        ('duplicate _allowed_pike_* definition in ArchitectureBoundary.cmake is rejected', CMAKE_PATH,
         CMAKE_BASE.replace('set(_allowed_pike_session pike_support pike_config pike_ai pike_tools)',
                                'set(_allowed_pike_session pike_support pike_config pike_ai pike_tools)\n'
                                'set(_allowed_pike_session pike_support pike_config pike_ai pike_tools)'), 'duplicate _allowed_pike_session'),
    )),
    ('run_until', (
        ('src/tools must not call RunUntil', 'src/tools/ToolPipeline.cpp',
         'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n', 'forbidden EventLoop::RunUntil'),
    )),
    ('source_layering', (
        ('pike_session must not include md4c or utf8proc', 'src/session/ReadModel.cpp',
         '#include <md4c.h>\n', 'pike_session must not include'),
        ('frontend may include sanctioned session protocol headers', 'src/tui/TuiApp.cpp',
         '#include "pike/session/SessionCoordinator.hpp"\n'
         '#include "pike/session/SessionCommand.hpp"\n'
         '#include "pike/session/ReadModel.hpp"\n'
         '#include "pike/session/SessionDirectory.hpp"\n'
         '#include "pike/session/ConversationRecord.hpp"\n', None),
        ('SessionChannel composition root may include SessionMcpAttachment', 'src/frontend/SessionChannel.cpp',
         '#include "pike/session/SessionMcpAttachment.hpp"\n', None),
        ('frontend header must not include non-existent session header', 'include/pike/frontend/SessionChannel.hpp',
         '#include "pike/session/NonExistentHeader.hpp"\n', 'NonExistentHeader.hpp'),
        ('frontend must not include session-internal ContextCompaction or ContextCompiler', 'src/cli/PrintMode.cpp',
         '#include "pike/session/ContextCompaction.hpp"\n#include "pike/session/ContextCompiler.hpp"\n', 'ContextCompaction.hpp'),
        ('pike_frontend must not include pike/cli or pike/tui', 'src/frontend/SessionChannel.cpp',
         '#include "pike/cli/CliApp.hpp"\n', 'pike_frontend must not include'),
        ('pike_cli must not include pike/tui or md4c', 'src/cli/PrintMode.cpp',
         '#include "pike/tui/TuiApp.hpp"\n', 'pike_cli must not include'),
        ('pike_tui must not include pike/cli', 'src/tui/TuiApp.cpp',
         '#include "pike/cli/CliApp.hpp"\n', 'pike_tui must not include'),
    )),
    ('combined', (
        ('frontend and EventLoop may call RunUntil', (
            ('run_until', 'src/cli/PrintMode.cpp',
             'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n'),
            ('run_until', 'src/support/EventLoop.cpp',
             'Status EventLoop::RunUntil(OpId op, Deadline d) { return Ok(); }\n'),
            ('run_until', 'include/pike/support/EventLoop.hpp',
             'Status RunUntil(OpId target, Deadline deadline);\n'),
        ), None),
    )),
    ('run_until', (
        ('src/support/HttpClient.cpp must not call RunUntil', 'src/support/HttpClient.cpp',
         'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n', 'forbidden EventLoop::RunUntil'),
        ('RunUntil in comments or string literals in core layers is ignored', 'src/ai/AnthropicProtocolAdapter.cpp',
         '// Never call RunUntil here\nconst char* msg = "RunUntil banned";\n', None),
        ('src/support/ProcDriver.cpp must not call RunUntil', 'src/support/ProcDriver.cpp',
         'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n', 'forbidden EventLoop::RunUntil'),
        ('include/pike/support (non-EventLoop) must not call RunUntil', 'include/pike/support/ProcDriver.hpp',
         'inline void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n', 'forbidden EventLoop::RunUntil'),
        ('src/ai must not call RunUntil', 'src/ai/AnthropicProtocolAdapter.cpp',
         'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n', 'forbidden EventLoop::RunUntil'),
        ('include/pike/ai must not call RunUntil', 'include/pike/ai/ModelRuntime.hpp',
         'inline void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n', 'forbidden EventLoop::RunUntil'),
        ('src/session must not call RunUntil', 'src/session/PromptRun.cpp',
         'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n', 'forbidden EventLoop::RunUntil'),
        ('src/tools must not call RunUntil', 'src/tools/ToolPipeline.cpp',
         'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n', 'forbidden EventLoop::RunUntil'),
    )),
    ('terminal_escapes', (
        ('frontend tui may emit terminal escape sequences', 'src/tui/DifferentialRenderer.cpp',
         'const char* sync = "\\x1b[?2026h";\n', None),
        ('comments in pike_session mentioning escape codes are allowed', 'src/session/ReadModel.cpp',
         '// Never emit \\x1b[31m in pike_session\nconst char* ok = "plain";\n', None),
        ('pike_session rejects hex escape literal', 'src/session/ReadModel.cpp',
         'const char* bad = "\\x1b[31mred\\x1b[0m";\n', 'forbidden terminal escape sequence'),
        ('pike_session rejects octal escape literal', 'include/pike/session/ReadModel.hpp',
         'constexpr const char* kBad = "\\033[0m";\n', 'forbidden terminal escape sequence'),
    )),
    ('markdown_links', (
        ('valid relative links, external urls, anchors, and code blocks pass', 'AGENTS.md',
         '[glossary](./GLOSSARY.md#language)\n'
         '[ext](https://example.com/does-not-exist)\n'
         '[anchor](#verification)\n'
         '`[inline](./nope.md)`\n'
         '```md\n'
         '[fenced](./also-nope.md)\n'
         '```\n', None),
        ('broken relative markdown link fails', 'AGENTS.md',
         'See [missing](./docs/does-not-exist.md).\n', 'broken relative link'),
    )),
    ('blocking_process', (
        ('ProcDriver may call fork and waitpid', 'src/support/ProcDriver.cpp',
         'pid_t p = fork(); waitpid(p, nullptr, WNOHANG);\n', None),
        ('comments and literals mentioning fork/system are allowed', 'src/tui/TerminalCapabilities.cpp',
         '// Never call fork() or waitpid()\nconst char* s = "popen() banned";\n', None),
        ('frontend helper must not call fork or waitpid', 'src/tui/TerminalCapabilities.cpp',
         'void copy() { pid_t p = ::fork(); ::waitpid(p, nullptr, 0); }\n', 'forbidden blocking process call'),
        ('core layer must not call popen or system', 'src/tools/ToolPipeline.cpp',
         'int run() { return std::system("ls"); }\n', 'forbidden blocking process call'),
    )),
    ('duplicate_test_cases', (
        ('unique TEST_CASE names including concatenated literals pass', [
            ('tests/a.cpp', 'TEST_CASE("first test") {}\nTEST_CASE("second " "test") {}\n'),
            ('tests/b.cpp', '// TEST_CASE("first test") {}\nTEST_CASE("third test") {}\n'),
        ], None),
        ('duplicate TEST_CASE across files fails', [
            ('tests/a.cpp', 'TEST_CASE("same " "name") {}\n'),
            ('tests/b.cpp', 'TEST_CASE("same name") {}\n'),
        ], 'duplicate TEST_CASE name'),
    )),
    ('blocking_wait', (
        ('EventLoop may call epoll_wait', 'src/support/EventLoop.cpp',
         'int n = epoll_wait(fd, events, 64, timeout);\n', None),
        ('member method named poll or select is allowed', 'src/tui/TuiApp.cpp',
         'driver.poll(); ptr->select(1); // sleep(1)\n', None),
        ('sleep outside EventLoop fails', 'src/tools/ToolPipeline.cpp',
         'void wait() { ::sleep(1); }\n', 'forbidden blocking wait call'),
        ('poll outside EventLoop fails', 'src/tui/TerminalInput.cpp',
         'int r = poll(&pfd, 1, 10);\n', 'forbidden blocking wait call'),
    )),
    ('no_throwing_stdlib', (
        ('non-throwing filesystem overloads with error_code pass', 'src/config/Settings.cpp',
         'std::error_code ec;\n'
         'bool ok = fs::exists(fs::path{p}, ec);\n'
         'fs::rename(a, b, ec);\n'
         'auto cwd = std::filesystem::current_path(ec);\n'
         'fs::directory_iterator it{p, fs::directory_options::skip_permission_denied, ec};\n'
         'const fs::directory_iterator end{};\n'
         'for (fs::recursive_directory_iterator rit(p, ec), rend; rit != rend; rit.increment(ec)) {}\n', None),
        ('rejects <regex> header', 'src/tools/BuiltinSearchTools.cpp', '#include <regex>\n', '<regex>'),
        ('rejects std::stoi', 'src/config/Settings.cpp', 'int n = std::stoi(s);\n', 'std::stoi'),
        ('rejects throwing fs::exists(path) without error_code', 'src/config/Settings.cpp',
         'bool ok = fs::exists(fs::path{p});\n', 'std::filesystem::exists()'),
        ('rejects throwing std::filesystem::rename(a, b) without error_code', 'src/config/Settings.cpp',
         'std::filesystem::rename(a, b);\n', 'std::filesystem::rename()'),
        ('rejects 1-argument throwing fs::directory_iterator(p)', 'src/support/PathUtils.cpp',
         'for (const auto& entry : fs::directory_iterator(p)) { (void)entry; }\n', 'std::filesystem::directory_iterator'),
        ('rejects 1-argument throwing std::filesystem::recursive_directory_iterator(p)', 'src/tools/BuiltinSearchTools.cpp',
         'std::filesystem::recursive_directory_iterator it{p};\n', 'std::filesystem::recursive_directory_iterator'),
    )),
    ('no_bare_nolint', (
        ('explicit NOLINT(check) and NOLINTEND pass', 'include/pike/support/Result.hpp',
         '// NOLINT(cppcoreguidelines-explicit-constructor)\n'
         '// NOLINTNEXTLINE(readability-identifier-naming)\n'
         '// NOLINTBEGIN(bugprone-foo)\n'
         '// NOLINTEND\n'
         'const char* s = "NOLINT";\n', None),
        ('rejects bare NOLINT', 'src/support/Result.cpp', 'int x = 0; // NOLINT\n', 'bare "NOLINT"'),
        ('rejects bare NOLINTNEXTLINE', 'src/support/Result.cpp',
         '// NOLINTNEXTLINE\nint x = 0;\n', 'bare "NOLINTNEXTLINE"'),
    )),
    ('no_c_assert', (
        ('static_assert, custom assert helpers, comments, and literals pass', 'src/support/Result.cpp',
         'static_assert(sizeof(int) >= 4);\n'
         'void check() { my_assert(true); obj.assert(1); ptr->assert(2); }\n'
         '// assert(false) and #include <cassert>\n'
         'const char* msg = "assert(false)";\n', None),
        ('rejects #include <cassert>', 'src/session/PromptRun.cpp', '#include <cassert>\n', '<cassert>'),
        ('rejects #include <assert.h>', 'include/pike/support/Result.hpp', '#include <assert.h>\n', '<assert.h>'),
        ('rejects bare assert(false)', 'src/tools/ToolPipeline.cpp',
         'void f(bool ok) { assert(ok); }\n', 'forbidden bare assert() call'),
    )),
    ('capturing_coroutine_lambdas', (
        ('allows captureless [] lambda coroutine with explicit parameters', 'src/session/PromptRun.cpp',
         'auto fn = [](int x) -> pike::Task<int> { co_return x + 1; };\n', None),
        ('rejects capturing [&] lambda coroutine', 'tests/ai/ModelRuntimeTest.cpp',
         'auto op = pike::StartTask(loop, [&]() -> pike::Task<void> { co_return; }());\n', 'CP.51'),
    )),
    ('version_macro_ssot', (
        ('Version.hpp is allowed to reference PIKE_VERSION_STRING', 'include/pike/support/Version.hpp',
         '#ifndef PIKE_VERSION_STRING\n'
         '#define PIKE_VERSION_STRING "0.1.0"\n'
         '#endif\n'
         'inline constexpr std::string_view kVersion = PIKE_VERSION_STRING;\n', None),
        ('other files must not reference PIKE_VERSION_STRING directly', 'src/cli/CliApp.cpp',
         'const char* v = PIKE_VERSION_STRING;\n', 'PIKE_VERSION_STRING'),
    )),
    ('source_layering', (
        ('parent path traversal in #include is rejected', 'src/frontend/SessionChannel.cpp',
         '#include "../session/JsonlSessionStore.hpp"\n', 'forbidden parent/src traversal'),
        ('cross-directory private header in #include is rejected', 'src/frontend/SessionChannel.cpp',
         '#include "JsonlSessionStore.hpp"\n', 'private header'),
    )),
    ('adr_references', (
        ('valid ADR reference passes',
         'src/session/PromptRun.cpp',
         '// Enforced per ADR-0001 and ADR-0003.\n',
         frozenset({'0001', '0003'}),
         None),
        ('stale ADR reference fails',
         'src/session/PromptRun.cpp',
         '// Legacy ADR-0014 reference.\n',
         frozenset({'0001', '0003'}),
         'ADR-0014'),
    )),
    ('legacy_debt_tokens', (
        ('clean source/docs text passes historical debt check', 'src/session/PromptRun.cpp',
         '// SliceView slice_data{}; FormatStopReason();\n', None),
    )),
    ('raw_heap_management', (
        ('deleted special members, smart pointers, and digit separators pass', 'src/tui/SessionOverlay.cpp',
         "constexpr int kMs = 1'000'000;\n"
         'struct S { S(const S&) = delete; S& operator=(const S&) = delete; };\n'
         'const char* label = "+ new session";\n'
         'const char* key = "app.session.delete";\n'
         'auto p = std::make_unique<int>(42);\n', None),
        ('rejects raw new expression', 'src/support/CurlDriver.cpp',
         'auto* ctx = new int(1);\n', 'forbidden raw "new"'),
        ('rejects raw delete expression', 'src/support/CurlDriver.cpp',
         'void cleanup(int* p) { delete p; }\n', 'forbidden raw "delete"'),
        ('rejects std::malloc and free', 'src/support/CurlDriver.cpp',
         'void* p = std::malloc(16); free(p);\n', 'forbidden C heap allocator'),
    )),
    ('combined', (
        ('UniqueFd.hpp and ProcDriver.cpp are allowlisted for raw close/fopen', (
            ('raw_fd_or_file_handles', 'include/pike/support/UniqueFd.hpp',
             'int r = ::close(fd); FILE* f = std::fopen(p, "rb"); std::fclose(f);\n'),
            ('raw_fd_or_file_handles', 'src/support/ProcDriver.cpp',
             'close(fd);\n'),
            ('raw_fd_or_file_handles', 'src/tools/BuiltinFileTools.cpp',
             'fd.Close(); obj.close(); ptr->close();\n'),
        ), None),
    )),
    ('raw_fd_or_file_handles', (
        ('rejects raw ::close outside allowlist', 'src/tools/BuiltinFileTools.cpp',
         'void f(int fd) { ::close(fd); }\n', 'forbidden raw close() call'),
        ('rejects parenthesized (::close)(fd) outside allowlist', 'src/tools/BuiltinFileTools.cpp',
         'void f(int fd) { (::close)(fd); }\n', 'forbidden raw close() call'),
        ('rejects raw std::fopen outside allowlist', 'src/config/Settings.cpp',
         'FILE* f = std::fopen(p, "rb");\n', 'forbidden raw'),
    )),
    ('combined', (
        ('rejects parenthesized (std::fopen) and (free)', (
            ('raw_fd_or_file_handles', 'src/config/Settings.cpp',
             'FILE* f = (std::fopen)(p, "rb");\n'),
            ('raw_heap_management', 'src/config/Settings.cpp',
             'void g(void* p) { (free)(p); }\n'),
        ), 'forbidden'),
    )),
    ('combined', (
        ('checked chmod/fchmod and operation-scoped shared_ptr<bool> flags pass', (
            ('ignored_permission_syscalls', 'src/support/FileLock.cpp',
             'if (::fchmod(fd, 0600) != 0) { return Fail(ErrorCode::kIoError, "bad"); }\n'
             'if (::chmod(p, 0700) != 0) { return Fail(ErrorCode::kIoError, "bad"); }\n'),
            ('shared_bool_liveness_guard', 'src/frontend/SessionChannel.cpp',
             'std::shared_ptr<bool> done = std::make_shared<bool>(false);\n'
             'std::shared_ptr<bool> cancelled{};\n'),
        ), None),
    )),
    ('ignored_permission_syscalls', (
        ('rejects (void)::fchmod silent permission failure', 'src/support/FileLock.cpp',
         '(void)::fchmod(fd.Get(), 0600);\n', 'ignored chmod()/fchmod()'),
        ('rejects static_cast<void>(::chmod(...)) silent permission failure', 'src/ai/ModelRuntimeDisk.cpp',
         'static_cast<void>(::chmod(path.c_str(), 0600));\n', 'ignored chmod()/fchmod()'),
    )),
    ('shared_bool_liveness_guard', (
        ('rejects std::shared_ptr<bool> alive_ liveness guard', 'src/tui/TuiController.cpp',
         'std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};\n', 'LifetimeOwner'),
    )),
    ('combined', (
        ('checked RegisterFd and fcntl(F_SETFL) pass', (
            ('ignored_io_setup', 'src/cli/RpcMode.cpp',
             'if (::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) { return Fail(ErrorCode::kIoError, "bad"); }\n'
             'const Status reg = loop.RegisterFd(fd, EPOLLIN, cb);\n'),
            ('unredacted_parse_errors', 'src/cli/RpcMode.cpp',
             'EmitError(std::nullopt, "parse", "Failed to parse command: invalid JSON");\n'),
        ), None),
    )),
    ('ignored_io_setup', (
        ('rejects ignored RegisterFd return value', 'src/cli/RpcMode.cpp',
         '(void)loop.RegisterFd(fd, EPOLLOUT, cb);\n', 'ignored RegisterFd()'),
        ('rejects ignored fcntl(F_SETFL) in reactor I/O layer', 'src/cli/HeadlessRuntime.hpp',
         '(void)::fcntl(fd_, F_SETFL, flags | O_NONBLOCK);\n', 'ignored fcntl(..., F_SETFL, ...)'),
    )),
    ('unredacted_parse_errors', (
        ('rejects glz::format_error in CLI wire boundary', 'src/cli/RpcMode.cpp',
         'EmitError(std::nullopt, "parse", glz::format_error(ec, trimmed));\n', 'forbidden glz::format_error()'),
    )),
    ('unsafe_glaze_write', (
        ('rejects bare glz::write_json in src/', 'src/cli/RpcMode.cpp',
         'auto s = glz::write_json(wire);\n', 'direct "glz::write_json"'),
        ('rejects direct glz::write in src/', 'src/session/JsonlSessionCodec.cpp',
         '(void)glz::write<kWriteOpts>(v, out);\n', 'direct "glz::write"'),
        ('rejects glz::write_json_partial in src/', 'src/tools/BashRender.cpp',
         '(void)glz::write_json_partial(v, keys, out);\n', 'direct "glz::write_json_partial"'),
        ('rejects glz::write_file_json in src/', 'src/config/Settings.cpp',
         '(void)glz::write_file_json(v, path, buf);\n', 'direct "glz::write_file_json"'),
        ('rejects glz::write_ndjson in src/', 'src/session/JsonlSessionCodec.cpp',
         '(void)glz::write_ndjson(v, out);\n', 'direct "glz::write_ndjson"'),
        ('rejects glz::write_jsonc in src/', 'src/config/Settings.cpp',
         '(void)glz::write_jsonc(v, out);\n', 'direct "glz::write_jsonc"'),
        ('rejects glz::to<glz::JSON> in src/', 'src/tools/McpProtocol.cpp',
         'glz::to<glz::JSON, Wire>::op(v, ctx, b, ix);\n', 'direct "glz::to<glz::JSON"'),
        ('rejects glz::generic::dump() in glaze-using src/', 'src/config/Settings.cpp',
         '#include <glaze/glaze.hpp>\nauto dumped = wrapper.dump();\n', 'direct Glaze .dump()'),
        ('allows unrelated .dump() in non-glaze src/', 'src/support/Debug.cpp',
         'auto dumped = state.dump();\n', None),
        ('allows glz::write inside JsonWrite.hpp SSOT', 'src/json/pike_json/JsonWrite.hpp',
         'return glz::write<kSafeOpts<Opts>>(value, buffer);\n', None),
        ('allows pike::json::Write in src/', 'src/cli/RpcMode.cpp',
         'auto ec = pike::json::Write(wire, out);\n', None),
    )),
    ('header_hygiene', (
        ('rejects pike_json/JsonWrite.hpp inside public include/pike/', 'include/pike/tools/Bad.hpp',
         '#include "pike_json/JsonWrite.hpp"\n', 'third-party header'),
    )),
    ('source_layering', (
        ('allows pike_json/JsonWrite.hpp from src/ modules', 'src/tools/BashRender.cpp',
         '#include "pike_json/JsonWrite.hpp"\n', None),
        ('rejects pike/* include inside src/json/', 'src/json/pike_json/JsonWrite.hpp',
         '#include "pike/support/Result.hpp"\n', 'must not include "pike/support/Result.hpp"'),
        ('rejects TUI third-party header inside src/json/', 'src/json/pike_json/JsonWrite.hpp',
         '#include <md4c.h>\n', 'must not include "md4c.h"'),
    )),
    ('no_orphan_public_headers', (
        ('public header included by src/ and allowlisted Overloaded.hpp pass', [
            ('include/pike/support/Overloaded.hpp', '#pragma once\n'),
            ('include/pike/cli/RpcMode.hpp', '#pragma once\n'),
            ('src/cli/RpcMode.cpp', '#include "pike/cli/RpcMode.hpp"\n'),
        ], None),
        ('rejects orphan public header with zero production includes', [
            ('include/pike/frontend/DeadCodec.hpp', '#pragma once\n'),
            ('src/frontend/SessionChannel.cpp', '#include "pike/frontend/SessionChannel.hpp"\n'),
        ], 'orphan public header'),
    )),
    ('no_orphan_private_headers', (
        ('private header included by sibling cpp passes', [
            ('src/tools/BashRender.hpp', '#pragma once\n'),
            ('src/tools/BashRender.cpp', '#include "BashRender.hpp"\n'),
        ], None),
        ('shared pike_json/JsonWrite.hpp included from src/ passes', [
            ('src/json/pike_json/JsonWrite.hpp', '#pragma once\n'),
            ('src/cli/RpcMode.cpp', '#include "pike_json/JsonWrite.hpp"\n'),
        ], None),
        ('rejects orphan private header with zero src includes', [
            ('src/tools/DeadInternal.hpp', '#pragma once\n'),
            ('src/tools/ToolPipeline.cpp', '#include "ToolPipelineImpl.hpp"\n'),
        ], 'orphan private header'),
    )),
    ('no_dead_public_config_fields', (
        ('public Config fields referenced under src/ pass', [
            ('include/pike/tools/ToolPipeline.hpp',
             'struct CodemodeConfig {\n  std::size_t max_tool_calls{200};\n};\n'),
            ('src/tools/CodemodeExecutor.cpp',
             'const auto cap = cfg.max_tool_calls;\n'),
        ], None),
        ('rejects public Config field with zero references under src/', [
            ('include/pike/tools/ToolPipeline.hpp',
             'struct CodemodeConfig {\n  std::string dead_hook{};\n};\n'),
            ('src/tools/CodemodeExecutor.cpp',
             'void Run() {}\n'),
        ], 'public config field "CodemodeConfig::dead_hook"'),
    )),
    ('legacy_debt_tokens', (
        ('historical debt token rejected: FTXUI', 'src/session/PromptRun.cpp', '// FTXUI leftover', 'FTXUI'),
        ('historical debt token rejected: MagpieGateway', 'src/session/PromptRun.cpp',
         '// MagpieGateway leftover', 'MagpieGateway'),
        ('historical debt token rejected: pi parity', 'src/session/PromptRun.cpp', '// pi parity check', 'pi parity'),
        ('historical debt token rejected: JSONL v3', 'src/session/PromptRun.cpp', '// JSONL v3 format', 'JSONL v3'),
        ('historical debt token rejected: Slice 13', 'src/session/PromptRun.cpp', '// Slice 13 rollout', 'Slice 13'),
    )),
)


def check(rule, *args):
    if hasattr(rules, f'check_{rule}'):
        return getattr(rules, f'check_{rule}')(*args)
    if rule in rules.REGEX_RULES:
        return rules.check_regex_rules(*args, rule)
    if rule == 'no_c_assert':
        path, source = args
        return rules.check_assert_headers(path, rules.iter_includes(source)) + rules.check_regex_rules(
            path, source, 'c_assert',
        )
    if rule == 'combined':
        return [error for name, *inputs in args[0] for error in check(name, *inputs)]
    return getattr(rules, f'check_{rule}')(*args)


class ArchitectureRulesTest(unittest.TestCase):
    def test_rule_cases(self):
        for rule, cases in RULE_CASES:
            for label, *args, expected in cases:
                with self.subTest(rule=rule, scenario=label):
                    errors = check(rule, *args)
                    if expected is None:
                        self.assertEqual(errors, [])
                    else:
                        self.assertTrue(any(expected in error for error in errors), errors)

    def test_adr_status_and_discovery(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            adr = root / 'docs' / 'adr'
            adr.mkdir(parents=True)
            (adr / '0001-reactor.md').write_text(
                '# ADR-0001: Reactor\n\n- Status: accepted\n', encoding='utf-8',
            )
            ids, errors = rules.collect_accepted_adrs(root)
            self.assertEqual(errors, [])
            self.assertEqual(ids, frozenset({'0001'}))

            (adr / '0009-legacy.md').write_text(
                '# ADR-0009: Old\n\n- Status: superseded\n', encoding='utf-8',
            )
            _, errors = rules.collect_accepted_adrs(root)
            self.assertTrue(any('must have "Status: accepted"' in error for error in errors), errors)


if __name__ == '__main__':
    unittest.main()
