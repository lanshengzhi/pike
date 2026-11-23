# Module Dependencies

The human-readable map of pike's strict layering (engineering rule 4 in [AGENTS.md](../AGENTS.md)). Every row is one CMake target in [CMakeLists.txt](../CMakeLists.txt); the *Depends on* column mirrors its `target_link_libraries` calls, so a link that is not in this table is not in the build, and vice versa.

## Dependency table

| Module | Depends on | Third-party, kept private |
| --- | --- | --- |
| `pike_support` | Abseil (inlined_vector) | libcurl |
| `pike_config` | `pike_support` | glaze |
| `pike_ai` | `pike_support` | glaze |
| `pike_tools` | `pike_ai`, `pike_config`, `pike_support` | glaze, quickjs |
| `pike_session` | `pike_ai`, `pike_config`, `pike_tools`, Abseil (inlined_vector) | glaze |
| `pike_frontend_runtime` | `pike_session`, `pike_support` | — |
| `pike_frontend_cli` | `pike_frontend_runtime`, `pike_session`, `pike_support` | glaze |
| `pike_frontend_tui` | `pike_frontend_runtime`, `pike_session`, `pike_support` | glaze, md4c, utf8proc |
| `pike` (executable) | `pike_frontend_cli`, `pike_frontend_tui`, `pike_support` | — |

`pike_compile_options` (the shared flags, including `-fno-exceptions -fno-rtti`) is not a module and is omitted. Test targets (`pike_tests`, `pike_fake_mcp_server`, `pike_fake_mcp_http_server`) link the modules they exercise and are not part of the layering.

## What the table cannot express

These layering rules from engineering rule 4 are protocol constraints the build graph does not enforce by itself:

- **`pike_ai` knows nothing** about `ConversationRecord`, branches, compaction, or `UserBash`.
- **`pike_session` (the headless core) knows nothing** about terminal UI libraries or terminal escape codes.
- **Frontends talk to `pike_session` solely through the sanctioned protocol surface** — the link edge `pike_frontend_* → pike_session` exists, and `scripts/check_architecture_rules.py` enforces a strict allowlist of `pike/session/` headers (`CompactionConfig.hpp`, `SessionCoordinator.hpp`, `SessionCommand.hpp`, `ReadModel.hpp`, `SessionDirectory.hpp`, `ConversationRecord.hpp`, `PromptQueue.hpp`, `RunOutcome.hpp`). Session internals (`JournalWriter.hpp`, `ConversationHistory.hpp`, `ContextCompiler.hpp`, `ContextCompaction.hpp`, and all other private headers under `src/session/`) live under `src/session/` and are forbidden in frontends and `src/app/`. Similarly, `pike_tools` exposes only its narrow public surface (`ToolPipeline.hpp`, `McpConfig.hpp`, `McpHost.hpp`) under `include/pike/tools/`, keeping transport/sandbox internals under `src/tools/`. `pike_frontend_runtime` (`FrontendRuntime`) serves as the compiled RAII composition root that wires `pike_ai` and `pike_tools` into `SessionCoordinator::Open`. In addition, `pike_frontend_cli` must not include `pike/tui/`, and `pike_frontend_tui` must not include `pike/cli/`.
- **Third-party headers stay out of public `.hpp` files** (engineering rule 2): `scripts/check_architecture_rules.py` enforces an allowlist on `include/` so private third-party headers remain inside each owning module's `.cpp` translation units — matching the *Third-party, kept private* column above.

And one invariant that spans every row: all I/O runs on the single-threaded epoll `EventLoop` owned by `pike_support` ([ADR-0001](./adr/0001-single-threaded-epoll-reactor-and-nested-pump.md)); no module above it introduces threads, and none may.

## Deriving and checking

The table follows the `add_library` / `target_link_libraries` calls in the root `CMakeLists.txt`. `scripts/check_architecture_rules.py` (run in `scripts/check.sh` and CI, with unit tests in `scripts/test_architecture_rules.py`) mechanically diffs this table against `CMakeLists.txt` and enforces header hygiene, single-threaded determinism, and source-level layering. When adding or moving a link, update this table in the same commit.
