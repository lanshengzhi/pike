# Share downloads/sources across worktrees, never dependency build outputs.
# Multiple Ninja processes writing the same *-build directory corrupt archives
# and invalidate each other's dependency graphs. ccache still shares objects.
if(NOT DEFINED FETCHCONTENT_BASE_DIR OR "${FETCHCONTENT_BASE_DIR}" STREQUAL "")
  if(DEFINED ENV{XDG_CACHE_HOME} AND NOT "$ENV{XDG_CACHE_HOME}" STREQUAL "")
    set(FETCHCONTENT_BASE_DIR "$ENV{XDG_CACHE_HOME}/pike-fetchcontent" CACHE PATH "Shared FetchContent cache" FORCE)
  elseif(DEFINED ENV{HOME} AND NOT "$ENV{HOME}" STREQUAL "")
    set(FETCHCONTENT_BASE_DIR "$ENV{HOME}/.cache/pike-fetchcontent" CACHE PATH "Shared FetchContent cache" FORCE)
  endif()
endif()

include(FetchContent)

# Population can update the shared source checkouts. Serialize configuration
# per cache, while each top-level build gets private subbuild/binary dirs.
file(MAKE_DIRECTORY "${FETCHCONTENT_BASE_DIR}")
file(LOCK "${FETCHCONTENT_BASE_DIR}/.pike-configure.lock"
     GUARD PROCESS TIMEOUT 600)

function(pike_declare_dependency name)
  FetchContent_Declare(
    "${name}"
    ${ARGN}
    SUBBUILD_DIR "${CMAKE_BINARY_DIR}/_deps/${name}-subbuild"
    BINARY_DIR "${CMAKE_BINARY_DIR}/_deps/${name}-build"
  )
endfunction()

set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

# ---- T01 Dependencies ----

# abseil-cpp (for absl::InlinedVector)
set(ABSL_PROPAGATE_CXX_STD ON CACHE BOOL "" FORCE)
set(ABSL_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(ABSL_USE_SYSTEM_INCLUDES ON CACHE BOOL "" FORCE)
set(ABSL_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
pike_declare_dependency(
  abseil-cpp
  GIT_REPOSITORY https://github.com/abseil/abseil-cpp.git
  GIT_TAG        20260817.0
  GIT_SHALLOW    TRUE
  SYSTEM
  EXCLUDE_FROM_ALL
)

# doctest (single test binary runner)
set(DOCTEST_WITH_TESTS OFF CACHE BOOL "" FORCE)
set(DOCTEST_WITH_MAIN_IN_STATIC_LIB OFF CACHE BOOL "" FORCE)
pike_declare_dependency(
  doctest
  GIT_REPOSITORY https://github.com/doctest/doctest.git
  GIT_TAG        v2.5.3
  GIT_SHALLOW    TRUE
  SYSTEM
  EXCLUDE_FROM_ALL
)

# Note on CLI11: Upstream CLI11 unconditionally uses C++ exceptions (throw/try/catch)
# for CLI::ParseError, CallForHelp, and CallForVersion, and does not compile under
# -fno-exceptions. Per AGENTS.md ("All targets compile with -fno-exceptions -fno-rtti"),
# pike implements a zero-exception CliApp parser returning pike::Result<T>.

FetchContent_MakeAvailable(abseil-cpp doctest)

# ---- T04 Dependencies ----

# glaze (exception-free JSON reflection/parsing for provider wire protocols)
pike_declare_dependency(
  glaze
  GIT_REPOSITORY https://github.com/stephenberry/glaze.git
  GIT_TAG        v9.1.0
  GIT_SHALLOW    TRUE
  SYSTEM
  EXCLUDE_FROM_ALL
)
FetchContent_MakeAvailable(glaze)

# ---- T06 Dependencies ----

# libcurl (system): multi-socket HTTP/SSE transport for pike_support.
# Header hygiene: <curl/curl.h> is confined to .cpp translation units.
find_package(CURL REQUIRED)

# ---- T09 Dependencies ----

# sqlite3 (single-file C amalgamation, WAL session journal). Compiled with
# SQLITE_THREADSAFE=0 because all journal I/O runs on the single-threaded
# reactor; <sqlite3.h> stays confined to .cpp translation units.
pike_declare_dependency(
  sqlite3_amalgamation
  URL      https://sqlite.org/2026/sqlite-amalgamation-3540100.zip
  URL_HASH SHA256=0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(sqlite3_amalgamation)

# ---- T10 Dependencies ----

# QuickJS-ng (embedded Codemode sandbox). The `qjs` static library is linked
# PRIVATE into pike_tools; <quickjs.h> never appears in a public header.
# QJS_BUILD_LIBC=OFF keeps the host std/os modules out of the embedded engine.
set(QJS_BUILD_LIBC OFF CACHE BOOL "" FORCE)
set(QJS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(QJS_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
pike_declare_dependency(
  quickjs
  GIT_REPOSITORY https://github.com/quickjs-ng/quickjs.git
  GIT_TAG        v0.18.0
  GIT_SHALLOW    TRUE
  SYSTEM
  EXCLUDE_FROM_ALL
)
FetchContent_MakeAvailable(quickjs)

# ---- T15 Dependencies ----

# FTXUI (main-screen scrollback flow): only the pure screen + dom rasterizer
# libraries are linked. ftxui::component (ScreenInteractive) is intentionally
# never built into pike; the single-threaded epoll reactor owns terminal input.
set(FTXUI_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_TESTS_FUZZER OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_MODULES OFF CACHE BOOL "" FORCE)
set(FTXUI_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(FTXUI_QUIET ON CACHE BOOL "" FORCE)
pike_declare_dependency(
  ftxui
  GIT_REPOSITORY https://github.com/ArthurSonzogni/FTXUI.git
  GIT_TAG        v7.0.3
  GIT_SHALLOW    TRUE
  SYSTEM
  EXCLUDE_FROM_ALL
)
FetchContent_MakeAvailable(ftxui)

# ---- Future Ticket Dependencies ----
# Reserve this section for:
#   - T15+: utf8proc, md4c
