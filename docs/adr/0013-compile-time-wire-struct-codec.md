# Compile-Time Wire Struct Codec Over yyjson

Status: accepted

## Context

`GLOSSARY.md` defines **Wire Struct** as the single declarative source of an external boundary contract (tool arguments, configuration files, machine protocol frames, and session records) from which parsing, serialization, and schema validation derive without code generation. In practice, only built-in tool argument decoding used a local C++23 `constexpr` descriptor tuple—and even there retained parallel `*Wire` and `*Args` mirror structs—while configuration (`Settings`), JSONL session records, provider stream decoders, model catalog entries, MCP frames, Codemode IPC, and RPC commands each hand-wrote repetitive JSON key tables, readers, writers, and intermediate `std::map` DOM builders totaling over 10,000 lines.

## Decision

1. **Single header-only compile-time codec in `pike_support` (`JsonCodec`):** Generalize the C++23 `constexpr` member-pointer field descriptor engine into a shared, zero-exception, zero-RTTI codec layered directly over `pike::json::View` and `pike::json::Writer` (`yyjson` arena backend).
2. **One `Wire Struct` per boundary contract:** Domain and boundary structs declare their `snake_case` wire schema once via a `constexpr` field tuple (supporting optional/nullable fields, defaults, constraints, and nested structs/maps/vectors) that drives:
   - `FromJson(View, T&, DecodePolicy)` with strict rejection of unknown keys or diagnostic-warning mode (e.g., `config.json`),
   - `ToJson(Writer&, const T&)` directly into `yyjson`'s mutable arena without constructing intermediate `pike::json::Object` trees, and
   - `BuildJsonSchema<T>()` for built-in tool declarations.
3. **Zero mirror DTOs and zero new third-party dependencies:** Eliminate parallel `*Wire`/`*Args` or intermediate serialization mirror structs across `config`, `ai`, `tools`, `session`, `cli`, and `tui` tool renderers without adding external reflection libraries or build-time code generators.

## Considered Options

- **Keep hand-written readers/writers per module:** Rejected because every boundary field is duplicated 3–4 times (key allowlist, parser, serializer, schema), causing multi-thousand-line boilerplate and drift risk (ADR-0005).
- **Adopt an external C++23 compile-time reflection library (e.g., `glaze`):** Rejected to preserve Pike's minimal dependency surface (zero new third-party runtime dependencies), avoid heavy template compile-time blowup under `-Werror` / `clang-tidy`, and keep strict control over `yyjson` arena allocation and Pike's `Result<T>` / `ResourceDiagnostic` error semantics.
- **External IDL / code generation (JSON Schema or Python codegen):** Rejected because generated sources violate `GLOSSARY.md`'s no-codegen **Wire Struct** invariant and add build-pipeline indirection.

## Consequences

- Adding or changing a boundary field becomes a single-line change in one `Wire Struct` descriptor (ADR-0005 Low Edit Friction).
- Boundary serialization shifts from intermediate `std::map` DOM construction to direct `yyjson` arena writing, reducing heap allocations on hot paths while keeping all external wire formats byte-compatible.
- Compile-time fold expressions enforce field-type and constraint consistency under `-fno-exceptions -fno-rtti` with zero virtual dispatch.
