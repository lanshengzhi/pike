# Pike Operational Playbook

Pike is a Linux-native C++23 coding-agent runtime. Source code, `CMakeLists.txt`, and `scripts/check_*.py` are the SSOT for CLI flags, wire schemas, tool specs, and module dependencies.

## Context Pointers

- **Naming concepts, types, or flags:** Read [GLOSSARY.md](./GLOSSARY.md) first.
- **Reactor, coroutines, `OffloadPool`, or `ProcDriver`:** Read [ADR-0001](./docs/adr/0001-single-threaded-epoll-coroutines-and-offload-pool.md).
- **Session history, `ContextCompiler`, `SessionCommand`, or `ReadModel`:** Read [ADR-0002](./docs/adr/0002-three-stage-message-model-and-single-read-model.md).
- **Interrupts, `Aborted` outcomes, or `stop_reason`:** Read [ADR-0003](./docs/adr/0003-aborted-first-class-terminal-outcome.md).
- **TUI rendering, screen modes, or overlays:** Read [ADR-0004](./docs/adr/0004-line-buffered-differential-terminal-renderer.md).
- **Designing contracts, diagnostics, or reviewing PRs:** Apply [ADR-0005](./docs/adr/0005-agentic-ergonomics.md) and [review-checklist.md](./docs/agents/review-checklist.md).
- **Provider streaming, JSONL session store, or native runtime boundaries:** Read [ADR-0007](./docs/adr/0007-native-runtime-boundaries-and-multi-session-hosting.md).
- **Headless `--mode json` / `--mode rpc` wire contracts:** Read [RpcMode.hpp](./include/pike/cli/RpcMode.hpp) and [JsonEventStream.hpp](./src/cli/JsonEventStream.hpp) (and read the authoritative external schema before changing wire fields, enums, or event sequences).
- **Model catalog discovery, metadata provenance, or `Provider Credential Store`:** Read [ADR-0008](./docs/adr/0008-discovered-model-catalog-and-provider-credentials.md).
- **`read` tool, `Read Projection`, `Read Budget`, `Read Cursor`, or `File Identity`:** Read [ADR-0009](./docs/adr/0009-literal-multi-budget-read-projection-kernel-and-zero-codec-image-gate.md).
- **`bash` tool, `Command Execution`, `Background Job`, `Output Spill`, or `Execution Stop`:** Read [ADR-0010](./docs/adr/0010-stateless-auto-backgrounding-bash-kernel-and-rolling-spill.md).
- **Testing seams, `Terminal Port`, or `tests/` rules:** Read [ADR-0011](./docs/adr/0011-public-seam-testing-and-zero-private-test-includes.md).
- **Dependencies or FetchContent cache:** Read [cmake/Dependencies.cmake](./cmake/Dependencies.cmake) (immutable tag-keyed cross-worktree cache).
- **Issues or specs:** Query GitHub with `gh`.

## Verification Loop

1. **Inner loop:** Iterate on new/modified tests first with `./scripts/check.sh "<test-pattern>" ["<subcase-pattern>"]` (targeted build + filtered doctest) or `./build/dev/pike_tests -tc="*Result*"` before running the full finish gate.
2. **Clang-tidy & sanitizers ([CMakePresets.json](./CMakePresets.json)):** Default `dev` builds with Clang so `check.sh` runs cached `clang-tidy --changed` directly on `build/dev` (set `PIKE_PROGRESS=1` for phase markers); use `cmake --preset gcc` for GCC or `cmake --preset sanitize && PIKE_BUILD_DIR=build/sanitize PIKE_SKIP_LINT=1 ./scripts/check.sh` for ASan/UBSan.
3. **Finish gate:** For any code, build, or doc change, finish with `./scripts/check.sh` (no args) until it exits 0 with `PASS:` (local runs auto-format changed C++ files). Report any required check that could not run or any `NOTE:` line printed by `check.sh`.

## Engineering Rules

1. **No Exceptions / No RTTI / Modern RAII:** Targets compile with `-fno-exceptions -fno-rtti`. Return `pike::Result<T>` / `pike::Status` (`PIKE_TRY` / `PIKE_ASSIGN_OR_RETURN` / `pike::Fail`), use `std::from_chars`, `std::error_code` `std::filesystem` overloads, and C++23 `std::visit` (`pike::Overloaded{...}` or `if constexpr` with `static_assert(false, ...)`). Manage POSIX handles, whole-file reads, lockfiles, and async owner lifetimes with `pike::UniqueFd`, `pike::ReadFileToString`, `pike::AdvisoryFileLock`, `pike::LifetimeOwner`/`pike::WeakHandle`, and `PIKE_LIFETIMEBOUND`.
2. **Header Hygiene:** Keep third-party headers in `.cpp` files; public headers under `include/` may include only C++/POSIX standard headers, `pike/` headers, and the allowlist in `scripts/check_architecture_rules.py` (mechanically enforced).
3. **Single-Threaded Determinism & Controlled Offload:** Run all I/O and state machines on the single-threaded `epoll` `EventLoop`, composing async work with `co_await pike::Task<T>` and captureless coroutine lambdas (confine `EventLoop::RunUntil` to outer CLI/test entry points). Confine `<thread>`, `<mutex>`, and `<condition_variable>` to `src/support/OffloadPool.cpp` for pure-value offload, and child process spawning to `ProcDriver` (plus `TuiApp` external editor); mechanically enforced by `scripts/check_architecture_rules.py`.
4. **Strict Layering:** Follow the acyclic target DAG in `CMakeLists.txt`. Keep `Headless Core` (`pike_session` and below) free of terminal escapes and UI state; frontends talk to sessions exclusively through `FrontendRuntime`, `SessionChannel`, `SessionCommand`, and `ReadModel`.
5. **Public-Seam Offline Testing (ADR-0011):** Tests verify observable behavior strictly through public `include/pike/` interfaces (zero `src/*` include directories on `pike_tests`, mechanically enforced). Prefer real OS resources (`TempDir`, real shells, `EventLoop`, `LoopbackHttpServer`), confining doubles to external boundaries (`MockAdapter`, fake MCP servers, `OffloadPool::CreateInline`, `TerminalPort`)—tests run offline without live API keys or external daemons.
6. **SSOT & `snake_case` Contracts:** Derive every Pike-owned JSON/CLI/wire contract from one `snake_case` `Wire Struct` without mirror structs or legacy aliases. Record new domain terms in `GLOSSARY.md` and hard-to-reverse decisions as accepted ADRs in `docs/adr/`.

## Agent skills

### Issue tracker

GitHub Issues in `lanshengzhi/pike` via `gh` CLI (with native sub-issues and `blocked_by` dependencies). See [docs/agents/issue-tracker.md](./docs/agents/issue-tracker.md).

### Triage labels

Five canonical triage roles (`needs-triage`, `needs-info`, `ready-for-agent`, `ready-for-human`, `wontfix`). See [docs/agents/triage-labels.md](./docs/agents/triage-labels.md).

### Domain docs

Single-context layout (`GLOSSARY.md` + `docs/adr/` at the repo root). See [docs/agents/domain.md](./docs/agents/domain.md).
