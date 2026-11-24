# Share immutable tag-keyed dependency checkouts across worktrees, never
# dependency build outputs. Multiple Ninja processes writing the same *-build
# directory corrupt archives and invalidate each other's dependency graphs;
# mutating an unversioned *-src checkout during a parallel worktree's configure
# deletes headers out from under active compilers. ccache still shares objects.
if(NOT DEFINED FETCHCONTENT_BASE_DIR OR "${FETCHCONTENT_BASE_DIR}" STREQUAL "")
  if(DEFINED ENV{XDG_CACHE_HOME} AND NOT "$ENV{XDG_CACHE_HOME}" STREQUAL "")
    set(FETCHCONTENT_BASE_DIR "$ENV{XDG_CACHE_HOME}/pike-fetchcontent" CACHE PATH "Shared FetchContent cache" FORCE)
  elseif(DEFINED ENV{HOME} AND NOT "$ENV{HOME}" STREQUAL "")
    set(FETCHCONTENT_BASE_DIR "$ENV{HOME}/.cache/pike-fetchcontent" CACHE PATH "Shared FetchContent cache" FORCE)
  else()
    set(FETCHCONTENT_BASE_DIR "${CMAKE_BINARY_DIR}/_deps" CACHE PATH "Shared FetchContent cache" FORCE)
  endif()
endif()

include(FetchContent)

file(MAKE_DIRECTORY "${FETCHCONTENT_BASE_DIR}")

# Populate an immutable, tag-keyed source checkout under FETCHCONTENT_BASE_DIR.
# Once the ready stamp exists, concurrent worktree configures never touch or
# re-clone the directory, so active compilers in other worktrees never see
# headers vanish mid-build. Tag updates populate a fresh sibling directory
# without disturbing checkouts pinned to older tags.
function(_pike_populate_pinned_git_source name git_repo git_tag git_shallow source_dir)
  set(ready_stamp "${source_dir}/.pike-fetchcontent-ready")
  if(EXISTS "${ready_stamp}")
    return()
  endif()

  file(LOCK "${FETCHCONTENT_BASE_DIR}/.pike-configure.lock"
       GUARD FUNCTION TIMEOUT 600)

  if(EXISTS "${ready_stamp}")
    return()
  endif()

  if(FETCHCONTENT_FULLY_DISCONNECTED)
    message(FATAL_ERROR
      "FETCHCONTENT_FULLY_DISCONNECTED is enabled, but pinned dependency "
      "'${name}' (${git_tag}) is not populated at '${source_dir}'.")
  endif()

  find_package(Git REQUIRED)

  get_filename_component(source_dir_name "${source_dir}" NAME)
  set(staging_dir "${FETCHCONTENT_BASE_DIR}/.${source_dir_name}.staging")

  set(clone_ok FALSE)
  set(last_out "")
  set(last_err "")
  foreach(attempt RANGE 1 3)
    file(REMOVE_RECURSE "${staging_dir}")
    if(git_shallow)
      set(clone_args clone --depth 1 --branch "${git_tag}" --config advice.detachedHead=false)
    else()
      set(clone_args clone --branch "${git_tag}" --config advice.detachedHead=false)
    endif()

    if(attempt EQUAL 1)
      message(STATUS "Fetching ${name} (${git_tag}) into shared cache ${source_dir}")
    else()
      message(STATUS "Retrying fetch of ${name} (${git_tag}), attempt ${attempt}/3")
    endif()

    execute_process(
      COMMAND "${GIT_EXECUTABLE}" ${clone_args} "${git_repo}" "${staging_dir}"
      RESULT_VARIABLE clone_rc
      OUTPUT_VARIABLE last_out
      ERROR_VARIABLE last_err
    )
    if(clone_rc EQUAL 0)
      set(clone_ok TRUE)
      break()
    endif()

    # Fallback for pinned commit SHAs (git clone --branch accepts branches/tags only).
    file(REMOVE_RECURSE "${staging_dir}")
    execute_process(
      COMMAND "${GIT_EXECUTABLE}" clone --no-checkout --config advice.detachedHead=false
              "${git_repo}" "${staging_dir}"
      RESULT_VARIABLE fallback_clone_rc
      OUTPUT_VARIABLE last_out
      ERROR_VARIABLE last_err
    )
    if(fallback_clone_rc EQUAL 0)
      execute_process(
        COMMAND "${GIT_EXECUTABLE}" -C "${staging_dir}" checkout --detach "${git_tag}"
        RESULT_VARIABLE checkout_rc
        OUTPUT_VARIABLE checkout_out
        ERROR_VARIABLE checkout_err
      )
      if(checkout_rc EQUAL 0)
        set(clone_ok TRUE)
        break()
      endif()
      set(last_out "${checkout_out}")
      set(last_err "${checkout_err}")
    endif()
  endforeach()

  if(NOT clone_ok)
    file(REMOVE_RECURSE "${staging_dir}")
    message(FATAL_ERROR
      "Failed to fetch dependency '${name}' (${git_repo} @ ${git_tag}):\n"
      "${last_out}\n${last_err}")
  endif()

  execute_process(
    COMMAND "${GIT_EXECUTABLE}" -C "${staging_dir}" submodule update --recursive --init
    RESULT_VARIABLE submod_rc
    OUTPUT_VARIABLE submod_out
    ERROR_VARIABLE submod_err
  )
  if(NOT submod_rc EQUAL 0)
    file(REMOVE_RECURSE "${staging_dir}")
    message(FATAL_ERROR
      "Failed to update submodules for dependency '${name}' (${git_tag}):\n"
      "${submod_out}\n${submod_err}")
  endif()

  file(WRITE "${staging_dir}/.pike-fetchcontent-ready"
       "repo=${git_repo}\ntag=${git_tag}\n")

  if(EXISTS "${source_dir}")
    file(REMOVE_RECURSE "${source_dir}")
  endif()
  file(RENAME "${staging_dir}" "${source_dir}")
endfunction()

function(_pike_populate_pinned_url_source name url url_hash source_dir)
  set(ready_stamp "${source_dir}/.pike-fetchcontent-ready")
  if(EXISTS "${ready_stamp}")
    return()
  endif()

  file(LOCK "${FETCHCONTENT_BASE_DIR}/.pike-configure.lock"
       GUARD FUNCTION TIMEOUT 600)

  if(EXISTS "${ready_stamp}")
    return()
  endif()

  if(FETCHCONTENT_FULLY_DISCONNECTED)
    message(FATAL_ERROR
      "FETCHCONTENT_FULLY_DISCONNECTED is enabled, but pinned dependency "
      "'${name}' is not populated at '${source_dir}'.")
  endif()

  get_filename_component(source_dir_name "${source_dir}" NAME)
  set(archive_path "${FETCHCONTENT_BASE_DIR}/.${source_dir_name}.archive")
  set(extract_dir "${FETCHCONTENT_BASE_DIR}/.${source_dir_name}.extract")
  set(staging_dir "${FETCHCONTENT_BASE_DIR}/.${source_dir_name}.staging")

  # Reuse a previously populated unversioned FetchContent archive if its hash matches.
  if(NOT EXISTS "${archive_path}")
    file(GLOB cached_archives
         "${FETCHCONTENT_BASE_DIR}/${name}-subbuild/${name}-populate-prefix/src/*")
    string(REGEX REPLACE "^SHA256=" "" expected_sha256 "${url_hash}")
    foreach(candidate IN LISTS cached_archives)
      if(NOT IS_DIRECTORY "${candidate}")
        file(SHA256 "${candidate}" cand_sha256)
        if("${cand_sha256}" STREQUAL "${expected_sha256}")
          file(COPY_FILE "${candidate}" "${archive_path}")
          break()
        endif()
      endif()
    endforeach()
  endif()

  file(DOWNLOAD "${url}" "${archive_path}"
       EXPECTED_HASH "${url_hash}"
       STATUS dl_status)
  list(GET dl_status 0 dl_rc)
  list(GET dl_status 1 dl_msg)
  if(NOT dl_rc EQUAL 0)
    file(REMOVE "${archive_path}")
    message(FATAL_ERROR
      "Failed to download dependency '${name}' (${url}): ${dl_msg}")
  endif()

  file(REMOVE_RECURSE "${extract_dir}" "${staging_dir}")
  file(MAKE_DIRECTORY "${extract_dir}")
  file(ARCHIVE_EXTRACT INPUT "${archive_path}" DESTINATION "${extract_dir}")

  file(GLOB extracted_entries LIST_DIRECTORIES true "${extract_dir}/*")
  list(LENGTH extracted_entries entry_count)
  if(entry_count EQUAL 1)
    list(GET extracted_entries 0 sole_entry)
    if(IS_DIRECTORY "${sole_entry}")
      file(RENAME "${sole_entry}" "${staging_dir}")
      file(REMOVE_RECURSE "${extract_dir}")
    else()
      file(RENAME "${extract_dir}" "${staging_dir}")
    endif()
  else()
    file(RENAME "${extract_dir}" "${staging_dir}")
  endif()

  file(WRITE "${staging_dir}/.pike-fetchcontent-ready"
       "url=${url}\nhash=${url_hash}\n")

  if(EXISTS "${source_dir}")
    file(REMOVE_RECURSE "${source_dir}")
  endif()
  file(RENAME "${staging_dir}" "${source_dir}")
endfunction()

function(pike_declare_dependency name)
  cmake_parse_arguments(
    DEP
    ""
    "GIT_REPOSITORY;GIT_TAG;GIT_SHALLOW;URL;URL_HASH"
    ""
    ${ARGN}
  )

  string(TOUPPER "${name}" upper_name)
  set(is_user_override FALSE)
  if(DEFINED FETCHCONTENT_SOURCE_DIR_${upper_name}
     AND NOT "${FETCHCONTENT_SOURCE_DIR_${upper_name}}" STREQUAL ""
     AND NOT "${FETCHCONTENT_SOURCE_DIR_${upper_name}}" STREQUAL "${_PIKE_MANAGED_SOURCE_DIR_${upper_name}}")
    set(is_user_override TRUE)
  endif()

  if(NOT is_user_override AND DEP_GIT_REPOSITORY AND DEP_GIT_TAG)
    string(REGEX REPLACE "[^A-Za-z0-9._-]" "_" safe_tag "${DEP_GIT_TAG}")
    set(pinned_source_dir "${FETCHCONTENT_BASE_DIR}/${name}-${safe_tag}-src")
    _pike_populate_pinned_git_source(
      "${name}"
      "${DEP_GIT_REPOSITORY}"
      "${DEP_GIT_TAG}"
      "${DEP_GIT_SHALLOW}"
      "${pinned_source_dir}"
    )
    set(FETCHCONTENT_SOURCE_DIR_${upper_name} "${pinned_source_dir}"
        CACHE PATH "Pinned shared source checkout for ${name}" FORCE)
    set(_PIKE_MANAGED_SOURCE_DIR_${upper_name} "${pinned_source_dir}"
        CACHE INTERNAL "Pike-managed source directory for ${name}" FORCE)
  elseif(NOT is_user_override AND DEP_URL AND DEP_URL_HASH)
    string(REGEX REPLACE "[^A-Za-z0-9]" "" clean_hash "${DEP_URL_HASH}")
    string(SUBSTRING "${clean_hash}" 0 20 short_hash)
    set(pinned_source_dir "${FETCHCONTENT_BASE_DIR}/${name}-${short_hash}-src")
    _pike_populate_pinned_url_source(
      "${name}"
      "${DEP_URL}"
      "${DEP_URL_HASH}"
      "${pinned_source_dir}"
    )
    set(FETCHCONTENT_SOURCE_DIR_${upper_name} "${pinned_source_dir}"
        CACHE PATH "Pinned shared source checkout for ${name}" FORCE)
    set(_PIKE_MANAGED_SOURCE_DIR_${upper_name} "${pinned_source_dir}"
        CACHE INTERNAL "Pike-managed source directory for ${name}" FORCE)
  endif()

  FetchContent_Declare(
    "${name}"
    ${ARGN}
    SUBBUILD_DIR "${CMAKE_BINARY_DIR}/_deps/${name}-subbuild"
    BINARY_DIR "${CMAKE_BINARY_DIR}/_deps/${name}-build"
  )
endfunction()

set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

# ---- Core & Test Dependencies ----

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

# ---- Serialization & Transport Dependencies ----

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

# libcurl (system): multi-socket HTTP/SSE transport for pike_support.
# Header hygiene: <curl/curl.h> is confined to .cpp translation units.
find_package(CURL REQUIRED)

# ---- Persistence Dependencies ----

# SQLite amalgamation (embedded WAL + FTS5 + JSON1 persistence foundation).
# <sqlite3.h> is confined strictly to .cpp translation units; never in include/.
pike_declare_dependency(
  sqlite3_amalgamation
  URL      https://sqlite.org/2026/sqlite-amalgamation-3540100.zip
  URL_HASH SHA256=0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(sqlite3_amalgamation)

# ---- TUI Rendering Dependencies (ADR-0010) ----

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

# ---- Code Intelligence Dependencies ----

# tree-sitter core C runtime and C++ grammar (compiled into pike_treesitter;
# <tree_sitter/api.h> is confined strictly to .cpp translation units).
pike_declare_dependency(
  tree_sitter
  GIT_REPOSITORY https://github.com/tree-sitter/tree-sitter.git
  GIT_TAG        v0.25.10
  GIT_SHALLOW    TRUE
  SOURCE_SUBDIR  __pike_raw_sources__
)
pike_declare_dependency(
  tree_sitter_cpp
  GIT_REPOSITORY https://github.com/tree-sitter/tree-sitter-cpp.git
  GIT_TAG        v0.23.4
  GIT_SHALLOW    TRUE
  SOURCE_SUBDIR  __pike_raw_sources__
)
FetchContent_MakeAvailable(tree_sitter tree_sitter_cpp)
