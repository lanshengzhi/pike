# Embed the Codemode prelude as a compressed byte span in its own translation unit.
find_package(Python3 COMPONENTS Interpreter REQUIRED)

function(pike_embed_codemode_prelude out_source_var)
  set(_gen_dir "${CMAKE_CURRENT_BINARY_DIR}/generated")
  file(MAKE_DIRECTORY "${_gen_dir}")
  set(_out "${_gen_dir}/CodemodePreludeAsset.cpp")
  set(_script "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_compressed_assets.py")
  set(_prelude "${CMAKE_CURRENT_SOURCE_DIR}/src/tools/codemode_prelude.js")

  execute_process(
    COMMAND "${Python3_EXECUTABLE}" "${_script}"
            --header "CodemodePreludeAsset.hpp"
            --namespace "pike::tools::codemode_prelude_asset"
            --output "${_out}"
            "kPreludeZlib=${_prelude}"
    RESULT_VARIABLE _rc
    ERROR_VARIABLE _err
  )
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "Failed to embed compressed assets into ${_out}:\n${_err}")
  endif()

  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_script}" "${_prelude}")
  set_source_files_properties("${_out}" PROPERTIES
    GENERATED TRUE
    SKIP_UNITY_BUILD_INCLUSION ON
    SKIP_PRECOMPILE_HEADERS ON
  )
  set(${out_source_var} "${_out}" PARENT_SCOPE)
endfunction()
