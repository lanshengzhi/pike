# Pike Operational Playbook

Pike is a Linux-native C++23 coding-agent runtime designed for [Agentic Ergonomics](./docs/adr/0005-agentic-ergonomics.md). Source code, `CMakeLists.txt`, and `scripts/check_*.py` are the single source of truth for CLI flags, `snake_case` wire schemas, tool specs, and module dependencies.

## References

- **Domain:** Before changing domain terms, read [GLOSSARY.md](./GLOSSARY.md), the vocabulary authority. Keep implementation details out of the glossary.
- **Architecture:** Before changing a boundary, read the relevant [ADRs](./docs/adr/): [ADR-0001](./docs/adr/0001-single-threaded-epoll-coroutines-and-offload-pool.md) for the single-threaded `epoll` reactor, `Task<T>` coroutines, `OffloadPool`, Linux sandboxing, `WorkspaceEngine`, SQLite store, and ACP/daemon architecture; [ADR-0002](./docs/adr/0002-three-stage-message-model-and-single-read-model.md) for the `ConversationRecord` / `ContextCompiler` / `InferenceRequest` and `SessionCommand` / `ReadModel` boundaries; [ADR-0003](./docs/adr/0003-aborted-first-class-terminal-outcome.md) for `Aborted` vs `Error` outcomes; and [ADR-0004](./docs/adr/0004-line-buffered-differential-terminal-renderer.md) for the differential TUI renderer.
- **Issues:** Issues and specs live on GitHub (use `gh`).
- **Build cache:** When changing dependency or cache configuration, read [Dependencies.cmake](./cmake/Dependencies.cmake) and [CMakeLists.txt](./CMakeLists.txt).

## Verification

- **Finish gate (single command):** For code or build changes, finish with `./scripts/check.sh` (no args). It runs fail-fast static checks (`check_variant_visitors.py`, `check_architecture_rules.py`, `check_format.py`, plus rule self-tests when `scripts/` changed), incremental build + full doctest suite, and changed-file `check_headers.py --changed` + `check_tidy.py --changed`.
- **Inner loop (sub-second):** During iteration, use `./scripts/check.sh "<test-pattern>"` (fast targeted build + filtered doctest run; skips full-repo lint sweeps) or run `./build/dev/pike_tests -tc="*Result*"` directly. A second positional pattern filters subcases.
- **One-time Clang / sanitizer setup:** Build presets live in [CMakePresets.json](./CMakePresets.json). `check.sh` automatically runs `clang-tidy --changed` when `build/clang/compile_commands.json` exists (`cmake --preset clang`). For sanitizer coverage, run `cmake --preset sanitize && PIKE_BUILD_DIR=build/sanitize PIKE_SKIP_LINT=1 ./scripts/check.sh`.
- If a required check cannot run (or `check.sh` prints a `NOTE:` about a skipped check), report what was skipped and why.

## Engineering Rules

1. **No Exceptions / No RTTI:** All targets compile with `-fno-exceptions -fno-rtti`. Return `pike::Result<T>` or `pike::Status` and propagate with `PIKE_TRY` / `PIKE_ASSIGN_OR_RETURN`.
2. **Header Hygiene:** Keep third-party headers (`<curl/curl.h>`, `<sqlite3.h>`, `<glaze/glaze.hpp>`, `<md4c.h>`, `<utf8proc.h>`) confined to `.cpp` translation units; public `.hpp` files may include only C++/POSIX standard headers, `pike/` headers, and explicitly allowlisted public types (enforced by `scripts/check_architecture_rules.py`).
3. **Single-Threaded Determinism & Controlled Offload:** All I/O and session/protocol state machines run on the single-threaded `epoll` `EventLoop` via non-blocking handles and `pike::Task<T>` coroutines (`EventLoop::RunUntil` is banned in core layers). Standard threading primitives (`<thread>`, `<mutex>`, `<condition_variable>`) are confined strictly to `src/support/OffloadPool.cpp` for pure-value background offload, and subprocess spawning is confined to `ProcDriver` (enforced by `scripts/check_architecture_rules.py`).
4. **Strict Layering:** Respect the acyclic module graph in `CMakeLists.txt` and protocol boundaries (`pike_session` has no terminal UI/escapes; frontends talk to `pike_session` only via `WorkspaceEngine`, `SessionChannel`, `SessionCommand`, and `ReadModel`; enforced by `scripts/check_architecture_rules.py` and `cmake/ArchitectureBoundary.cmake`).
5. **Offline Deterministic Testing:** Drive unit and E2E tests via `MockAdapter` (`PIKE_PROVIDER=mock`), `OffloadPool::CreateInline`, and recorded `.sse` fixtures—never require live API keys or external daemon processes in automated tests.
6. **Single Source of Truth & `snake_case` Contracts:** Follow [ADR-0005](./docs/adr/0005-agentic-ergonomics.md). All Pike-owned JSON/CLI/wire contracts use `snake_case` and derive from a single declarative definition without mirror structs or legacy aliases. New domain terms update `GLOSSARY.md`; hard-to-reverse decisions get an ADR.
