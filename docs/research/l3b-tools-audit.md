# L3b Research: `tools` Layer Architectural Audit

> **Ticket:** [#221](https://github.com/lanshengzhi/pike/issues/221) (Map [#217](https://github.com/lanshengzhi/pike/issues/217))  
> **Scope:** `include/pike/tools/`, `include/pike/tools/internal/`, `src/tools/` (plus direct boundary consumers in `src/app/main.cpp`, `src/tui/ToolRenderers.cpp`, `src/session/SessionCoordinator.cpp`, and `src/support/ProcDriver.cpp`)  
> **Reference ADRs:** `ADR-0002`, `ADR-0004`, `ADR-0005`, `ADR-0011`, `ADR-0013`  
> **Exact Footprint:** **57 files / 38,715 lines** total (`include/pike/tools/`: 10 headers, 1,908 lines; `src/tools/`: 46 C++ files, 35,991 lines + `codemode_prelude.js`, 816 lines = 36,807 lines). The 46 C++ files under `src/tools/` (35,991 lines) correspond to the ticket's "~36.0k LOC across 46 source files".

---

## Executive Summary & Severity Matrix

Pike's `pike_tools` static library is well-disciplined against its documented ADRs in several key areas: **zero** ADR-0011 Background Job / `bash_stop` remnants remain anywhere in `tools`, `codemode` nested recursion is structurally blocked via `ToolExposure::kModelOnly`, and all three execution routes (`direct`, `tool_call`, `script`) converge on a single `ToolPipeline::Impl::ExecuteCall` gate.

However, the audit found **two `P0` security/isolation defects**, **six `P1` architectural/security/correctness defects**, **seven `P2` hygiene/modularity findings**, and **three explicit `Trade-off`s**:

| ID | Severity | Area | Finding Summary |
|---|---|---|---|
| **S-1** | **P0** | Codemode / Env | `CodemodeExecutor.cpp:2080` spawns the worker with empty `env_set`/`env_unset`; `ProcDriver.cpp:689` leaves `::environ` intact, leaking all parent API keys/tokens into the QuickJS worker address space. |
| **S-2** | **P0** | Hooks / Policy | `HookRunner.cpp:421-445` uses a denylist (`*_API_KEY`, `ANTHROPIC_AUTH_TOKEN`, preset keys) rather than an allowlist, leaving non-matching secrets inherited; and `HookRunner.cpp:512-515` lets `def.env` overwrite `PIKE_HOOK_DEPTH` (even in project hooks) to defeat recursion prevention. |
| **S-3** | **P1** | Codemode / Sandbox | `CodemodeWorker.cpp:365-391` ignores return values of `prctl(PR_SET_NO_NEW_PRIVS)`, `setrlimit(*)`, and `prctl(PR_SET_SECCOMP)` instead of failing closed if hardening fails. |
| **S-4** | **P1** | Execution Policy | `ExecutionPolicy.cpp:707` resolves relative `extra_read_roots` with `ResolvePathToCwd(raw)` (process cwd) instead of `workspace_root` (diverges inside a multi-session `Resident Daemon`), unlike `CanonicalizeAllowedRoots` at `:272`. |
| **S-5** | **P1** | Subdomain Graph | Cyclic private-header coupling across all five logical subdomains (25 cross-subdomain `#include` edges, including mutual cycles `core <-> builtin`, `core <-> governance`, `core <-> codemode`, and `core -> mcp`) prevents splitting `pike_tools` into isolated CMake targets without first extracting shared seam headers. |
| **S-6** | **P1** | Monoliths | Six `src/tools/` files exceed the 2,000-line ceiling (`ReadText.cpp` 2,525, `McpHost.cpp` 2,494, `BuiltinSearchTools.cpp` 2,350, `BuiltinFileTools.cpp` 2,300, `CodemodeExecutor.cpp` 2,179, `BashSpill.cpp` 2,016), with `BuiltinFileTools.cpp` pinned at 100% of budget (2,300/2,300) and `McpHost.cpp` 6 lines shy (2,494/2,500). |
| **S-7** | **P1** | Dead Code | `McpHost::StartFromEnv` (`include/pike/tools/McpHost.hpp:253`, `src/tools/McpHost.cpp:2239`) and `StartOptions::config_options` (`McpHost.hpp:177`) have zero callers across `include/`, `src/`, and `tests/`. |
| **S-8** | **P1** | Boundary Leakage | `src/tools/ToolPipelineImpl.hpp` exposes `BashExecutor`, `CodemodeExecutor`, `ExecutionPolicyInternal`, `HookRunner`, `ToolSelection`, and `ToolWireSchemas` to every consumer (`ToolPipeline.cpp`, `ToolInvocation.cpp`, `ToolPipelineCodemode.cpp`, `HookToolGate.cpp`, `HookPostToolUse.cpp`), creating an implicit God-struct coupling governance directly into `ToolPipeline::Impl`. |
| **H-1** | **P2** | Env Reads | 8 `ENV_READ_BUDGETS` `getenv` sites remain in `src/tools/` (see Axis 3); most are resolvable via `pike_config`/caller injection, though `McpConfig.cpp:61` (`${VAR}` config expansion) is legitimately dynamic. |
| **H-2** | **P2** | Hardcoding | Hardcoded `/tmp/pike-mcp-artifacts` (`McpOutput.cpp:36`), `/tmp` (`BashExecutor.cpp:801`, `BashSpill.cpp:1938`, `HookRunner.cpp:495`), `/bin/bash`/`/bin/sh` (`BashExecutor.cpp:197,216`), `/proc/self/exe` (`CodemodeExecutor.cpp:2088`), and scattered budget/watermark constants across 6 headers/sources. |
| **H-3** | **P2** | Duplication | Duplicated `StripTrailingSlash`/`StripTrailingSlashes`, `PATH` executable lookup (`BashExecutor.cpp:198-216` vs `BuiltinSearchTools.cpp:126-143`), and `ExposureWireName()`/`ToolExposureToString()` (`ToolPipelineCodemode.cpp:106` vs `McpConfig.cpp:755`). |
| **H-4** | **P2** | Minor Bug | `ExecutionPolicy.cpp:333` (`BuildApprovalRequestForMultiPath`) hardcodes `.nested_in_codemode = true` (currently safe only because `read_many`/`edit_many` are `script_only_parent`-gated, but fragile if exposed directly). |
| **H-5** | **P2** | Dead Include | `src/session/SessionCoordinator.cpp:19` includes `pike/tools/BashDetailsWire.hpp` with zero references in the file. |
| **H-6** | **P2** | Codemode Diagnostics | `SeccompDisabledByEnv()` (`CodemodeWorker.cpp:294`) is controlled by a raw env var with no warning emitted to stderr/details when disabled outside tests. |
| **H-7** | **P2** | Flat Target Risk | Compiling 36k LOC into one flat `pike_tools` CMake target (`CMakeLists.txt:217-227`) gives `builtin`, `governance`, and `mcp` compile-time visibility to `<quickjs.h>` and `src/tools/` private headers, plus forces full `pike_tools` rebuild/relink on any subdomain edit. |
| **T-1** | **Trade-off** | Wire Headers | `tui/ToolRenderers.cpp:11-12` includes `BashDetailsWire.hpp` and `CodemodeDetailsWire.hpp` directly to decode body-free `details_json`/`progress_json` SSOT wire structs and reuse formatting helpers (`SignalName`, `FormatDurationSeconds`, `IsKnownCodemodeScriptStop`). |
| **T-2** | **Trade-off** | Tool Surface | `tool_call` remains registered as `kModelOnly` with `default_active = false` (`ToolWireSchemas.cpp:849-864`), intentionally retained per `ADR-0005` for explicit selection pending gateway interop tests. |
| **T-3** | **Trade-off** | Codemode Self-Exec | `src/app/main.cpp:124-126` dispatches `--internal-codemode-worker` before CLI parsing/env mutation (`AI_AGENT`, `PIKE_OFFLINE`, proxy), avoiding a second shipped binary at the cost of a thin `app -> CodemodeWorker.hpp` hook. |

---

## 1. Design Intent & Internal Subdomain Dependency Map

### Subdomain Partition (All 57 Files)

| Subdomain | Files | Lines | External `pike/*` Layers Included | Purpose |
|---|---:|---:|---|---|
| **core** (pipeline & registry) | 12 | 7,753 | `ai`, `config`, `support` | `ToolPipeline` facade, unified call/batch sequence, `ToolSelection`, `ToolSearchRanker`, `ToolWireSchemas`, codemode host bridge |
| **builtin** (workspace tools) | 11 | 11,864 | `support` | `read` kernel/renderer, `write`/`edit`/`edit_many`/`read_many`, SIMD `grep`/`find`/`ls`, `bash` executor & rolling `OutputShaper` spill |
| **governance** (policy & hooks) | 12 | 3,673 | `ai`, `config`, `support` | `ExecutionPolicy`, `HookRunner`, `HookAsyncPool`, `HookOutputSpill`, `pre_tool_use`/`post_tool_use` pipeline gates |
| **mcp** (remote tools & OAuth) | 14 | 10,149 | `ai`, `config`, `support` | `McpHost`, `McpConfig`, `McpOAuth`, `McpPeer`/`McpProtocol`, stdio & HTTP/SSE transports, `McpRequestClock`, `McpOutput` |
| **codemode** (QuickJS sandbox) | 8 | 5,276 | `support` | `CodemodeExecutor`, `CodemodeWorker`, `CodemodeProtocol`, embedded `codemode_prelude.js`, `CodemodeDetailsWire` |
| **Total** | **57** | **38,715** | `ai`, `config`, `support` | Note: `qjs` is linked `PRIVATE` to `pike_tools` (`CMakeLists.txt:225`) |

#### Exact File Inventory by Subdomain

- **core (12 files, 7,753 lines):** `include/pike/tools/ToolPipeline.hpp` (465), `src/tools/ToolPipelineCodemode.cpp` (1,949), `src/tools/ToolWireSchemas.cpp` (1,634), `src/tools/ToolInvocation.cpp` (1,391), `src/tools/ToolPipeline.cpp` (715), `src/tools/ToolSearchRanker.cpp` (464), `src/tools/ToolSelection.cpp` (398), `src/tools/ToolWireSchemas.hpp` (285), `src/tools/ToolPipelineImpl.hpp` (251), `src/tools/ToolSelection.hpp` (80), `src/tools/ToolInvocation.hpp` (71), `src/tools/ToolSearchRanker.hpp` (50).
- **builtin (11 files, 11,864 lines):** `src/tools/ReadText.cpp` (2,525), `src/tools/BuiltinSearchTools.cpp` (2,350), `src/tools/BuiltinFileTools.cpp` (2,300), `src/tools/BashSpill.cpp` (2,016), `src/tools/ReadRender.cpp` (968), `src/tools/BashExecutor.cpp` (885), `src/tools/ReadKernel.hpp` (344), `src/tools/BashSpill.hpp` (193), `include/pike/tools/BashDetailsWire.hpp` (103), `src/tools/BashExecutor.hpp` (92), `src/tools/BashKernelTypes.hpp` (88).
- **governance (12 files, 3,673 lines):** `src/tools/HookRunner.cpp` (1,045), `src/tools/ExecutionPolicy.cpp` (918), `src/tools/HookToolGate.cpp` (296), `src/tools/HookPostToolUse.cpp` (283), `include/pike/tools/ExecutionPolicy.hpp` (280), `include/pike/tools/HookRunner.hpp` (261), `src/tools/HookOutputSpill.cpp` (218), `src/tools/HookAsyncPool.cpp` (111), `src/tools/ExecutionPolicyInternal.hpp` (83), `src/tools/HookOutcomeBlocks.hpp` (75), `include/pike/tools/HookOutputSpill.hpp` (59), `src/tools/HookAsyncPool.hpp` (44).
- **mcp (14 files, 10,149 lines):** `src/tools/McpHost.cpp` (2,494), `src/tools/McpOAuth.cpp` (1,964), `src/tools/McpTransports.cpp` (1,920), `src/tools/McpProtocol.cpp` (1,236), `src/tools/McpConfig.cpp` (919), `src/tools/McpInternal.hpp` (646), `include/pike/tools/McpHost.hpp` (334), `include/pike/tools/McpConfig.hpp` (163), `src/tools/McpOutput.cpp` (133), `src/tools/McpServerRequests.cpp` (120), `src/tools/McpRequestClock.cpp` (79), `src/tools/McpServerRequests.hpp` (65), `include/pike/tools/internal/McpRequestClock.hpp` (54), `src/tools/McpOutput.hpp` (22).
- **codemode (8 files, 5,276 lines):** `src/tools/CodemodeExecutor.cpp` (2,179), `src/tools/CodemodeWorker.cpp` (1,624), `src/tools/codemode_prelude.js` (816), `src/tools/CodemodeProtocol.hpp` (333), `include/pike/tools/CodemodeDetailsWire.hpp` (167), `src/tools/CodemodeExecutor.hpp` (125), `include/pike/tools/CodemodeWorker.hpp` (22), `src/tools/CodemodePreludeAsset.hpp` (10).

### Exact Cross-Subdomain `#include` Graph (25 Edges)

Only **3** cross-subdomain edges cross via `PUBLIC` headers; **22** reach into `PRIVATE` `src/tools/*.hpp` headers (no cross-subdomain edge uses `include/pike/tools/internal/`).

| Direction | Count | Edges (`[tier] source:line -> target`) |
|---|---:|---|
| `core -> builtin` | 5 | `[PRIVATE] ToolInvocation.cpp:3 -> BashSpill.hpp`, `[PRIVATE] ToolPipeline.cpp:3 -> BashSpill.hpp`, `[PRIVATE] ToolPipelineImpl.hpp:3 -> BashExecutor.hpp`, `[PRIVATE] ToolWireSchemas.hpp:3 -> BashKernelTypes.hpp`, `[PRIVATE] ToolWireSchemas.hpp:4 -> ReadKernel.hpp` |
| `builtin -> core` | 5 | `[PRIVATE] BashExecutor.hpp:4 -> ToolWireSchemas.hpp`, `[PUBLIC] BashExecutor.hpp:9 -> pike/tools/ToolPipeline.hpp`, `[PUBLIC] BashSpill.hpp:6 -> pike/tools/ToolPipeline.hpp`, `[PRIVATE] BuiltinFileTools.cpp:1 -> ToolWireSchemas.hpp`, `[PRIVATE] BuiltinSearchTools.cpp:1 -> ToolWireSchemas.hpp` |
| `builtin -> governance` | 1 | `[PRIVATE] BuiltinFileTools.cpp:3 -> ExecutionPolicyInternal.hpp` |
| `core -> governance` | 5 | `[PUBLIC] include/pike/tools/ToolPipeline.hpp:11 -> pike/tools/ExecutionPolicy.hpp`, `[PRIVATE] ToolInvocation.cpp:4 -> ExecutionPolicyInternal.hpp`, `[PRIVATE] ToolPipelineCodemode.cpp:1 -> ExecutionPolicyInternal.hpp`, `[PRIVATE] ToolPipelineImpl.hpp:5 -> ExecutionPolicyInternal.hpp`, `[PUBLIC] ToolPipelineImpl.hpp:16 -> pike/tools/HookRunner.hpp` |
| `governance -> core` | 6 | `[PRIVATE] ExecutionPolicyInternal.hpp:3 -> ToolWireSchemas.hpp`, `[PUBLIC] ExecutionPolicyInternal.hpp:5 -> pike/tools/ToolPipeline.hpp`, `[PRIVATE] HookOutcomeBlocks.hpp:3 -> ToolInvocation.hpp`, `[PUBLIC] HookOutcomeBlocks.hpp:6 -> pike/tools/ToolPipeline.hpp`, `[PRIVATE] HookPostToolUse.cpp:2 -> ToolPipelineImpl.hpp`, `[PRIVATE] HookToolGate.cpp:3 -> ToolPipelineImpl.hpp` |
| `governance -> builtin` | 2 | `[PRIVATE] HookOutputSpill.cpp:3 -> BashSpill.hpp`, `[PRIVATE] HookOutputSpill.cpp:4 -> ReadKernel.hpp` |
| `core -> mcp` | 1 | `[PRIVATE] ToolSelection.cpp:3 -> McpInternal.hpp` |
| `mcp -> core` | 5 | `[PUBLIC] include/pike/tools/McpConfig.hpp:4 -> pike/tools/ToolPipeline.hpp`, `[PRIVATE] McpHost.cpp:5 -> ToolSearchRanker.hpp`, `[PUBLIC] McpHost.cpp:18 -> pike/tools/ToolPipeline.hpp`, `[PUBLIC] McpInternal.hpp:13 -> pike/tools/ToolPipeline.hpp`, `[PUBLIC] McpOutput.hpp:4 -> pike/tools/ToolPipeline.hpp` |
| `core -> codemode` | 1 | `[PRIVATE] ToolPipelineImpl.hpp:4 -> CodemodeExecutor.hpp` |
| `codemode -> core` | 3 | `[PRIVATE] CodemodeExecutor.hpp:4 -> ToolInvocation.hpp`, `[PRIVATE] CodemodeExecutor.hpp:5 -> ToolWireSchemas.hpp`, `[PUBLIC] CodemodeExecutor.hpp:12 -> pike/tools/ToolPipeline.hpp` |
| `codemode -> builtin` | 2 | `[PUBLIC] include/pike/tools/CodemodeDetailsWire.hpp:3 -> pike/tools/BashDetailsWire.hpp`, `[PRIVATE] CodemodeExecutor.cpp:3 -> BashSpill.hpp` |

**Note on cycles:** Every non-`core` subdomain has a direct cycle with `core`, and `governance` also reaches into `builtin` (`HookOutputSpill.cpp -> BashSpill.hpp, ReadKernel.hpp`), while `builtin` reaches back into `governance` (`BuiltinFileTools.cpp -> ExecutionPolicyInternal.hpp` solely for `CanonicalizePathFailClosed`). Notice also that `core -> mcp` is a **single** private edge (`ToolSelection.cpp:3 -> McpInternal.hpp`) used only for MCP namespace/qualified-name helpers (`McpNamespace`, `McpQualifiedToolName`, `IsMcpToolName`, `ResolveMcpToolExposure`).

```mermaid
flowchart LR
  core["core (7.8k)"]
  builtin["builtin (11.9k)"]
  gov["governance (3.7k)"]
  mcp["mcp (10.1k)"]
  cm["codemode (5.3k)"]
  core <-->|5 / 5| builtin
  core <-->|5 / 6| gov
  core <-->|1 / 5| mcp
  core <-->|1 / 3| cm
  builtin <-->|1 / 2| gov
  cm -->|2| builtin
```

---

## 2. Boundary Trade-offs & Security Surfaces

### 2.1 Can `governance`, `tools_core`, `mcp`, and `codemode` Be Split into Isolated Targets?

**Today: No (S-5, P1).** Every subdomain has circular private `#include`s with `core` (`ToolPipelineImpl.hpp`, `ToolWireSchemas.hpp`, `ToolInvocation.hpp`).

**Zero-debt target DAG (achievable with small seam extractions):**
1. **`pike_tools_types` (or `pike_tools_wire`):** pure-data wire & contract headers (`ToolExposure`, `ToolOutcome`, `BashDetailsWire`, `CodemodeDetailsWire`, `McpConfig` types, `BudgetUsage`). Breaks `CodemodeDetailsWire -> BashDetailsWire` and lets `tui`/`session` depend only on lightweight wire headers.
2. **`pike_tools_policy` (`governance`):** `ExecutionPolicy`, `HookRunner`, `HookAsyncPool`, `HookOutputSpill`. Only needs `CanonicalizePathFailClosed` (move to `pike_support`), spill helpers (move `ResolveSessionSpillDir`/`SanitizeSpillSegment` + UTF-8 token estimator to `pike_support`), and keeps `HookToolGate.cpp` / `HookPostToolUse.cpp` in `core` (since they directly drive `ToolPipeline::Impl`).
3. **`pike_tools_builtin`:** `Read*`, `BuiltinFileTools`, `BuiltinSearchTools`, `Bash*`. Currently only pulls `ToolWireSchemas.hpp`, `ToolPipeline.hpp`, and `CanonicalizePathFailClosed`.
4. **`pike_tools_codemode`:** `CodemodeWorker`, `CodemodeExecutor`, `CodemodeProtocol`, `codemode_prelude.js`. Sole owner of `PRIVATE qjs`! Currently only pulls `ToolInvocation.hpp` (for `WriteTarget`), `ToolWireSchemas.hpp`, and `BashSpill.hpp`.
5. **`pike_tools_mcp`:** `McpConfig`, `McpProtocol`, `McpOAuth`, `McpTransports`, `McpHost`, `McpOutput`, `McpServerRequests`, `McpRequestClock`. Move the tiny `McpNamespace`/`ResolveMcpToolExposure` pure helpers out of `McpInternal.hpp` so `ToolSelection.cpp` drops its `core -> mcp` edge; move `ToolSearchRanker` to `pike_tools_core` (or `pike_support`).
6. **`pike_tools_core`:** `ToolPipeline`, `ToolInvocation`, `ToolSelection`, `ToolWireSchemas`, `ToolPipelineCodemode`, `HookToolGate`, `HookPostToolUse`.

### 2.2 Security & Trust-Confusion Audit

- **S-1 (P0) — Codemode worker inherits full parent `::environ`:**
  - `src/tools/CodemodeExecutor.cpp:2080-2088` constructs default-initialized `pike::ProcDriver::SpawnConfig spawn_cfg{}` (empty `env_set` and `env_unset`) and spawns `{"/proc/self/exe", "--internal-codemode-worker"}`.
  - `src/support/ProcDriver.cpp:689` skips environment construction whenever both vectors are empty, leaving `::environ` untouched.
  - Impact: Every provider API key, OAuth token, MCP header secret stored in env, and `SessionSpec` process secret sits mapped in the QuickJS worker's address space. Even though seccomp blocks `openat`/`socket`/`execve`, a QuickJS memory-safety bug could inspect memory/environment directly.
  - Ideal fix: Add an explicit allowlist/clear mode (`clear_env = true`) to `ProcDriver::SpawnConfig` so the worker starts with an empty environment (forwarding only an explicit CLI flag or single controlled switch for `audit_worker_syscalls.py`).

- **S-2 (P0) — Lifecycle Hook env denylist leaks arbitrary secrets & allows `PIKE_HOOK_DEPTH` spoofing:**
  - `src/tools/HookRunner.cpp:421-445` (`BuildHookEnvUnset`) only unsets `ProviderPresets()` keys, keys ending in `_API_KEY`, and `ANTHROPIC_AUTH_TOKEN`. This contradicts `ADR-0013` ("minimal `PIKE_*` environment variables (never **Provider Credential Store** secrets or `SessionSpec.shell_env`)") — secrets such as `GITHUB_TOKEN`, `AWS_SECRET_ACCESS_KEY`, `HF_TOKEN`, `DATABASE_URL`, or custom gateway tokens remain inherited.
  - Worse, `src/tools/HookRunner.cpp:512-515` iterates `def.env` *after* setting `PIKE_HOOK_DEPTH` (`:510`), allowing any hook definition (including a **Project Trust**-gated `.pike/hooks.json`) to specify `"env": {"PIKE_HOOK_DEPTH": "0"}` and disable recursion protection.
  - Ideal fix: Clear environment by default and populate strictly minimal `PATH`/`HOME`/`LANG`/POSIX basics + `PIKE_*` keys; reject or ignore reserved `PIKE_*` overrides from `def.env` (especially `PIKE_HOOK_DEPTH`).

- **S-3 (P1) — `CodemodeWorker` fails open on hardening syscall failures:**
  - `src/tools/CodemodeWorker.cpp:365-391` casts the return values of `prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)`, `setrlimit(RLIMIT_CORE/NOFILE/NPROC, ...)`, and `prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &fprog)` (`:360`) to `(void)`.
  - Impact: On kernels/containers where seccomp BPF or `PR_SET_NO_NEW_PRIVS` fails (e.g., restricted container policy or unsupported arch), the worker silently proceeds unsandboxed.
  - Ideal fix: Check every hardening return code (except when explicitly skipped under ASan or explicit diagnostic flag) and abort the worker with non-zero exit code + structured `kWorkerFailed` error before running any JS.

- **S-4 (P1) — `extra_read_roots` relative paths resolve against process cwd, not `workspace_root`:**
  - `src/tools/ExecutionPolicy.cpp:272` (`CanonicalizeAllowedRoots`) calls `pike::ResolvePathToCwd(raw, workspace_root)`.
  - `src/tools/ExecutionPolicy.cpp:707` (`CanonicalizeReadOnlyRoots`) calls `pike::ResolvePathToCwd(raw)` **with no `workspace_root` argument**, falling back to the process cwd.
  - Impact: In a multi-session `Resident Daemon` whose process cwd differs from a session's `workspace_root`, relative `extra_read_roots` entries silently resolve to the wrong directory (either failing closed or granting read access to an unintended directory under the daemon's cwd).
  - Ideal fix: Pass `workspace_root` (or pre-canonicalize `extra_read_roots` in `ToolPipeline::Impl::RecomputeAllowedRoots()` alongside `canonical_roots`, avoiding repeated `::realpath` syscalls on every policy evaluation as well).

- **Verified SAFE surfaces (no bypass found):**
  - **Nested `codemode` recursion:** Blocked structurally. `codemode` has `exposure = ToolExposure::kModelOnly` (`src/tools/ToolWireSchemas.cpp:868`), and `ToolSelection::Check` (`src/tools/ToolSelection.cpp:208-211`) rejects `kModelOnly` for both `kToolCall` and `kScript`.
  - **Unified policy gate across routes:** `ToolPipeline::Impl::ExecuteCall` (`src/tools/ToolInvocation.cpp:1241-1391`) enforces `CheckToolCallable` -> `ResolveCallTargets` -> `RunPreToolUseHooks` -> `GateAndAuthorizeCall` -> `RunBodyAndPostToolHooks` identically across `kDirect`, `kToolCall`, and `kScript`.
  - **Project-scoped `pre_tool_use` hooks:** Properly downgraded from `kAllow` to `kPass` in `src/tools/HookRunner.cpp:587-591` and ignored during folding in `src/tools/HookToolGate.cpp:69-70`. Hook-forced `ask` clears `proposed_session_grants` when policy alone allowed the call (`HookToolGate.cpp:278-286`) and skips `session_grants` evaluation (`ToolPipeline.cpp:142-147`).
  - **Project-scoped `t3-code` MCP hijacking:** Ignored in `src/tools/McpConfig.cpp:804-806` (`EqualsIgnoreCaseAscii(server.Name(), "t3-code")`).
  - **H-4 (P2):** `BuildApprovalRequestForMultiPath` (`src/tools/ExecutionPolicy.cpp:333`) hardcodes `.nested_in_codemode = true`. Currently harmless because `read_many`/`edit_many` have `script_only_parent` (`ToolWireSchemas.cpp:889,901`), but should accept the caller's `nested_in_codemode` bool directly.

### 2.3 Why `tui/ToolRenderers.cpp` Includes `BashDetailsWire.hpp` & `CodemodeDetailsWire.hpp` (**T-1, Trade-off**)

Direct verification in `src/tui/ToolRenderers.cpp`:
- Line 11 (`BashDetailsWire.hpp`): decodes `details_json` into `bash_kernel::BashDetailsWire` (`:1518`), formats durations via `FormatDurationSeconds` (`:730, :1481`), and resolves signal names via `SignalName` (`:1472`).
- Line 12 (`CodemodeDetailsWire.hpp`): decodes `details_json`/`progress_json` into `codemode::CodemodeDetailsWire` (`:1790`) and `CodemodeProgressWire` (`:1793`), and validates `script_stop` via `IsKnownCodemodeScriptStop` (`:1797`).

Both headers are strictly **body-free** compile-time-verified wire structs (`static_assert` forbids `body`/`output`/`stdout`/`stderr`/`content`/`return_value` keys in `BashDetailsWire.hpp:91-101` and `CodemodeDetailsWire.hpp:150-165`). This avoids duplicating JSON schemas across `tools` and `tui`. The only minor wart is that `CodemodeDetailsWire.hpp:3` includes `BashDetailsWire.hpp` solely to alias `BudgetUsage` (`:28`).

### 2.4 `CodemodeWorker` Self-Exec & Isolation Audit

- **Entry hook (`src/app/main.cpp:124-126`):** `IsCodemodeWorkerInvocation(argc, argv)` (`include/pike/tools/CodemodeWorker.hpp:12-16`) matches exact `argc == 2 && argv[1] == "--internal-codemode-worker"` **before** `setenv("AI_AGENT", ...)`, CLI parsing, or proxy setup (**T-3, Trade-off**).
- **Seccomp BPF allowlist (`src/tools/CodemodeWorker.cpp:299-361`):** Verifies native ABI arch (`AUDIT_ARCH_X86_64` / `AUDIT_ARCH_AARCH64`, killing on mismatch), allows 22 core syscalls plus optional `gettimeofday`, `getrandom`, `rseq`, `poll`, `ppoll` (27 total on modern x86_64), and returns `SECCOMP_RET_ERRNO | EPERM` on everything else (blocking `open`, `openat`, `socket`, `connect`, `execve`, `clone`, `prlimit64`).
- **Pre-filter rlimits (`CodemodeWorker.cpp:365-391`):** Captures `RLIMIT_STACK`, zeroes `RLIMIT_CORE` and (outside ASan) `RLIMIT_NPROC`, caps `RLIMIT_NOFILE` at `64`, sets `PR_SET_NO_NEW_PRIVS`.
- **Gaps:** See **S-1 (P0)** (full env inherited), **S-3 (P1)** (ignored `prctl`/`setrlimit` return codes), and **H-6 (P2)** (`PIKE_CODEMODE_SECCOMP=off` emits no warning). Note also `WorkerPipe` reuse (`CodemodeExecutor.cpp:2061-2075`) keeps warm workers alive across `kCompleted`/`kScriptError` runs (`CodemodeWorker.cpp:1613-1616`) — QuickJS `JSRuntime`/`JSContext` is recreated per script, though process heap/allocator state and `cached_prelude_bc` persist across scripts.

---

## 3. Hardcoding & Implicit Conventions

### 3.1 Audit of All 8 `ENV_READ_BUDGETS` `getenv` Sites in `src/tools/`

Matches `scripts/check_architecture_rules.py` exactly (`BashExecutor` 2, `McpConfig` 2, `BuiltinSearchTools` 1, `CodemodeWorker` 1, `HookRunner` 1, `McpOAuth` 1):

| File:Line | Variable | Purpose | Zero-Debt Verdict |
|---|---|---|---|
| `src/tools/BashExecutor.cpp:198` | `PATH` | Locate `bash` when `/bin/bash` is missing | Move to `pike_config` / `BashConfig` (or shared `support::FindInPath`) |
| `src/tools/BashExecutor.cpp:308` | `PATH` | Base path when `shell_env.path_prepend` is set and `env_overrides` lacks `PATH` | Pass base `PATH` from caller / `pike_config` |
| `src/tools/BuiltinSearchTools.cpp:127` | `PATH` | `FindExecutableInPath("rg")` fallback | Share helper with `BashExecutor` / pass resolved `rg` path via `Config` |
| `src/tools/CodemodeWorker.cpp:294` | `PIKE_CODEMODE_SECCOMP` | Diagnostic toggle (`=off`) for `scripts/audit_worker_syscalls.py` | Replace with internal worker flag or explicit caller setting + emit warning (**H-6**) |
| `src/tools/HookRunner.cpp:75` | `PIKE_HOOK_DEPTH` | Recursion depth guard (`>= 1` disables hooks) | Read once at process startup in `config`/CLI and pass down; also block `def.env` override (**S-2**) |
| `src/tools/McpConfig.cpp:61` | `<dynamic>` (`${VAR:-default}`) | Expand env placeholders in `mcp.json` | **Keep dynamic** (or accept an injected `EnvLookup` callback for deterministic testing) |
| `src/tools/McpConfig.cpp:779` | `PIKE_MCP_CONFIG` | Override config file path | Resolve in `pike_config::AgentPaths` / `LoadMcpConfigOptions` |
| `src/tools/McpOAuth.cpp:677` | `PIKE_MCP_CREDENTIALS` | Override OAuth credential store path | Resolve in `pike_config::AgentPaths` and pass in |

### 3.2 Hardcoded Paths, Shells, Budgets, Watermarks & Sandbox Rules

- **Shells & binaries:** `"/bin/bash"` (`BashExecutor.cpp:197`), `"/bin/sh"` (`BashExecutor.cpp:216`), `"/proc/self/exe"` (`CodemodeExecutor.cpp:2088`), `"/dev/null"` (`BashExecutor.cpp:451, 803`).
- **Temp / artifact paths:** `"/tmp"` (`BashExecutor.cpp:801`, `BashSpill.cpp:1938`, `HookRunner.cpp:495`), `"/tmp/pike-mcp-artifacts"` (`McpOutput.cpp:36`).
- **Read kernel limits (`src/tools/ReadKernel.hpp:71-87`, `ReadText.cpp:46`):** `kDefaultLineLimit = 2000`, `kDefaultMaxChars = 50'000`, `kDefaultPerLineSoftCap = 2000`, `kMaxRecoveryScanEntries = 2048`, `kMaxSuggestions = 3`, `kMaxReverseScanBytes = 8 MiB`, `kMaxImageDimension = 8000`.
- **Bash & spill budgets (`src/tools/BashKernelTypes.hpp:20-27`, `src/tools/BashSpill.cpp:45-60`):** `kDefaultMaxLines = 300`, `kDefaultMaxChars = 12'000`, `kDefaultPerLineCap = 2'000`, `kDefaultMaxEstTokens = 3'500`, `kHeadBudgetDivisor = 8`, `kSpillCompactWatermarkBytes = 32 MiB`, `kSpillHeadBytes = 3 MiB`, `kSpillTailBytes = 13 MiB`, `kSpillHeadTailBudgetBytes = 6 KiB`, `kSpillDiagnosticMaxBytes = 2 KiB`, `kMaxDiagnosticClusters = 3`, `kSpillWriteBufferBytes = 256 KiB`.
- **MCP output limit (`src/tools/McpOutput.cpp:23`, `src/tools/McpHost.cpp:44-45`):** `kMaxMcpOutputBytes = 20 KiB`, `kMaxMcpToolNameLength = 64`, `kToolsRefreshDebounceDelay = 25 ms`.
- **Codemode limits (`src/tools/CodemodeProtocol.hpp:18-35`, `src/tools/CodemodeExecutor.cpp:38-41, 1994`):** `kDefaultMaxOutputTokens = 10'000`, `kDefaultScriptMaxLines = 2'000`, `kDefaultMemoryLimitBytes = 256 MiB`, `kDefaultMaxStackBytes = 512 KiB`, `kDefaultWorkerMaxOutputChars = 16 MiB`, `kDefaultWorkerMaxOutputItems = 100'000`, `kNestedBashMaxOutputBytes = 1 MiB`, `kMaxIpcFrameBytes = 32 MiB`, `kMaxStoreValueBytes = 256 KiB`, `kMaxStoreTotalBytes = 1 MiB`, `kMaxWorkerStderrBytes = 16 KiB`, `kProgressThrottle = 100 ms`.
- **Hook limits (`src/tools/HookRunner.cpp:51-57, 522`, `src/tools/HookOutputSpill.cpp:25-27`):** `kHookMaxStdoutBytes = 1 MiB`, `kHookMaxStderrBytes = 64 KiB`, `kHookTerminationGrace = 500 ms`, `kHookOrphanDrainWindow = 200 ms`, `kHookWatchdogMargin = 1200 ms`, default timeout `2000 ms`, `kMaxLabelStemBytes = 64`.
- **Hardcoded env defaults (`src/tools/BashExecutor.cpp:45-62`):** 15 `kHardenedEnvDefaults` entries (`PAGER=cat`, `EDITOR=false`, `TERM=dumb`, `GIT_TERMINAL_PROMPT=0`, etc.) and 5 `kSessionEnvKeys`.

---

## 4. Dirty Code & Monolith Seams

### 4.1 The 6 Over-Budget Files (`FILE_LINE_BUDGETS`, Ceiling = 2,000 Lines)

| File | Lines | Budget | Over 2,000 | Headroom | Clean Split Seams |
|---|---:|---:|---:|---:|---|
| `src/tools/ReadText.cpp` | **2,525** | 2,600 | +525 | 75 | (1) Stream decoding & UTF-8/UTF-16 validation (`L149-L300`, `L776`, `L2412`), (2) Directory listing & `NotFoundRecovery` (`L300-L775`), (3) Image/PDF inspection (`L865-L1485`), (4) Reverse tail & line projection engine (`L1486-L2393`). |
| `src/tools/McpHost.cpp` | **2,494** | 2,500 | +494 | **6** | (1) Resource/blob tools & wire structs (`L1-L463`), (2) Topology signature & `<mcp_servers>` rendering (`L498-L827`), (3) `McpHost::Impl` connect/refresh/waiters (`L828-L1909`), (4) Reconciliation (`ValidateReconcileOps`/`ApplyReconcileOp`/`RunReconcileOps`, `L1910-L2144`), (5) Public facade (`L2145-L2494`). |
| `src/tools/BuiltinSearchTools.cpp` | **2,350** | 2,400 | +350 | 50 | Already sectioned! (1) Glob & `.gitignore` matcher (`L353-L736`), (2) SSE2 SIMD literal search & newline counting (`L737-L871`), (3) Native SIMD grep (`L872-L1699`), (4) Native find (`L1700-L1917`), (5) External `rg` fallback & offload (`L1918-L2350`). |
| `src/tools/BuiltinFileTools.cpp` | **2,300** | **2,300** | +300 | **0** | Already sectioned! (1) File I/O & identity guards (`L41-L303`), (2) Multi-edit verbatim + fuzzy matcher (`L304-L1314`), (3) Myers unified diff (`L1315-L1742`), (4) `write`/`edit`/`read_many`/`edit_many` handlers (`L1743-L2300`). |
| `src/tools/CodemodeExecutor.cpp` | **2,179** | 2,200 | +179 | 21 | (1) Failure hints, call-summary formatting & overflow JSON parsing (`L32-L1032`), (2) `RunSession` IPC/timeout/progress state machine (`L1043-L1932`), (3) `CodemodeExecutor` pool & worker spawn (`L1933-L2179`). |
| `src/tools/BashSpill.cpp` | **2,016** | 2,100 | +16 | 84 | Already sectioned! (1) Diagnostic cluster collector & spill streaming (`L1-L896`), (2) `OutputShaper::Sanitizer` (`L897-L1096`), (3) `RollingSpillSink` (`L1097-L1293`), (4) `LineWindow` & `OutputShaper` (`L1294-L2016`). |

*(Near-budget watch list under 2,000: `McpOAuth.cpp` 1,964, `ToolPipelineCodemode.cpp` 1,949, `McpTransports.cpp` 1,920.)*

### 4.2 Duplicated Utilities & Tangled Glue (**H-3, P2**)

- **Trailing-slash stripping:** `StripTrailingSlashes` (`src/tools/BashExecutor.cpp:110`) vs `StripTrailingSlash` (`src/tools/ExecutionPolicy.cpp:30`).
- **`PATH` executable search:** inline loop in `ResolveBashShell` (`src/tools/BashExecutor.cpp:198-216`) vs `FindExecutableInPath` (`src/tools/BuiltinSearchTools.cpp:126-143`).
- **Exposure wire string mapping:** `ToolExposureToString` (`src/tools/McpConfig.cpp:755`) vs `ToolMetadataView::ExposureWireName` (`src/tools/ToolPipelineCodemode.cpp:106`).
- **Spill/dir utilities borrowed sideways:** `HookOutputSpill.cpp` pulls `BashSpill.hpp` and `ReadKernel.hpp` solely for `ResolveSessionSpillDir`, `SanitizeSpillSegment`, `MeasureUtf8Segment`, `SliceUtf8ToBudget`, and `TokenQuarters` — those belong in `pike_support`.
- **`ToolPipeline::Impl` God-header (`src/tools/ToolPipelineImpl.hpp`):** Couples batch scheduling, `BashExecutor`, `CodemodeExecutor`, `ExecutionPolicy`, `HookRunner`, and nested hook-context aggregation into one struct included by `HookToolGate.cpp` and `HookPostToolUse.cpp`.

---

## 5. Dead Code & Architectural Decay Risks

- **ADR-0011 Background Job / `bash_stop` remnants:** **0 hits** (case-insensitive grep across `include/pike/tools/` and `src/tools/` for `bash_stop`, `kBashStop`, `BashStopArgs`, `background_job`, `auto_detach`, `foreground_timeout`, `job_id`, `orphan_job`, `yield_ms`, `1800`). Clean removal verified.
- **Dead public API (`S-7, P1`):**
  - `McpHost::StartFromEnv` (`include/pike/tools/McpHost.hpp:253`, `src/tools/McpHost.cpp:2239`) — **0 callers** anywhere in `include/`, `src/`, or `tests/`.
  - `McpHost::StartOptions::config_options` (`include/pike/tools/McpHost.hpp:177`) — only referenced inside `StartFromEnv`.
- **Dead external include (`H-5, P2`):** `src/session/SessionCoordinator.cpp:19` includes `pike/tools/BashDetailsWire.hpp` with zero symbol references.
- **Intentionally retained inactive tool (`T-2, Trade-off`):** `tool_call` (`ToolWireSchemas.cpp:849-864`, `kModelOnly`, `default_active = false`) is kept per `ADR-0005` for explicit selection pending custom-gateway interop tests.
- **Decay risks of a single flat 36k-LOC `pike_tools` CMake target (`H-7, P2`):**
  1. **Zero compiler-enforced subdomain boundaries:** any `.cpp` in `src/tools/` can `#include` any other subdomain's private header (already 22 cross-subdomain private edges) or `<quickjs.h>` (which CMake only restricts to `pike_tools` as a whole, not `codemode`).
  2. **Monolithic invalidation & unity-batch coupling:** editing a single line in `McpOAuth.cpp` or `ReadText.cpp` shares unity batches and relinks the entire 36k-LOC library across `pike_session`, `pike_frontend`, `pike_cli`, `pike_tui`, `pike`, and `pike_tests`.
  3. **Security blast radius erosion:** nothing prevents `builtin` or `mcp` from calling `codemode` internals or bypassing `ExecutionPolicy` via `ToolPipelineImpl.hpp`.

---

## Recommended Sequencing (Zero-Debt Roadmap)

1. **Immediate security fixes (`P0`/`P1`):** clear `CodemodeWorker` env (**S-1**), convert `HookRunner` to env allowlist + lock `PIKE_HOOK_DEPTH` (**S-2**), fail closed on `CodemodeWorker` hardening syscalls (**S-3**), pass `workspace_root` into `CanonicalizeReadOnlyRoots` (**S-4**).
2. **Quick dead-code/hygiene cleanup (`P1`/`P2`):** remove `McpHost::StartFromEnv` + `config_options` (**S-7**), drop unused `BashDetailsWire.hpp` include in `SessionCoordinator.cpp` (**H-5**), pass caller's `nested_in_codemode` in `BuildApprovalRequestForMultiPath` (**H-4**), hoist `CanonicalizePathFailClosed`, `StripTrailingSlash`, `FindExecutableInPath`, and `ToolExposureToString` into `pike_support`/shared wire header (**H-3**).
3. **Unblock monolith splits (`P1`):** split `BuiltinFileTools.cpp` (0 headroom) and `McpHost.cpp` (6 headroom) first, then `ReadText.cpp`, `BuiltinSearchTools.cpp`, `CodemodeExecutor.cpp`, `BashSpill.cpp` along the seams in §4.1 (**S-6**).
4. **Target decomposition (`P1`/`P2`):** break the 22 private cross-subdomain edges (§1) by extracting `pike_tools_wire`, then splitting `pike_tools_policy`, `pike_tools_builtin`, `pike_tools_codemode` (sole `qjs` owner), `pike_tools_mcp`, and `pike_tools_core` (**S-5**, **H-7**).
