# Pike Operational Playbook

Pike is a single-threaded C++23 coding-agent runtime designed for [Agentic Ergonomics](./docs/adr/0005-agentic-ergonomics.md). Source code, `CMakeLists.txt`, [spec/pi/upstream.json](./spec/pi/upstream.json), and `scripts/check_*.py` are the single source of truth for flags, schemas, and module dependencies.

## References

- **Domain:** Before changing domain terms, read [GLOSSARY.md](./GLOSSARY.md), the vocabulary authority. Keep implementation details out of the glossary.
- **Architecture:** Before changing a boundary, read the relevant [ADRs](./docs/adr/): [ADR-0008](./docs/adr/0008-pi-external-parity-and-runtime-boundaries.md) and [ADR-0013](./docs/adr/0013-pi-schema-snapshot-and-parity-manifest.md) for `pi` parity boundaries, [ADR-0011](./docs/adr/0011-local-model-gateway-contract.md) for the Model Gateway contract, and [ADR-0012](./docs/adr/0012-reactor-native-async-core-and-scoped-nested-pump.md) for reactor-native async boundaries.
- **Issues:** Issues and specs live on GitHub (use `gh`).
- **Build cache:** When changing dependency or cache configuration, read [Dependencies.cmake](./cmake/Dependencies.cmake) and [CMakeLists.txt](./CMakeLists.txt).

## Verification

- **Finish gate (single command):** For code or build changes, finish with `./scripts/check.sh` (no args). It runs fail-fast static checks (`check_variant_visitors.py`, `check_architecture_rules.py`, `check_pi_parity.py`, `check_format.py`, plus rule self-tests when `scripts/` changed), incremental build + full doctest suite, and changed-file `check_headers.py --changed` + `check_tidy.py --changed`.
- **Inner loop (sub-second):** During iteration, use `./scripts/check.sh "<test-pattern>"` (fast targeted build + filtered doctest run; skips full-repo lint sweeps) or run `./build/dev/pike_tests -tc="*Result*"` directly. A second positional pattern filters subcases.
- **One-time Clang / sanitizer setup:** Build presets live in [CMakePresets.json](./CMakePresets.json). `check.sh` automatically runs `clang-tidy --changed` when `build/clang/compile_commands.json` exists (`cmake --preset clang`). For sanitizer coverage, run `cmake --preset sanitize && PIKE_BUILD_DIR=build/sanitize PIKE_SKIP_LINT=1 ./scripts/check.sh`.
- If a required check cannot run (or `check.sh` prints a `NOTE:` about a skipped check), report what was skipped and why.

## Engineering Rules

1. **No Exceptions / No RTTI:** All targets compile with `-fno-exceptions -fno-rtti`. Return `pike::Result<T>` or `pike::Status` and propagate with `PIKE_TRY` / `PIKE_ASSIGN_OR_RETURN`.
2. **Header Hygiene:** Keep third-party headers confined to `.cpp` translation units; public `.hpp` files may include only C++/POSIX standard headers, `pike/` headers, and explicitly allowlisted public types (enforced by `scripts/check_architecture_rules.py`).
3. **Single-Threaded Determinism:** All I/O runs on the single-threaded `epoll` `EventLoop`. Never introduce worker threads, mutexes, condition variables, or blocking subprocess calls outside `ProcDriver` (enforced by `scripts/check_architecture_rules.py`).
4. **Strict Layering:** Respect the acyclic module graph in `CMakeLists.txt` and protocol boundaries (`pike_session` has no terminal UI/escapes; frontends talk to `pike_session` only via `SessionCommand` and `ReadModel`; enforced by `scripts/check_architecture_rules.py` and `cmake/ArchitectureBoundary.cmake`).
5. **Offline Deterministic Testing:** Drive unit and E2E tests via `MockAdapter` (`PIKE_PROVIDER=mock`) and recorded `.sse` fixtures—never require live API keys or external daemon processes in automated tests.
6. **Agentic Ergonomics:** Follow [ADR-0005](./docs/adr/0005-agentic-ergonomics.md). New domain terms update `GLOSSARY.md`; hard-to-reverse decisions get an ADR. Never turn an emergent, cross-module property into a local coding-style rule.
