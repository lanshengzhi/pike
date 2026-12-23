#!/usr/bin/env python3
"""Regression cases for the mechanical architecture rules."""
import pathlib
import tempfile
import unittest

import check_architecture_rules as rules

CMAKE_PATH = 'cmake/ArchitectureBoundary.cmake'
CMAKE_BASE = '\n'.join((
    'set(_allowed_pike_support "")',
    'set(_allowed_pike_config pike_support)',
    'set(_allowed_pike_ai pike_support pike_config)',
    'set(_allowed_pike_tools pike_support pike_config pike_ai)',
    'set(_allowed_pike_session pike_support pike_config pike_ai pike_tools)',
    'set(_allowed_pike_frontend pike_support pike_config pike_ai pike_tools pike_session)',
    'set(_allowed_pike_agents pike_support pike_config pike_ai pike_tools pike_session pike_frontend)',
    'set(_allowed_pike_cli pike_support pike_config pike_ai pike_tools pike_session pike_frontend pike_agents)',
    'set(_allowed_pike_tui pike_support pike_config pike_ai pike_tools pike_session pike_frontend)',
))

# Each group holds (scenario, *checker_args, expected_substring_or_None) rows.
RULE_CASES = (
    ('header_hygiene', (
        ('public header with stdlib (<coroutine>), POSIX, and pike headers', 'include/pike/support/Task.hpp',
         '#pragma once\n// #include <curl/curl.h>\n#include <coroutine>\n#include <string>\n'
         '#include <sys/eventfd.h>\n#include <sys/types.h>\n#include "pike/support/Result.hpp"\n', None),
        ('cpp file may include private third-party header', 'src/support/CurlDriver.cpp',
         '#include <curl/curl.h>\n#include <md4c.h>\n#include <utf8proc.h>\n', None),
        ('public header includes curl.h', 'include/pike/support/HttpClient.hpp', '#pragma once\n#include <curl/curl.h>\n', 'curl/curl.h'),
        ('public header includes md4c.h', 'include/pike/session/SessionDirectory.hpp', '#pragma once\n#include <md4c.h>\n', 'md4c.h'),
        ('public header includes unallowlisted third-party headers', 'include/pike/tui/TuiApp.hpp',
         '#pragma once\n#include <utf8proc.h>\n#include <yyjson.h>\n', 'utf8proc.h'),
        ('public header rejects third-party C headers', 'include/pike/tools/ToolPipeline.hpp', '#pragma once\n#include <md4c.h>\n', 'md4c.h'),
        ('public support header rejects linux/landlock.h', 'include/pike/support/PathUtils.hpp', '#pragma once\n#include <linux/landlock.h>\n', 'linux/landlock.h'),
        ('rejects yyjson.h inside public include/pike/', 'include/pike/tools/Bad.hpp', '#include <yyjson.h>\n', 'third-party header'),
    )),
    ('single_threaded', (
        ('pthread_sigmask and comments/strings allowed', 'src/support/ProcDriver.cpp',
         '#include <pthread.h>\n// Never use #include <thread> or std::mutex\n'
         'const char* note = "pthread_create is forbidden";\nint f() { return ::pthread_sigmask(0, nullptr, nullptr); }\n', None),
        ('OffloadPool.cpp may use <thread>, <mutex>, and <condition_variable>', 'src/support/OffloadPool.cpp',
         '#include <condition_variable>\n#include <mutex>\n#include <thread>\n'
         'void f() { std::mutex m; std::condition_variable cv; std::thread t; }\n', None),
        ('OffloadPool.hpp public header must NOT include <thread> or <mutex>', 'include/pike/support/OffloadPool.hpp', '#pragma once\n#include <mutex>\n', '<mutex>'),
        ('OffloadPool.cpp still rejects <future> and std::async', 'src/support/OffloadPool.cpp', '#include <future>\nvoid f() { (void)std::async([]{}); }\n', '<future>'),
        ('rejects <thread>', 'src/session/PromptRun.cpp', '#include <thread>\n', '<thread>'),
        ('rejects <mutex>', 'include/pike/ai/ModelRuntime.hpp', '#include <mutex>\n', '<mutex>'),
        ('rejects <condition_variable>', 'src/tools/McpPeer.cpp', '#include <condition_variable>\n', '<condition_variable>'),
        ('rejects pthread_create', 'src/support/EventLoop.cpp', 'int f() { return pthread_create(0, 0, 0, 0); }\n', 'pthread_create'),
        ('rejects std::jthread', 'src/support/HttpClient.cpp', 'void f() { std::jthread t; }\n', 'std::jthread'),
    )),
    ('source_layering', (
        ('pike_session may include pike_ai, pike_config, and pike_tools', 'src/session/PromptRun.cpp',
         '#include "pike/ai/ModelMessage.hpp"\n#include "pike/config/Settings.hpp"\n#include "pike/tools/ToolPipeline.hpp"\n', None),
        ('pike_config may include pike_support', 'src/config/AgentPaths.cpp', '#include "pike/support/Result.hpp"\n', None),
        ('pike_config must not include pike_session or pike_ai', 'src/config/ResourceLoader.cpp', '#include "pike/session/SessionCoordinator.hpp"\n', 'pike_config must not include'),
        ('src/ai may include pike_config privately', 'src/ai/ModelRuntime.cpp', '#include "pike/config/AgentPaths.hpp"\n', None),
        ('include/pike/ai public header must not include pike_config', 'include/pike/ai/ModelRuntime.hpp',
         '#include "pike/config/Settings.hpp"\n', 'public header in pike_ai must not include'),
        ('a layer may include its own internal headers from src/ and from other internal headers', 'src/tui/TuiController.hpp',
         '#include "pike/tui/internal/RenderScheduler.hpp"\n', None),
        ('internal headers may include each other', 'include/pike/tui/internal/TuiSession.hpp',
         '#include "pike/tui/internal/RenderScheduler.hpp"\n', None),
        ('another layer must not include an internal header', 'src/app/main.cpp',
         '#include "pike/tui/internal/RenderScheduler.hpp"\n', 'visible only to pike_tui and tests'),
        ('a public header must not expose an internal header', 'include/pike/tui/TuiApp.hpp',
         '#include "pike/tui/internal/TuiSession.hpp"\n', 'public header must not include internal header'),
        ('pike_support must not include pike_config or pike_ai', 'include/pike/support/EventLoop.hpp', '#include "pike/config/AgentPaths.hpp"\n', 'pike_support must not include'),
        ('pike_ai must not include pike_session', 'src/ai/AnthropicProtocolAdapter.cpp', '#include "pike/session/ConversationRecord.hpp"\n', 'pike_ai must not include'),
        ('pike_tools must not include pike_session', 'src/tools/ToolPipeline.cpp', '#include "pike/session/ReadModel.hpp"\n', 'pike_tools must not include'),
        ('pike_session must not include md4c or utf8proc', 'src/session/ReadModel.cpp', '#include <md4c.h>\n', 'pike_session must not include'),
        ('pike_session must not include quickjs.h', 'src/session/ReadModel.cpp', '#include <quickjs.h>\n', 'confined strictly to pike_tools'),
        ('pike_tools may include quickjs.h privately', 'src/tools/CodemodeWorker.cpp', '#include <quickjs.h>\n', None),
        ('frontend may include sanctioned session protocol headers', 'src/tui/TuiApp.cpp',
         '#include "pike/session/SessionCoordinator.hpp"\n#include "pike/session/SessionCommand.hpp"\n'
         '#include "pike/session/ReadModel.hpp"\n#include "pike/session/SessionDirectory.hpp"\n'
         '#include "pike/session/ConversationRecord.hpp"\n', None),
        ('SessionChannel composition root may include SessionCoordinator', 'src/frontend/SessionChannel.cpp', '#include "pike/session/SessionCoordinator.hpp"\n', None),
        ('frontend header must not include non-existent session header', 'include/pike/frontend/SessionChannel.hpp',
         '#include "pike/session/NonExistentHeader.hpp"\n', 'NonExistentHeader.hpp'),
        ('frontend must not include session-internal ContextCompaction or ContextCompiler', 'src/cli/PrintMode.cpp',
         '#include "pike/session/ContextCompaction.hpp"\n#include "pike/session/ContextCompiler.hpp"\n', 'ContextCompaction.hpp'),
        ('pike_frontend must not include pike/cli or pike/tui', 'src/frontend/SessionChannel.cpp', '#include "pike/cli/CliApp.hpp"\n', 'pike_frontend must not include'),
        ('pike_cli must not include pike/tui or md4c', 'src/cli/PrintMode.cpp', '#include "pike/tui/TuiApp.hpp"\n', 'pike_cli must not include'),
        ('pike_tui must not include pike/cli', 'src/tui/TuiApp.cpp', '#include "pike/cli/CliApp.hpp"\n', 'pike_tui must not include'),
        ('parent path traversal in #include is rejected', 'src/frontend/SessionChannel.cpp', '#include "../session/JsonlSessionStore.hpp"\n', 'forbidden parent/src traversal'),
        ('cross-directory private header in #include is rejected', 'src/frontend/SessionChannel.cpp', '#include "JsonlSessionStore.hpp"\n', 'private header'),
    )),
    ('cmake_layer_dag_sync', (
        ('ArchitectureBoundary.cmake layer DAG matches LAYER_ALLOWED_PIKE_SUBDIRS', CMAKE_PATH, (rules.ROOT / CMAKE_PATH).read_text(encoding='utf-8'), None),
        ('drifted ArchitectureBoundary.cmake layer DAG is rejected', CMAKE_PATH,
         CMAKE_BASE.replace('set(_allowed_pike_tools pike_support pike_config pike_ai)',
                            'set(_allowed_pike_tools pike_support pike_config pike_ai pike_session)'), 'drifted from'),
        ('commented-out _allowed_pike_* lines are ignored', CMAKE_PATH,
         '# set(_allowed_pike_tools pike_support pike_session)\n'
         + CMAKE_BASE.replace('set(_allowed_pike_support "")', 'set(_allowed_pike_support "")  # root layer'), None),
        ('duplicate _allowed_pike_* definition is rejected', CMAKE_PATH,
         CMAKE_BASE.replace('set(_allowed_pike_session pike_support pike_config pike_ai pike_tools)',
                            'set(_allowed_pike_session pike_support pike_config pike_ai pike_tools)\n'
                            'set(_allowed_pike_session pike_support pike_config pike_ai pike_tools)'), 'duplicate _allowed_pike_session'),
    )),
    ('run_until', (
        ('RunUntil in comments or string literals in core layers is ignored', 'src/ai/AnthropicProtocolAdapter.cpp',
         '// Never call RunUntil here\nconst char* msg = "RunUntil banned";\n', None),
        *((f'{path} must not call RunUntil', path,
           'inline void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n',
           'forbidden EventLoop::RunUntil')
          for path in (
              'src/support/HttpClient.cpp', 'src/support/ProcDriver.cpp', 'include/pike/support/ProcDriver.hpp',
              'src/ai/AnthropicProtocolAdapter.cpp', 'include/pike/ai/ModelRuntime.hpp',
              'src/session/PromptRun.cpp', 'src/tools/ToolPipeline.cpp',
          )),
    )),
    ('terminal_escapes', (
        ('frontend tui may emit terminal escape sequences', 'src/tui/DifferentialRenderer.cpp', 'const char* sync = "\\x1b[?2026h";\n', None),
        ('comments in pike_session mentioning escape codes are allowed', 'src/session/ReadModel.cpp', '// Never emit \\x1b[31m in pike_session\nconst char* ok = "plain";\n', None),
        ('pike_session rejects hex escape literal', 'src/session/ReadModel.cpp', 'const char* bad = "\\x1b[31mred\\x1b[0m";\n', 'forbidden terminal escape sequence'),
        ('pike_session rejects octal escape literal', 'include/pike/session/ReadModel.hpp', 'constexpr const char* kBad = "\\033[0m";\n', 'forbidden terminal escape sequence'),
        ('pike_tools rejects hex escape literal across Headless Core', 'src/tools/BuiltinFileTools.cpp', 'const char* bad = "\\x1b[32mok";\n', 'forbidden terminal escape sequence'),
    )),
    ('frontend_session_encapsulation', (
        ('SessionChannel composition root may include SessionCoordinator', 'src/frontend/SessionChannel.cpp', '#include "pike/session/SessionCoordinator.hpp"\n', None),
        ('pike_cli must not include SessionCoordinator', 'src/cli/RpcMode.cpp', '#include "pike/session/SessionCoordinator.hpp"\n', 'SessionChannel'),
        ('pike_tui must not reference SessionCoordinator', 'src/tui/TuiController.cpp', 'void f(SessionCoordinator& s) { (void)s; }\n', 'SessionChannel'),
    )),
    ('read_kernel_decoupling', (
        ('ReadKernel must not include EventLoop or OffloadPool', 'src/tools/ReadText.cpp', '#include "pike/support/EventLoop.hpp"\n', 'decoupled'),
        ('ToolPipeline may include EventLoop', 'src/tools/ToolPipeline.cpp', '#include "pike/support/EventLoop.hpp"\n', None),
    )),
    ('render_scheduler_minimal_includes', (
        ('RenderScheduler may include EventLoop and LifetimeGuard', 'include/pike/tui/internal/RenderScheduler.hpp',
         '#include "pike/support/EventLoop.hpp"\n#include "pike/support/LifetimeGuard.hpp"\n', None),
        ('RenderScheduler rejects extra pike headers', 'include/pike/tui/internal/RenderScheduler.hpp',
         '#include "pike/session/ReadModel.hpp"\n', 'EventLoop and LifetimeGuard'),
    )),
    ('raw_timer_cancel', (
        ('rejects manual CancelTimer outside support/RenderScheduler', 'src/cli/RpcMode.cpp',
         'void f(EventLoop& loop, OpId id) { (void)loop.CancelTimer(id); }\n', 'ScopedLoopTimer'),
        ('allows CancelTimer inside ScopedLoopTimer.hpp', 'include/pike/support/ScopedLoopTimer.hpp',
         'bool f() { return loop_->CancelTimer(id); }\n', None),
    )),
    ('public_view_lifetimebound', (
        ('public view accessor with PIKE_LIFETIMEBOUND passes', 'include/pike/frontend/SessionChannel.hpp',
         'class SessionChannel {\n public:\n  [[nodiscard]] std::string_view SessionDir() const noexcept PIKE_LIFETIMEBOUND;\n};\n', None),
        ('public view accessor without PIKE_LIFETIMEBOUND fails', 'include/pike/frontend/SessionChannel.hpp',
         'class SessionChannel {\n public:\n  [[nodiscard]] std::string_view SessionDir() const noexcept;\n};\n', 'PIKE_LIFETIMEBOUND'),
        ('non-owning view comment opt-out passes', 'include/pike/support/Cursor.hpp',
         'class Cursor {\n public:\n  [[nodiscard]] std::string_view Key() const noexcept;  // non-owning view\n};\n', None),
    )),
    ('markdown_links', (
        ('valid relative links, external urls, anchors, and code blocks pass', 'AGENTS.md',
         '[readme](./README.md#verification)\n[ext](https://example.com/does-not-exist)\n[anchor](#verification)\n'
         '`[inline](./nope.md)`\n```md\n[fenced](./also-nope.md)\n```\n', None),
        ('broken relative markdown link fails', 'AGENTS.md', 'See [missing](./docs/does-not-exist.md).\n', 'broken relative link'),
    )),
    ('blocking_process', (
        ('ProcDriver may call fork and waitpid', 'src/support/ProcDriver.cpp', 'pid_t p = fork(); waitpid(p, nullptr, WNOHANG);\n', None),
        ('comments and literals mentioning fork/system are allowed', 'src/tui/TerminalCapabilities.cpp', '// Never call fork() or waitpid()\nconst char* s = "popen() banned";\n', None),
        ('frontend helper must not call fork or waitpid', 'src/tui/TerminalCapabilities.cpp', 'void copy() { pid_t p = ::fork(); ::waitpid(p, nullptr, 0); }\n', 'forbidden blocking process call'),
        ('core layer must not call popen or system', 'src/tools/ToolPipeline.cpp', 'int run() { return std::system("ls"); }\n', 'forbidden blocking process call'),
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
        ('EventLoop may call epoll_wait', 'src/support/EventLoop.cpp', 'int n = epoll_wait(fd, events, 64, timeout);\n', None),
        ('member method named poll or select is allowed', 'src/tui/TuiApp.cpp', 'driver.poll(); ptr->select(1); // sleep(1)\n', None),
        ('sleep outside EventLoop fails', 'src/tools/ToolPipeline.cpp', 'void wait() { ::sleep(1); }\n', 'forbidden blocking wait call'),
        ('poll outside EventLoop fails', 'src/tui/TerminalInput.cpp', 'int r = poll(&pfd, 1, 10);\n', 'forbidden blocking wait call'),
    )),
    ('no_throwing_stdlib', (
        ('non-throwing filesystem overloads with error_code pass', 'src/config/Settings.cpp',
         'std::error_code ec;\nbool ok = fs::exists(fs::path{p}, ec);\nfs::rename(a, b, ec);\n'
         'auto cwd = std::filesystem::current_path(ec);\n'
         'fs::directory_iterator it{p, fs::directory_options::skip_permission_denied, ec};\n'
         'const fs::directory_iterator end{};\n'
         'for (fs::recursive_directory_iterator rit(p, ec), rend; rit != rend; rit.increment(ec)) {}\n', None),
        ('rejects <regex> header', 'src/tools/BuiltinSearchTools.cpp', '#include <regex>\n', '<regex>'),
        ('rejects std::stoi', 'src/config/Settings.cpp', 'int n = std::stoi(s);\n', 'std::stoi'),
        ('rejects throwing fs::exists(path) without error_code', 'src/config/Settings.cpp', 'bool ok = fs::exists(fs::path{p});\n', 'std::filesystem::exists()'),
        ('rejects throwing std::filesystem::rename(a, b) without error_code', 'src/config/Settings.cpp', 'std::filesystem::rename(a, b);\n', 'std::filesystem::rename()'),
        ('rejects 1-argument throwing fs::directory_iterator(p)', 'src/support/PathUtils.cpp',
         'for (const auto& entry : fs::directory_iterator(p)) { (void)entry; }\n', 'std::filesystem::directory_iterator'),
        ('rejects 1-argument throwing std::filesystem::recursive_directory_iterator(p)', 'src/tools/BuiltinSearchTools.cpp',
         'std::filesystem::recursive_directory_iterator it{p};\n', 'std::filesystem::recursive_directory_iterator'),
    )),
    ('no_bare_nolint', (
        ('explicit NOLINT(check) and NOLINTEND pass', 'include/pike/support/Result.hpp',
         '// NOLINT(cppcoreguidelines-explicit-constructor)\n// NOLINTNEXTLINE(readability-identifier-naming)\n'
         '// NOLINTBEGIN(bugprone-foo)\n// NOLINTEND\nconst char* s = "NOLINT";\n', None),
        ('rejects bare NOLINT', 'src/support/Result.cpp', 'int x = 0; // NOLINT\n', 'bare "NOLINT"'),
        ('rejects bare NOLINTNEXTLINE', 'src/support/Result.cpp', '// NOLINTNEXTLINE\nint x = 0;\n', 'bare "NOLINTNEXTLINE"'),
    )),
    ('no_c_assert', (
        ('static_assert, custom assert helpers, comments, and literals pass', 'src/support/Result.cpp',
         'static_assert(sizeof(int) >= 4);\nvoid check() { my_assert(true); obj.assert(1); ptr->assert(2); }\n'
         '// assert(false) and #include <cassert>\nconst char* msg = "assert(false)";\n', None),
        ('rejects #include <cassert>', 'src/session/PromptRun.cpp', '#include <cassert>\n', '<cassert>'),
        ('rejects #include <assert.h>', 'include/pike/support/Result.hpp', '#include <assert.h>\n', '<assert.h>'),
        ('rejects bare assert(false)', 'src/tools/ToolPipeline.cpp', 'void f(bool ok) { assert(ok); }\n', 'forbidden bare assert() call'),
    )),
    ('capturing_coroutine_lambdas', (
        ('allows captureless [] lambda coroutine with explicit parameters', 'src/session/PromptRun.cpp',
         'auto fn = [](int x) -> pike::Task<int> { co_return x + 1; };\n', None),
        ('rejects capturing [&] lambda coroutine', 'tests/ai/ModelRuntimeTest.cpp',
         'auto op = pike::StartTask(loop, [&]() -> pike::Task<void> { co_return; }());\n', 'CP.51'),
    )),
    ('version_macro_ssot', (
        ('Version.hpp is allowed to reference PIKE_VERSION_STRING', 'include/pike/support/Version.hpp',
         '#ifndef PIKE_VERSION_STRING\n#define PIKE_VERSION_STRING "0.1.0"\n#endif\n'
         'inline constexpr std::string_view kVersion = PIKE_VERSION_STRING;\n', None),
        ('other files must not reference PIKE_VERSION_STRING directly', 'src/cli/CliApp.cpp', 'const char* v = PIKE_VERSION_STRING;\n', 'PIKE_VERSION_STRING'),
    )),
    ('adr_references', (
        ('valid ADR reference passes', 'src/session/PromptRun.cpp', '// Enforced per ADR-0001 and ADR-0003.\n', frozenset({'0001', '0003'}), None),
        ('stale ADR reference fails', 'src/session/PromptRun.cpp', '// Legacy ADR-0014 reference.\n', frozenset({'0001', '0003'}), 'ADR-0014'),
    )),
    ('file_line_budgets', (
        ('files within the limit and frozen hotspots at their budget pass',
         {'src/a/Small.cpp': 2000, 'src/a/Hot.cpp': 4679}, {'src/a/Hot.cpp': 4700}, 2000, None),
        ('unlisted file over the limit must be split', {'src/a/New.cpp': 2001}, {}, 2000, 'exceeds the 2000-line file limit'),
        ('frozen hotspot may not grow past its budget', {'src/a/Hot.cpp': 4701}, {'src/a/Hot.cpp': 4700}, 2000,
         'exceeds its frozen budget of 4700'),
        ('shrunken hotspot must lower its budget', {'src/a/Hot.cpp': 4590}, {'src/a/Hot.cpp': 4700}, 2000,
         'lower its FILE_LINE_BUDGETS entry to 4600'),
        ('hotspot back within the limit drops its entry', {'src/a/Hot.cpp': 1990}, {'src/a/Hot.cpp': 2100}, 2000,
         'remove its FILE_LINE_BUDGETS entry'),
        ('budget for a deleted file is stale', {}, {'src/a/Gone.cpp': 2100}, 2000, 'no longer exists'),
    )),
    ('env_reads', (
        ('frontends and pike_config may read the environment', 'src/frontend/SessionChannel.cpp',
         'const char* v = std::getenv("PIKE_WORKSPACE");\n', {}, None),
        ('pike_config may read the environment', 'src/config/AgentPaths.cpp', 'auto* v = ::secure_getenv("HOME");\n', {}, None),
        ('member calls named getenv are not environment reads', 'src/tools/BashExecutor.cpp', 'env.getenv("PATH"); p->getenv("X");\n', {}, None),
        ('grandfathered reads at their budget pass', 'src/ai/ModelRuntime.cpp',
         'std::getenv("A"); getenv("B");\n', {'src/ai/ModelRuntime.cpp': 2}, None),
        ('new Headless Core read is rejected', 'src/session/PromptRun.cpp', 'int x;\nauto* v = std::getenv("PIKE_NEW");\n', {},
         'src/session/PromptRun.cpp:2: environment read #1 in Headless Core, 0 allowed'),
        ('grandfathered file may not add a read', 'src/ai/ModelRuntime.cpp',
         'std::getenv("A");\nstd::getenv("B");\n', {'src/ai/ModelRuntime.cpp': 1}, 'src/ai/ModelRuntime.cpp:2: environment read #2'),
        ('removed read must lower the budget', 'src/ai/ModelRuntime.cpp', 'std::getenv("A");\n', {'src/ai/ModelRuntime.cpp': 2},
         'lower its ENV_READ_BUDGETS entry from 2'),
    )),
    ('raw_heap_management', (
        ('deleted special members, smart pointers, and digit separators pass', 'src/tui/SessionOverlay.cpp',
         "constexpr int kMs = 1'000'000;\nstruct S { S(const S&) = delete; S& operator=(const S&) = delete; };\n"
         'const char* label = "+ new session";\nconst char* key = "app.session.delete";\nauto p = std::make_unique<int>(42);\n', None),
        ('rejects raw new expression', 'src/support/CurlDriver.cpp', 'auto* ctx = new int(1);\n', 'forbidden raw "new"'),
        ('rejects raw delete expression', 'src/support/CurlDriver.cpp', 'void cleanup(int* p) { delete p; }\n', 'forbidden raw "delete"'),
        ('rejects std::malloc and free', 'src/support/CurlDriver.cpp', 'void* p = std::malloc(16); free(p);\n', 'forbidden C heap allocator'),
    )),
    ('raw_fd_or_file_handles', (
        ('rejects raw ::close outside allowlist', 'src/tools/BuiltinFileTools.cpp', 'void f(int fd) { ::close(fd); }\n', 'forbidden raw close() call'),
        ('rejects parenthesized (::close)(fd) outside allowlist', 'src/tools/BuiltinFileTools.cpp', 'void f(int fd) { (::close)(fd); }\n', 'forbidden raw close() call'),
        ('rejects raw std::fopen outside allowlist', 'src/config/Settings.cpp', 'FILE* f = std::fopen(p, "rb");\n', 'forbidden raw'),
    )),
    ('ignored_permission_syscalls', (
        ('rejects (void)::fchmod silent permission failure', 'src/support/FileLock.cpp', '(void)::fchmod(fd.Get(), 0600);\n', 'ignored chmod()/fchmod()'),
        ('rejects static_cast<void>(::chmod(...)) silent permission failure', 'src/ai/ModelRuntimeDisk.cpp',
         'static_cast<void>(::chmod(path.c_str(), 0600));\n', 'ignored chmod()/fchmod()'),
    )),
    ('shared_bool_liveness_guard', (
        ('rejects std::shared_ptr<bool> alive_ liveness guard', 'src/tui/TuiController.cpp',
         'std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};\n', 'LifetimeOwner'),
    )),
    ('ignored_io_setup', (
        ('rejects ignored RegisterFd return value', 'src/cli/RpcMode.cpp', '(void)loop.RegisterFd(fd, EPOLLOUT, cb);\n', 'ignored RegisterFd()'),
        ('rejects ignored fcntl(F_SETFL) in reactor I/O layer', 'src/cli/HeadlessRuntime.hpp',
         '(void)::fcntl(fd_, F_SETFL, flags | O_NONBLOCK);\n', 'ignored fcntl(..., F_SETFL, ...)'),
    )),
    ('json_backend_isolation', (
        ('rejects direct yyjson.h in src/cli/', 'src/cli/RpcMode.cpp', '#include <yyjson.h>\n', 'direct <yyjson.h> include outside src/support/Json.cpp'),
        ('rejects direct yyjson.h in src/config/', 'src/config/Settings.cpp', '#include "yyjson.h"\n', 'direct <yyjson.h> include outside src/support/Json.cpp'),
        ('allows yyjson.h inside src/support/Json.cpp', 'src/support/Json.cpp', '#include <yyjson.h>\n', None),
        ('allows pike/support/Json.hpp in src/', 'src/cli/RpcMode.cpp', '#include "pike/support/Json.hpp"\n', None),
    )),
    ('no_private_test_includes', (
        ('tests may include public pike/ headers', 'tests/tools/ToolTest.cpp', '#include "pike/tools/ToolPipeline.hpp"\n', None),
        ('tests must not include private src/ headers', 'tests/tools/ToolTest.cpp', '#include "../src/tools/ToolPipelineImpl.hpp"\n', 'public include/pike/ seams'),
    )),
    ('cmake_no_test_src_includes', (
        ('pike_tests may include tests/support', 'CMakeLists.txt', 'target_include_directories(pike_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/support)\n', None),
        ('pike_tests must not include src/', 'CMakeLists.txt', 'target_include_directories(pike_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/tools)\n', 'zero private test includes'),
        ('pike_bench must not include src/', 'CMakeLists.txt', 'target_include_directories(pike_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/tools)\n', 'zero private test includes'),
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
        ('rejects orphan private header with zero src includes', [
            ('src/tools/DeadInternal.hpp', '#pragma once\n'),
            ('src/tools/ToolPipeline.cpp', '#include "ToolPipelineImpl.hpp"\n'),
        ], 'orphan private header'),
    )),
    ('no_dead_public_config_fields', (
        ('public Config fields referenced under src/ pass', [
            ('include/pike/tools/ToolPipeline.hpp', 'struct CodemodeConfig {\n  std::size_t max_tool_calls{200};\n};\n'),
            ('src/tools/CodemodeExecutor.cpp', 'const auto cap = cfg.max_tool_calls;\n'),
        ], None),
        ('rejects public Config field with zero references under src/', [
            ('include/pike/tools/ToolPipeline.hpp', 'struct CodemodeConfig {\n  std::string dead_hook{};\n};\n'),
            ('src/tools/CodemodeExecutor.cpp', 'void Run() {}\n'),
        ], 'public config field "CodemodeConfig::dead_hook"'),
    )),
    ('private_pimpl', (
        ('public facade Pimpl under include/pike/ passes',
         'include/pike/tools/McpHost.hpp', 'class McpHost { struct Impl; std::unique_ptr<Impl> impl_; };\n', None),
        ('concrete private struct in src/ header passes',
         'src/tools/BashExecutor.hpp', 'class BashExecutor { struct State { int fd{-1}; }; };\n', None),
        ('rejects private-only Pimpl forward declaration under src/**/*.hpp',
         'src/tools/BashExecutor.hpp', 'class BashExecutor {\n  struct Impl;\n  std::unique_ptr<Impl> impl_;\n};\n',
         'private-only Pimpl'),
    )),
    ('duplicate_json_codec_specializations', (
        ('distinct JsonStruct and JsonValueCodec specializations pass', [
            ('include/pike/tools/BashDetailsWire.hpp',
             'namespace pike::json {\ntemplate <> struct JsonStruct<pike::tools::BashDetailsWire> {};\n}\n'),
            ('src/ai/CatalogEngine.cpp',
             'namespace pike::json {\ntemplate <> struct JsonStruct<pike::ai::ModelPricing> {};\n'
             'template <> struct JsonValueCodec<pike::ai::ModelKind> {};\n}\n'),
        ], None),
        ('rejects duplicate JsonStruct specialization across files (including namespace alias)', [
            ('src/ai/CatalogEngine.cpp',
             'namespace pike::json {\ntemplate <> struct JsonStruct<pike::ai::ModelPricing> {};\n}\n'),
            ('src/cli/JsonEventStream.cpp',
             'namespace a = pike::ai;\nnamespace pike::json {\n'
             'template <> struct JsonStruct<a::ModelPricing> {};\n}\n'),
        ], 'duplicate JsonStruct<pike::ai::ModelPricing>'),
        ('rejects duplicate JsonValueCodec specialization across files', [
            ('src/ai/A.cpp', 'template <> struct JsonValueCodec<pike::ai::TokenUsage> {};\n'),
            ('src/session/B.cpp', 'template <> struct JsonValueCodec<pike::ai::TokenUsage> {};\n'),
        ], 'duplicate JsonValueCodec<pike::ai::TokenUsage>'),
    )),
    ('combined', (
        ('frontend and EventLoop may call RunUntil', (
            ('run_until', 'src/cli/PrintMode.cpp', 'void f(EventLoop& loop, OpId op) { (void)loop.RunUntil(op, EventLoop::Now()); }\n'),
            ('run_until', 'src/support/EventLoop.cpp', 'Status EventLoop::RunUntil(OpId op, Deadline d) { return Ok(); }\n'),
            ('run_until', 'include/pike/support/EventLoop.hpp', 'Status RunUntil(OpId target, Deadline deadline);\n'),
        ), None),
        ('UniqueFd.hpp and ProcDriver.cpp are allowlisted for raw close/fopen', (
            ('raw_fd_or_file_handles', 'include/pike/support/UniqueFd.hpp', 'int r = ::close(fd); FILE* f = std::fopen(p, "rb"); std::fclose(f);\n'),
            ('raw_fd_or_file_handles', 'src/support/ProcDriver.cpp', 'close(fd);\n'),
            ('raw_fd_or_file_handles', 'src/tools/BuiltinFileTools.cpp', 'fd.Close(); obj.close(); ptr->close();\n'),
        ), None),
        ('rejects parenthesized (std::fopen) and (free)', (
            ('raw_fd_or_file_handles', 'src/config/Settings.cpp', 'FILE* f = (std::fopen)(p, "rb");\n'),
            ('raw_heap_management', 'src/config/Settings.cpp', 'void g(void* p) { (free)(p); }\n'),
        ), 'forbidden'),
        ('checked chmod/fchmod and operation-scoped shared_ptr<bool> flags pass', (
            ('ignored_permission_syscalls', 'src/support/FileLock.cpp',
             'if (::fchmod(fd, 0600) != 0) { return Fail(ErrorCode::kIoError, "bad"); }\n'
             'if (::chmod(p, 0700) != 0) { return Fail(ErrorCode::kIoError, "bad"); }\n'),
            ('shared_bool_liveness_guard', 'src/frontend/SessionChannel.cpp',
             'std::shared_ptr<bool> done = std::make_shared<bool>(false);\nstd::shared_ptr<bool> cancelled{};\n'),
        ), None),
        ('checked RegisterFd and fcntl(F_SETFL) pass', (
            ('ignored_io_setup', 'src/cli/RpcMode.cpp',
             'if (::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) { return Fail(ErrorCode::kIoError, "bad"); }\n'
             'const Status reg = loop.RegisterFd(fd, EPOLLIN, cb);\n'),
        ), None),
    )),
)


def check(rule, *args):
    if rule == 'combined':
        return [err for name, *inputs in args[0] for err in check(name, *inputs)]
    if hasattr(rules, f'check_{rule}'):
        return getattr(rules, f'check_{rule}')(*args)
    return rules.check_rules(*args, rule)


class ArchitectureRulesTest(unittest.TestCase):
    def test_rule_cases(self):
        for rule, cases in RULE_CASES:
            for label, *args, expected in cases:
                with self.subTest(rule=rule, scenario=label):
                    errors = check(rule, *args)
                    if expected is None:
                        self.assertEqual(errors, [])
                    else:
                        self.assertTrue(any(expected in err for err in errors), errors)

    def test_adr_status_and_discovery(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            self.assertEqual(rules.collect_accepted_adrs(root), (frozenset(), []))
            self.assertTrue(rules.check_adr_references('AGENTS.md', 'See ADR-0005.', frozenset()))
            self.assertEqual(rules.check_adr_references('docs/agents/domain.md', 'Contradicts ADR-NNNN.', frozenset()), [])
            adr = root / 'docs' / 'adr'
            adr.mkdir(parents=True)
            (adr / '0001-reactor.md').write_text('# ADR-0001: Reactor\n\n- Status: accepted\n', encoding='utf-8')
            ids, errors = rules.collect_accepted_adrs(root)
            self.assertEqual((ids, errors), (frozenset({'0001'}), []))
            (adr / '0009-legacy.md').write_text('# ADR-0009: Old\n\n- Status: superseded\n', encoding='utf-8')
            _, errors = rules.collect_accepted_adrs(root)
            self.assertTrue(any('must have "Status: accepted"' in err for err in errors), errors)


if __name__ == '__main__':
    unittest.main()
