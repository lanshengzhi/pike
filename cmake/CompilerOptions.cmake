# Enforce -fno-exceptions -fno-rtti across all targets (including FetchContent deps)
# so ABI and binary invariants hold everywhere.
add_compile_options(
  $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
  $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
)

find_program(PIKE_LLD_PROGRAM ld.lld)
if(PIKE_LLD_PROGRAM)
  add_link_options(-fuse-ld=lld)
endif()

# Strict warnings for pike's own targets without tripping third-party build scripts.
add_library(pike_compile_options INTERFACE)
target_compile_options(pike_compile_options
  INTERFACE
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
    -Wall
    -Wextra
    -Wconversion
    -Wsign-conversion
    -Wshadow
    -Wnon-virtual-dtor
    -Woverloaded-virtual
    -Wnull-dereference
    -Wformat=2
    -Werror
)
