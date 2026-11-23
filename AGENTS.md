# Pike Operational Playbook

Pike is a single-threaded C++23 coding-agent runtime designed for [Agentic Ergonomics](./docs/agents/agentic-ergonomics.md).

## References

- **Domain:** Before changing domain terms, read [GLOSSARY.md](./GLOSSARY.md), the vocabulary authority. Keep implementation details out of the glossary.
- **Architecture:** Before changing a boundary, read the relevant [ADRs](./docs/adr/). For `pi` parity boundaries, read [ADR-0008](./docs/adr/0008-pi-external-parity-and-runtime-boundaries.md) and [ADR-0013](./docs/adr/0013-pi-schema-snapshot-and-parity-manifest.md); for model gateway changes, read [ADR-0011](./docs/adr/0011-local-model-gateway-contract.md); for the sequenced migration plan, read [pi-alignment-roadmap.md](./docs/pi-alignment-roadmap.md).
- **Module boundaries:** For the human-readable layer map and the protocol rules the build cannot express, read [module-dependencies.md](./docs/module-dependencies.md).
- **Spec:** For active `pi`-alignment tracking, read GitHub issue #21 (`gh issue view 21`) and child phase issues #22–#28; clean-slate spec #16 and tracer-bullet tickets #1–#15 are historical.
- **Issues:** For tracker operations, read [issue-tracker.md](./docs/agents/issue-tracker.md); for triage, also read [triage-labels.md](./docs/agents/triage-labels.md).
- **Build cache:** When changing dependency or cache configuration, read [Dependencies.cmake](./cmake/Dependencies.cmake) and [CMakeLists.txt](./CMakeLists.txt).

## Verification

- **Finish gate (single command):** For code or build changes, finish with `./scripts/check.sh` (no args). It runs fail-fast static checks (`check_variant_visitors.py`, `check_architecture_rules.py`, `check_pi_parity.py`, `check_format.py`, plus rule self-tests `test_variant_visitors.py`, `test_architecture_rules.py`, `test_pi_parity.py`, `test_check_sh.py` when `scripts/` changed), incremental build + full doctest suite, and changed-file `check_headers.py --changed` + `check_tidy.py --changed`.
- **Inner loop (sub-second):** During iteration, use `./scripts/check.sh "<test-pattern>"` (fast targeted build + filtered doctest run; skips full-repo lint sweeps) or run `./build/dev/pike_tests -tc="*Result*"` directly. A second positional pattern filters subcases.
- **One-time Clang / sanitizer setup:** `check.sh` automatically runs `clang-tidy --changed` when `build/clang/compile_commands.json` exists (configure once with `CC=clang CXX=clang++ cmake -S . -B build/clang -G Ninja -DCMAKE_BUILD_TYPE=Debug`). For sanitizer coverage, run `PIKE_BUILD_DIR=build/sanitize PIKE_SKIP_LINT=1 ./scripts/check.sh` after configuring `-DPIKE_SANITIZE_ADDRESS=ON -DPIKE_SANITIZE_UNDEFINED=ON`.
- For documentation-only changes, check the affected content and links.
- If a required check cannot run (or `check.sh` prints a `NOTE:` about a skipped check), report what was skipped and why.

## Engineering Rules

1. **No Exceptions / No RTTI:** All targets compile with `-fno-exceptions -fno-rtti`. Return `pike::Result<T>` or `pike::Status` and propagate with `PIKE_TRY` / `PIKE_ASSIGN_OR_RETURN`.
2. **Header Hygiene:** Keep third-party headers confined to `.cpp` translation units; public `.hpp` files may include only C++/POSIX standard headers, `pike/` headers, and explicitly allowlisted public types (enforced by `scripts/check_architecture_rules.py`).
3. **Single-Threaded Determinism:** All I/O runs on the single-threaded `epoll` `EventLoop`. Never introduce worker threads, mutexes, condition variables, or blocking subprocess calls outside `ProcDriver` (enforced by `scripts/check_architecture_rules.py`).
4. **Strict Layering:** Follow the module graph and protocol rules in [module-dependencies.md](./docs/module-dependencies.md) (enforced by `scripts/check_architecture_rules.py` and `cmake/ArchitectureBoundary.cmake`).
5. **Offline Deterministic Testing:** Drive unit and E2E tests via `MockAdapter` (`PIKE_PROVIDER=mock`) and recorded `.sse` fixtures—never require live API keys or external daemon processes in automated tests.
6. **Agentic Ergonomics:** Follow the [standard](./docs/agents/agentic-ergonomics.md). New domain terms update `GLOSSARY.md`; hard-to-reverse decisions get an ADR; PR evidence covers all six dimensions. Never turn an emergent, cross-module property into a local coding-style rule.
