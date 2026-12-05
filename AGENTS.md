# Pike

Linux-native C++23 coding-agent runtime (`-fno-exceptions -fno-rtti`). Source code, `CMakeLists.txt`, `.clang-tidy`, and `scripts/check_*.py` are the SSOT.

## Verification

- Targeted tests: `./scripts/check.sh "<test-pattern>" ["<subcase-pattern>"]`
- Sanitizers (ASan/UBSan): `./scripts/check.sh --sanitize "<test-pattern>"`
- Finish gate (required before completion): `./scripts/check.sh`
