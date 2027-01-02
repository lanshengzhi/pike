# Embeds static text assets as zlib-9 compressed byte spans into standalone
# C++ translation units so the pike binary stays self-contained and compact.
find_package(Python3 COMPONENTS Interpreter REQUIRED)

function(_pike_embed_compressed_assets out_source_var out_filename header namespace)
  set(_gen_dir "${CMAKE_CURRENT_BINARY_DIR}/generated")
  file(MAKE_DIRECTORY "${_gen_dir}")
  set(_out "${_gen_dir}/${out_filename}")
  set(_script "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_compressed_assets.py")

  set(_cli_entries "")
  set(_deps "${_script}")
  foreach(_entry IN LISTS ARGN)
    string(REPLACE "|" ";" _parts "${_entry}")
    list(GET _parts 0 _symbol)
    list(GET _parts 1 _path)
    if(NOT EXISTS "${_path}")
      message(FATAL_ERROR "Missing embedded asset: ${_path}")
    endif()
    list(APPEND _cli_entries "${_symbol}=${_path}")
    list(APPEND _deps "${_path}")
  endforeach()

  execute_process(
    COMMAND "${Python3_EXECUTABLE}" "${_script}"
            --header "${header}"
            --namespace "${namespace}"
            --output "${_out}"
            ${_cli_entries}
    RESULT_VARIABLE _rc
    ERROR_VARIABLE _err
  )
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "Failed to embed compressed assets into ${_out}:\n${_err}")
  endif()

  foreach(_dep IN LISTS _deps)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_dep}")
  endforeach()
  set_source_files_properties("${_out}" PROPERTIES
    GENERATED TRUE
    SKIP_UNITY_BUILD_INCLUSION ON
    SKIP_PRECOMPILE_HEADERS ON
  )
  set(${out_source_var} "${_out}" PARENT_SCOPE)
endfunction()

function(pike_embed_codemode_prelude out_source_var)
  _pike_embed_compressed_assets(
    _generated
    "CodemodePreludeAsset.cpp"
    "CodemodePreludeAsset.hpp"
    "pike::tools::codemode_prelude_asset"
    "kPreludeZlib|${CMAKE_CURRENT_SOURCE_DIR}/src/tools/codemode_prelude.js"
  )
  set(${out_source_var} "${_generated}" PARENT_SCOPE)
endfunction()
