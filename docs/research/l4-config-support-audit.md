# L4 Research: Config Convergence and Support Infrastructure Audit

- **Ticket:** [#222](https://github.com/lanshengzhi/pike/issues/222) (map [#217](https://github.com/lanshengzhi/pike/issues/217))
- **Commit audited:** `f00e9d0e` (`main`)
- **ADRs consulted:** `ADR-0012` (Session Settings Precedence), `ADR-0013` (Lifecycle Hooks), `ADR-0014` (Align with Pi in Behaviour, Not in Layering), `ADR-0015` (Provider Credential Order)
- **Domain glossary:** `GLOSSARY.md`
- **Architecture rules:** `scripts/check_architecture_rules.py`

## Executive Summary

Pike's two foundation layers total **21,789 lines** across **73 files**:

| Layer | Public Headers | Header LOC | Private/Impl Files | Impl LOC | Total LOC |
| --- | ---: | ---: | ---: | ---: | ---: |
| `support` | 32 | 5,831 | 25 | 9,587 | 15,418 |
| `config` | 10 | 1,547 | 6 | 4,824 | 6,371 |
| **Total** | **42** | **7,378** | **31** | **14,411** | **21,789** |

Neither layer contains a `P0` runtime defect, and the mechanical DAG (`support` → `config` → `ai` → `tools` → `session` → `frontend` → `{agents→cli, tui}` → `app`) is strictly enforced by `scripts/check_architecture_rules.py`. However, both layers show meaningful **boundary drift, duplication, and convergence gaps** when compared against a zero-debt foundation:

- **Top `P1` findings (9):**
  1. **`support` has absorbed domain/feature modules** (`MediaBlobStore.hpp` with ADR-0009 attachment constants and `AttachmentInput`, `ImageUtils.hpp` prompt-note formatting, `ProcDriver.cpp` bash-hang `/proc/<pid>/wchan` heuristic, `FileUtils.hpp::InspectWorkspaceSnapshot`, and domain `ErrorCode` values including dead `kDatabaseError`).
  2. **No single process-env/config convergence point:** `src/app/main.cpp:154-157` mutates process env via `::setenv()` as an implicit global bus; `PIKE_WORKSPACE`, `PIKE_OFFLINE`, `PIKE_PROVIDER`, `PIKE_MCP_CONFIG`, `PIKE_SESSION_DIR`, and `HOME` are re-read across upper layers; user `config.json` is parsed **3 times on startup** (`main.cpp:118` + twice in `ResourceLoader::Reload()` at `Resources.cpp:1627,1638`).
  3. **`UpdateUserSettings` is unlocked** (`src/config/Settings.cpp:1072-1117`), unlike `ProjectTrustStore` and `ProviderCredentialStore`, allowing lost-update races across concurrent processes (e.g., daemon + CLI/TUI).
  4. **Unit mismatch bug in `ImageUtils.cpp:364-368`:** `kMaxInlineBytes = 4500 * 1024` (the base64 cap in `ImageResizeOptions::max_base64_bytes`) is compared directly against raw decoded `byte_size`.
  5. **Duplicated path/tilde/BOM/string/env-interpolation helpers** across `PathUtils.cpp`, `AgentPaths.cpp`, `ConfigStores.cpp`, `HooksConfig.cpp`, `Settings.cpp`, `Resources.cpp`, `MediaBlobStore.cpp`, and `src/tools/McpConfig.cpp` — including reimplementing helpers that already exist in `StringUtils.hpp`.
  6. **`CancelSlot.hpp` duplicates `ActiveTaskSlot.hpp`** with weaker safety (no destructor auto-cancel, no `LifetimeOwner`/`WeakHandle`), used in only one owner (`TuiController`).
  7. **`ZlibDecompress` piggybacks inside `src/support/ImageResize.cpp:695-714`** (reusing `stbi_zlib_decode_malloc`), coupling HTML export and the codemode worker to the image-resizing TU excluded from unity builds.
  8. **Oversized `config` god-headers & god-files:** `Settings.hpp`/`Settings.cpp` (346/1,120 LOC) bundles engine, provider-catalog, codemode, compaction, and TUI preferences plus a 30+ field flat `UserSettingsPatch`; `Resources.cpp` (1,778 LOC) mixes frontmatter parsing, git-worktree detection, `.gitignore` stacking, system-prompt authoring, skill/template/theme discovery, slash-command registration, and atomic reload orchestration.
  9. **Process-wide mutable command cache in `ConfigStores.cpp:656-658`** (`CommandValueCache()`) permanently caches failed (`std::nullopt`) `!command` secret lookups with no TTL or invalidation except explicit `ClearConfigValueCache()`.
- **Important hypothesis correction:** Contrary to the audit prompt's tentative suggestion, `src/support/HttpClient.cpp` does **not** implement proxy or HTTP authentication policy. Proxy injection lives in `src/app/main.cpp:103-123` (`::setenv("ALL_PROXY", ...)`), and `HttpClient.cpp` only redacts credential headers (`authorization`, `proxy-authorization`, etc.) in `PIKE_TRACE` logs (`HttpClient.cpp:164-174`).

Per `ADR-0014` ("Align with Pi in Behaviour, Not in Layering"), recommendations below target concrete defects and ownership seams inside Pike's single-binary layout (`include/pike/<layer>/` and `include/pike/<layer>/internal/`), not gratuitous package splits.

---

## Severity Legend

| Rating | Meaning |
| --- | --- |
| `P0` | Active crash, security hole, data corruption, or broken invariant in production paths. |
| `P1` | Concrete bug, race, significant layer leak, convergence failure, or high-cost duplication/decay risk worth fixing before further growth. |
| `P2` | Moderate hygiene, maintainability, or minor consistency issue; fix opportunistically or alongside adjacent work. |
| `Trade-off` | Deliberate design choice with documented rationale and acceptable cost. |

---

## 1. Design Intent & Module Map

### 1.1 `config` layer (`include/pike/config/`, `src/config/`)

Design intent: XDG and project-local path resolution, **Project Trust**-gated loading of `config.json`, `hooks.json`, **Context Files**, **Skills**, **Prompt Templates**, themes, keybindings, **Provider Credential Store**, and declarative slash-command registry (`GLOSSARY.md`, `ADR-0012`, `ADR-0013`, `ADR-0015`). Depends only on `support`.

#### Public headers (`include/pike/config/`, 10 files, 1,547 LOC)

| Header | LOC | Fan-in (`src/`+`include/` files) | Responsibility |
| --- | ---: | ---: | --- |
| `AgentPaths.hpp` | 97 | 25 | `ExpandTilde`, `ResolvePath`, `CanonicalizePath`, `ResolveWorkspaceCandidatePath`, `IsPathWithin*`, XDG dir resolution, standard path builders |
| `Settings.hpp` | 346 | 17 | `Settings`, `LoadedSettings`, `UserSettingsPatch`, `TuiSettings`, `ProviderEndpointConfig`, `DeclaredModelConfig`, `CompactionSettings`, `RetrySettings`, `CodemodeSettings`, tool modifiers |
| `ProjectTrust.hpp` | 127 | 10 | `TrustDecision`, `ProjectTrustStore`, `DetectTrustRequiringProjectResources`, `ResolveProjectTrust` |
| `ContextFiles.hpp` | 135 | 9 | `DiscoverContextFiles`, `DiscoverSystemPromptFile`, `DiscoverAppendSystemPromptFile`, `ResolvePromptInput`, `BuildSystemPromptSections`, `BuildSkillCatalog`, `DiffSystemPromptSections` |
| `Skills.hpp` | 93 | 9 | `Skill`, `SkillEntry`, `LoadSkills`, `NormalizeSkillNames`, `EnabledSkills`, `FormatSkillEntry*`, `ExpandSkillBlock` |
| `Diagnostics.hpp` | 35 | 8 | `DiagnosticSeverity`, `ResourceCollision`, `ResourceDiagnostic` |
| `HooksConfig.hpp` | 271 | 7 | `HookSource`, `HookErrorPolicy`, `HookMatcher` (3-tier PCRE2/literal/wildcard), `HookSandboxConfig`, `HookDefinition`, `HooksConfig`, `HookEventSlot`, `LoadHooksConfig`, `JsonValueCodec<HookErrorPolicy>` |
| `ResourceLoader.hpp` | 185 | 7 | `GitIgnoreStack`, `ThemeResource`, `KeybindingsResource`, `SlashCommandDescriptor`, `BuildSlashCommandRegistry`, `ResourceSnapshot`, `ResourceLoader` |
| `PromptTemplates.hpp` | 63 | 5 | `PromptTemplate`, `ParseCommandArgs`, `SubstituteTemplateArgs`, `LoadPromptTemplates`, `ExpandPromptTemplate` |
| `ProviderCredentialStore.hpp` | 195 | 5 | `ProviderCredential`, `LockedCredentialStore`, `ProviderCredentialStore`, `ResolveConfigValue*`, `LookupCachedConfigCommand`, `ResolveConfigHeaders`, `ClearConfigValueCache` |

#### Private/implementation files (`src/config/`, 6 files, 4,824 LOC)

| File | LOC | Implements |
| --- | ---: | --- |
| `Resources.cpp` | 1,778 | `GitIgnoreStack`, `Frontmatter.hpp`, `ContextFiles`, system prompt builder, `Skills`, `PromptTemplates`, slash command registry, themes/keybindings, `ResourceLoader::Reload` |
| `ConfigStores.cpp` | 1,123 | `LockedJsonFileStore`, `ProjectTrustStore`, `ResolveProjectTrust`, `ProviderCredentialStore`, `LockedCredentialStore`, `$VAR`/`!command` resolution & cache |
| `Settings.cpp` | 1,120 | `JsonStruct`/`JsonValueCodec` specializations for `Settings`, validation/sanitization, merging, `LoadSettings`, `ApplyUserSettingsPatch`, `UpdateUserSettings` |
| `HooksConfig.cpp` | 533 | `HookMatcher`, `hooks.json` loader/merger, `HookEventSlots`, `EffectiveHookSandbox`, `JsonValueCodec<HookErrorPolicy>` |
| `AgentPaths.cpp` | 236 | `ExpandTilde`, `ResolvePath`, `CanonicalizePath`, `ResolveWorkspaceCandidatePath`, `IsPathWithin*`, `ResolveXdgDir`, path builders |
| `Frontmatter.hpp` | 34 | Private header: `StripUtf8Bom`, `NormalizeNewlines`, `ParsedFrontmatter`, `ParseFrontmatter`, `StripFrontmatter` |

### 1.2 `support` layer (`include/pike/support/`, `src/support/`)

Design intent: Zero-upper-dependency foundation providing single-threaded epoll reactor, lazy C++23 coroutines, `Result<T>`/`Error`, POSIX RAII handles, non-blocking subprocess & HTTP/SSE drivers, JSON DOM + declarative **Wire Struct** codec, string/UTF-8/path/glob/regex/crypto utilities.

#### Public headers (`include/pike/support/`, 32 files, 5,831 LOC)

| Header | LOC | Fan-in | Category | Notes |
| --- | ---: | ---: | --- | --- |
| `JsonCodec.hpp` | 1,215 | 30 | Serialization | **Largest header.** Template-heavy Wire Struct codec + JSON Schema generator |
| `Task.hpp` | 878 | 19 | Async | **2nd largest.** `Task<T>`, `Task<void>`, `Sleep`, `WhenAll`, `StartTask`, detached frame state |
| `Result.hpp` | 548 | 67 | Core | **3rd largest.** `ErrorCode`, `SourceLoc`, `Error`, `ErrorBuilder`, boxed `Result<T>`, `Result<void>`, `PIKE_TRY`/`PIKE_CO_TRY` |
| `Json.hpp` | 383 | 52 | Serialization | `Value`, `View`, `ArrayCursor`, `ObjectCursor`, `Doc`, `Writer` (hides `yyjson.h`) |
| `OffloadPool.hpp` | 267 | 8 | Async | `OffloadPool` (only TU allowed `<thread>`/`<mutex>`/`<condition_variable>`) + `ParallelWorkQueue` |
| `AsyncOpAwaiter.hpp` | 263 | 10 | Async | Generic `AsyncOpAwaiter` bridge from callback ops to `co_await` |
| `ProcDriver.hpp` | 252 | 15 | I/O | Non-blocking process-group driver, pidfd reap, Landlock/rlimit sandbox, `/proc/*/wchan` helper |
| `EventLoop.hpp` | 204 | 38 | Async | Single-threaded epoll + timerfd reactor, `OpId`, `AsyncOp`, `CallFrame`, `RunUntil` |
| `ActiveTaskSlot.hpp` | 170 | 6 | Async | RAII generation-keyed single-slot task/cancel guard with `LifetimeOwner` |
| `HttpClient.hpp` | 162 | 12 | I/O | libcurl multi-socket client + `PIKE_TRACE` recorder (hides `<curl/curl.h>`) |
| `PipeFramer.hpp` | 136 | 8 | I/O | Non-blocking newline/framed pipe reader/writer |
| `MediaBlobStore.hpp` | 131 | 15 | **Domain leak** | ADR-0009 limits, `MediaRef`, `AttachmentInput`, PDF page estimator, content-addressed blob store |
| `CancelToken.hpp` | 118 | 18 | Async | `CancelToken`, `CancelSource` |
| `ScopedLoopTimer.hpp` | 104 | 20 | Async | RAII `EventLoop` timer handle |
| `UniqueFd.hpp` | 93 | 33 | OS | `UniqueFd`, `UniqueFile`, `OpenFile`, `CloseFile`, `ReadFileToString` |
| `OAuthUtils.hpp` | 91 | 5 | **Mixed** | URL/query encoding + base64url + `getrandom` + PKCE + loopback HTTP socket/HTML helpers |
| `StringUtils.hpp` | 89 | 65 | Text | `kUtf8Bom`, `IsAsciiSpace`, `TrimAscii`, `ToLowerAscii`, `EqualsIgnoreCaseAscii`, `StripUtf8BomView`, `HexDigitValue`, `CountNewlinesFast` |
| `Regex.hpp` | 86 | 3 | Text | PCRE2 wrapper (used by `grep` and `HookMatcher`) |
| `LifetimeGuard.hpp` | 84 | 34 | Core | `LifetimeOwner<T>`, `WeakHandle<T>`, `PIKE_LIFETIMEBOUND` |
| `CancelSlot.hpp` | 80 | 1 | **Duplicate** | Non-RAII predecessor to `ActiveTaskSlot`; used only by `TuiController`/`TuiCommands` |
| `SseParser.hpp` | 78 | 4 | I/O | Incremental SSE stream parser |
| `ImageUtils.hpp` | 76 | 21 | **Mixed** | Magic-byte MIME detection, dimension parsing, `ResizeImageBytes`, `TranscodeImageToPng`, **plus generic `Base64Encode`/`Base64Decode`**, plus prompt note formatters |
| `FileUtils.hpp` | 72 | 19 | OS | `DirectoryOfPath`, `WriteAllFd`, `MakeDirectories`, `WriteFileAtomically`, `Verify/ReadSecureRegularFile`, **plus `InspectWorkspaceSnapshot`** |
| `Utf8.hpp` | 61 | 17 | Text | UTF-8 validation/sanitization helpers |
| `FileLock.hpp` | 42 | 4 | OS | Non-blocking `flock(2)` RAII wrapper |
| `PathUtils.hpp` | 36 | 8 | OS | `NormalizePathInput`, `ResolvePathToCwd`, `ResolvePathCandidates`, `ResolveBestPathToCwd` |
| `Glob.hpp` | 31 | 3 | Text | `MatchGlob`, `GitIgnoreRule`, `ParseGitIgnoreContent`, `MatchGitIgnoreRule` |
| `StrFormat.hpp` | 22 | 22 | Text | `StrCat`, `StrAppend`, `FormatFixed1`, `FormatGeneral*`, `FormatHex*` |
| `Sha256.hpp` | 16 | 5 | Crypto | FIPS 180-4 SHA-256 |
| `Zlib.hpp` | 16 | 3 | Compression | `ZlibDecompress` (implemented in `ImageResize.cpp`!) |
| `Overloaded.hpp` | 14 | 16 | Core | `std::visit` helper (allowlisted in `ORPHAN_PUBLIC_HEADER_ALLOWLIST`) |
| `Version.hpp` | 13 | 6 | Core | `pike::kVersion` SSOT wrapping `PIKE_VERSION_STRING` |

#### Implementation files (`src/support/`, 25 files, 9,587 LOC)

`Json.cpp` (1,668), `ProcDriver.cpp` (1,553), `HttpClient.cpp` (975), `ImageResize.cpp` (716, `SKIP_UNITY_BUILD_INCLUSION ON`), `MediaBlobStore.cpp` (568), `EventLoop.cpp` (462), `ImageUtils.cpp` (407), `OffloadPool.cpp` (399), `FileUtils.cpp` (345), `OAuthUtils.cpp` (328), `PathUtils.cpp` (301), `Result.cpp` (296), `Glob.cpp` (241), `Utf8.cpp` (224), `PipeFramer.cpp` (184), `SseParser.cpp` (156), `Regex.cpp` (136), `Sha256.cpp` (123), `ActiveTaskSlot.cpp` (109), `StrFormat.cpp` (88), `CancelToken.cpp` (82), `AsyncOpAwaiter.cpp` (78), `FileLock.cpp` (70), `UniqueFd.cpp` (43), `StringUtils.cpp` (35).

(Headers that are header-only: `CancelSlot.hpp`, `JsonCodec.hpp` [split impl in `Json.cpp`], `LifetimeGuard.hpp`, `Overloaded.hpp`, `ScopedLoopTimer.hpp`, `Task.hpp`, `Version.hpp`, `Zlib.hpp` [impl in `ImageResize.cpp`].)

---

## 2. Boundary Trade-offs & Leaks

### 2.1 Domain concepts absorbed into `support`

| Item | Location | Verdict | Evidence & Analysis |
| --- | --- | --- | --- |
| `MediaBlobStore`, `MediaRef`, `AttachmentInput`, ADR-0009 attachment constants, PDF page estimator | `include/pike/support/MediaBlobStore.hpp:16-129`, `src/support/MediaBlobStore.cpp` | **`P1`** | `GLOSSARY.md` places **Media Blob Store** under *Persistence, Projection, and Hosting* (`session`). Yet `support` owns ADR-0009 product limits (`kMaxImageAttachmentBytes`, `kMaxPdfAttachmentBytes`, `kMaxAttachmentsPerTurn`, `kMaxTotalImageBytesPerTurn`, `kMaxActivePdfPages`, `kMaxActiveBase64Bytes`), wire input `AttachmentInput` (comment literally references `startTurn`, `steerTurn`, `daemon_generate_text`), and a 260-LOC uncompressed PDF dictionary scanner (`MediaBlobStore.cpp:104-370`). Zero lower layers need this; it sits in `support` only because `ai`, `tools`, `session`, and `cli` all share `MediaRef` (15 includers). |
| `OAuthUtils` | `include/pike/support/OAuthUtils.hpp:1-91`, `src/support/OAuthUtils.cpp:1-328` | **`P2` / `Trade-off`** | Despite its domain-sounding name, most functions are actually **generic** primitives: RFC 3986 percent/query encoding (`UrlEncode`, `PercentDecode`, `ParseQueryParams/Pairs`), `Base64UrlEncode/Decode`, `FillRandomBytes`, `BindLoopbackListener`, and `FormatLoopbackHtmlResponse`. Only `GeneratePkcePair()` (`OAuthUtils.cpp:299-304`) and OAuth-specific error messages (`OAuthUtils.cpp:28,43,51,61,72,272,282`) are OAuth-domain. Both `ai/OAuthLogin.cpp` and `tools/McpOAuth.cpp` share these primitives, which justifies keeping them in `support` under `ADR-0014` — but renaming to `UrlUtils`/`NetUtils`/`CryptoRandom` would prevent the header from inviting more auth logic into `support`. |
| `ImageUtils` / `ImageResize` | `include/pike/support/ImageUtils.hpp:1-76`, `src/support/ImageUtils.cpp:1-407`, `src/support/ImageResize.cpp:1-716` | **`P1`** | Mixes three unrelated concerns in one header: (1) generic `Base64Encode`/`Base64Decode` (used by non-image callers like `OAuthUtils.cpp:3,234,260`), (2) binary image codec/dimension/resize utilities (`DetectSupportedImageMimeType`, `ParseImageDimensions`, `ResizeImageBytes`, `TranscodeImageToPng`), and (3) model-prompt formatting policy (`FormatImageReadNote`, `FormatResizedImageDimensionNote`, `ImageUtils.cpp:358-405`). Worse, `ZlibDecompress` lives inside `ImageResize.cpp:695-714`. |
| `HttpClient` proxy / auth behavior | `include/pike/support/HttpClient.hpp`, `src/support/HttpClient.cpp` | **`Trade-off` (hypothesis refuted)** | `HttpClient.cpp` contains **no** proxy resolution (`CURLOPT_PROXY`) and **no** HTTP auth (`CURLOPT_HTTPAUTH`/`CURLOPT_USERPWD`) logic. Proxy env injection is handled in `src/app/main.cpp:103-123` (`::setenv("ALL_PROXY", ...)`), relying implicitly on libcurl reading env vars. `HttpClient.cpp:164-174` only has `IsCredentialHeader()` to redact `authorization`, `proxy-authorization`, `x-api-key`, `cookie*`, `set-cookie*` in `PIKE_TRACE` output. **Minor leak:** `HttpClient` couples transport to `PIKE_TRACE` recording format (`PIKE_MOCK_SSE` v1 comments, `HttpClient.hpp:85-87`). |
| `ErrorCode` domain values | `include/pike/support/Result.hpp:15-39` | **`P2`** | `support` defines layer-specific codes: `kRateLimited`, `kContextLengthExceeded`, `kAuthError`, `kUpstreamServerError`, `kUpstreamBadRequest`, `kToolExecutionFailed`, `kToolValidationFailed`, `kDatabaseError`. Acceptable as a closed cross-layer wire enum, except `kDatabaseError` is completely dead (see §5). |
| `ProcDriver::InspectBlockingWaitChannel` | `include/pike/support/ProcDriver.hpp:215-219`, `src/support/ProcDriver.cpp:1095-1168` | **`P2`** | Heuristic reading `/proc/<pid>/wchan` and `/proc/<pid>/task/*/children` to match interactive blocking kernel symbols (`n_tty_read`, `tty_read`, `pipe_read`, `pipe_wait`, `pipe_wait_readable`, `fifo_open`, `wait_for_partner`, `wait_woken`) belongs to the `bash` tool's hang detector, not the generic subprocess driver. |
| `FileUtils::InspectWorkspaceSnapshot` | `include/pike/support/FileUtils.hpp:59-71`, `src/support/FileUtils.cpp:292-345` | **`P2`** | Walks up to 32 ancestors for `.git` and lists capped top-level entries for prompt/workspace context. Only 2 callers (`src/session/SessionCoordinator.cpp:3085`, `src/tools/ToolPipelineCodemode.cpp:1423`). Workspace/git-repo concepts sit above `support`. |
| `ParallelWorkQueue` inside `OffloadPool.hpp` | `include/pike/support/OffloadPool.hpp:24-48`, `src/support/OffloadPool.cpp:278-345` | **`P2`** | Used solely by `src/tools/BuiltinSearchTools.cpp:1375,1508,1715,1827` (filesystem grep/find traversal spillover queue). Unrelated to `OffloadPool`'s general-purpose reactor-bridged API. |

### 2.2 Does `config` cleanly converge process env & config?

**Verdict: `P1` — No. Env reads, config loading, and precedence logic are fragmented across `app`, `frontend`, `cli`, `ai`, `tools`, `session`, `tui`, and `config`.**

- **`main.cpp` uses process env as an implicit global bus:** `src/app/main.cpp:122,132-133,154-159` calls `::setenv()` for `ALL_PROXY`, `AI_AGENT`, `PIKE_CODING_AGENT`, `PIKE_AGENT_DIR`, `PIKE_CONFIG_DIR`, `PIKE_DATA_DIR`, `PIKE_STATE_DIR`, and `PIKE_OFFLINE` so lower layers can re-read them via `std::getenv` instead of passing a typed startup context down from `config`/`frontend`.
- **Repeated startup parsing of user `config.json`:**
  1. `src/app/main.cpp:118-120` calls `LoadSettings({}, *config_dir, /*project_trusted=*/false)` solely to read `user.http_proxy`.
  2. `src/config/Resources.cpp:1627` calls `LoadSettings(next.cwd, next.config_dir, /*project_trusted=*/false)` solely to read `user.default_project_trust`.
  3. `src/config/Resources.cpp:1638` immediately calls `LoadSettings(next.cwd, next.config_dir, next.trust.trusted)` again — re-reading and re-parsing the exact same user `config.json` a **third** time (and discarding `user_only.diagnostics` from call #2).
- **Duplicate/split env & path resolution outside `config`:**
  - `PIKE_WORKSPACE`: `src/frontend/SessionChannel.cpp:38` (with raw `::getcwd(PATH_MAX)` fallback at lines 41-47) **and** `src/cli/ProviderCommand.cpp:1460`.
  - `PIKE_OFFLINE`: `src/app/main.cpp:135`, `src/cli/ProbeCommand.cpp:84`, `src/cli/DaemonCommand.cpp:3964`, `src/ai/ModelRuntime.cpp:169`.
  - `PIKE_PROVIDER`: `src/cli/ProbeCommand.cpp:89,181`, `src/cli/ProviderCommand.cpp:1473`, `src/ai/ModelRuntime.cpp:421,2486`.
  - `PIKE_MCP_CONFIG`: `src/cli/McpCommand.cpp:141` **and** `src/tools/McpConfig.cpp:779`.
  - `HOME`: `src/support/PathUtils.cpp:131` (with `getpwuid_r` fallback), `src/config/AgentPaths.cpp:90,104,205` (no `getpwuid_r` fallback), `src/tui/TextLayout.cpp:448`, `src/tui/Completion.cpp:508`.
  - `XDG_RUNTIME_DIR`: `src/cli/DaemonCommand.cpp:673` (outside `AgentPaths.hpp`, which only resolves config/data/state XDG dirs).
- **Domain/prompt logic leaking into `config`:**
  - `src/config/Resources.cpp:1072-1127` (`BuildSystemPromptSections`) embeds the agent identity preamble (`"You are a coding assistant running inside pike..."`, line 1090), tool-selection guideline prose (`bash`/`grep`/`find`/`ls`/`mcp__<server>__<tool>`), and `<project_instructions>`/`<skills>` XML framing.
  - `src/config/Resources.cpp:1518-1597` (`BuildSlashCommandRegistry`) hardcodes the three headless built-in commands (`compact`, `trust`, `reload`) owned by `session`/`frontend`.
  - `include/pike/config/Settings.hpp:191-218` embeds `TuiSettings` (`TerminalSettings`, `ImageSettings`, `MarkdownSettings`, `BranchSummarySettings`) in the core `Settings` header, coupling `ai`, `tools`, and `session` (`src/ai`, `src/tools`, `src/session` all include `Settings.hpp`) to TUI preference structs.
  - `include/pike/config/ProviderCredentialStore.hpp:164-193` bundles an `EventLoop`+`ProcDriver` async `!command` secret evaluator and process-global cache alongside the mode-0600 JSON credential store, forcing `ProviderCredentialStore.hpp` to include `EventLoop.hpp`, `Task.hpp`, `CancelToken.hpp`, and `FileLock.hpp`.
- **Silent error swallowing:** `src/config/Resources.cpp:1622` ignores `ResolveConfigDir()` failure without emitting a `ResourceDiagnostic`, unlike `src/config/HooksConfig.cpp:436-443` which records a warning.
- **`ADR-0012`/`ADR-0015` alignment note:** `Settings.cpp:988-1007` properly blocks project-scoped `http_proxy` (with warning) and `default_project_trust` (silently — no warning diagnostic emitted!). `ConfigStores.cpp` cleanly keeps credential storage mode-0600/atomic/fail-closed with `flock` double-checked OAuth rotation (`RefreshWithLock`).

### 2.3 Oversized `support` public headers & internal exposure

| Header | LOC | Classification | Why it is oversized / exposes internals |
| --- | ---: | --- | --- |
| `JsonCodec.hpp` | 1,215 | **`P2` / `Trade-off`** | Zero-codegen declarative Wire Struct codec legitimately requires templates, but mixes **public contract** (`Field`, `JsonStruct`, `JsonValueCodec`, `FromJson`, `ToJson`, `BuildJsonSchema`), **~850 lines of `detail::` metaprogramming**, and **JSON Schema emission** in one header included by 30 TUs. Splitting `JsonSchema.hpp` and moving `detail::` template plumbing to a private/detail header under `include/pike/support/internal/`? (Note: `internal/` is blocked from other layers by `check_architecture_rules.py`, so `detail/` would need a separate public subheader or explicit separation.) |
| `Task.hpp` | 878 | **`P2`** | Combines `Task<T>`/`Task<void>`, `DetachedTaskExecutionState` (concrete runtime state exposed in `promise_type`), `TrackedLeafAwaiter`/`TrackedWhenAllAwaiter`, `SleepAwaiter`, `WhenAll` (tuple + vector), and `DetachedTaskDriver`/`StartTask`. `Task<T>` and `Task<void>` duplicate 80+ lines of boilerplate. `WhenAll` and `Sleep` could live in separate headers so callers only needing `Task<T>` don't parse 878 LOC. |
| `Result.hpp` | 548 | **`Trade-off`** | Included by 67 files. Boxed `Error*` keeps `Status` at 8 bytes and shrinks coroutine frames. `Result<T>` / `Result<void>` / `ErrorBuilder` / `SourceLoc` / `PIKE_TRY` macros are tight and well-motivated, though `Result.hpp` also carries domain `ErrorCode` enumerators (see §2.1). |
| `Json.hpp` | 383 | **`Trade-off`** | Cleanly hides `yyjson.h` (enforced by `json_backend_isolation` rule). `ArrayCursor`/`ObjectCursor` expose raw `void*` fields (`Json.hpp:153-156,170-174`) purely as ABI-opaque `yyjson` pointers — acceptable pimpl-by-void* trade-off for zero-alloc iteration. |
| `EventLoop.hpp` | 204 | **`Trade-off`** | Clean reactor interface; exposes `TimerEntry` / `FdEntry` / `completed_ring_` private layout to avoid heap-indirection overhead (no Pimpl). |
| `OffloadPool.hpp` | 267 | **`P2`** | Exposes `ParallelWorkQueue` (used only by `BuiltinSearchTools.cpp`) alongside `OffloadPool`. |

---

## 3. Hardcoding & Implicit Conventions

### 3.1 `ENV_READ_BUDGETS` `getenv` sites in `src/support/` (2/2 audited)

| File:Line | Variable | Behavior | Assessment |
| --- | --- | --- | --- |
| `src/support/HttpClient.cpp:825` | `PIKE_TRACE` | Read once inside `HttpClient::Create()`. If non-empty, opens process-exclusive trace file and records all `record_trace == true` requests/responses with credential redaction. `CreateUntraced()` bypasses it. | **`P2`:** Should be passed as an optional `trace_path` parameter on `HttpClientOptions` from `config`/frontends, dropping the `ENV_READ_BUDGETS` entry. |
| `src/support/PathUtils.cpp:131` | `HOME` | Read inside `ResolveHomeDir()`, falling back to `getpwuid_r(getuid(), ...)` with buffer doubling up to `kMaxPasswdBufSize = 1 MiB` (line 138). | **`P2`:** `AgentPaths.cpp` reads `HOME` **without** `getpwuid_r`, creating subtle inconsistency when `HOME` is unset (e.g. systemd/cron). Both should share one resolver (with `HOME` passed in or read solely in `config`). |

### 3.2 `getenv` sites in `src/config/` (2/2 audited)

| File:Line | Variable | Callers | Assessment |
| --- | --- | --- | --- |
| `src/config/AgentPaths.cpp:34` (`NonEmptyEnv`) | `PIKE_CONFIG_DIR`, `PIKE_DATA_DIR`, `PIKE_STATE_DIR`, `PIKE_AGENT_DIR`, `XDG_CONFIG_HOME`, `XDG_DATA_HOME`, `XDG_STATE_HOME`, `HOME` | `ResolveXdgDir` (85-91), `ExpandTilde` (104), `UserAgentsSkillsDir` (205) | **`Trade-off`:** `config` is explicitly designated by `scripts/check_architecture_rules.py:92` as the place where process environment is read. |
| `src/config/ConfigStores.cpp:679` (`ReadEnvNonEmpty`) | Arbitrary `$VAR` / `${VAR}` names from provider secrets & `extra_headers` | `ResolveTemplateValue` (776, 789) | **`P2`:** Duplicates `AgentPaths.cpp::NonEmptyEnv` (and `src/tools/McpConfig.cpp:61`). **Security/hygiene note:** `ResolveTemplateValue` interpolates *any* env var name (e.g. `$HOME`, `$LD_PRELOAD`), and failed `!command` evaluations are cached indefinitely in a static map. |

### 3.3 Unconverged `getenv` sites outside `config`/`support` (context for convergence)

| Layer | File:Line | Variable(s) |
| --- | --- | --- |
| `app` | `src/app/main.cpp:106,135,136` | `ALL_PROXY`/`HTTPS_PROXY`/`HTTP_PROXY` (and lowercase), `PIKE_OFFLINE`, `PIKE_DAEMON` (plus 8 `::setenv` calls at lines 122,132-133,154-159) |
| `frontend` | `src/frontend/SessionChannel.cpp:38,52` | `PIKE_WORKSPACE`, `PIKE_RECOVERY_MAX_RETRIES` (uses `std::strtoul` at line 62 instead of `std::from_chars`) |
| `cli` | `src/cli/DaemonCommand.cpp:669,673,3964` | `PIKE_DAEMON_SOCKET`, `XDG_RUNTIME_DIR`, `PIKE_OFFLINE` |
| `cli` | `src/cli/ProbeCommand.cpp:84,89,181` | `PIKE_OFFLINE`, `PIKE_PROVIDER` |
| `cli` | `src/cli/ProviderCommand.cpp:183,1460,1473` | `<api_key_env>`, `PIKE_WORKSPACE`, `PIKE_PROVIDER` |
| `cli` | `src/cli/McpCommand.cpp:141` | `PIKE_MCP_CONFIG` |
| `ai` | `src/ai/ModelRuntime.cpp:169,421,2486`, `ModelTypes.cpp:77`, `OAuthLogin.cpp:73`, `ProtocolAdapters.cpp:3556,3907,3913,3930-3931` | `PIKE_OFFLINE`, `PIKE_PROVIDER`, `PIKE_MOCK_*`, `<api_key_env>` |
| `tools` | `src/tools/BuiltinSearchTools.cpp:127`, `BashExecutor.cpp:198,308`, `CodemodeWorker.cpp:294`, `HookRunner.cpp:75`, `McpConfig.cpp:61,779`, `McpOAuth.cpp:677` | `PATH`, `PIKE_CODEMODE_SECCOMP`, `PIKE_HOOK_DEPTH`, `${VAR}`, `PIKE_MCP_CONFIG`, `PIKE_MCP_CREDENTIALS` |
| `session` | `src/session/SessionStore.cpp:62,1869` | `PIKE_SESSION_DIR` |
| `tui` | `src/tui/TextLayout.cpp:448`, `Completion.cpp:508`, `TuiController.cpp:109,116,2154,2156`, `TuiCommands.cpp:2097`, `TuiApp.cpp:56,152,317,353`, `TerminalCapabilities.cpp:77` | `HOME`, `VISUAL`, `EDITOR`, `PIKE_KEEP_AWAKE`, `PIKE_CLIPBOARD_OSC52`, terminal probes, `<api_key_env>` |

### 3.4 Hardcoded paths, filenames, and XDG fallbacks

- `include/pike/config/AgentPaths.hpp:11`: `kProjectConfigDirName = ".pike"`.
- `src/config/AgentPaths.cpp:153-167,205`: `.config/pike`, `.local/share/pike`, `.local/state/pike`, `.agents/skills`.
- `src/config/ConfigStores.cpp:233-235`: `kTrustResources` hardcodes 8 entries (`config.json`, `mcp.json`, `hooks.json`, `skills`, `prompts`, `themes`, `SYSTEM.md`, `APPEND_SYSTEM.md`) — duplicated in spirit with `AgentPaths.cpp` path builders.
- `src/config/ConfigStores.cpp:435-436`: error message hardcodes `"set PIKE_CONFIG_DIR, XDG_CONFIG_HOME, or HOME"` — **omits `PIKE_AGENT_DIR`**, unlike `AgentPaths.cpp:95`.
- `src/config/Resources.cpp:297-303`: `kContextCandidates` hardcodes `AGENTS.override.md > AGENTS.md > AGENTS.MD > CLAUDE.md > CLAUDE.MD`.
- `src/config/Resources.cpp:462`: skips `node_modules` when scanning skills.
- `src/config/ConfigStores.cpp:699`: hardcodes `"/bin/sh", "-c"` for `!command` config values.
- `src/support/OAuthUtils.cpp:270`: hardcodes `"/dev/urandom"` fallback.
- `src/support/ProcDriver.cpp:1121,1158`: hardcodes `"/proc/<pid>/task/*/children"` and `"/proc/<pid>/wchan"`.

### 3.5 Hardcoded buffer, concurrency, and timeout limits

| Location | Constant | Value | Note |
| --- | --- | --- | --- |
| `include/pike/support/EventLoop.hpp:52` | `kCompletedRingSize` | `1024` | Fixed ring for pre-completed `OpId`s |
| `src/support/EventLoop.cpp:308,320` | `kMaxWaitMs` | 24h | Duplicated in two functions |
| `src/support/HttpClient.cpp:354` | `kMaxHeaderBytes` | 64 KiB | Hardcoded in error message too (line 640) |
| `src/support/HttpClient.cpp:765-768` | TCP keepalive / DNS | 30s / 15s / 300s | Inline literals |
| `src/support/ProcDriver.cpp:40,45,50,249,1150` | Read/drain/exec/retry/inspect | 64 KiB / 64 KiB / 10s / 250ms / 32 PIDs | Reasonable internal bounds |
| `src/support/ImageResize.cpp:68-70` | Decode limits / JPEG qualities | 16384 px / 64 MP / `{85,70,55,40}` | Decompression-bomb guard |
| `src/support/ImageUtils.cpp:363-364` | `kMaxInlineDim` / `kMaxInlineBytes` | 2000 px / 4,500 KiB | **Duplicates `ImageResizeOptions` defaults AND compares base64 cap to raw byte size (`P1`)** |
| `include/pike/support/MediaBlobStore.hpp:17-26` | ADR-0009 attachment caps | 10 MiB img / 20 MiB PDF / 100 turn / 80 MiB total / 100 pages / 24 MiB b64 | Product policy in `support` |
| `src/support/MediaBlobStore.cpp:30-32` | PDF scan bounds | 1M pages / depth 32 / 4M steps | DoS guard |
| `src/support/PipeFramer.hpp:18-21` | Default frame caps | 4 MiB in / 4 MiB out | Configurable via `PipeFramerLimits` |
| `src/support/SseParser.hpp:28` | `kDefaultMaxBufferBytes` | configurable | Clean |
| `src/config/ConfigStores.cpp:701-704` | `!command` timeout / output | 10s / 64 KiB / 200ms grace | Hardcoded |
| `src/config/HooksConfig.cpp:403-407` | Default hook timeouts | 2s / 5s / 2s / 2s / 30s | Clean slot table |
| `src/config/Resources.cpp:383-384,443,635` | Skill name/desc/depth, ignore cap | 64 / 1024 / depth 16 / 256 KiB | Hardcoded |

### 3.6 Implicit global mutable state

| Location | State | Classification | Risk |
| --- | --- | --- | --- |
| `src/config/ConfigStores.cpp:657` | `CommandValueCache()` (`static std::unordered_map<std::string, std::optional<std::string>>`) | **`P1`** | Unbounded process-global cache; caches failures (`std::nullopt`) permanently until `ClearConfigValueCache()`. Violates per-session isolation inside `Resident Daemon`. |
| `src/support/HttpClient.cpp:181` | `OpenTracePaths()` (`static std::set<std::string>`) | **`Trade-off`** | Single-threaded process-exclusivity guard preventing two live clients from truncating the same `PIKE_TRACE` file. Cleanly cleaned up in `~TraceFile()`. |
| `src/support/HttpClient.cpp:85` | `AcquireCurlShare()` (`static std::weak_ptr<CurlShareHandle>`) | **`Trade-off`** | Process-wide DNS/TLS-session share handle; released when last `HttpClient` dies. Safe only under single-threaded reactor invariant. |
| `src/support/FileUtils.cpp:144` | `next_tmp_seq` (`static std::uint64_t`) | **`P2`** | Unsynchronized counter for temp filenames in `WriteFileAtomically`. Safe on reactor thread; latent UB if ever called from `OffloadPool`. |
| `src/support/Json.cpp` / `JsonCodec.hpp:712` | `StructOffsets<T>()` (`static const std::array<...>`) | **`Trade-off`** | Immutable once initialized; benign. |

---

## 4. Dirty Code & Duplication

### 4.1 Cross-layer & intra-layer duplicated helpers

| Helper / Pattern | Duplicated Locations | Severity |
| --- | --- | --- |
| **UTF-8 BOM stripping** (canonical `pike::StripUtf8BomView` exists in `StringUtils.hpp:65`) | `src/config/HooksConfig.cpp:57,307-308` (redefines `kUtf8Bom`), `src/config/Settings.cpp:695,1088` (raw `"\xEF\xBB\xBF"`), `src/config/Resources.cpp:766` (allocating wrapper `StripUtf8Bom`), `src/tools/ReadText.cpp:862` | **`P1`** |
| **ASCII trim / hex / case-insensitive compare** (canonical helpers exist in `StringUtils.hpp:18,22,43,53,73`) | `src/support/PathUtils.cpp:23` (`TrimAsciiWhitespace`), `35` (`HexNibble`), `43` (`StartsWithCaseInsensitive`), `src/config/Resources.cpp:102` (`IsAsciiSpace` — file already includes `StringUtils.hpp`!) | **`P1`** |
| **Percent-decoding** | `src/support/PathUtils.cpp:54-83` (`MaybeDecodeFileUri`) vs `src/support/OAuthUtils.cpp:117-162` (`UrlDecodeLenient`, `PercentDecode`) | **`P2`** |
| **Path normalization & tilde expansion** | `src/support/PathUtils.cpp:129-174` (`ResolveHomeDir`, `ExpandHomePrefix`, `NormalizeLexical`, `CurrentProcessCwd`) vs `src/config/AgentPaths.cpp:16-31,101-125` (same logic minus `getpwuid_r` fallback) | **`P1`** |
| **Parent/basename extraction** | `src/support/FileUtils.cpp:55` (`DirectoryOfPath`), `src/support/MediaBlobStore.cpp:74` (`BasenameOfPath`), `src/config/ConfigStores.cpp:261` (`ParentDir`), `src/config/HooksConfig.cpp:161` (`BasenameOf`), `src/config/Resources.cpp:78` (`ParentPath`) | **`P2`** |
| **Git-root ancestor walk (`.git`)** | 4 separate walks inside `src/config/Resources.cpp` (`PromptResourcePath`:84-96, `FindShadowedContextFile`:333-366, `GitIgnoreStack::LoadAncestors`:660-683, `LoadSkills`:1185-1196) + `src/support/FileUtils.cpp:292` (`InspectWorkspaceSnapshot`) + `src/tui/GitStatus.cpp:75` | **`P1`** |
| **`${VAR}` env interpolation** | `src/config/ConfigStores.cpp:751-797` (`ResolveTemplateValue`) vs `src/tools/McpConfig.cpp:45-73` (supports `${VAR:-default}`, drops `$VAR`) | **`P1`** |
| **`NonEmptyEnv` helper** | `src/config/AgentPaths.cpp:34` vs `src/config/ConfigStores.cpp:677` (`ReadEnvNonEmpty`) | **`P2`** |
| **Credential store read/write bypass** | Inside `src/config/ConfigStores.cpp`: `LockedJsonFileStore` (44-180) vs `LoadCredentialsUnlocked` (571-590) & `WriteCredentialsUnlocked` (592-608); plus `Set` (986-1015) and `SetOAuth` (1017-1046) duplicate validation/normalization already performed by `UpdateCredential` (917-921) | **`P1`** |
| **Settings double-decode & JSON DOM mismatch** | `src/config/Settings.cpp:972-1028`: `DecodeLoadedSettings` decodes `proj_doc` into `out.project`, then calls `FromJson(proj_doc->Root(), out.merged, {.merge_maps = true})` a second time. `LoadSettings` uses zero-copy `ParseDoc`/`View`, while `ApplyUserSettingsPatch` (1056) and `UpdateUserSettings` (1072) re-parse with owned `Value`, and `ApplyMapPatch` (870) round-trips `ProviderEndpointConfig` via `Parse(ToJsonString(cfg))` | **`P2`** |
| **Throwing-style C number parsing** | `src/support/ProcDriver.cpp:1132` (`std::strtol`) and `src/frontend/SessionChannel.cpp:62` (`std::strtoul`) vs `std::from_chars` used elsewhere | **`P2`** |

### 4.2 Deep dive on the 5 hotspot implementation files

1. **`src/support/Json.cpp` (1,668 LOC — approaching `MAX_FILE_LINES = 2000`):**
   - Cleanly splits into two unrelated halves: lines 1-756 implement `Json.hpp` (`Value`, `View`, cursors, `Doc`, `Writer`, `ParseDoc`/`Parse`/`Write`/`QuoteString`), while lines 758-1668 implement `JsonCodec.hpp`'s table-driven codec & JSON Schema emitters (`EncodeStructByTable`, `DecodeStructByTable`, `Write*Schema`). **Recommendation (`P2`):** Split lines 758-1668 into `src/support/JsonCodec.cpp`.
2. **`src/support/ProcDriver.cpp` (1,553 LOC):**
   - Mixes pipe/fd wrappers, pidfd reaping/abandonment, Landlock + `setrlimit` sandboxing (526-604), async-signal-safe `ExecInChild` (606-683), environment construction (685-731), reactor spawn/stdin/drain/termination state machine, and `/proc/<pid>/wchan` hang inspection (1095-1168). **Recommendation (`P2`):** Move Landlock/`setrlimit` into a cohesive helper file or internal module and move `InspectBlockingWaitChannel` to `src/tools/`.
3. **`src/config/Resources.cpp` (1,778 LOC — closest file in `config`/`support` to the 2,000-line ceiling!):**
   - Combines 7 distinct responsibilities in one file: `Frontmatter.hpp` impl (766-880), `GitIgnoreStack` (635-762), `ContextFiles` + git-worktree shadowing (297-380, 882-960), system prompt builder & diffing (962-1127, 1320-1370), `Skills` discovery/expansion (383-530, 1150-1318), `PromptTemplates` arg tokenizer/substitution/discovery (532-580, 1372-1515), slash command registry (1518-1597), and `ResourceLoader::Reload` (1619-1778). **Recommendation (`P1`):** Split along existing header boundaries (`Frontmatter.cpp`, `GitIgnoreStack.cpp`, `ContextFiles.cpp`, `Skills.cpp`, `PromptTemplates.cpp`, `ResourceLoader.cpp`).
4. **`src/config/ConfigStores.cpp` (1,123 LOC):**
   - Combines `LockedJsonFileStore`, `ProjectTrust`, `ProviderCredentialStore`, and `$VAR`/`!command` secret evaluation + global cache. Contains internal duplication (`LockedJsonFileStore` vs `*CredentialsUnlocked`, `Set`/`SetOAuth` vs `UpdateCredential`). Also `RefreshWithLock` is synchronous (blocking on the caller's `refresh_fn` while holding an advisory `flock`), and line 435 error omits `PIKE_AGENT_DIR`. **Recommendation (`P1`):** Split `ProjectTrust.cpp`, `ProviderCredentialStore.cpp`, and `ConfigValueResolver.cpp` (and eliminate the `*CredentialsUnlocked` duplication).
5. **`src/config/Settings.cpp` (1,120 LOC):**
   - Clean declarative `JsonStruct` tables, but carries 25+ `TuiSettings` / `ProviderEndpointConfig` structs, 2× `proj_doc` decoding, mixed `View`/`Value` patch paths, inline BOM stripping (695, 1088), and an unlocked `UpdateUserSettings` (`P1`). **Recommendation (`P1`):** Wrap `UpdateUserSettings` in `AdvisoryFileLock` (reusing `LockedJsonFileStore` semantics from `ConfigStores.cpp`) and switch lines 695/1088 to `pike::StripUtf8BomView`.

---

## 5. Dead Code & Architectural Decay Risks

### 5.1 Unused, dead, or single-caller code

| Item | Location | Production Callers (`src/` files) | Severity | Notes |
| --- | --- | ---: | --- | --- |
| `ErrorCode::kDatabaseError` | `include/pike/support/Result.hpp:36`, `src/support/Result.cpp:36`, `src/cli/HostProtocol.cpp:1192` | 0 producers | **`P2`** | Pike has no database (`GLOSSARY.md` explicitly avoids embedded SQL). Dead enumerator left in wire/error contract (also in `ResultTest.cpp:113`). |
| `CancelSlot` | `include/pike/support/CancelSlot.hpp:1-80` | 1 owner (`TuiController.hpp:421,458` + `TuiCommands.cpp:186`) | **`P1`** | Non-RAII duplicate of `ActiveTaskSlot.hpp` (missing destructor auto-cancel and `LifetimeOwner`/`WeakHandle`). Migrate the 2 fields in `TuiController` to `ActiveTaskSlot` and delete `CancelSlot.hpp`. |
| `ParallelWorkQueue` | `include/pike/support/OffloadPool.hpp:24-48` | 1 file (`src/tools/BuiltinSearchTools.cpp`) | **`P2`** | Single-consumer search helper living in `support/OffloadPool.hpp`. |
| `InspectWorkspaceSnapshot` | `include/pike/support/FileUtils.hpp:59-71` | 2 files (`SessionCoordinator.cpp:3085`, `ToolPipelineCodemode.cpp:1423`) | **`P2`** | Workspace/git inspection in generic `FileUtils`. |
| `PercentDecode` / `UrlDecodeLenient` | `include/pike/support/OAuthUtils.hpp:28,32` | 1 file each | **`P2`** | Only used inside `OAuthUtils.cpp` / tests; check if both need public exposure. |
| `HasTrustRequiringProjectResources`, `IsPathWithinCanonical`, `DefaultConfigDir` | `include/pike/config/*.hpp` | 1 file each (mostly internal or thin wrapper) | **`Trade-off`** | Clean thin wrappers; low maintenance cost. |
| `Overloaded.hpp` | `include/pike/support/Overloaded.hpp` | 16 `src/` files | **`Trade-off`** | Allowlisted in `ORPHAN_PUBLIC_HEADER_ALLOWLIST` (`scripts/check_architecture_rules.py:47`) only because the regex checker ignores template-only headers or direct header-to-header inclusion; actually widely used (16 files). |

### 5.2 Architecture allowlists & build exclusions

1. **`PUBLIC_VIEW_LIFETIMEBOUND_ALLOWLIST` — `("include/pike/support/Json.hpp", "Key")` (`scripts/check_architecture_rules.py:48-51`):**
   - Refers to `ObjectCursor::Key()` at `include/pike/support/Json.hpp:164` (`std::string_view Key() const noexcept;`).
   - **Why it exists (justified `Trade-off`):** The returned `std::string_view` points into the owning `Doc`'s arena buffer, **not** into the stack-local `ObjectCursor` itself. Marking `ObjectCursor::Key()` with `PIKE_LIFETIMEBOUND` would falsely tie the view's lifetime to the transient cursor object rather than the `Doc`. Adding a `// non-owning view` comment (which line 740 of `check_architecture_rules.py` already recognizes) or keeping the narrow allowlist entry documents this accurately — though `Value()` on `ObjectCursor` is safe only because it returns `View` (not `string_view`/`span`).
2. **`ImageResize.cpp` unity-build exclusion (`CMakeLists.txt:199-201`):**
   - `set_source_files_properties(src/support/ImageResize.cpp PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)`.
   - **Why it exists (justified `Trade-off`):** `ImageResize.cpp:27-57` defines `STB_IMAGE_IMPLEMENTATION` / `STB_IMAGE_WRITE_IMPLEMENTATION` and suppresses 8–9 GCC/Clang warnings around `<stb_image.h>` and `<stb_image_write.h>`. Excluding it from unity batches prevents macro, symbol, and warning leakage into neighboring `src/support/*.cpp` TUs.
   - **Decay risk (`P1`):** Because `ZlibDecompress` (`include/pike/support/Zlib.hpp:13`) is implemented inside `src/support/ImageResize.cpp:695-714` using `stbi_zlib_decode_malloc`, non-image subsystems (`src/session/SessionHtmlExport.cpp:11`, `src/tools/CodemodeWorker.cpp:8`) transitively depend on `stb_image` and this unity-build outlier. Splitting a tiny `src/support/Zlib.cpp` (or linking system zlib/miniz) removes that hidden coupling.

### 5.3 "Junk drawer" architectural decay risks

`support` currently holds **32 public headers / 15,418 LOC** — nearly 2.5× the size of `config` — and serves as the fallback destination whenever two upper layers need to share something. Three concrete signs of junk-drawer drift:

1. **Product policy leaking down to dodge DAG edges:** `MediaBlobStore.hpp` (ADR-0009 turn caps, `AttachmentInput`), `ImageUtils.cpp` (prompt resize hints), `FileUtils.hpp` (`InspectWorkspaceSnapshot`), `ProcDriver.cpp` (bash wchan hang heuristic), `OffloadPool.hpp` (`ParallelWorkQueue`).
2. **Unrelated utilities piggybacking on existing TUs:** `Base64Encode`/`Base64Decode` inside `ImageUtils.cpp`; `ZlibDecompress` inside `ImageResize.cpp`; `JsonCodec` implementation inside `Json.cpp`.
3. **Lack of a `config` startup/env contract:** Because `main.cpp` cannot pass a single `ProcessConfig` into lower layers cleanly, `::setenv()` bridges startup flags to scattered `std::getenv()` calls, and `Resources.cpp` is forced to keep growing (1,778 LOC) as the catch-all for every new resource type.

---

## 6. Consolidated Findings & Zero-Debt Comparison

| ID | Severity | Area | Finding | Zero-Debt Ideal |
| --- | --- | --- | --- | --- |
| F1 | `P1` | `support` / `session` | `MediaBlobStore.hpp` puts ADR-0009 caps, `AttachmentInput`, PDF estimator, and blob store in `support` | Keep generic `Sha256` + `WriteFileAtomically` in `support`; move `MediaBlobStore` & ADR-0009 attachment constants to `session` (or a dedicated shared data header if `ai`/`tools` only need `MediaRef`). |
| F2 | `P1` | `config` / `app` / `frontend` / `cli` | `main.cpp` mutates process env via `::setenv()`; env reads scattered across 7 layers; user `config.json` parsed 3× on startup | Single `ProcessEnv`/`StartupConfig` resolved once at startup in `config` (or `app`), passed down explicitly; `ResourceLoader::Reload()` reads user `config.json` once. |
| F3 | `P1` | `config` | `UpdateUserSettings` (`Settings.cpp:1072`) writes without `AdvisoryFileLock` | Share `LockedJsonFileStore` between `ProjectTrustStore`, `ProviderCredentialStore`, and `Settings`. |
| F4 | `P1` | `support` | `ImageUtils.cpp:364-368` compares `kMaxInlineBytes` (4,500 KiB base64 cap) against raw `byte_size` | Compare `EstimateBase64Bytes(byte_size)` or pass `ImageResizeOptions` as SSOT. |
| F5 | `P1` | `support` / `config` / `tools` | Duplicated BOM strip, `TrimAscii`, `IsAsciiSpace`, `HexNibble`, path/tilde resolution, git-root walk (4× in `Resources.cpp`), `${VAR}` interpolation | One owner per primitive: `StringUtils.hpp` for text/BOM/hex, `PathUtils.cpp` (with `getpwuid_r`) for tilde/norm, one `FindGitRoot`, one `InterpolateEnv`. |
| F6 | `P1` | `support` | `CancelSlot.hpp` duplicates `ActiveTaskSlot.hpp` without RAII destructor or `LifetimeOwner` | Migrate `TuiController`'s 2 slots to `ActiveTaskSlot` and remove `CancelSlot.hpp`. |
| F7 | `P1` | `support` | `ZlibDecompress` implemented inside `ImageResize.cpp:695` (`stb_image` TU) | Separate `src/support/Zlib.cpp` (or remove `stb_image` coupling from HTML export & codemode worker). |
| F8 | `P1` | `config` | `Resources.cpp` (1,778 LOC) and `ConfigStores.cpp` (1,123 LOC) are multi-responsibility monoliths with internal duplication (`*CredentialsUnlocked`, `Set`/`SetOAuth`) | Split along existing header seams (`Frontmatter.cpp`, `GitIgnoreStack.cpp`, `ContextFiles.cpp`, `Skills.cpp`, `PromptTemplates.cpp`, `ResourceLoader.cpp`, `ProjectTrust.cpp`, `ProviderCredentialStore.cpp`, `ConfigValueResolver.cpp`). |
| F9 | `P1` | `config` | `CommandValueCache()` (`ConfigStores.cpp:657`) is an unbounded global static caching `!command` failures forever | Scope cache to session/runtime instance with explicit TTL or negative-cache opt-out; move `!command` evaluator out of `ProviderCredentialStore.hpp`. |
| F10 | `P2` | `config` | `Settings.hpp` embeds `TuiSettings` (coupled to `ai`/`tools`/`session`); `Settings.cpp` double-decodes `proj_doc` & mixes `View`/`Value` | Separate `TuiSettings` into its own header/sub-struct; unify patch/decode paths; emit warning when project config sets `default_project_trust`. |
| F11 | `P2` | `support` | `HttpClient.cpp:825` (`PIKE_TRACE`) and `PathUtils.cpp:131` (`HOME`) consume the 2 `ENV_READ_BUDGETS` entries | Pass `trace_path` via `HttpClientOptions` and `home_dir` from `config`; drop both `ENV_READ_BUDGETS` entries. |
| F12 | `P2` | `support` | `Json.cpp` (1,668 LOC), `JsonCodec.hpp` (1,215 LOC), `Task.hpp` (878 LOC) combine multiple sub-concerns | Split `JsonCodec.cpp` out of `Json.cpp`; consider splitting `WhenAll`/`Sleep` from `Task.hpp` and `JsonSchema` from `JsonCodec.hpp`. |
| F13 | `P2` | `support` | Minor domain leaks & single-caller helpers: `ProcDriver::InspectBlockingWaitChannel`, `FileUtils::InspectWorkspaceSnapshot`, `OffloadPool.hpp::ParallelWorkQueue`, `ImageUtils::Format*Note`, `ImageUtils::Base64*`, `OAuthUtils` naming | Move single-owner helpers to `tools`/`session`; hoist `Base64*` to its own utility header; rename `OAuthUtils` to reflect generic URL/random/loopback role. |
| F14 | `P2` | `support` | Dead `ErrorCode::kDatabaseError`; unsynchronized `FileUtils.cpp:144` `next_tmp_seq`; `std::strtol`/`std::strtoul` in `ProcDriver.cpp:1132` & `SessionChannel.cpp:62`; `ConfigStores.cpp:435` omits `PIKE_AGENT_DIR` | Remove `kDatabaseError` (when wire-compatible), switch to `std::from_chars`, use `std::atomic` or PID+counter+random for temp files, fix error message. |
| T1 | `Trade-off` | `support` | `ImageResize.cpp` unity-build exclusion (`CMakeLists.txt:199`) | Keep isolated while `stb_image*` is header-implemented here. |
| T2 | `Trade-off` | `support` | `PUBLIC_VIEW_LIFETIMEBOUND_ALLOWLIST` for `Json.hpp::ObjectCursor::Key()` | Keep allowlisted (or tag `// non-owning view`); view lifetime tracks `Doc`, not cursor. |
| T3 | `Trade-off` | `support` | `HttpClient.cpp` has no proxy/auth logic; redacts credential headers in `PIKE_TRACE` | Intentional delegation to libcurl; consider explicit `HttpClientOptions::proxy` only if per-session proxies are needed. |
| T4 | `Trade-off` | `support` | `Result.hpp` (548 LOC), `Json.hpp` (383 LOC), `EventLoop.hpp` (204 LOC), `Overloaded.hpp` | Well-motivated compact value/zero-alloc designs under `-fno-exceptions -fno-rtti`. |
