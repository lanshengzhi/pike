cmake_minimum_required(VERSION 3.25)

# Module Topology (enforced by cmake/ArchitectureBoundary.cmake & scripts/check_architecture_rules.py):
#   pike_support (reactor, Task, CancelToken, OffloadPool, Result, Proc/Curl/Http, sandbox, snapshots) [PRIVATE: libcurl, util]
#     ├── pike_config     (XDG AgentPaths, config.json, trust, skills, prompts, context)  [PRIVATE: glaze]
#     ├── pike_ai         (SSE parser, provider adapters, catalog, MockAdapter)           [PRIVATE: glaze]
#     └── pike_code_intel (SymbolIndex, PatchApplier, LspDiagnosticsBridge)               [PRIVATE: pike_treesitter, glaze]
#           └── pike_tools   (ToolPipeline, built-ins, PTY sessions, subagent hooks, MCP) [PRIVATE: glaze]
#                 └── pike_session (WorkspaceEngine, subagents, PolicyGate, SQLite WAL, ReadModel) [PRIVATE: glaze, pike_sqlite3]
#                       └── pike_frontend_runtime (FrontendRuntime, SessionChannel, AcpServer, DaemonServer) [PRIVATE: glaze]
#                             ├── pike_frontend_cli (subcommand CLI: exec, acp, daemon, session, models, mcp) [PRIVATE: glaze]
#                             └── pike_frontend_tui (thin protocol TUI over SessionChannel, themes, keys)     [PRIVATE: glaze, md4c, utf8proc]
#                                   └── pike (executable)
#
# Public contracts live under include/pike/<layer>/; implementations live under src/<layer>/*.cpp.

# Must be set before project() so compiler checks and targets use ccache.
find_program(PIKE_CCACHE_PROGRAM ccache)
if(PIKE_CCACHE_PROGRAM)
  if(NOT DEFINED CMAKE_C_COMPILER_LAUNCHER)
    set(CMAKE_C_COMPILER_LAUNCHER "${PIKE_CCACHE_PROGRAM}")
  endif()
  if(NOT DEFINED CMAKE_CXX_COMPILER_LAUNCHER)
    set(CMAKE_CXX_COMPILER_LAUNCHER "${PIKE_CCACHE_PROGRAM}")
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

add_library(pike_sqlite3 STATIC "${sqlite3_amalgamation_SOURCE_DIR}/sqlite3.c")
target_include_directories(pike_sqlite3 SYSTEM PUBLIC "${sqlite3_amalgamation_SOURCE_DIR}")
target_compile_definitions(pike_sqlite3
  PRIVATE
    SQLITE_THREADSAFE=1
    SQLITE_ENABLE_FTS5
    SQLITE_ENABLE_JSON1
    SQLITE_OMIT_LOAD_EXTENSION
    SQLITE_DQS=0
    SQLITE_DEFAULT_MEMSTATUS=0
)
target_compile_options(pike_sqlite3 PRIVATE -w)

add_library(pike_treesitter STATIC
  "${tree_sitter_SOURCE_DIR}/lib/src/lib.c"
  "${tree_sitter_cpp_SOURCE_DIR}/src/parser.c"
  "${tree_sitter_cpp_SOURCE_DIR}/src/scanner.c"
)
set_target_properties(pike_treesitter PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(pike_treesitter
  SYSTEM PUBLIC "${tree_sitter_SOURCE_DIR}/lib/include"
  PRIVATE
    "${tree_sitter_SOURCE_DIR}/lib/src"
    "${tree_sitter_cpp_SOURCE_DIR}/src"
)
target_compile_options(pike_treesitter PRIVATE -w)

find_library(PIKE_UTIL_LIBRARY util REQUIRED)

# ---- Headless Core ----

file(GLOB PIKE_SUPPORT_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/support/*.cpp")
add_library(pike_support STATIC ${PIKE_SUPPORT_SOURCES})
target_include_directories(pike_support PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(pike_support
  PUBLIC absl::inlined_vector pike_compile_options
  PRIVATE CURL::libcurl ${PIKE_UTIL_LIBRARY}
)

file(GLOB PIKE_CONFIG_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/config/*.cpp")
add_library(pike_config STATIC ${PIKE_CONFIG_SOURCES})
target_link_libraries(pike_config
  PUBLIC pike_support pike_compile_options
  PRIVATE glaze::glaze
)

file(GLOB PIKE_AI_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/*.cpp")
add_library(pike_ai STATIC ${PIKE_AI_SOURCES})
target_include_directories(pike_ai PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/ai)
target_link_libraries(pike_ai
  PUBLIC pike_support pike_compile_options
  PRIVATE glaze::glaze
)

file(GLOB PIKE_CODE_INTEL_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/code_intel/*.cpp")
add_library(pike_code_intel STATIC ${PIKE_CODE_INTEL_SOURCES})
target_include_directories(pike_code_intel PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/code_intel)
target_link_libraries(pike_code_intel
  PUBLIC pike_support pike_compile_options
  PRIVATE pike_treesitter glaze::glaze
)

file(GLOB PIKE_TOOLS_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/tools/*.cpp")
add_library(pike_tools STATIC ${PIKE_TOOLS_SOURCES})
target_include_directories(pike_tools PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/tools)
target_link_libraries(pike_tools
  PUBLIC pike_ai pike_config pike_code_intel pike_support pike_compile_options
  PRIVATE glaze::glaze
)

file(GLOB PIKE_SESSION_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/session/*.cpp")
add_library(pike_session STATIC ${PIKE_SESSION_SOURCES})
target_include_directories(pike_session PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/session)
target_link_libraries(pike_session
  PUBLIC pike_ai pike_config pike_tools absl::inlined_vector pike_compile_options
  PRIVATE glaze::glaze pike_sqlite3
)

# ---- Frontends & Entry Point ----

file(GLOB PIKE_FRONTEND_RUNTIME_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/frontend/*.cpp")
add_library(pike_frontend_runtime STATIC ${PIKE_FRONTEND_RUNTIME_SOURCES})
target_include_directories(pike_frontend_runtime PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/frontend)
target_link_libraries(pike_frontend_runtime
  PUBLIC pike_session pike_support pike_compile_options
  PRIVATE glaze::glaze
)

file(GLOB PIKE_FRONTEND_CLI_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/frontend/cli/*.cpp")
add_library(pike_frontend_cli STATIC ${PIKE_FRONTEND_CLI_SOURCES})
target_include_directories(pike_frontend_cli PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/frontend/cli)
target_link_libraries(pike_frontend_cli
  PUBLIC pike_frontend_runtime pike_session pike_support pike_compile_options
  PRIVATE glaze::glaze
)

file(GLOB PIKE_FRONTEND_TUI_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/frontend/tui/*.cpp")
add_library(pike_frontend_tui STATIC ${PIKE_FRONTEND_TUI_SOURCES})
target_include_directories(pike_frontend_tui PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/frontend/tui)
target_link_libraries(pike_frontend_tui
  PUBLIC pike_frontend_runtime pike_session pike_support pike_compile_options
  PRIVATE glaze::glaze md4c utf8proc
)

add_executable(pike src/app/main.cpp)
target_link_libraries(pike
  PRIVATE pike_frontend_cli pike_frontend_tui pike_support pike_compile_options
)

include(GNUInstallDirs)
install(TARGETS pike RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

# ---- Deterministic Test Fixtures & Single Test Binary ----

add_executable(pike_fake_mcp_server tests/support/FakeMcpServer.cpp)
target_link_libraries(pike_fake_mcp_server PRIVATE pike_compile_options)

add_executable(pike_fake_mcp_http_server tests/support/FakeMcpHttpServer.cpp)
target_link_libraries(pike_fake_mcp_http_server PRIVATE pike_compile_options)

file(GLOB_RECURSE PIKE_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/*Test.cpp")
add_executable(pike_tests
  tests/test_main.cpp
  ${PIKE_TEST_SOURCES}
)
target_include_directories(pike_tests
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/support
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ai
    ${CMAKE_CURRENT_SOURCE_DIR}/src/code_intel
    ${CMAKE_CURRENT_SOURCE_DIR}/src/session
    ${CMAKE_CURRENT_SOURCE_DIR}/src/tools
    ${CMAKE_CURRENT_SOURCE_DIR}/src/frontend
    ${CMAKE_CURRENT_SOURCE_DIR}/src/frontend/cli
    ${CMAKE_CURRENT_SOURCE_DIR}/src/frontend/tui
)
target_link_libraries(pike_tests
  PRIVATE
    pike_support
    pike_config
    pike_code_intel
    pike_frontend_cli
    pike_frontend_tui
    pike_ai
    pike_tools
    pike_session
    pike_sqlite3
    glaze::glaze
    doctest::doctest
    pike_compile_options
    ${PIKE_UTIL_LIBRARY}
)

# ---- Automated Architecture Boundary Verification ----
pike_verify_architecture_boundaries(
  OUTPUT_GRAPH "${CMAKE_BINARY_DIR}/pike_target_graph.txt"
)
target_compile_definitions(pike_tests
  PRIVATE
    DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
    PIKE_TARGET_GRAPH_PATH="${CMAKE_BINARY_DIR}/pike_target_graph.txt"
    PIKE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    PIKE_E2E_PIKE_BIN="$<TARGET_FILE:pike>"
    PIKE_TEST_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
    PIKE_FAKE_MCP_SERVER_BIN="$<TARGET_FILE:pike_fake_mcp_server>"
    PIKE_FAKE_MCP_HTTP_SERVER_BIN="$<TARGET_FILE:pike_fake_mcp_http_server>"
)
# Keep pike_tests decoupled from pike and the fake MCP fixture servers so
# `--target pike_tests` skips relinking `pike` during unit-only L1 runs
# (scripts/check.sh builds needed runtime binaries on demand).
