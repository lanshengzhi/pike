# Compiler, linker, sanitizer, and warning invariants for Pike.

# Enforce -fno-exceptions -fno-rtti across all targets (including FetchContent deps)
# so ABI and binary invariants hold everywhere.
add_compile_options(
  $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
  $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
)

# Prefer mold for fast non-LTO linking (Debug/Sanitize/GCC) when installed,
# and a version-matched ld.lld for Clang LTO bitcode compatibility (e.g.
# clang-19 alongside system lld-18).
find_program(PIKE_MOLD_PROGRAM mold)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  string(REGEX MATCH "^[0-9]+" _pike_clang_major "${CMAKE_CXX_COMPILER_VERSION}")
  find_program(PIKE_LLD_PROGRAM NAMES "ld.lld-${_pike_clang_major}" ld.lld)
  if(PIKE_MOLD_PROGRAM AND PIKE_LLD_PROGRAM)
    add_link_options(
      $<$<CONFIG:Release,MinSizeRel>:--ld-path=${PIKE_LLD_PROGRAM}>
      $<$<NOT:$<CONFIG:Release,MinSizeRel>>:--ld-path=${PIKE_MOLD_PROGRAM}>
    )
  elseif(PIKE_LLD_PROGRAM)
    add_link_options("--ld-path=${PIKE_LLD_PROGRAM}")
  elseif(PIKE_MOLD_PROGRAM)
    add_link_options("--ld-path=${PIKE_MOLD_PROGRAM}")
  endif()
else()
  find_program(PIKE_LLD_PROGRAM ld.lld)
  if(PIKE_MOLD_PROGRAM)
    add_link_options(-fuse-ld=mold)
  elseif(PIKE_LLD_PROGRAM)
    add_link_options(-fuse-ld=lld)
  endif()
endif()

# Normalize source paths across worktrees so ccache shares objects reliably and
# backtraces stay concise in every build configuration.
add_compile_options(-ffile-prefix-map=${CMAKE_SOURCE_DIR}=)

# Emit compact line-table debug info (-g1) in Debug builds by default to halve
# DWARF generation and object I/O while preserving file:line backtraces and
# sanitizer symbolization. Set -DPIKE_FULL_DEBUG_INFO=ON for full variable DWARF.
option(PIKE_FULL_DEBUG_INFO
  "Emit full DWARF debug info (-g) in Debug builds instead of line tables (-g1)" OFF)
if(NOT PIKE_FULL_DEBUG_INFO)
  add_compile_options($<$<CONFIG:Debug>:-g1>)
endif()

# ---- Release / MinSizeRel binary-size optimization ----
# Pike is I/O- and network-bound; optimize Release builds for minimal executable
# size and compact I-cache footprint. Apply globally so third-party static
# libraries inherit section splitting, unwind-table removal, and path stripping.
# Exceptions are disabled globally (-fno-exceptions), so .eh_frame tables are
# unused at runtime.
option(PIKE_RELEASE_FULL_LTO
  "Use single-threaded Full LTO in Release/MinSizeRel instead of parallel ThinLTO" OFF)

add_compile_options(
  $<$<CONFIG:Release,MinSizeRel>:-ffunction-sections>
  $<$<CONFIG:Release,MinSizeRel>:-fdata-sections>
  $<$<CONFIG:Release,MinSizeRel>:-fno-unwind-tables>
  $<$<CONFIG:Release,MinSizeRel>:-fno-asynchronous-unwind-tables>
  $<$<CONFIG:Release,MinSizeRel>:-fvisibility=hidden>
  $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CONFIG:Release,MinSizeRel>>:-fvisibility-inlines-hidden>
  $<$<CONFIG:Release,MinSizeRel>:-fno-jump-tables>
  $<$<CONFIG:Release,MinSizeRel>:-fmerge-all-constants>
  $<$<CONFIG:Release,MinSizeRel>:-fomit-frame-pointer>
  $<$<CONFIG:Release,MinSizeRel>:-fno-ident>
)
add_link_options(
  $<$<CONFIG:Release,MinSizeRel>:-Wl,--gc-sections>
  $<$<CONFIG:Release,MinSizeRel>:-Wl,--as-needed>
  $<$<CONFIG:Release,MinSizeRel>:-Wl,-O2>
  $<$<CONFIG:Release,MinSizeRel>:-Wl,--build-id=none>
  $<$<CONFIG:Release,MinSizeRel>:-Wl,--hash-style=gnu>
  $<$<CONFIG:Release,MinSizeRel>:-Wl,-z,pack-relative-relocs>
  $<$<CONFIG:Release,MinSizeRel>:-Wl,-z,noseparate-code>
)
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
        $<$<CONFIG:Release,MinSizeRel>:-Wl,--thinlto-cache-dir=${CMAKE_BINARY_DIR}/.thinlto-cache>
      )
    endif()
    add_link_options(
      $<$<CONFIG:Release,MinSizeRel>:-Wl,--icf=all>
      $<$<CONFIG:Release,MinSizeRel>:-Wl,-mllvm,-enable-merge-functions>
      $<$<CONFIG:Release,MinSizeRel>:-Wl,-mllvm,-mergefunc-use-aliases>
      $<$<CONFIG:Release,MinSizeRel>:-Wl,-mllvm,-enable-machine-outliner=always>
      $<$<CONFIG:Release,MinSizeRel>:-Wl,-mllvm,-inline-threshold=0>
    )
  endif()
else()
  # GCC GIMPLE LTO is incompatible with ld.lld; keep -Os + --gc-sections + fast linker.
  add_compile_options($<$<CONFIG:Release,MinSizeRel>:-Os>)
  if(PIKE_MOLD_PROGRAM OR PIKE_LLD_PROGRAM)
    add_link_options($<$<CONFIG:Release,MinSizeRel>:-Wl,--icf=all>)
  endif()
endif()

# ---- Sanitizer builds (opt-in; CI 'sanitize' job runs ASan + UBSan) ----
# Global flags instrument every target including FetchContent dependencies so
# cross-boundary accesses in C/third-party seams are caught too.
option(PIKE_SANITIZE_ADDRESS "Compile and link all targets with AddressSanitizer" OFF)
option(PIKE_SANITIZE_UNDEFINED
  "Compile all targets with UndefinedBehaviorSanitizer, aborting on findings" OFF)

set(pike_sanitize_compile_flags "")
set(pike_sanitize_link_flags "")
if(PIKE_SANITIZE_ADDRESS)
  list(APPEND pike_sanitize_compile_flags
    -fsanitize=address
    -fno-sanitize-recover=address
  )
  list(APPEND pike_sanitize_link_flags -fsanitize=address)
endif()
if(PIKE_SANITIZE_UNDEFINED)
  list(APPEND pike_sanitize_compile_flags
    -fsanitize=undefined
    -fno-sanitize-recover=undefined
  )
  list(APPEND pike_sanitize_link_flags -fsanitize=undefined)
endif()
if(pike_sanitize_compile_flags)
  list(APPEND pike_sanitize_compile_flags -fno-omit-frame-pointer)
  add_compile_options(${pike_sanitize_compile_flags})
  add_link_options(${pike_sanitize_link_flags})
endif()

# Strict warnings and shared definitions for Pike's own targets without tripping
# third-party build scripts.
add_library(pike_compile_options INTERFACE)
target_compile_options(pike_compile_options
  INTERFACE
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
    -fstack-protector-strong
    $<$<NOT:$<CONFIG:Debug>>:-U_FORTIFY_SOURCE>
    $<$<NOT:$<CONFIG:Debug>>:-D_FORTIFY_SOURCE=3>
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
target_compile_definitions(pike_compile_options
  INTERFACE
    PIKE_VERSION_STRING="${PROJECT_VERSION}"
    $<$<CONFIG:Debug>:_GLIBCXX_ASSERTIONS>
    $<$<CONFIG:Release,MinSizeRel>:GLZ_DEFAULT_OPTIMIZATION_SIZE>
    $<$<CONFIG:Release,MinSizeRel>:GLZ_DISABLE_ALWAYS_INLINE>
    $<$<CONFIG:Release,MinSizeRel>:GLZ_DISABLE_SIMD>
)
