# Compiler, linker, sanitizer, and warning invariants for Pike.

# Enforce -fno-exceptions -fno-rtti across all targets (including FetchContent deps).
add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions> $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>)

# Prefer mold for fast non-LTO linking and a version-matched ld.lld for Clang LTO.
find_program(PIKE_MOLD_PROGRAM mold)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  string(REGEX MATCH "^[0-9]+" _pike_clang_major "${CMAKE_CXX_COMPILER_VERSION}")
  find_program(PIKE_LLD_PROGRAM NAMES "ld.lld-${_pike_clang_major}" ld.lld)
  if(PIKE_MOLD_PROGRAM AND PIKE_LLD_PROGRAM)
    add_link_options(
      $<$<CONFIG:Release,MinSizeRel>:--ld-path=${PIKE_LLD_PROGRAM}>
      $<$<NOT:$<CONFIG:Release,MinSizeRel>>:--ld-path=${PIKE_MOLD_PROGRAM}>)
  elseif(PIKE_LLD_PROGRAM)
    add_link_options("--ld-path=${PIKE_LLD_PROGRAM}")
  elseif(PIKE_MOLD_PROGRAM)
    add_link_options("--ld-path=${PIKE_MOLD_PROGRAM}")
  endif()
else()
  # GCC LTO objects need a linker that loads GCC's LTO plugin. mold and the
  # default GNU ld do; ld.lld does not (it fails with "undefined symbol: main"),
  # so lld is confined to the non-LTO configurations.
  find_program(PIKE_LLD_PROGRAM ld.lld)
  if(PIKE_MOLD_PROGRAM)
    add_link_options(-fuse-ld=mold)
  elseif(PIKE_LLD_PROGRAM)
    add_link_options($<$<NOT:$<CONFIG:Release,MinSizeRel>>:-fuse-ld=lld>)
  endif()
endif()

# Normalize source paths across worktrees for ccache hits and concise backtraces.
add_compile_options(-ffile-prefix-map=${CMAKE_SOURCE_DIR}=)

option(PIKE_FULL_DEBUG_INFO "Emit full DWARF debug info (-g) in Debug builds instead of line tables (-g1)" OFF)
if(NOT PIKE_FULL_DEBUG_INFO)
  add_compile_options($<$<CONFIG:Debug>:-g1>)
endif()

# Release / MinSizeRel binary-size optimization (applied globally including static deps).
option(PIKE_RELEASE_FULL_LTO "Use single-threaded Full LTO in Release/MinSizeRel instead of parallel ThinLTO" OFF)

# Guarantee NDEBUG in Release/MinSizeRel even when CMAKE_*_FLAGS_RELEASE is overridden/empty,
# so assert() and SourceLoc::__builtin_FUNCTION() strings are always stripped.
add_compile_definitions($<$<CONFIG:Release,MinSizeRel>:NDEBUG>)

set(_pike_rel_compile_flags
  -ffunction-sections -fdata-sections -fno-unwind-tables -fno-asynchronous-unwind-tables
  -fvisibility=hidden -fno-jump-tables -fmerge-all-constants -fomit-frame-pointer -fno-ident)
foreach(_flag IN LISTS _pike_rel_compile_flags)
  add_compile_options($<$<CONFIG:Release,MinSizeRel>:${_flag}>)
endforeach()
add_compile_options($<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CONFIG:Release,MinSizeRel>>:-fvisibility-inlines-hidden>)

set(_pike_rel_link_flags
  -Wl,--gc-sections -Wl,--as-needed -Wl,-O2 -Wl,--build-id=none
  -Wl,--hash-style=gnu -Wl,-z,pack-relative-relocs -Wl,-z,noseparate-code)
foreach(_flag IN LISTS _pike_rel_link_flags)
  add_link_options($<$<CONFIG:Release,MinSizeRel>:${_flag}>)
endforeach()

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  add_compile_options($<$<CONFIG:Release,MinSizeRel>:-Oz>)
  if(PIKE_LLD_PROGRAM)
    if(PIKE_RELEASE_FULL_LTO)
      add_compile_options($<$<CONFIG:Release,MinSizeRel>:-flto=full>)
      add_link_options($<$<CONFIG:Release,MinSizeRel>:-flto=full>)
    else()
      add_compile_options($<$<CONFIG:Release,MinSizeRel>:-flto=thin>)
      add_link_options(
        $<$<CONFIG:Release,MinSizeRel>:-flto=thin>
        $<$<CONFIG:Release,MinSizeRel>:-Wl,--thinlto-jobs=all>
        $<$<CONFIG:Release,MinSizeRel>:-Wl,--thinlto-cache-dir=${CMAKE_BINARY_DIR}/.thinlto-cache>)
    endif()
    foreach(_flag IN ITEMS
        -Wl,--icf=all -Wl,-mllvm,-enable-merge-functions -Wl,-mllvm,-mergefunc-use-aliases
        -Wl,-mllvm,-enable-machine-outliner=always -Wl,-mllvm,-inline-threshold=0)
      add_link_options($<$<CONFIG:Release,MinSizeRel>:${_flag}>)
    endforeach()
  endif()
else()
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL "12")
    set(_pike_gcc_size_opt -Oz)
  else()
    set(_pike_gcc_size_opt -Os)
  endif()
  add_compile_options($<$<CONFIG:Release,MinSizeRel>:${_pike_gcc_size_opt}>)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    if(PIKE_RELEASE_FULL_LTO)
      add_compile_options($<$<CONFIG:Release,MinSizeRel>:-flto=1>)
      add_link_options(
        $<$<CONFIG:Release,MinSizeRel>:-flto=1>
        $<$<CONFIG:Release,MinSizeRel>:-flto-partition=one>
        $<$<CONFIG:Release,MinSizeRel>:${_pike_gcc_size_opt}>)
    else()
      add_compile_options($<$<CONFIG:Release,MinSizeRel>:-flto=auto>)
      add_link_options(
        $<$<CONFIG:Release,MinSizeRel>:-flto=auto>
        $<$<CONFIG:Release,MinSizeRel>:${_pike_gcc_size_opt}>)
    endif()
  endif()
  # GNU ld has no --icf; only mold links GCC Release builds with it.
  if(PIKE_MOLD_PROGRAM)
    add_link_options($<$<CONFIG:Release,MinSizeRel>:-Wl,--icf=all>)
  endif()
endif()

# Opt-in sanitizers (global instrumentation catches cross-boundary C/third-party bugs).
option(PIKE_SANITIZE_ADDRESS "Compile and link all targets with AddressSanitizer" OFF)
option(PIKE_SANITIZE_UNDEFINED "Compile all targets with UndefinedBehaviorSanitizer, aborting on findings" OFF)

set(_pike_san_compile "")
set(_pike_san_link "")
foreach(_san IN ITEMS ADDRESS:address UNDEFINED:undefined)
  string(REPLACE ":" ";" _parts "${_san}")
  list(GET _parts 0 _opt)
  list(GET _parts 1 _kind)
  if(PIKE_SANITIZE_${_opt})
    list(APPEND _pike_san_compile -fsanitize=${_kind} -fno-sanitize-recover=${_kind})
    list(APPEND _pike_san_link -fsanitize=${_kind})
  endif()
endforeach()
if(_pike_san_compile)
  add_compile_options(${_pike_san_compile} -fno-omit-frame-pointer)
  add_link_options(${_pike_san_link})
endif()

# Strict warnings and shared definitions for Pike's own targets.
add_library(pike_compile_options INTERFACE)
target_compile_options(pike_compile_options INTERFACE
  $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
  $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
  -fstack-protector-strong
  $<$<NOT:$<CONFIG:Debug>>:-U_FORTIFY_SOURCE>
  $<$<NOT:$<CONFIG:Debug>>:-D_FORTIFY_SOURCE=3>
  -Wall -Wextra -Wconversion -Wsign-conversion -Wshadow
  -Wnon-virtual-dtor -Woverloaded-virtual -Wnull-dereference -Wformat=2 -Werror
  # GCC <= 14 ships a broken -Wdangling-reference (false-positives on
  # functions returning references into arguments, e.g. JsonPath) and a
  # broken -Wdangling-pointer (false-positives on spans bound to temporaries
  # inside suspended coroutine frames). Both are reworked in GCC 15.
  $<$<CXX_COMPILER_ID:GNU>:-Wno-dangling-reference>
  $<$<CXX_COMPILER_ID:GNU>:-Wno-dangling-pointer>)
target_compile_definitions(pike_compile_options INTERFACE
  PIKE_VERSION_STRING="${PROJECT_VERSION}"
  $<$<CONFIG:Debug>:_GLIBCXX_ASSERTIONS>)
