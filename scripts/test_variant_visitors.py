#!/usr/bin/env python3
"""Exercise the checker on known-good/bad snippets and compiler exhaustiveness."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys

sys.dont_write_bytecode = True
from check_variant_visitors import check

repo_root = Path(__file__).resolve().parent.parent
fixtures = repo_root / "tests" / "variant_visitors"
failed = False
cases = {
    "valid.cpp": True,
    "exhaustive_compile.cpp": True,
    "missing_else.cpp": False,
    "nested_assert.cpp": False,
    "catch_all.cpp": False,
    "named_visitor.cpp": False,
    "wrong_assert.cpp": False,
}
for name, expected_valid in cases.items():
    path = fixtures / name
    errors = check(path.read_text(encoding="utf-8"))
    if bool(errors) == expected_valid:
        print(f"FAIL: {path.name}: {errors}", file=sys.stderr)
        failed = True


def resolve_compiler():
    env_cxx = os.environ.get("CXX", "").strip()
    if env_cxx:
        return shlex.split(env_cxx)
    for candidate in ("c++", "g++", "clang++"):
        path = shutil.which(candidate)
        if path:
            return [path]
    return None


compiler = resolve_compiler()
if compiler is None:
    print("FAIL: no C++ compiler found to verify variant exhaustiveness", file=sys.stderr)
    failed = True
else:
    compile_fixture = fixtures / "exhaustive_compile.cpp"
    base_cmd = [
        *compiler,
        "-std=c++23",
        "-fno-exceptions",
        "-fno-rtti",
        "-Wall",
        "-Wextra",
        "-Wconversion",
        "-Wsign-conversion",
        "-Wshadow",
        "-Wnon-virtual-dtor",
        "-Werror",
        "-fsyntax-only",
        f"-I{repo_root / 'include'}",
        str(compile_fixture),
    ]
    ok_res = subprocess.run(base_cmd, capture_output=True, text=True)
    if ok_res.returncode != 0:
        print(
            f"FAIL: {compile_fixture.name} should compile when all alternatives are handled:\n{ok_res.stderr}",
            file=sys.stderr,
        )
        failed = True

    fail_res = subprocess.run(
        [*base_cmd, "-DPIKE_TEST_UNHANDLED_ALTERNATIVE"],
        capture_output=True,
        text=True,
    )
    if fail_res.returncode == 0:
        print(
            f"FAIL: {compile_fixture.name} unexpectedly compiled with an unhandled variant alternative",
            file=sys.stderr,
        )
        failed = True
    elif "unhandled sample variant" not in fail_res.stderr:
        print(
            f"FAIL: {compile_fixture.name} failed to compile, but not from the exhaustiveness static_assert:\n{fail_res.stderr}",
            file=sys.stderr,
        )
        failed = True

if failed:
    sys.exit(1)
print("PASS: variant visitor checker fixtures and compiler exhaustiveness")
