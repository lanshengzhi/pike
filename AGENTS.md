# Pike Operational Playbook

Pike is a single-threaded C++23 coding-agent runtime designed for [Agentic Ergonomics](./docs/agents/agentic-ergonomics.md).

## References

- **Domain:** Before changing domain terms, read [GLOSSARY.md](./GLOSSARY.md), the vocabulary authority. Keep implementation details out of the glossary.
- **Architecture:** Before changing a boundary, read the relevant [ADRs](./docs/adr/). For `pi` parity boundaries, read [ADR-0008](./docs/adr/0008-pi-external-parity-and-runtime-boundaries.md); for model gateway changes, read [ADR-0011](./docs/adr/0011-local-model-gateway-contract.md); for the sequenced migration plan, read [pi-alignment-roadmap.md](./docs/pi-alignment-roadmap.md).
- **Module boundaries:** For the human-readable layer map and the protocol rules the build cannot express, read [module-dependencies.md](./docs/module-dependencies.md).
- **Spec:** For active `pi`-alignment tracking, read GitHub issue #21 (`gh issue view 21`) and child phase issues #22–#28; clean-slate spec #16 and tracer-bullet tickets #1–#15 are historical.
- **Issues:** For tracker operations, read [issue-tracker.md](./docs/agents/issue-tracker.md); for triage, also read [triage-labels.md](./docs/agents/triage-labels.md).
- **Build cache:** When changing dependency or cache configuration, read [Dependencies.cmake](./cmake/Dependencies.cmake) and [CMakeLists.txt](./CMakeLists.txt).

## Verification

- For code or build changes, finish with `./scripts/check.sh` (no args: incremental build, full-repo architecture/variant/format gates, and full doctest suite).
- During iteration, use `./scripts/check.sh "<test-pattern>"` (fast targeted build + filtered doctest run; skips full-repo architecture/variant/format sweeps) or run an already-built test binary directly, for example `./build/dev/pike_tests -tc="*Result*"`. A second positional pattern filters subcases.
- **CI static analysis (`clang-tidy`, `-Werror`, cognitive complexity ≤ 60):** before finishing C++ changes, run `python3 scripts/check_tidy.py --changed` (or pass changed `src/**/*.cpp` files) against a Clang build (`CC=clang CXX=clang++ cmake -S . -B build/clang -G Ninja -DCMAKE_BUILD_TYPE=Debug`). For sanitizer coverage, run `PIKE_BUILD_DIR=build/sanitize ./scripts/check.sh` with `-DPIKE_SANITIZE_ADDRESS=ON -DPIKE_SANITIZE_UNDEFINED=ON`.
- For documentation-only changes, check the affected content and links.
- If a required check cannot run, report what was skipped and why.

## Engineering Rules

1. **No Exceptions / No RTTI:** All targets compile with `-fno-exceptions -fno-rtti`. Return `pike::Result<T>` or `pike::Status` and propagate with `PIKE_TRY` / `PIKE_ASSIGN_OR_RETURN`.
2. **Header Hygiene:** Keep third-party headers confined to `.cpp` translation units; public `.hpp` files may include only C++/POSIX standard headers, `pike/` headers, and explicitly allowlisted public types (enforced by `scripts/check_architecture_rules.py`).
3. **Single-Threaded Determinism:** All I/O runs on the single-threaded `epoll` `EventLoop`. Never introduce worker threads, mutexes, condition variables, or blocking subprocess calls outside `ProcDriver` (enforced by `scripts/check_architecture_rules.py`).
4. **Strict Layering:** Follow the module graph and protocol rules in [module-dependencies.md](./docs/module-dependencies.md) (enforced by `scripts/check_architecture_rules.py` and `cmake/ArchitectureBoundary.cmake`).
5. **Offline Deterministic Testing:** Drive unit and E2E tests via `MockAdapter` (`PIKE_PROVIDER=mock`) and recorded `.sse` fixtures—never require live API keys or external daemon processes in automated tests.
6. **Agentic Ergonomics:** Follow the [standard](./docs/agents/agentic-ergonomics.md). New domain terms update `GLOSSARY.md`; hard-to-reverse decisions get an ADR; PR evidence covers all six dimensions. Never turn an emergent, cross-module property into a local coding-style rule.
