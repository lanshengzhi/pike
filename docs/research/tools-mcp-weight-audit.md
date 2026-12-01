# Tools and MCP Codebase Weight & Cut-Lever Audit

- **Ticket:** `lanshengzhi/pike#56` (Parent Map: `#54`, feeding decision tickets `#60` and `#61`)
- **Scope:** All 55 production files under `src/tools/` and `include/pike/tools/` (**21,469 LOC**), plus all cross-layer MCP files (`src/session/SessionMcpAttachment.cpp`, `include/pike/session/SessionMcpAttachment.hpp`, `src/cli/McpCommand.cpp`, `include/pike/cli/McpCommand.hpp`), MCP-only support code (`src/support/Sha256.cpp`, `include/pike/support/Sha256.hpp`), and inline MCP / `Background Job` touchpoints across `session/`, `frontend/`, `tui/`, `cli/`, `config/`, and `app/`.
- **Baseline:** Pike production C++ (`src/` + `include/`) is **100,222 LOC** across 263 files (target guiding budget: `<=50k LOC`).

---

## 1. Executive Summary

| Audited Bucket | Files | Production LOC | % of Pike (100,222 LOC) | Primary Role |
|---|---:|---:|---:|---|
| Dedicated MCP files in `tools/` (`Mcp*`) | 19 | 7,417 | 7.4% | Config, JSON-RPC protocol, `MCP Peer`, stdio/HTTP transports, OAuth 2.0 + loopback, host & resource tools |
| Dedicated MCP files outside `tools/` | 4 | 1,705 | 1.7% | `SessionMcpAttachment` (779) + `pike mcp` CLI (`McpCommand`, 926) |
| MCP-only adjacent modules (`ToolSearchRanker` + `Sha256`) | 4 | 707 | 0.7% | BM25 `tool_search` ranker (541 of 568 LOC) + SHA-256 (139 LOC, MCP-only callers) |
| Inline cross-layer MCP touchpoints (outside `tools/`) | — | ~890 | 0.9% | `session/` (~280), `frontend/` (~95), `tui/` (~450), `cli/app/config` (~65) |
| Built-in tools + `ToolPipeline` (excl. `ToolSearchRanker`) | 34 | 13,484 | 13.5% | `ToolPipeline`/`ToolWireSchemas` (3,148), `read` (3,275), `bash` (3,827), file write/edit/diff (1,845), `grep`/`find`/`ls` (1,389) |
| **Total Audited Surface (non-overlapping)** | **61+** | **~24,203** | **24.1%** | *(Note: ~340 LOC of MCP/dynamic/`tool_search` glue inside `ToolPipeline.*`/`ToolWireSchemas.*` is counted inside the 13,484 row above and broken out separately in §2–§3.)* |

*(Secondary context: `tests/` contains an additional **2,442 LOC** of MCP-only tests/fixtures across 7 files plus 2 fake server executables in `CMakeLists.txt:116-120`.)*

### Headline Cut Potential (No Double Counting)

- **MCP Decision (`#60`):**
  - **Option 1 — Full MCP removal:** saves **~10,950–11,100 LOC** (~11.0% of total Pike), deletes `DynamicTool`, `ToolExposure`, `ToolNamespace`, `tool_search`, `Sha256`, `McpRuntimePort`, `/mcp` TUI overlay, and `pike mcp` CLI.
  - **Option 2a — Minimal stdio-only `MCP Peer` (direct-only, no resources, no `tool_search`, no runtime `/mcp` or CLI):** retains **~1,450–1,650 LOC**, saves **~9,350–9,550 LOC** (~85% of MCP weight cut while preserving local stdio MCP servers).
  - **Option 2b — Minimal stdio-only `MCP Peer` + `tool_search` deferred loading:** retains **~2,250–2,450 LOC**, saves **~8,550–8,750 LOC**.
- **Built-in Tools Decision (`#61`):**
  - **Conservative / High-SNR Cuts (keeps `read` ergonomics, `bash` `Background Job`s, `Fuzzy Match`):** saves **~4,400–4,800 LOC** in `tools/` (+ ~120 LOC in `tui/`) by dropping non-default `grep`/`find`/`ls` + `OutputSpillover` (~1,750), replacing Myers `UnifiedDiff` with span-based hunks (~515), ADR-0009 Tier A (~940), ADR-0010 Tier A (~885), and `BuiltinFileTools`/`ToolPipeline` deduplication (~600).
  - **Aggressive Simplification (supersedes ADR-0009 & drops ADR-0010 `Background Job`s):** saves **~7,300–7,900 LOC** in `tools/` (+ ~520 LOC cross-layer in `session/`/`cli/`/`tui/`) — shrinking built-in tools from **13,484 LOC** down to **~5,200–5,800 LOC** (or **~4,900–5,500 LOC** if `Fuzzy Match` is also removed).
- **Combined Tools + MCP Reduction Range:** **~13,800 LOC** (Option 2a + Conservative Built-in) up to **~19,200 LOC** (Option 1 + Aggressive Built-in) — delivering **28% to 38% of the entire ~50k LOC reduction goal** from this subsystem alone.

---

## 2. Full MCP Stack Inventory & Coupling Surface

### 2.1 Dedicated MCP Files (23 files, 9,122 LOC)

| Subsystem | File | LOC | Primary Symbols & Responsibilities |
|---|---|---:|---|
| **Config** | `include/pike/tools/McpConfig.hpp` | 160 | `McpTransport`, `McpConfigScope`, `McpOAuthConfig`, `McpServerConfig`, `McpHttpServerConfig`, `McpServerDefinition`, `McpConfig`, CRUD API (`Load`/`Add`/`Remove`/`UpdateMcpServerConfig`) |
| **Config** | `src/tools/McpConfig.cpp` | 1,172 | `mcp_config_wire::{McpOAuthWire,McpServerEntryWire,McpConfigFileWire}`, URL/loopback parser (`ParseHttpUrl`), env var `${VAR:-def}` expansion (`ExpandMcpEnvVars`), project-level override-only policy merging (`MergeProjectMcpConfig`), atomic JSON write-back for `pike mcp` |
| **Protocol** | `src/tools/McpProtocol.hpp` | 283 | `McpErrorKind`, `McpProtocolError`, `kMcpProtocolVersion` (`2025-06-18`), tool & resource descriptors, `McpFrameDecoder`, `IsMcpUiResource` |
| **Protocol** | `src/tools/McpProtocol.cpp` | 831 | Glaze wire structs (`mcp_wire::*`), JSON-RPC 2.0 encode/decode (`EncodeMcpRequest`/`DecodeMcpFrame`), `McpFrameDecoder::Feed`, parsers for `initialize`, `tools/list`, `tools/call`, `resources/list`, `resources/templates/list`, `resources/read` |
| **Peer** | `src/tools/McpPeer.hpp` | 227 | `McpViolationPolicy` (`kTolerate` vs `kEnd`), `McpRequestKind`, `McpExchange`/`McpNotify` seams, `McpPeer` |
| **Peer** | `src/tools/McpPeer.cpp` | 337 | `McpPeer::MatchResponse`, `RejectIncoming`, `StartInitializeHandshake`, 64-page `StartDiscoverTools`, `StartCallTool`, `StartListResources`/`Templates`/`ReadResource` |
| **Async Glue** | `src/tools/McpAsync.hpp` | 155 | `detail::CompleteNow`, `detail::OpAwaiter` (callback→coroutine awaiter), `detail::LaunchCancelableTask` |
| **Stdio Transport** | `src/tools/McpStdioClient.hpp` | 71 | `McpStdioClient` (inherits `McpPeerClientBase`) |
| **Stdio Transport** | `src/tools/McpStdioClient.cpp` | 524 | `ProcDriver` spawn/stdin/stdout/stderr, outbound backpressure buffer (`QueueOutbound`/`FlushOutbound`), rolling stderr tail (`OnStderr`), pending request map + abandoned-ID set, orderly EOF→grace→kill (`Stop`) |
| **HTTP/SSE Transport** | `src/tools/McpHttpClient.hpp` | 69 | `McpHttpClient` (inherits `McpPeerClientBase`) |
| **HTTP/SSE Transport** | `src/tools/McpHttpClient.cpp` | 545 | Streamable-HTTP POST via `pike::HttpClient::StartBuffered`, `Mcp-Session-Id` tracking, HTTP 404 session re-init retry, SSE `text/event-stream` response extraction, HTTP DELETE teardown, `McpOAuthSession` integration |
| **OAuth 2.0** | `src/tools/McpOAuth.hpp` | 99 | `McpOAuthSession` |
| **OAuth 2.0** | `src/tools/McpOAuth.cpp` | 826 | Mode-0600 credential store (`mcp-credentials.json`), PKCE S256 (`GenerateCodeVerifier`, `Sha256Digest`), `getrandom` state, proactive refresh skew, 401/403 recovery via `HttpClient::CreateUntraced()`, `RemoveCredential`/`HasCredential` |
| **OAuth Loopback** | `src/tools/McpOAuthLoopback.hpp` | 82 | `detail::LoopbackListener` |
| **OAuth Loopback** | `src/tools/McpOAuthLoopback.cpp` | 450 | Self-rolled non-blocking TCP `127.0.0.1` HTTP/1.1 server on `EventLoop` (RFC 8252 §7.3), query percent-decoding, HTML response writer |
| **Tool Source** | `src/tools/McpToolSource.hpp` | 177 | `McpToolSource` interface, `McpPeerClientBase`, `RegisterMcpTools`, `RegisterMcpResourceTools` |
| **Tool Source** | `src/tools/McpToolSource.cpp` | 664 | `McpQualifiedToolName` (64-char limit + SHA-256 8-hex suffix), `ResolveMcpToolExposure` (exact + wildcard), `RegisterMcpTools`, `StartListFanOutTool` + `FormatReadResourceResult` + `RegisterMcpResourceTools` (`list_mcp_resources`, `list_mcp_resource_templates`, `read_mcp_resource`), `McpPeerClientBase` wrappers |
| **Host** | `include/pike/tools/McpHost.hpp` | 154 | `McpServerState`, `McpServerSnapshot`, `McpHostStartOptions`, `McpHost` |
| **Host** | `src/tools/McpHost.cpp` | 591 | Multi-server startup coroutine (`McpHost::Start`/`StartFromEnv`), `StartAuthenticateHttpServer`, `RemoveOAuthCredential`, `RenderMcpServersSection`, live `SetServerExposure`, `DisableServer`, `StartReconnect`, resource-tool & `ApplyMcpAutoActivation` rebuild |
| **Session Attachment** | `include/pike/session/SessionMcpAttachment.hpp` | 94 | `SessionMcpMode`, `SessionMcpOptions`, `SessionMcpAttachment` |
| **Session Attachment** | `src/session/SessionMcpAttachment.cpp` | 685 | `PortImpl` (`McpRuntimePort`), `PendingStartup`, `StartupWaiter`/`WatchStartup`, `HandleReload`, `HandleManage` (`kSync`/`kStatus`/`kDisable`/`kSetExposure`/`kLogout`/`kEnable`/`kReconnect`), `SessionClosed`/`SessionReplaced` lifecycle subscription |
| **CLI Command** | `include/pike/cli/McpCommand.hpp` | 17 | `RunMcpCommand` |
| **CLI Command** | `src/cli/McpCommand.cpp` | 909 | `pike mcp list [--json]`, `add` (16 flags incl. OAuth/header/bearer), `remove`, `login` (blocks `EventLoop` for OAuth loopback), `logout` |
| **Subtotal** | **23 files** | **9,122** | *(7,417 in `tools/` + 1,705 in `session/` & `cli/`)* |

### 2.2 MCP-Only Adjacent Modules (4 files, 707 LOC)

| File | LOC | Coupling Verification (Primary Source) |
|---|---:|---|
| `src/tools/ToolSearchRanker.hpp` | 50 | `TokenizeToolSearch`, `CreateToolSearchDocument`, `RankToolSearch` are ONLY called by `ToolPipeline::Impl::ExecuteToolSearch` (`src/tools/ToolPipeline.cpp:495,501`), which ONLY indexes `ToolExposure::kDeferred` `DynamicTool` entries (MCP). Only `MatchesToolPattern` (`ToolSearchRanker.cpp:491-516`, 27 LOC) is shared with `--tools`/`--exclude-tools`. |
| `src/tools/ToolSearchRanker.cpp` | 518 | Self-rolled camelCase tokenizer, English stop-word filter, plural stemmer, JSON Pointer `#/...` `$ref` resolver (`ResolveLocalRef`), schema crawler (`CollectSchemaText`), and Okapi BM25 ranker (~491 LOC) + `MatchesToolPattern` (27 LOC). |
| `include/pike/support/Sha256.hpp` | 16 | Public SHA-256 declaration. |
| `src/support/Sha256.cpp` | 123 | **ONLY two callers in the entire repository:** `McpToolSource.cpp:391` (`Sha256Hex` for >64-char MCP tool name suffix) and `McpOAuth.cpp:574` (`Sha256Digest` for PKCE S256). |

### 2.3 Inline Cross-Layer Touchpoints (28 shared files, ~1,230 LOC total)

| Layer | Files & Key Symbols | Est. MCP / `tool_search` LOC |
|---|---|---:|
| **`tools/` (shared)** | `include/pike/tools/ToolPipeline.hpp` (`ToolExposure`, `ToolNamespace`, `DynamicTool`, `DynamicToolResult`, `ActivateTools`, `SyncPromotedTools`, `ApplyMcpAutoActivation`, `RegisterTool`/`UnregisterTool`/`UpdateToolExposure`, `SetToolsActivatedObserver`); `src/tools/ToolPipelineImpl.hpp`; `src/tools/ToolPipeline.cpp` (`ExecuteToolSearch` L472-525, `RunDynamicTool` L765-788, `RegisterTool`/`UnregisterTool`/`UpdateToolExposure` L1334-1442, `ActivateTools`/`SyncPromotedTools`/`ApplyMcpAutoActivation` L175-236,343-351, MCP branches in `ResolveCliToolsAllowlist`/`RecomputeActiveTools`); `src/tools/ToolWireSchemas.hpp/.cpp` (`ToolSearchWire`, `ToolSearchArgs`, `kToolSearchFields`, `ValidateToolSearch`, `ToolSpec` `"tool_search"`, `IsMcpToolName`, `ValidateDynamicArgumentsJson`, `ValidateDynamicParametersSchema`) | ~340 |
| **`session/` (shared)** | `include/pike/session/ReadModel.hpp` (`ReadMcpServer`, `mcp_servers`, `last_mcp_status`, `McpStateUpdated`); `src/session/ReadModel.cpp` (L345-347); `include/pike/session/SessionCommand.hpp` (`McpAction`, `ManageMcp`); `include/pike/session/SessionCoordinator.hpp` (`McpRuntimePort` L180-204, `Config::mcp_runtime`); `src/session/SessionCoordinatorImpl.hpp`; `src/session/SessionCoordinator.cpp` (`SetToolsActivatedObserver` L369-378, `SyncPromotedTools` L515-531, `SubmitManageMcp` dispatch L1329-1330, `CancelInFlightMcpWork` L1094,1364); `src/session/SessionResourceSync.cpp` (`has_mcp_tools`/`mcp_section` L87-99, `CancelInFlightMcpWork` L340-366, MCP reload L386-435, `SubmitManageMcp` L554-628); `src/session/PromptRun.cpp` (`tool_search` `RuntimeContextDeltaRecord` L1326-1335, tool-delta staging L780-878); `src/session/ContextCompiler.cpp` (`added_tools`/`removed_tools` replay L110,417,516) | ~280 |
| **`frontend/` (shared)** | `include/pike/frontend/SessionChannel.hpp` (`OAuthPromptCallback`, `ToolFlags::no_mcp`, `Options::async_mcp_startup`); `src/frontend/SessionChannel.cpp` (`SessionMcpAttachment` ownership, `StartInitialMcp` L441-470, `SessionChannel::Open` MCP wiring L1462-1493) | ~95 |
| **`tui/` (shared)** | `src/tui/SelectorOverlays.cpp` (`McpExposureNext`/`McpStateToken` L330-345, `/mcp` overlay L1079-1237); `src/tui/OverlayController.hpp/.cpp` (`OverlayKind::kMcp`, `McpOverlayState`); `src/tui/StartupHeader.cpp` (`AppendMcpSection` L289-342); `src/tui/TuiCommands.cpp` (`/mcp` L904-912, `HandleMcpSubcommand` L1025-1073, `OpenMcpOverlay` L1883-1885); `src/tui/TuiController.hpp/.cpp` (`ShowOAuthPrompt` L329-342, `HandleMcpStateUpdated` L584-605, `oauth_blocked_*`); `src/tui/TuiApp.cpp` (`async_mcp_startup` + OAuth stderr fallback L1093-1120); `src/tui/ToolRenderers.cpp` (`RenderToolSearchCard` L1351-1369); `src/tui/BuiltinToolCall.cpp` (`ToolSearchCallWire` L71,228); `src/tui/TreeOverlay.cpp` (L143-150); `src/tui/Completion.cpp` (`/mcp` entry) | ~450 |
| **`cli/` & `app/` (shared)** | `include/pike/cli/CliApp.hpp` (`CliAction::kMcp`, `mcp_args`); `src/cli/CliApp.cpp` (`--no-mcp`, `--no-builtin-tools`, `mcp` subcommand routing & help L248-252,461,831,856-857,951); `src/cli/PrintMode.cpp` (L234) & `src/cli/JsonEventStream.cpp` (L667) (`McpStateUpdated`); `src/app/main.cpp` (L3,122-128) | ~40 |
| **`config/` (shared)** | `include/pike/config/AgentPaths.hpp/.cpp` (`UserMcpConfigPath`, `ProjectMcpConfigPath`, `McpCredentialsPath`); `include/pike/config/ContextFiles.hpp/.cpp` (`has_mcp_tools`, `mcp_servers_section`, `<mcp_servers>` prompt tag); `src/config/ProjectTrust.cpp` (`"mcp.json"` L34) | ~25 |
| **Subtotal Inline** | **28 shared files** | **~1,230** |

**Grand Total MCP Footprint:** `9,122` (dedicated) + `680` (MCP-only adjacent: 541 BM25 + 139 `Sha256`) + `~1,230` (inline cross-layer) = **~11,032 LOC (~11.0% of Pike's 100,222 LOC production codebase)**.

*(Note on `tests/`: removing MCP also drops **2,442 LOC** of MCP-specific tests/fixtures — `McpConfigTest.cpp` 329, `McpHostTest.cpp` 323, `McpCommandTest.cpp` 147, `SessionMcpAttachmentTest.cpp` 177, `FakeMcpServer.cpp` 342, `FakeMcpHttpServer.cpp` 368, `McpHttpFixtures.hpp` 756 — plus two CMake fixture targets in `CMakeLists.txt:116-120`.)*

---

## 3. Side-by-Side Comparison: Option 1 (Full MCP Removal) vs Option 2 (Minimal Stdio-Only `MCP Peer`)

Option 2 splits cleanly into **Option 2a** (strict minimal stdio `MCP Peer`: direct-only tool registration at session open, no resources, no `tool_search`) and **Option 2b** (minimal stdio `MCP Peer` keeping `tool_search` deferred loading for large toolsets).

| Dimension | Current Baseline | Option 1: Full MCP Removal | Option 2a: Minimal Stdio `MCP Peer` (Direct-Only) | Option 2b: Minimal Stdio `MCP Peer` + `tool_search` |
|---|---:|---:|---:|---:|
| **Production LOC Retained (MCP + adjacent + inline)** | **~11,030** | **0** | **~1,450–1,650** | **~2,250–2,450** |
| **Production LOC Saved** | 0 | **~11,030 (100%)** | **~9,380–9,580 (~86%)** | **~8,580–8,780 (~79%)** |
| **Transports** | Stdio + Streamable-HTTP/SSE | None | Stdio only (`ProcDriver`) | Stdio only (`ProcDriver`) |
| **Auth / OAuth 2.0 / Loopback** | Full RFC 8252 + PKCE S256 + 0600 store (1,457 LOC) | Dropped | Dropped | Dropped |
| **`pike mcp` CLI (`McpCommand`)** | `list`/`add`/`remove`/`login`/`logout` (926 LOC) | Dropped | Dropped (users edit `mcp.json` directly) | Dropped |
| **TUI `/mcp` Overlay & Live Mgmt** | Overlay, `/mcp` subcommands, `McpRuntimePort`, `SessionMcpAttachment` (~1,700 LOC) | Dropped | Dropped (static load at `SessionChannel::Open`) | Dropped |
| **MCP Resources (`*_mcp_resource*`)** | 3 dynamic tools + fan-out + UI filter (~450 LOC) | Dropped | Dropped (tools only) | Dropped (tools only) |
| **Config (`McpConfig`)** | Read + Write CRUD + project override-only merge + HTTP/OAuth wire (1,332 LOC) | Dropped | Read-only stdio `mcp.json` loader (`command`, `args`, `env`, `cwd`, `timeout`; ~180 LOC) | Read-only stdio `mcp.json` loader + `exposure` field (~220 LOC) |
| **`McpProtocol` + `McpPeer` + `McpStdioClient`** | 2,428 LOC (dual-transport seam, 2 violation policies, resources) | Dropped | Collapsed single-transport stdio peer + tool JSON-RPC (~1,000 LOC: protocol ~420, peer ~200, stdio ~380) | Same (~1,000 LOC) |
| **`McpHost` + `McpToolSource`** | 1,586 LOC (reconnect, disable, exposure, snapshots, resources) | Dropped | Thin startup-only host + `RegisterMcpTools` (~200–250 LOC; replace `Sha256` suffix with FNV-1a or drop `Sha256`) | Same + `ToolExposure` (~280 LOC) |
| **`ToolSearchRanker` + `Sha256`** | 680 LOC (541 BM25 + 139 `Sha256`) | Dropped (move 27-LOC `MatchesToolPattern` to `ToolPipeline.cpp`) | Dropped | Keeps `ToolSearchRanker` (541 LOC); drops `Sha256` |

### Architectural Ripple Effects (`Tool Exposure`, `Runtime Context Delta`, `Tool Pipeline`)

1. **`Tool Exposure` (`include/pike/tools/ToolPipeline.hpp:34-39`):**
   - Currently has 4 enum values: `kDirect`, `kDeferred`, `kHidden`, `kModelOnly`.
   - Every single core built-in tool (`read`, `bash`, `bash_stop`, `edit`, `write`, `grep`, `find`, `ls`) is hardcoded `kDirect` (`ToolWireSchemas.cpp:607-721`). `kModelOnly` exists solely for `tool_search`, and `kDeferred`/`kHidden` exist solely for MCP servers.
   - **Under Option 1 or Option 2a:** `ToolExposure` disappears completely from `ToolPipeline.hpp` and `GLOSSARY.md`.
   - **Under Option 2b:** `ToolExposure` stays (can drop `kHidden` if `/mcp` is gone).

2. **`Runtime Context Delta` (`include/pike/session/ConversationRecord.hpp:47-58`):**
   - Primary source reveals **three** distinct producers of `RuntimeContextDeltaRecord` (not just MCP):
     1. `"tool_search"` (`src/session/PromptRun.cpp:1329`) — promotes deferred MCP tools (`added_tools`/`removed_tools`).
     2. `"resources_reload"` (`src/session/PromptRun.cpp:874`) — `/reload` injecting updated system prompt sections (`content`) and any tool changes from MCP reload.
     3. `"background_job_completed"` (`src/session/PromptRun.cpp:1138`) — ADR-0010 synthetic wakeup notification carrying completed `Background Job` output.
   - **Under Option 1 or Option 2a:** `RuntimeContextDeltaRecord` itself still serves `/reload` (if kept) and `Background Job` wakeups (if ADR-0010 background jobs are kept), **but** `added_tools` and `removed_tools` tool-schema mutation become completely unnecessary because the tool set is frozen at `Session Genesis`! This deletes `SessionCoordinator::Impl::SyncPromotedTools` (`SessionCoordinator.cpp:515-531`), `SetToolsActivatedObserver` (`SessionCoordinator.cpp:369-378`), `PromptRun` `tool_search` delta emission (`PromptRun.cpp:1326-1340`), and `ContextCompiler` tool-list delta replay (`ContextCompiler.cpp:110,417,516`) — saving ~120 LOC of subtle branch-replay logic in `pike_session`.

3. **`Tool Pipeline` (`include/pike/tools/ToolPipeline.hpp`, `src/tools/ToolPipeline.cpp`):**
   - **Under Option 1:** Removes the entire dynamic tool subsystem (`DynamicTool`, `DynamicToolResult`, `ToolNamespace`, `RegisterTool`/`UnregisterTool`/`UpdateToolExposure`, `ActivateTools`/`SyncPromotedTools`/`ApplyMcpAutoActivation`, `ExecuteToolSearch`, `RunDynamicTool`, `ToolsActivatedObserver`, `ValidateDynamicArgumentsJson`, `ValidateDynamicParametersSchema`, `IsMcpToolName`) — **~340 LOC** removed from `ToolPipeline.*` + `ToolWireSchemas.*`. `ToolPipeline` becomes a clean, static, closed-set built-in executor.
   - **Under Option 2a:** Keeps only a minimal `RegisterTool`/`RunDynamicTool` seam (~90 LOC) and drops `ToolExposure`, `ToolNamespace`, `UpdateToolExposure`, `ActivateTools`, `SyncPromotedTools`, `ApplyMcpAutoActivation`, `ExecuteToolSearch`, and `ToolsActivatedObserver` (~250 LOC saved in `ToolPipeline.*`/`ToolWireSchemas.*`).
   - **Secondary benefit across both Option 1 & Option 2:** Eliminates `SessionChannel`'s `async_mcp_startup` race machinery (`PendingStartup`, `StartupWaiter`, `WatchStartup`, `McpStateUpdated`, `McpRuntimePort`) and `ProjectTrust`'s `"mcp.json"` gating complexity (Option 1 removes `"mcp.json"` from `ProjectTrust.cpp:34`; Option 2 keeps the 1-line `project_trusted` check when loading `<cwd>/.pike/mcp.json`).

---

## 4. Built-in Tools File-by-File Inventory (36 files, 14,052 LOC)

Every non-MCP file in `src/tools/` and `include/pike/tools/`, classified into **User-Facing Feature**, **Self-Rolled Infrastructure**, and **Shallow Glue / Boilerplate** (estimates summed to exact file LOC):

| Group | File | LOC | Feature | Self-Rolled Infra | Glue / Boilerplate | Key Symbols & Audit Findings |
|---|---|---:|---:|---:|---:|---|
| **Pipeline** | `include/pike/tools/ToolPipeline.hpp` | 287 | 140 | 0 | 147 | Public facade; ~90 LOC MCP/dynamic/`ToolExposure` surface; ~57 LOC `BackgroundJob` forwarding; `StartBatch` + `Cancel(OpId)` have **zero production callers** (`PromptRun.cpp:1362` uses `ExecuteBatch`). |
| **Pipeline** | `src/tools/ToolPipelineImpl.hpp` | 125 | 25 | 0 | 100 | Pimpl declaration mirroring `ToolPipeline` methods. |
| **Pipeline** | `src/tools/ToolPipeline.cpp` | 1,557 | 580 | 320 | 657 | Stage 1-4 batch engine + `WhenAll` read-wave scheduling (~380); `AsyncToolAwaiter` (140, duplicates `StopJobAwaiter` & `OpAwaiter`); `ExecuteToolSearch` + `DynamicTool` + `ToolExposure` (~220); `ResolveCliToolsAllowlist`/`RecomputeActiveTools`/`ResolveDefaultTools` (~200); Pimpl forwarding & `StartBatch` legacy wrapper (~270). |
| **Schemas** | `src/tools/ToolWireSchemas.hpp` | 116 | 45 | 0 | 71 | `ToolKind`, `ToolSpec`, `*Args` structs. |
| **Schemas** | `src/tools/ToolWireSchemas.cpp` | 926 | 320 | 295 | 311 | 10 Glaze `Wire Struct`s + compile-time `FieldTableLockedToStruct` + `BuildObjectSchema` reflection schema builder (~260 infra); hand-rolled `AppendJsonEscaped` (35, Glaze already exists); 9 `Validate*` functions (~210); `BuiltinToolSpecs` table (140). |
| **Spillover** | `src/tools/OutputSpillover.hpp` | 18 | 0 | 0 | 18 | Legacy spillover header. |
| **Spillover** | `src/tools/OutputSpillover.cpp` | 119 | 0 | 100 | 19 | **ONLY called by `grep` (`ToolPipeline.cpp:828`)**, which is `default_active = false` and already caps at 50KB! Redundant with `BashSpill`. |
| **Search Rank** | `src/tools/ToolSearchRanker.hpp` | 50 | 0 | 25 | 25 | MCP `tool_search` BM25 header + `MatchesToolPattern`. |
| **Search Rank** | `src/tools/ToolSearchRanker.cpp` | 518 | 0 | 491 | 27 | Self-rolled BM25 + stemmer + JSON Pointer `$ref` schema crawler (491 LOC, 100% MCP-only) + 27 LOC `MatchesToolPattern`. |
| **`read` (ADR-0009)** | `src/tools/ReadKernel.hpp` | 285 | 145 | 40 | 100 | `ReadWire`, `FileIdentity`, `PageStop`, `TextProjection`/`DirectoryProjection`/`ImageProjection`, 11 `ReadError` structs, `ByteSource` concept + type-erased `ByteSourceView` (~50 LOC). |
| **`read` (ADR-0009)** | `src/tools/ReadInternal.hpp` | 176 | 30 | 95 | 51 | `PageHasher` (FNV-1a+Murmur, unused outside `read`), endian readers (`ReadU16/U24/U32`), `DecodeState`. |
| **`read` (ADR-0009)** | `src/tools/ReadAcquire.cpp` | 659 | 310 | 230 | 119 | `AcquireTarget` (`O_NONBLOCK` + `fstat`, ~100); `OsDirectorySource` + `ProjectDirectory` (~210); `Read Path Recovery` (`EditDistance` + `CanonicalizeFilename` + `RecoverNotFoundInParent`, ~175); orchestration (`ReadFromPath`/`ReadFromByteSourceImpl`, ~174). |
| **`read` (ADR-0009)** | `src/tools/ReadMedia.cpp` | 633 | 170 | 395 | 68 | 24-format `DetectBinaryMagic` table (~80); UTF-16 BOM + alternating-NUL heuristic (`DetectUtf16`, ~65); full structural `ValidatePng`/`ValidateJpeg`+`SkipJpegEntropy`/`ValidateGif`/`ValidateWebp`+`BestEffortDims` (~290); `BuildResizeHint` shell-quoting (~30); `ProjectImage` mutation-retry loop (~168). |
| **`read` (ADR-0009)** | `src/tools/ReadRender.cpp` | 589 | 265 | 0 | 324 | `RenderModelView` + headers/footers (~265); **`RenderStructuredJson` + 3 wire structs (`TextStructuredWire`, `DirectoryStructuredWire`, `ImageStructuredWire`) (~185 LOC — ZERO production consumers!)**; 11-variant `RenderReadError` (~85); enum tables (~54). |
| **`read` (ADR-0009)** | `src/tools/ReadText.cpp` | 933 | 350 | 485 | 98 | Streaming UTF-8 DFA + UTF-16LE/BE surrogate decoder (`DecodeChunk`, ~175); CJK `TokenQuarters` (~40); `LineCountCursor` + `CountTotalLines`/`CountRemainingLines` (~135); `LocateLargeFileTail` + `ProjectLargeFileTail` reverse scanner (~215); `ProjectionState` + `PastEofKind::kTailFallback` (~368). |
| **`bash` (ADR-0010)** | `include/pike/tools/BackgroundJob.hpp` | 53 | 53 | 0 | 0 | `BackgroundJobSnapshot`, `BackgroundJobSummary`, `BackgroundJobCompleted`. |
| **`bash` (ADR-0010)** | `include/pike/tools/BashDetailsWire.hpp` | 55 | 40 | 0 | 15 | `BashDetailsWire` (actively consumed by `src/tui/ToolRenderers.cpp:1147` `RenderBashCard`). |
| **`bash` (ADR-0010)** | `src/tools/BashKernelTypes.hpp` | 146 | 85 | 0 | 61 | `BashWire`, `BashStopWire`, 7-variant `ExecutionStop`, `BashRequest`/`BashOutputSummary`/`BashOutcome`. |
| **`bash` (ADR-0010)** | `src/tools/BashPrepare.hpp` | 38 | 15 | 0 | 23 | Prepare declarations. |
| **`bash` (ADR-0010)** | `src/tools/BashPrepare.cpp` | 421 | 155 | 165 | 101 | Shell resolution + 15 hardened env defaults (~150); **cosmetic `StripLeadingWorkspaceCdForDisplay` shell lexer (`ParseLiteralCdTarget`, `MatchLeadingCdAnd`, ~165 LOC)**; timeout clamping (`PrepareBashRequest`, ~106). |
| **`bash` (ADR-0010)** | `src/tools/BashSanitizer.hpp` | 79 | 20 | 35 | 24 | `BashSanitizer` state-machine header. |
| **`bash` (ADR-0010)** | `src/tools/BashSanitizer.cpp` | 229 | 60 | 169 | 0 | Streaming ANSI CSI/OSC/ESC + `\r` overwrite collapse + NUL binary gate (reuses `read_kernel::DecodeChunk`). |
| **`bash` (ADR-0010)** | `src/tools/BashSpill.hpp` | 215 | 40 | 95 | 80 | `RollingSpillSink` & `OutputShaper` headers. |
| **`bash` (ADR-0010)** | `src/tools/BashSpill.cpp` | 1,020 | 150 | 780 | 90 | `RollingSpillSink` (`copy_file_range` + `pread`/`write` fallback + line-aligned `AlignHeadEnd`/`AlignTailStart` + atomic sibling `rename()`, ~445 LOC) + `OutputShaper` (pre-overflow + 1/8 head + 7/8 tail + single-mega-line rolling suffix fallback, ~575 LOC). |
| **`bash` (ADR-0010)** | `src/tools/BashRender.hpp` | 43 | 15 | 0 | 28 | Render declarations. |
| **`bash` (ADR-0010)** | `src/tools/BashRender.cpp` | 432 | 210 | 50 | 172 | `SignalName` 21-signal switch (48 LOC), `ExecutionStop` mapping & rendering, `BuildDetailsWire`, `RenderBashStopToolOutcome`. |
| **`bash` (ADR-0010)** | `src/tools/BashExecutor.hpp` | 153 | 60 | 0 | 93 | `BashExecutor` class header. |
| **`bash` (ADR-0010)** | `src/tools/BashExecutor.cpp` | 943 | 420 | 190 | 333 | Foreground + detached `Background Job` lifecycle (`Execution` struct, 3 timers, `HandleDetachWindowExpired`, `CompleteForeground`/`CompleteDetached`, `StartStopJob`/`StopJob`/`StopAllJobs`/`TerminateAllForTeardown`, `StopJobAwaiter` 90 LOC). |
| **File I/O** | `src/tools/BuiltinFileTools.hpp` | 59 | 20 | 0 | 39 | `DeviceInode`, `ValidatedCall`, `ExecuteRead`/`Write`/`Edit`. |
| **File I/O** | `src/tools/BuiltinFileTools.cpp` | 509 | 125 | 260 | 124 | `ExecuteRead` adapter (55); `ExecuteWrite`/`Edit` (60); **`OpenRegularFile` + `ReadWholeFile` + `WriteWholeFile` + `CreateParentDirs` + `ResolveSymlinkChainForWrite` + `DeviceInode` TOCTOU ceremony (~380 LOC — duplicates `pike::WriteFileAtomically`, `pike::ReadFileToString`, and `fs::create_directories`!)**. |
| **Edit Match** | `src/tools/EditMatch.hpp` | 31 | 15 | 0 | 16 | `EditPlan`, `BuildEditPlan`. |
| **Edit Match** | `src/tools/EditMatch.cpp` | 590 | 320 | 190 | 80 | Multi-edit uniqueness/overlap checks (~180); `Fuzzy Match` Unicode folding + trailing-WS trim + whole-line widening (~240); CRLF offset-map preservation (`CrlfPositions`/`ToOriginalOffset`/`ApplyReplacementsToOriginal`, ~120); error messages (~50). |
| **Diff** | `src/tools/UnifiedDiff.hpp` | 31 | 10 | 0 | 21 | `UnifiedDiffOptions`, `MakeUnifiedDiff`. |
| **Diff** | `src/tools/UnifiedDiff.cpp` | 625 | 70 | 535 | 20 | **Self-rolled linear-space bidirectional Myers diff + FNV-1a hashing + `SlideRuns` blank-line heuristic**, ONLY called by `ExecuteEdit` (`BuiltinFileTools.cpp:500`), where exact edit spans are already known. |
| **Search Tools** | `src/tools/BuiltinSearchTools.hpp` | 98 | 30 | 20 | 48 | `grep`/`find`/`ls` params + `TruncateHead`/`TruncateLine`/`FormatSize`. |
| **Search Tools** | `src/tools/BuiltinSearchTools.cpp` | 1,291 | 440 | 570 | 281 | **All 3 tools (`grep`, `find`, `ls`) are `default_active = false`.** `ls` (~90, duplicates `read` dir projection); `rg --json` runner + Glaze parser (~260); `fd` runner (~170); pure-C++ `FallbackGrep` (literal-only, no regex!) + `FallbackFind` + DP `MatchGlobSimple` (~320); `TruncateHead`/`FormatSize`/`FallbackAsyncState` (~250, duplicates `ToolPipeline` offload & `ReadText`/`BashSpill` formatting). |
| **TOTAL BUILT-IN** | **36 files** | **14,052** | **4,733 (33.7%)** | **5,535 (39.4%)** | **3,784 (26.9%)** | **66.3% of built-in tools LOC is self-rolled infra or glue!** |

---

## 5. Ranked Built-in Tool Cut & Deepening Levers (for Ticket `#61`)

Ranked by **LOC saved per unit of agent-ergonomics cost** (highest ROI first):

### Lever 1: Remove non-default `grep`, `find`, `ls` + `OutputSpillover`
- **Target:** `BuiltinSearchTools.hpp/.cpp` (1,389), `OutputSpillover.hpp/.cpp` (137), search cases/wires in `ToolWireSchemas.cpp` (~135) & `ToolPipeline.cpp` (~85), plus TUI `RenderGrepCard`/`RenderFindCard`/`RenderLsCard` (~120).
- **Estimated Savings:** **~1,750 LOC in `tools/`** (+ ~120 LOC in `tui/` = **~1,870 LOC total**).
- **Rationale:** All three tools are already `default_active = false` (`ToolWireSchemas.cpp:390-393, 683-721`). Default Pike sessions already use `read` for directories (ADR-0009) and `bash` (`rg`/`fd`/`find`) for search. `OutputSpillover` has literally one caller (`grep` at `ToolPipeline.cpp:828`) and duplicates `BashSpill`.
- **Agent-Ergonomics Trade-off:** **Near-zero** for default sessions; removes `--tools grep,find,ls` opt-in. *(Fallback partial option: drop `ls`, `OutputSpillover`, and pure-C++ `FallbackGrep`/`FallbackFind`/`MatchGlobSimple`, keeping thin `rg`/`fd` wrappers → saves ~850 LOC.)*

### Lever 2: Replace Myers `UnifiedDiff` engine with span-based hunk diff
- **Target:** `src/tools/UnifiedDiff.hpp/.cpp` (656 LOC) + `EditPlan` (`src/tools/EditMatch.hpp/.cpp`).
- **Estimated Savings:** **~500–530 LOC** (replaces 656 LOC Myers engine with ~120–150 LOC hunk formatter).
- **Rationale:** `MakeUnifiedDiff` has a single caller (`BuiltinFileTools.cpp:500`), where `EditMatch.cpp` already computed the exact non-overlapping replacement offsets and line spans. Trimming common leading/trailing lines around each replacement, emitting 3 lines of surrounding context, and merging overlapping context windows produces valid standard unified diff (`--- a/`, `+++ b/`, `@@ ... @@`) directly compatible with TUI `RenderEditCard` (`src/tui/ToolRenderers.cpp:1003`).
- **Agent-Ergonomics Trade-off:** **Negligible.** Only large multi-line `old_text`→`new_text` blocks that leave interior lines unchanged display as one `-`/`+` block instead of split sub-hunks.

### Lever 3: Deduplicate `BuiltinFileTools.cpp` & `ToolPipeline.cpp` infrastructure
- **Target:**
  1. `BuiltinFileTools.cpp` (509 → ~180 LOC): replace hand-rolled `CreateParentDirs` and `WriteWholeFile` (153 LOC) with `pike::WriteFileAtomically` (`include/pike/support/FileUtils.hpp:40`, extending it with optional preserve-mode if needed) and `pike::ReadFileToString`; drop `DeviceInode` two-stage TOCTOU authorization ceremony (leftover from removed `PathPolicy::ConfinedToRoot`) → **saves ~320 LOC**.
  2. `ToolPipeline.cpp` & `ToolWireSchemas.cpp`: delete zero-production-caller `ToolPipeline::StartBatch` & `Cancel(OpId)` (~100 LOC; update test helper `ExecuteBatchSync` to wrap `ExecuteBatch`), consolidate the 3 duplicated callback→coroutine awaiters (`AsyncToolAwaiter` 140 LOC in `ToolPipeline.cpp`, `StopJobAwaiter` 90 LOC in `BashExecutor.cpp`, `OpAwaiter` 65 LOC in `McpAsync.hpp`) into one shared `pike::support` helper (~150 LOC saved), replace hand-rolled `AppendJsonEscaped` with Glaze (~35 LOC), simplify `--tools` CLI modifier/glob resolver (~100 LOC) → **saves ~385 LOC**.
- **Estimated Savings:** **~650–700 LOC** (pure deepening / boilerplate elimination).
- **Agent-Ergonomics Trade-off:** **Zero.**

### Lever 4: Reopen ADR-0009 (`read` Stack — 3,275 LOC)
Two concrete scenarios for `#61`:

- **Scenario 4A (Prune zero-consumer & low-ROI complexity, preserve core ADR-0009 UX):**
  - Drop unused body-free `details_json` (`RenderStructuredJson`, 3 `render_wire::*` structs, `PageHasher`, `page_hash` — **zero production consumers** outside `Read*.cpp`): **-250 LOC**.
  - Drop `Read Path Recovery` (`EditDistance`, `CanonicalizeFilename`, `RecoverNotFoundInParent` in `ReadAcquire.cpp:273-445`): **-190 LOC**.
  - Drop UTF-16LE/BE detection & streaming surrogate decoder (`ReadMedia.cpp:112-176`, `ReadText.cpp:101-172, 273-290, 346-350`; `edit`/`write` only support UTF-8 anyway): **-200 LOC**.
  - Replace full structural PNG/JPEG/GIF/WebP parsers (`ValidatePng`/`ValidateJpeg`+`SkipJpegEntropy`/`ValidateGif`/`ValidateWebp`, ~290 LOC) with magic + header-dimension + size-cap + trailer check (~70 LOC): **-220 LOC**.
  - Remove `ByteSource` concept / `ByteSourceView` type-erasure indirection (use `UniqueFd` directly; tests use real `TempDir` files per ADR-0011): **-80 LOC**.
  - **Scenario 4A Savings:** **~940 LOC** (`read`: 3,275 → ~2,335 LOC).
  - **Trade-off:** Low. Retains literal `{line}→` framing, directory reading, negative-offset tail reads, CJK-fair budget, `O_NONBLOCK` FIFO/device guard, and fail-closed image gate.

- **Scenario 4B (Supersede ADR-0009 aggressively — Lean Literal `read`):**
  - Everything in 4A, PLUS:
  - Drop large-file reverse tail scan (`LocateLargeFileTail`/`ProjectLargeFileTail`, ~215 LOC) and `PastEofKind::kTailFallback` (~60 LOC; return clear EOF error with total line count on small files).
  - Replace dual CJK quarter-token + char + line + per-line soft-cap budget with simple `max_lines` + `max_chars` (UTF-8 codepoint count) + per-line cap (~150 LOC saved).
  - Collapse 24-format `DetectBinaryMagic` table to 4 image magics + NUL/control-byte check (~80 LOC saved).
  - Collapse 6 files (`ReadKernel.hpp`, `ReadInternal.hpp`, `ReadAcquire.cpp`, `ReadMedia.cpp`, `ReadRender.cpp`, `ReadText.cpp`) into 2 files (`ReadTool.hpp/.cpp`), removing inter-stage DTOs and 11-variant `ReadError` ceremony (~450 LOC saved).
  - **Scenario 4B Savings:** **~2,100 LOC** (`read`: 3,275 → **~1,150 LOC**).
  - **Trade-off:** Moderate. Models use `bash` (`tail -n`) for tail reads on >4 MiB files and see generic `binary file` instead of `elf`/`pdf`/`sqlite`; CJK files remain char-capped (fair vs byte cap) without quarter-token weighting. Keeps literal `{line}→`, directory pagination, `O_NONBLOCK` special-file protection, UTF-8 sanitization, and fail-closed image gate.

### Lever 5: Reopen ADR-0010 (`bash` Stack — 3,827 LOC in `tools/` + ~400 LOC cross-layer)
Two concrete scenarios for `#61`:

- **Scenario 5A (Keep `Background Job`s, cut over-engineered internals):**
  - Replace `RollingSpillSink` 32 MiB atomic sibling `copy_file_range` compaction (`BashSpill.cpp:62-236, 364-446`, ~330 LOC) with a simple bounded append-to-file spill (cap at e.g. 16 MiB and append `[spill cap reached]` footer without killing the process): **-300 LOC**.
  - Simplify `OutputShaper` (`BashSpill.cpp:458-1018`, ~575 LOC) from dual pre/post-overflow + 1/8 head + 7/8 tail + single-mega-line rolling suffix state machine into a single bounded head+tail line deque + single mega-line slice: **-320 LOC**.
  - Remove cosmetic `StripLeadingWorkspaceCdForDisplay` shell lexer (`BashPrepare.cpp:108-257, 349-359`): **-165 LOC**.
  - Simplify `BashRender.cpp` (replace 21-case `SignalName` switch with `sigabbrev_np` on Linux/glibc; streamline `ExecutionStop` mapping): **-100 LOC**.
  - **Scenario 5A Savings:** **~885 LOC** (`bash`: 3,827 → ~2,940 LOC).
  - **Trade-off:** Low. Preserves auto-backgrounding, `bash_stop`, streaming sanitization, live `read`-inspectable spill logs, and `BashDetailsWire` TUI cards; only loses infinite-output >32 MiB middle-elided spill compaction and cosmetic `cd <root> &&` hiding.

- **Scenario 5B (Drop `Background Job`s & `bash_stop` — Foreground-Only Stateless `bash`):**
  - Everything in 5A, PLUS:
  - Drop `BackgroundJob.hpp` (53 LOC), `bash_stop` wire/schema/rendering (~90 LOC), detached lifecycle in `BashExecutor.cpp` (`running_jobs_`, `finished_jobs_`, `StopWaiter`, `StopJobAwaiter`, `HandleDetachWindowExpired`, `CompleteDetached`, `StartStopJob`/`StopJob`/`StopAllJobs`/`TerminateAllForTeardown`, ~620 LOC), `ToolPipeline` background-job observers/methods (~95 LOC), and **~400 LOC** cross-layer `Background Job` / `Settled`-vs-`Quiescent` / synthetic wakeup code across `SessionCoordinator`, `ReadModel`, `SessionCommand`, `SessionLifecycleOps`, `RpcMode`, `JsonEventStream`, and `TUI`.
  - **Scenario 5B Savings:** **~2,550 LOC in `tools/`** + **~400 LOC cross-layer** = **~2,950 LOC total** (`bash` in `tools/`: 3,827 → **~1,275 LOC**).
  - **Trade-off:** **High** for interactive dev workflows (long builds still run synchronously with explicit `timeout` up to 1800s and clean ADR-0003 `Interrupt`, but agents cannot spawn a background dev server or overlap a 5-minute build with file reads).

### Lever 6 (Optional): Drop `Fuzzy Match` in `EditMatch.cpp` (621 LOC)
- **Target:** `FoldCodePoint`, `TrimTrailingWhitespace`, `WidenReplacementsToLines`, `LineSpans`, `ReplacementLineRange`, `NormalizeForFuzzyMatch` (`src/tools/EditMatch.cpp:35-230, 434-459, 487-560`).
- **Estimated Savings:** **~250 LOC** (`EditMatch.cpp`: 590 → ~340 LOC).
- **Trade-off:** Moderate-to-High relative to small LOC gain (~250 LOC). `Fuzzy Match` directly prevents failed-edit retry loops caused by LLM trailing-whitespace or smart-quote drift. **Recommendation: keep `Fuzzy Match`** unless final budget allocation (`#64`) needs the last few hundred lines.

---

## 6. Combined Budget Scenarios Summary (Feeds `#60`, `#61`, `#64`)

| Scenario | MCP Choice (`#60`) | Built-in Choice (`#61`) | Tools + Cross-Layer LOC Saved | Remaining `tools/` LOC (from 21,469) |
|---|---|---|---:|---:|
| **A. Balanced (Keep Stdio MCP + Bg Bash)** | Option 2a (Stdio Direct-Only) | Levers 1 + 2 + 3 + 4A + 5A | **~14,300 LOC** *(~11,500 in `tools/` + ~2,800 cross-layer)* | **~9,980 LOC** |
| **B. Lean Core (Drop MCP, Keep Bg Bash)** | Option 1 (Full Removal) | Levers 1 + 2 + 3 + 4B + 5A | **~17,000 LOC** *(~14,150 in `tools/` + ~2,850 cross-layer)* | **~7,320 LOC** |
| **C. Max Cut (Drop MCP + Lean Read + Sync Bash)** | Option 1 (Full Removal) | Levers 1 + 2 + 3 + 4B + 5B | **~19,100 LOC** *(~15,820 in `tools/` + ~3,250 cross-layer)* | **~5,650 LOC** |

All three scenarios stay 100% compliant with `#54`'s hard red lines: single-threaded `EventLoop` + `Offload Pool` (ADR-0001), `Headless Core` / `Session Channel` / `Read Model` (ADR-0002 & ADR-0007), `Aborted` semantics (ADR-0003), `-fno-exceptions -fno-rtti`, `Wire Struct` SSOT (ADR-0005), and offline public-seam testing (ADR-0011).
