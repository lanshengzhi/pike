# Variant visitor convention

Pike's inline `std::visit` type-dispatch visitors enumerate each alternative in
`if constexpr` conditions. A known alternative that needs no work gets an
explicit empty branch with a comment. The last `else` contains only
`static_assert(kAlwaysFalse<T>, "...");`, from `pike/support/AlwaysFalse.hpp`.
A newly added variant alternative then fails compilation until each visitor
handles or explicitly ignores it.

Run `python3 scripts/check_variant_visitors.py` for a fast local check, and
`python3 scripts/test_variant_visitors.py` for its checker fixtures and
compiler-backed exhaustiveness test (`tests/variant_visitors/exhaustive_compile.cpp`
compiles when all alternatives are handled and fails with the `static_assert`
when an unhandled alternative is added). Both also run in `scripts/check.sh` and CI. The checker scans `.cpp` and `.hpp` files under
`src/` and `include/`, including disabled preprocessor branches. It requires
all literal `std::visit` calls there to use this convention: an inline lambda
with one `const auto&` parameter, `using T = std::decay_t<decltype(parameter)>;`,
a single `if constexpr` / `else if constexpr` chain, conditions consisting of
ORs of `std::is_same_v<T, NamedType>`, and the terminal assertion. Other visitor
forms are rejected and require a deliberate update to the checker and fixtures.

This is a token-based structural check, not a C++ parser or semantic analysis.
It ignores comments and string/character literals, but does not expand macros,
resolve names, or inspect calls spelled through aliases, wrappers, or generated
code. It does not prove that the compared types are distinct variant
alternatives or that a branch's behavior is correct. Compiler instantiation of
actual `std::visit` calls supplies the missing exhaustiveness check; review is
still needed for macro-generated or differently spelled calls and behavioral
correctness. Tests and third-party code are outside the scan.
