# Pike Operational Playbook

Pike is a Linux-native C++23 coding-agent runtime. Source code, `CMakeLists.txt`, and `scripts/check_*.py` are the SSOT for CLI flags, wire schemas, tool specs, and module dependencies.

## Context Pointers

- **Naming concepts, types, or flags:** Read [GLOSSARY.md](./GLOSSARY.md) first.
- **Reviewing diffs/PRs, coding standards, or contract ergonomics:** Apply [review-checklist.md](./docs/agents/review-checklist.md) and [ADR-0005](./docs/adr/0005-agentic-ergonomics.md).
- **Reactor, coroutines, `OffloadPool`, `ProcDriver`, or shared async/pipe primitives (`AsyncOpAwaiter`, `ScopedLoopTimer`, `ActiveTaskSlot`, `PipeFramer`):** Read [ADR-0001](./docs/adr/0001-single-threaded-epoll-coroutines-and-offload-pool.md).
- **Session history, `ContextCompiler`, `SessionCommand`, or `ReadModel`:** Read [ADR-0002](./docs/adr/0002-three-stage-message-model-and-single-read-model.md).
- **Interrupts, `Aborted` outcomes, or `stop_reason`:** Read [ADR-0003](./docs/adr/0003-aborted-first-class-terminal-outcome.md).
- **TUI rendering, screen modes, or overlays:** Read [ADR-0004](./docs/adr/0004-line-buffered-differential-terminal-renderer.md).
- **Provider streaming, JSONL session store, or native runtime boundaries:** Read [ADR-0007](./docs/adr/0007-native-runtime-boundaries-and-multi-session-hosting.md).
- **Headless `--mode json` / `--mode rpc` wire contracts:** Read [RpcMode.hpp](./include/pike/cli/RpcMode.hpp) and [JsonEventStream.hpp](./src/cli/JsonEventStream.hpp).
- **Model catalog discovery, metadata provenance, or `Provider Credential Store`:** Read [ADR-0008](./docs/adr/0008-discovered-model-catalog-and-provider-credentials.md).
- **`read` tool, `Read Projection`, `Read Budget`, `Read Cursor`, or `File Identity`:** Read [ADR-0009](./docs/adr/0009-literal-multi-budget-read-projection-kernel-and-zero-codec-image-gate.md).
- **`bash` tool, `Command Execution`, `Background Job`, `Output Spill`, or `Execution Stop`:** Read [ADR-0010](./docs/adr/0010-stateless-auto-backgrounding-bash-kernel-and-rolling-spill.md).
- **Testing seams, `Terminal Port`, or `tests/` rules:** Read [ADR-0011](./docs/adr/0011-public-seam-testing-and-zero-private-test-includes.md).
- **`codemode` tool, `Script Execution`, or `Script Stop`:** Read [ADR-0012](./docs/adr/0012-process-isolated-quickjs-codemode-sandbox.md).
- **`Wire Struct` JSON codec, schema derivation, or boundary serialization:** Read [ADR-0013](./docs/adr/0013-compile-time-wire-struct-codec.md).
- **Dependencies or FetchContent cache:** Read [cmake/Dependencies.cmake](./cmake/Dependencies.cmake) (immutable tag-keyed cross-worktree cache).

## Verification Loop

1. **Inner loop:** Iterate on new/modified tests first with `./scripts/check.sh "<test-pattern>" ["<subcase-pattern>"]` (targeted build + filtered doctest) or `./build/dev/pike_tests -tc="*Result*"`.
2. **ASan/UBSan & presets ([CMakePresets.json](./CMakePresets.json)):** When a change touches `LifetimeOwner`/`WeakHandle`, callbacks/observers, or async ownership, run `./scripts/check.sh --sanitize "<test-pattern>"` (or `--sanitize` with no filter for the full suite) before the finish gate (`PIKE_PROGRESS=1` streams phase progress on cold builds). Use `cmake --preset gcc` for GCC verification. Debug builds default to unity batches, shared PCH, and `-g1` line tables (pass `-DPIKE_FULL_DEBUG_INFO=ON` for full variable DWARF or `-DPIKE_UNITY_BUILD=OFF` for per-file TUs).
3. **Finish gate:** For any code, build, or doc change, finish with `./scripts/check.sh` (no args) until it exits 0 with `PASS:` (local runs auto-format changed C++ files in place—pass `PIKE_SKIP_FORMAT_CHECK=1` during intermediate sweeps or re-read before further edits—and run cached `clang-tidy --changed` on `build/dev`). Report any required check that could not run or any `NOTE:` line printed by `check.sh`.

## Engineering Rules

Mechanical bans (header hygiene, threading primitives, `RunUntil` boundaries, throwing stdlib, raw heap/FD handles, private test includes, layer DAG) are enforced by `scripts/check_architecture_rules.py` and `CMakeLists.txt`. Keep these upfront invariants while implementing:

1. **No Exceptions / No RTTI / Modern RAII:** Return `pike::Result<T>` / `pike::Status` (`PIKE_TRY` / `PIKE_ASSIGN_OR_RETURN` / `pike::Fail`), use `std::from_chars`, `std::error_code` `std::filesystem` overloads, `pike::json` (`pike/support/Json.hpp`, backed privately by `yyjson`), and C++23 `std::visit` (`pike::Overloaded{...}` or `if constexpr` with `static_assert(false, ...)`). Manage handles, lockfiles, and async owner lifetimes with `pike::UniqueFd`, `pike::ReadFileToString`, `pike::AdvisoryFileLock`, and `pike::LifetimeOwner`/`pike::WeakHandle`.
2. **Single-Threaded Determinism:** Run all I/O and state machines on the single-threaded `epoll` `EventLoop`, composing async work with `co_await pike::Task<T>` and captureless coroutine lambdas; offload pure CPU work via `OffloadPool` and spawn subprocesses via `ProcDriver`.
3. **Strict Layering:** Frontends talk to sessions exclusively through `SessionChannel`, `SessionCommand`, and `ReadModel`, keeping `Headless Core` (`pike_session` and below) free of UI state and terminal escapes.
4. **Public-Seam Offline Testing (ADR-0011):** Test observable behavior strictly through public `include/pike/` interfaces using real OS resources (`TempDir`, real shells, `EventLoop`, `LoopbackHttpServer`), confining doubles to external boundaries (`ModelRuntime::CreateMock`, fake MCP servers, `OffloadPool::CreateInline`, `TerminalPort`) with zero live API keys or external daemons.
5. **SSOT & `snake_case` Contracts:** Derive every Pike-owned JSON/CLI/wire contract from one `snake_case` `Wire Struct` without mirror structs or legacy aliases; record new domain terms in `GLOSSARY.md` and hard-to-reverse decisions as accepted ADRs in `docs/adr/`.

## Agent skills

### Issue tracker

GitHub Issues in `lanshengzhi/pike` via `gh` CLI (with native sub-issues and `blocked_by` dependencies). See [docs/agents/issue-tracker.md](./docs/agents/issue-tracker.md).

### Triage labels

Five canonical triage roles (`needs-triage`, `needs-info`, `ready-for-agent`, `ready-for-human`, `wontfix`). See [docs/agents/triage-labels.md](./docs/agents/triage-labels.md).

### Domain docs

Single-context layout (`GLOSSARY.md` + `docs/adr/` at the repo root). See [docs/agents/domain.md](./docs/agents/domain.md).
