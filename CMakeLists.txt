cmake_minimum_required(VERSION 3.25)

# Public contracts live under include/pike/<layer>/; implementations live under src/<layer>/*.cpp.
# Module dependency DAG is defined below via target_link_libraries and mechanically enforced by
# cmake/ArchitectureBoundary.cmake and scripts/check_architecture_rules.py.

# Must be set before project() so compiler checks and targets use ccache.
find_program(PIKE_CCACHE_PROGRAM ccache)
if(PIKE_CCACHE_PROGRAM)
  # Rewrite absolute paths inside source/build trees to relative paths so
  # ccache shares Unity objects across git worktrees and build dirs. PCH compiles
  # are excluded (see pike_pch_std below): a cached PCH records the producing
  # worktree's absolute anchor-TU path and fails -Winvalid-pch once that worktree
  # is deleted.
  set(_pike_ccache_base_dir "${CMAKE_SOURCE_DIR}")
  string(FIND "${CMAKE_BINARY_DIR}/" "${CMAKE_SOURCE_DIR}/" _pike_bin_in_src)
  if(NOT _pike_bin_in_src EQUAL 0)
    execute_process(
      COMMAND "${PIKE_CCACHE_PROGRAM}" --version
      OUTPUT_VARIABLE _pike_ccache_ver_out
      ERROR_QUIET
      OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    if(_pike_ccache_ver_out MATCHES "ccache version ([0-9]+\\.[0-9]+)"
       AND CMAKE_MATCH_1 VERSION_GREATER_EQUAL "4.10")
      set(_pike_ccache_base_dir "${CMAKE_SOURCE_DIR}:${CMAKE_BINARY_DIR}")
    endif()
  endif()
  set(_pike_ccache_launcher
    "${PIKE_CCACHE_PROGRAM}"
    "sloppiness=pch_defines,time_macros,include_file_mtime,include_file_ctime"
    "hash_dir=false"
    "base_dir=${_pike_ccache_base_dir}"
  )
  if(NOT DEFINED CMAKE_C_COMPILER_LAUNCHER)
    set(CMAKE_C_COMPILER_LAUNCHER ${_pike_ccache_launcher})
  endif()
  if(NOT DEFINED CMAKE_CXX_COMPILER_LAUNCHER)
    set(CMAKE_CXX_COMPILER_LAUNCHER ${_pike_ccache_launcher})
  endif()
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

project(pike VERSION 0.1.0 LANGUAGES C CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "pike only supports Linux (found CMAKE_SYSTEM_NAME='${CMAKE_SYSTEM_NAME}')")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(cmake/CompilerOptions.cmake)
include(cmake/Dependencies.cmake)
include(cmake/ArchitectureBoundary.cmake)

# Only test harnesses (`PikeE2ERunner.hpp`) allocate PTYs via openpty().
find_library(PIKE_UTIL_LIBRARY util REQUIRED)

# ---- Build-Speed Optimizations (Unity Build + Shared Precompiled Headers) ----

option(PIKE_UNITY_BUILD
  "Batch translation units via CMake unity builds for fast cold builds" ON)
set(PIKE_UNITY_BATCH_SIZE "16" CACHE STRING
  "Number of source files per unity translation unit (0 = all per target)")
option(PIKE_USE_PCH
  "Share precompiled headers across Pike targets" ON)

set(_PIKE_STD_PCH_HEADERS
  <algorithm>
  <array>
  <atomic>
  <cctype>
  <cerrno>
  <charconv>
  <chrono>
  <cmath>
  <concepts>
  <coroutine>
  <csignal>
  <cstddef>
  <cstdint>
  <cstdio>
  <cstdlib>
  <cstring>
  <ctime>
  <deque>
  <expected>
  <filesystem>
  <functional>
  <initializer_list>
  <limits>
  <map>
  <memory>
  <optional>
  <ranges>
  <set>
  <span>
  <string>
  <string_view>
  <system_error>
  <tuple>
  <type_traits>
  <unordered_map>
  <unordered_set>
  <utility>
  <variant>
  <vector>
)

if(PIKE_USE_PCH)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # Instantiate templates inside the PCH once and omit embedded PCH timestamps
    # so ccache achieves deterministic cache hits across clean rebuilds.
    add_compile_options(
      $<$<COMPILE_LANGUAGE:CXX>:-fpch-instantiate-templates>
      $<$<COMPILE_LANGUAGE:CXX>:-Xclang>
      $<$<COMPILE_LANGUAGE:CXX>:-fno-pch-timestamp>
    )
  elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND PIKE_CCACHE_PROGRAM)
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-fpch-preprocess>)
  endif()
  set(_pike_pch_stub "${CMAKE_BINARY_DIR}/generated/pike_pch_stub.cpp")
  if(NOT EXISTS "${_pike_pch_stub}")
    file(WRITE "${_pike_pch_stub}" "// Empty anchor TU for shared PCH generation.\n")
  endif()

  add_library(pike_pch_std STATIC "${_pike_pch_stub}")
  target_link_libraries(pike_pch_std PRIVATE pike_compile_options)
  target_precompile_headers(pike_pch_std PRIVATE ${_PIKE_STD_PCH_HEADERS})
  # Bypass ccache for the PCH target: one anchor TU per build tree, negligible
  # cost, and it can never serve a cross-worktree poisoned PCH.
  if(PIKE_CCACHE_PROGRAM)
    set_target_properties(pike_pch_std PROPERTIES
      C_COMPILER_LAUNCHER "" CXX_COMPILER_LAUNCHER "")
  endif()

  # Test PCH anchor (std + doctest) living in its own target for the same reason:
  # pike_tests reuses it via REUSE_FROM and keeps ccache for its real sources.
  # It must carry the same compile definitions as pike_tests so the frozen doctest
  # AST matches consumer command lines.
  add_library(pike_pch_tests STATIC "${_pike_pch_stub}")
  target_link_libraries(pike_pch_tests PRIVATE pike_compile_options doctest::doctest)
  target_compile_definitions(pike_pch_tests PRIVATE
    DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
    DOCTEST_COUNTER=__COUNTER__
  )
  target_precompile_headers(pike_pch_tests PRIVATE
    ${_PIKE_STD_PCH_HEADERS}
    <doctest/doctest.h>
  )
  if(PIKE_CCACHE_PROGRAM)
    set_target_properties(pike_pch_tests PROPERTIES
      C_COMPILER_LAUNCHER "" CXX_COMPILER_LAUNCHER "")
  endif()
endif()

function(pike_enable_fast_build target pch_kind)
  if(PIKE_UNITY_BUILD)
    set_target_properties(${target} PROPERTIES
      UNITY_BUILD ON
      UNITY_BUILD_BATCH_SIZE "${PIKE_UNITY_BATCH_SIZE}"
    )
    # GCC treats unity-#included .cpp files as headers for -Wsubobject-linkage,
    # falsely flagging PImpl structs holding anonymous-namespace types.
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
      target_compile_options(${target} PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:-Wno-subobject-linkage>
      )
    endif()
  endif()
  if(PIKE_USE_PCH)
    if("${pch_kind}" STREQUAL "STD")
      target_precompile_headers(${target} REUSE_FROM pike_pch_std)
    elseif("${pch_kind}" STREQUAL "TESTS")
      # Reuse the dedicated pike_pch_tests anchor (which bypasses ccache, see
      # above) instead of a per-target PCH ccache could poison across worktrees.
      target_precompile_headers(${target} REUSE_FROM pike_pch_tests)
    endif()
  endif()
endfunction()

# ---- Headless Core ----

find_path(PIKE_PCRE2_INCLUDE_DIR pcre2.h REQUIRED)
find_library(PIKE_PCRE2_8_LIBRARY pcre2-8 REQUIRED)

file(GLOB PIKE_SUPPORT_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/support/*.cpp")
add_library(pike_support STATIC ${PIKE_SUPPORT_SOURCES})
target_include_directories(pike_support PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_include_directories(pike_support PRIVATE ${PIKE_PCRE2_INCLUDE_DIR})
target_link_libraries(pike_support
  PUBLIC pike_compile_options
  PRIVATE CURL::libcurl yyjson stb_headers ${PIKE_PCRE2_8_LIBRARY}
)
pike_enable_fast_build(pike_support STD)
set_source_files_properties(src/support/ImageResize.cpp PROPERTIES
  SKIP_UNITY_BUILD_INCLUSION ON
)

file(GLOB PIKE_CONFIG_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/config/*.cpp")
add_library(pike_config STATIC ${PIKE_CONFIG_SOURCES})
target_link_libraries(pike_config
  PUBLIC pike_support pike_compile_options
)
pike_enable_fast_build(pike_config STD)

file(GLOB PIKE_AI_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/*.cpp")
add_library(pike_ai STATIC ${PIKE_AI_SOURCES})
target_include_directories(pike_ai PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/ai)
target_link_libraries(pike_ai
  PUBLIC pike_support pike_compile_options
  PRIVATE pike_config
)
pike_enable_fast_build(pike_ai STD)

include(cmake/GenerateSessionExportHtmlAssets.cmake)
pike_embed_codemode_prelude(PIKE_CODEMODE_PRELUDE_ASSET)
file(GLOB PIKE_TOOLS_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/tools/*.cpp")
add_library(pike_tools STATIC ${PIKE_TOOLS_SOURCES} ${PIKE_CODEMODE_PRELUDE_ASSET})
target_include_directories(pike_tools PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src/tools
  ${CMAKE_CURRENT_BINARY_DIR}/generated
)
target_link_libraries(pike_tools
  PUBLIC pike_ai pike_support pike_config pike_compile_options
  PRIVATE qjs
)
pike_enable_fast_build(pike_tools STD)

pike_embed_session_export_html(PIKE_SESSION_EXPORT_HTML_ASSETS)
file(GLOB PIKE_SESSION_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/session/*.cpp")
add_library(pike_session STATIC ${PIKE_SESSION_SOURCES} ${PIKE_SESSION_EXPORT_HTML_ASSETS})
target_include_directories(pike_session PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src/session
  ${CMAKE_CURRENT_BINARY_DIR}/generated
)
target_link_libraries(pike_session
  PUBLIC pike_ai pike_config pike_tools pike_support pike_compile_options
)
pike_enable_fast_build(pike_session STD)

# ---- Frontends & Entry Point ----

file(GLOB PIKE_FRONTEND_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/frontend/*.cpp")
add_library(pike_frontend STATIC ${PIKE_FRONTEND_SOURCES})
target_include_directories(pike_frontend PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/frontend)
target_link_libraries(pike_frontend
  PUBLIC pike_session pike_support pike_compile_options
)
pike_enable_fast_build(pike_frontend STD)

file(GLOB PIKE_AGENTS_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/agents/*.cpp")
add_library(pike_agents STATIC ${PIKE_AGENTS_SOURCES})
target_link_libraries(pike_agents
  PUBLIC pike_frontend pike_support pike_compile_options
)
pike_enable_fast_build(pike_agents STD)

file(GLOB PIKE_CLI_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/cli/*.cpp")
add_library(pike_cli STATIC ${PIKE_CLI_SOURCES})
target_include_directories(pike_cli PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/cli)
target_link_libraries(pike_cli
  PUBLIC pike_agents pike_frontend pike_session pike_support pike_compile_options
)
pike_enable_fast_build(pike_cli STD)

file(GLOB PIKE_TUI_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/tui/*.cpp")
add_library(pike_tui STATIC ${PIKE_TUI_SOURCES})
target_include_directories(pike_tui PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/tui)
target_link_libraries(pike_tui
  PUBLIC pike_frontend pike_session pike_support pike_compile_options
  PRIVATE md4c
)
pike_enable_fast_build(pike_tui STD)

add_executable(pike src/app/main.cpp)
target_link_libraries(pike
  PRIVATE pike_cli pike_tui pike_support pike_compile_options
)
pike_enable_fast_build(pike STD)
target_link_options(pike
  PRIVATE $<$<CONFIG:Release,MinSizeRel>:-Wl,--strip-all>
)

include(GNUInstallDirs)
install(TARGETS pike RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

# ---- Deterministic Test Fixtures & Single Test Binary ----

add_executable(pike_fake_mcp_server tests/support/FakeMcpServer.cpp)
target_link_libraries(pike_fake_mcp_server PRIVATE pike_compile_options)
pike_enable_fast_build(pike_fake_mcp_server STD)

add_executable(pike_fake_mcp_http_server tests/support/FakeMcpHttpServer.cpp)
target_link_libraries(pike_fake_mcp_http_server PRIVATE pike_compile_options)
pike_enable_fast_build(pike_fake_mcp_http_server STD)

file(GLOB_RECURSE PIKE_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/*Test.cpp")
add_executable(pike_tests
  tests/test_main.cpp
  ${PIKE_TEST_SOURCES}
)
# tests/test_main.cpp defines DOCTEST_CONFIG_IMPLEMENT; keep it out of unity
# batches and PCH pre-inclusion of <doctest/doctest.h>.
set_source_files_properties(tests/test_main.cpp PROPERTIES
  SKIP_UNITY_BUILD_INCLUSION ON
  SKIP_PRECOMPILE_HEADERS ON
)
# Lifecycle Hook suites compile standalone so their addition never shifts
# existing unity batch boundaries (which rely on shared TU using-declarations).
set_source_files_properties(
  tests/config/HooksConfigTest.cpp
  tests/cli/HooksCommandTest.cpp
  tests/session/HooksSessionTest.cpp
  tests/session/HookReadModelTest.cpp
  tests/session/HookPreToolUseSessionTest.cpp
  tests/session/HookRunnerLifecycleTest.cpp
  tests/tools/HookRunnerTest.cpp
  tests/config/HooksContextLimitTest.cpp
  tests/tools/HookOutputSpillTest.cpp
  tests/session/HookPreToolRewriteTest.cpp
  tests/session/HookPreToolContextTest.cpp
  tests/config/HooksSandboxConfigTest.cpp
  tests/cli/HooksSandboxCommandTest.cpp
  tests/session/HookSandboxSessionTest.cpp
  tests/config/HooksAsyncConfigTest.cpp
  tests/tools/HookAsyncPoolTest.cpp
  tests/session/HookAsyncSessionTest.cpp
  tests/session/HookPreCompactTest.cpp
  tests/session/HookUserPromptSubmitTest.cpp
  tests/session/HookPostToolUseSessionTest.cpp
  tests/session/HookContentBlocksSessionTest.cpp
  tests/frontend/SessionSpecHooksTest.cpp
  tests/frontend/SessionChannelHooksForwardingTest.cpp
  tests/cli/HooksCliOverridesE2ETest.cpp
  tests/cli/HooksDaemonE2ETest.cpp
  tests/cli/HooksUtilityInferenceTest.cpp
  tests/cli/HooksListCompletenessTest.cpp
  tests/cli/HookHostProtocolE2ETest.cpp
  tests/cli/HookRecursionE2ETest.cpp
  PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON
)
set_source_files_properties(
  tests/session/HookStopSessionTest.cpp
  PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON
)
target_include_directories(pike_tests
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/support
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli
)
target_link_libraries(pike_tests
  PRIVATE
    pike_support
    pike_config
    pike_frontend
    pike_agents
    pike_cli
    pike_tui
    pike_ai
    pike_tools
    pike_session
    doctest::doctest
    pike_compile_options
    ${PIKE_UTIL_LIBRARY}
)
pike_enable_fast_build(pike_tests TESTS)

# ---- Automated Architecture Boundary Verification ----
pike_verify_architecture_boundaries(
  OUTPUT_GRAPH "${CMAKE_BINARY_DIR}/pike_target_graph.txt"
)
target_compile_definitions(pike_tests
  PRIVATE
    DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
    DOCTEST_COUNTER=__COUNTER__
)
# Keep worktree/build-directory path macros confined to tests/test_main.cpp so
# all test translation units stay path-independent and share ccache across worktrees.
set_source_files_properties(tests/test_main.cpp PROPERTIES
  COMPILE_DEFINITIONS
    "PIKE_E2E_PIKE_BIN=\"$<TARGET_FILE:pike>\";PIKE_TEST_FIXTURE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures\";PIKE_FAKE_MCP_SERVER_BIN=\"$<TARGET_FILE:pike_fake_mcp_server>\""
)
# Keep pike_tests decoupled from pike and the fake MCP fixture servers so
# `--target pike_tests` skips relinking `pike` during unit-only L1 runs
# (scripts/check.sh builds needed runtime binaries on demand).

# ---- On-Demand Offline Microbenchmark Binary (Excluded from Default Builds) ----
# Links and includes strictly public module interfaces. Build with:
#   cmake --build build/release --target pike_bench
add_executable(pike_bench EXCLUDE_FROM_ALL tests/bench/PikeBench.cpp)
target_link_libraries(pike_bench
  PRIVATE
    pike_support
    pike_config
    pike_ai
    pike_tools
    pike_session
    pike_frontend
    pike_tui
    pike_compile_options
)
pike_enable_fast_build(pike_bench STD)
