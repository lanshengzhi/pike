# Compiler, linker, sanitizer, and warning invariants for Pike.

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
    _GLIBCXX_ASSERTIONS
)
