# Share immutable tag/hash-keyed dependency checkouts across worktrees, never
# per-worktree build directories (concurrent Ninja writes corrupt *-build).
if(NOT DEFINED FETCHCONTENT_BASE_DIR OR "${FETCHCONTENT_BASE_DIR}" STREQUAL "")
  if(DEFINED ENV{XDG_CACHE_HOME} AND NOT "$ENV{XDG_CACHE_HOME}" STREQUAL "")
    set(_pike_fc_base "$ENV{XDG_CACHE_HOME}/pike-fetchcontent")
  elseif(DEFINED ENV{HOME} AND NOT "$ENV{HOME}" STREQUAL "")
    set(_pike_fc_base "$ENV{HOME}/.cache/pike-fetchcontent")
  else()
    set(_pike_fc_base "${CMAKE_BINARY_DIR}/_deps")
  endif()
  set(FETCHCONTENT_BASE_DIR "${_pike_fc_base}" CACHE PATH "Shared FetchContent cache" FORCE)
endif()

include(FetchContent)
file(MAKE_DIRECTORY "${FETCHCONTENT_BASE_DIR}")

# Populate an immutable, tag- or hash-keyed source directory under
# FETCHCONTENT_BASE_DIR guarded by a cross-worktree lock and atomic rename.
function(_pike_populate_pinned_source name mode source_dir arg1 arg2 arg3)
  set(ready_stamp "${source_dir}/.pike-fetchcontent-ready")
  if(EXISTS "${ready_stamp}")
    return()
  endif()

  file(LOCK "${FETCHCONTENT_BASE_DIR}/.pike-configure.lock" GUARD FUNCTION TIMEOUT 600)
  if(EXISTS "${ready_stamp}")
    return()
  endif()
  if(FETCHCONTENT_FULLY_DISCONNECTED)
    message(FATAL_ERROR
      "FETCHCONTENT_FULLY_DISCONNECTED is enabled, but pinned dependency "
      "'${name}' is not populated at '${source_dir}'.")
  endif()

  get_filename_component(dir_name "${source_dir}" NAME)
  set(staging_dir "${FETCHCONTENT_BASE_DIR}/.${dir_name}.staging")

  if("${mode}" STREQUAL "GIT")
    set(git_repo "${arg1}")
    set(git_tag "${arg2}")
    set(git_shallow "${arg3}")
    find_package(Git REQUIRED)

    set(clone_ok FALSE)
    set(last_out "")
    set(last_err "")
    foreach(attempt RANGE 1 3)
      file(REMOVE_RECURSE "${staging_dir}")
      set(clone_args clone --branch "${git_tag}" --config advice.detachedHead=false)
      if(git_shallow)
        list(INSERT clone_args 1 --depth 1)
      endif()
      if(attempt EQUAL 1)
        message(STATUS "Fetching ${name} (${git_tag}) into shared cache ${source_dir}")
      else()
        message(STATUS "Retrying fetch of ${name} (${git_tag}), attempt ${attempt}/3")
      endif()

      execute_process(
        COMMAND "${GIT_EXECUTABLE}" ${clone_args} "${git_repo}" "${staging_dir}"
        RESULT_VARIABLE clone_rc OUTPUT_VARIABLE last_out ERROR_VARIABLE last_err)
      if(clone_rc EQUAL 0)
        set(clone_ok TRUE)
        break()
      endif()

      # Fallback for pinned commit SHAs (git clone --branch accepts branches/tags only).
      file(REMOVE_RECURSE "${staging_dir}")
      execute_process(
        COMMAND "${GIT_EXECUTABLE}" clone --no-checkout --config advice.detachedHead=false
                "${git_repo}" "${staging_dir}"
        RESULT_VARIABLE fb_rc OUTPUT_VARIABLE last_out ERROR_VARIABLE last_err)
      if(fb_rc EQUAL 0)
        execute_process(
          COMMAND "${GIT_EXECUTABLE}" -C "${staging_dir}" checkout --detach "${git_tag}"
          RESULT_VARIABLE co_rc OUTPUT_VARIABLE co_out ERROR_VARIABLE co_err)
        if(co_rc EQUAL 0)
          set(clone_ok TRUE)
          break()
        endif()
        set(last_out "${co_out}")
        set(last_err "${co_err}")
      endif()
    endforeach()

    if(NOT clone_ok)
      file(REMOVE_RECURSE "${staging_dir}")
      message(FATAL_ERROR "Failed to fetch dependency '${name}' (${git_repo} @ ${git_tag}):\n${last_out}\n${last_err}")
    endif()
    execute_process(
      COMMAND "${GIT_EXECUTABLE}" -C "${staging_dir}" submodule update --recursive --init
      RESULT_VARIABLE sub_rc OUTPUT_VARIABLE sub_out ERROR_VARIABLE sub_err)
    if(NOT sub_rc EQUAL 0)
      file(REMOVE_RECURSE "${staging_dir}")
      message(FATAL_ERROR "Failed to update submodules for dependency '${name}' (${git_tag}):\n${sub_out}\n${sub_err}")
    endif()
    set(stamp_content "repo=${git_repo}\ntag=${git_tag}\n")
  else()
    set(url "${arg1}")
    set(url_hash "${arg2}")
    set(archive_path "${FETCHCONTENT_BASE_DIR}/.${dir_name}.archive")
    set(extract_dir "${FETCHCONTENT_BASE_DIR}/.${dir_name}.extract")

    # Reuse a previously populated unversioned FetchContent archive if its hash matches.
    if(NOT EXISTS "${archive_path}")
      file(GLOB cached_archives "${FETCHCONTENT_BASE_DIR}/${name}-subbuild/${name}-populate-prefix/src/*")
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

    file(DOWNLOAD "${url}" "${archive_path}" EXPECTED_HASH "${url_hash}" STATUS dl_status)
    list(GET dl_status 0 dl_rc)
    list(GET dl_status 1 dl_msg)
    if(NOT dl_rc EQUAL 0)
      file(REMOVE "${archive_path}")
      message(FATAL_ERROR "Failed to download dependency '${name}' (${url}): ${dl_msg}")
    endif()

    file(REMOVE_RECURSE "${extract_dir}" "${staging_dir}")
    file(MAKE_DIRECTORY "${extract_dir}")
    file(ARCHIVE_EXTRACT INPUT "${archive_path}" DESTINATION "${extract_dir}")
    file(GLOB entries LIST_DIRECTORIES true "${extract_dir}/*")
    list(LENGTH entries entry_count)
    if(entry_count EQUAL 1)
      list(GET entries 0 sole)
    endif()
    if(entry_count EQUAL 1 AND IS_DIRECTORY "${sole}")
      file(RENAME "${sole}" "${staging_dir}")
      file(REMOVE_RECURSE "${extract_dir}")
    else()
      file(RENAME "${extract_dir}" "${staging_dir}")
    endif()
    set(stamp_content "url=${url}\nhash=${url_hash}\n")
  endif()

  file(WRITE "${staging_dir}/.pike-fetchcontent-ready" "${stamp_content}")
  if(EXISTS "${source_dir}")
    file(REMOVE_RECURSE "${source_dir}")
  endif()
  file(RENAME "${staging_dir}" "${source_dir}")
endfunction()

function(pike_declare_dependency name)
  cmake_parse_arguments(DEP "" "GIT_REPOSITORY;GIT_TAG;GIT_SHALLOW;URL;URL_HASH" "" ${ARGN})
  string(TOUPPER "${name}" upper_name)
  set(is_user_override FALSE)
  if(DEFINED FETCHCONTENT_SOURCE_DIR_${upper_name}
     AND NOT "${FETCHCONTENT_SOURCE_DIR_${upper_name}}" STREQUAL ""
     AND NOT "${FETCHCONTENT_SOURCE_DIR_${upper_name}}" STREQUAL "${_PIKE_MANAGED_SOURCE_DIR_${upper_name}}")
    set(is_user_override TRUE)
  endif()

  set(pinned_source_dir "")
  if(NOT is_user_override AND DEP_GIT_REPOSITORY AND DEP_GIT_TAG)
    string(REGEX REPLACE "[^A-Za-z0-9._-]" "_" safe_tag "${DEP_GIT_TAG}")
    set(pinned_source_dir "${FETCHCONTENT_BASE_DIR}/${name}-${safe_tag}-src")
    _pike_populate_pinned_source("${name}" GIT "${pinned_source_dir}"
      "${DEP_GIT_REPOSITORY}" "${DEP_GIT_TAG}" "${DEP_GIT_SHALLOW}")
  elseif(NOT is_user_override AND DEP_URL AND DEP_URL_HASH)
    string(REGEX REPLACE "[^A-Za-z0-9]" "" clean_hash "${DEP_URL_HASH}")
    string(SUBSTRING "${clean_hash}" 0 20 short_hash)
    set(pinned_source_dir "${FETCHCONTENT_BASE_DIR}/${name}-${short_hash}-src")
    _pike_populate_pinned_source("${name}" URL "${pinned_source_dir}"
      "${DEP_URL}" "${DEP_URL_HASH}" "")
  endif()

  if(pinned_source_dir)
    set(FETCHCONTENT_SOURCE_DIR_${upper_name} "${pinned_source_dir}"
        CACHE PATH "Pinned shared source checkout for ${name}" FORCE)
    set(_PIKE_MANAGED_SOURCE_DIR_${upper_name} "${pinned_source_dir}"
        CACHE INTERNAL "Pike-managed source directory for ${name}" FORCE)
  endif()

  FetchContent_Declare("${name}" ${ARGN}
    SUBBUILD_DIR "${CMAKE_BINARY_DIR}/_deps/${name}-subbuild"
    BINARY_DIR "${CMAKE_BINARY_DIR}/_deps/${name}-build")
endfunction()

macro(_pike_fetch_git_dep name repo tag)
  foreach(_opt IN ITEMS ${ARGN})
    set(${_opt} OFF CACHE BOOL "" FORCE)
  endforeach()
  pike_declare_dependency("${name}"
    GIT_REPOSITORY "${repo}" GIT_TAG "${tag}" GIT_SHALLOW TRUE SYSTEM EXCLUDE_FROM_ALL)
  FetchContent_MakeAvailable("${name}")
endmacro()

set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

# Test runner (doctest), RFC-8259 JSON (yyjson, PRIVATE to pike_support),
# system libcurl, header-only stb image codecs (PRIVATE to pike_support),
# CommonMark/GFM (md4c, PRIVATE to pike_tui),
# and QuickJS-ng C11 sandbox (PRIVATE to pike_tools).
_pike_fetch_git_dep(doctest https://github.com/doctest/doctest.git v2.5.3
  DOCTEST_WITH_TESTS DOCTEST_WITH_MAIN_IN_STATIC_LIB)
_pike_fetch_git_dep(yyjson https://github.com/ibireme/yyjson.git 0.13.0
  YYJSON_BUILD_TESTS YYJSON_BUILD_DOC YYJSON_BUILD_FUZZER YYJSON_BUILD_MISC YYJSON_INSTALL)
if(TARGET yyjson)
  # Pike only uses strict RFC-8259 in-memory parsing and serialization; disable
  # incremental reader, stdio file helpers, JSON Pointer/Patch utils, and
  # non-standard extensions to trim binary size.
  target_compile_definitions(yyjson PUBLIC
    YYJSON_DISABLE_INCR_READER=1
    YYJSON_DISABLE_FILE=1
    YYJSON_DISABLE_UTILS=1
    YYJSON_DISABLE_NON_STANDARD=1)
endif()
find_package(CURL REQUIRED)
pike_declare_dependency(stb
  GIT_REPOSITORY https://github.com/nothings/stb.git
  GIT_TAG 21866938dc8288aec83f31bb02e655a0d3847cd7
  GIT_SHALLOW FALSE
  SYSTEM EXCLUDE_FROM_ALL)
FetchContent_MakeAvailable(stb)
if(NOT TARGET stb_headers)
  add_library(stb_headers INTERFACE)
  target_include_directories(stb_headers SYSTEM INTERFACE
    "${stb_SOURCE_DIR}"
    "${stb_SOURCE_DIR}/deprecated")
endif()
_pike_fetch_git_dep(md4c https://github.com/mity/md4c.git v0.6.0
  BUILD_MD2HTML_EXECUTABLE)
_pike_fetch_git_dep(quickjs https://github.com/quickjs-ng/quickjs.git v0.18.0
  QJS_BUILD_LIBC QJS_BUILD_EXAMPLES)
