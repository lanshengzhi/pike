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

# ---- Phase 7 / ADR-0010 TUI Dependencies ----

# utf8proc (grapheme/display-width measurement for the line-buffered TUI).
# Linked PRIVATE into pike_frontend_tui; <utf8proc.h> never enters include/.
set(UTF8PROC_INSTALL OFF CACHE BOOL "" FORCE)
set(UTF8PROC_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
pike_declare_dependency(
  utf8proc
  GIT_REPOSITORY https://github.com/JuliaStrings/utf8proc.git
  GIT_TAG        v2.12.0
  GIT_SHALLOW    TRUE
  SYSTEM
  EXCLUDE_FROM_ALL
)

# md4c (CommonMark / GFM Markdown parser for the line-buffered TUI).
# Linked PRIVATE into pike_frontend_tui; <md4c.h> never enters include/.
set(BUILD_MD2HTML_EXECUTABLE OFF CACHE BOOL "" FORCE)
pike_declare_dependency(
  md4c
  GIT_REPOSITORY https://github.com/mity/md4c.git
  GIT_TAG        v0.6.0
  GIT_SHALLOW    TRUE
  SYSTEM
  EXCLUDE_FROM_ALL
)
FetchContent_MakeAvailable(utf8proc md4c)
