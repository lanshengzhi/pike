# TUI Codebase Weight and Cut-Lever Audit

- **Issue:** [#55](https://github.com/lanshengzhi/pike/issues/55) (under parent map [#54](https://github.com/lanshengzhi/pike/issues/54); feeds decision [#59](https://github.com/lanshengzhi/pike/issues/59))
- **Scope:** Full primary-source audit of `include/pike/tui/` (2 files), `src/tui/` (58 files), `src/app/main.cpp` entry coupling, and `tests/tui/` `Terminal Port` public-seam usage.
- **Target:** Cut `pike_tui` from **32,741 LOC** (32.7% of Pike's **100,222 LOC** production C++) to **<=15,000 LOC** (with an aggressive **<=10,000 LOC** option) while preserving `Headless Core` decoupling, `Session Channel`, `Read Model`, `-fno-exceptions -fno-rtti`, and ADR-0011 `Terminal Port` offline testing.

---

## 1. Executive Summary

`pike_tui` is Pike's single largest module at **32,741 LOC across 60 files** (32.7% of all 100,222 production C++ lines in `src/` and `include/`, exceeding `tools` at 21,469 LOC and `session` at 14,496 LOC).

Over half of `pike_tui` is **not** core chat interaction (streaming markdown, tool cards, multiline prompt editing, and session control). Instead, weight is heavily concentrated in four areas:

1. **Seven interactive modal overlays + settings cycler (~8,750 LOC):** `TreeOverlay` (1,647), `SessionOverlay` (1,260, including a hand-rolled PCRE shorthand translator and threaded forest builder), `SelectorOverlays` (1,239), `ProviderOverlay` + `TuiProviders` (1,468, duplicating `pike provider` CLI), `SettingsOverlay` + `TuiCommands` settings cycler (~1,353), and `OverlayController` (1,784, carrying 29 virtual `OverlayHost` callbacks and ~65 pre-ADR-0011 getter accessors).
2. **Dual-mode fullscreen terminal-emulator re-implementation (~2,450 LOC):** `FullscreenViewport` (1,466) and `TuiNavigation` (478) plus alt-screen/mouse/hit-testing hooks re-implement scrollbars, mouse drag/double/triple-click text selection, and UTF-8 transcript search—capabilities every modern terminal emulator provides natively in primary-screen `regular` mode.
3. **Self-rolled infrastructure with zero-exception replacements or simpler substitutes (~4,900 LOC):** generated Unicode tables (`UnicodeTables.cpp` + `Unicode.cpp`, 1,828 LOC—even though `utf8proc.h` is **already allowlisted** in `scripts/check_architecture_rules.py:134`), an OKLab/OKHSL/OKLCH perceptual color + JSON theme engine (`Theme.cpp`, 1,385 LOC), a 90-action `keybindings.json` manager (`Keybindings.cpp`, 856 LOC), and a word-level LCS DP intra-line diff engine inside `ToolRenderers.cpp` (~615 LOC).
4. **OS host auxiliaries and niche terminal protocols (~2,100 LOC):** Linux `inotify` + git worktree/reftable watcher (`GitStatus`, 576 LOC) solely for a footer branch label, Wayland/X11 clipboard MIME probing (`TuiApp.cpp`, ~520 LOC), Kitty/iTerm2 inline graphics (`InlineImage`, 414 LOC), `systemd-inhibit` (`KeepAwake`, 233 LOC), async `trash` CLI deletion (`TuiController.cpp`, ~170 LOC), and OSC 7501 / OSC 9;4 protocols.

### Cluster Summary

| # | Functional Cluster | Files | Current LOC | Share of TUI | Scenario A (`<=15k`) | Scenario B (`<=10k`) |
|---|---|---:|---:|---:|---:|---:|
| 1 | Modal Overlays & Completion Dock | 7 | 7,815 | 23.9% | ~1,450 | 0 |
| 2 | Controller, Slash Commands, Nav & Render Glue | 6 | 6,128 | 18.7% | ~3,550 | ~2,450 |
| 3 | Rendering Engines, Viewport, Transcript, Markdown, Tool Cards, Theme | 18 | 8,688 | 26.5% | ~3,700 | ~2,260 |
| 4 | Input, Keybindings, Prompt Editor, Completion & History | 10 | 4,388 | 13.4% | ~2,280 | ~1,420 |
| 5 | Unicode, Text Layout & Sanitization | 7 | 2,758 | 8.4% | ~1,110 | ~1,110 |
| 6 | Public Seam, OS Host & Auxiliaries | 12 | 2,964 | 9.1% | ~1,260 | ~1,110 |
| **Total** | **`include/pike/tui/` + `src/tui/`** | **60** | **32,741** | **100.0%** | **~13,350** (-59.2%) | **~8,350** (-74.5%) |

**Bottom line:** Reaching `<=15k LOC` does **not** require turning Pike into a dumb readline REPL. Cutting duplicated overlays, dropping the fullscreen alt-screen engine (reopening ADR-0004 to standardize on primary-screen `regular` mode), adopting `utf8proc`, replacing the OKHSL/JSON theme engine and `keybindings.json`, trimming word-level LCS diffing, and removing host auxiliaries lands at **~13,350 LOC** (leaving ~1,650 LOC of headroom below 15k) while retaining streaming Markdown, structured tool cards, multiline prompt editing, `/model`, `/thinking`, slim `/resume`, `/trust`, and slash/`@` completion.

---

## 2. Exact File-by-File Inventory

### Module Context (`src/` + `include/` = 100,222 LOC, 263 files)

`tui`: **32,741** (32.7%) | `tools`: 21,469 (21.4%) | `session`: 14,496 (14.5%) | `ai`: 8,492 (8.5%) | `support`: 7,583 (7.6%) | `cli`: 6,664 (6.6%) | `config`: 5,004 (5.0%) | `frontend`: 3,611 (3.6%) | `app`: 162 (0.2%).

### Cluster 1: Modal Overlays & Completion Dock — 7,815 LOC (7 files, 23.9%)

| File | LOC | Key Symbols & Responsibilities |
|---|---:|---|
| `src/tui/TreeOverlay.cpp` | 1,647 | `BuildTreeNodes`, `RenderHorizontalTreeViewport`, active-first DFS, 5 filter modes (`default`/`no_tools`/`user_only`/`labeled_only`/`all`), subtree folding, horizontal scrolling, fuzzy search, bookmark labels, 3-way branch-summary sub-dialog + custom summary prompt. |
| `src/tui/SessionOverlay.cpp` | 1,260 | `TranslateRegexShorthands` (L211), `CompiledRegex` (L287, POSIX ERE wrapper), `ScoreSession` (L494, quoted-phrase + fuzzy + `re:` 3-tier scorer), `BuildThreadedRows` (L538, parent-child forest with cycle detection), inline rename, 2-step delete confirm, 3 sort modes, all-dirs/named/path toggles. |
| `src/tui/SelectorOverlays.cpp` | 1,239 | `OpenModelOverlay` (L370, ~350 LOC, all/scoped tabs, fuzzy filter, default pinning, pricing bar), `OpenScopedModelsOverlay` (L661, ~430 LOC, multi-select editor for Ctrl+P cycle list with reorder/bulk ops), `OpenThinkingOverlay` (L928, ~155 LOC), `OpenMcpOverlay` (L1081, ~165 LOC, toggle/reconnect/exposure/search). |
| `src/tui/ProviderOverlay.cpp` | 1,032 | 10-state interactive provider CRUD/auth/probe wizard (`kList`, `kActions`, `kApiKeyInput`, `kAddName`, `kAddUrl`, `kAddProtocol`, `kAddAuthMode`, `kAddAuthValue`, `kAddConfirmHttp`, `kProbing`) with masked secret wiping. |
| `src/tui/OverlayController.cpp` | 919 | Modal framing, `ResolveTrustOverlayMeta` (`kTrust` project trust prompt), generic selector (`kFork`), `kHotkeys` viewer, `kTreeLabelInput`, `AppendCompletionDock`, central overlay key dispatch. |
| `src/tui/OverlayController.hpp` | 865 | 13 `OverlayKind` enum values, `OverlayHost` interface (29 virtual methods), state structs for all overlays, ~65 getter accessors (many unreferenced outside tests prior to ADR-0011). |
| `src/tui/SettingsOverlay.cpp` | 853 | Interactive settings menu over 31 keys with fuzzy filter, 6 submenus (`kThemeSingle`, `kThemeAutomatic`, `kThemeAutoLightPick`, `kThemeAutoDarkPick`, `kModelThinkingModel`, `kModelThinkingLevel`), live theme preview/revert. |

### Cluster 2: Controller, Slash Commands, Navigation & Render Glue — 6,128 LOC (6 files, 18.7%)

| File | LOC | Key Symbols & Responsibilities |
|---|---:|---|
| `src/tui/TuiController.cpp` | 1,959 | Core controller lifecycle, settings/theme/keybindings loading, OSC 10/11/4/997 color/scheme reply handling (L423), `ReadModel` event projection, key dispatch, clipboard paste/image attachment, `CopyToClipboard` OSC 52 (L1383), `OpenExternalEditor` (L1446), OSC 0/9;4/7501 emission + progress keepalive timer, double-Ctrl+C/Esc timers, async `trash` CLI subprocess spawner (`session_trash_procs_`, `FormatTrashOutcomeHint`, L1788–1940, ~170 LOC). |
| `src/tui/TuiCommands.cpp` | 1,893 | 25 slash commands (`/clone`, `/compact`, `/copy`, `/export`, `/fork`, `/help`, `/hotkeys`, `/import`, `/jobs`, `/login`, `/logout`, `/mcp`, `/model`, `/name`, `/new`, `/provider`, `/quit`, `/reload`, `/resume`, `/scoped-models`, `/session`, `/settings`, `/thinking`, `/tree`, `/trust`), `!`/`!!` shell execution, `/session` stats, `RefreshModelsAsync`, plus **~500 LOC** (L1314–1816) of `BuildSettingsItems`, `BuildDisplayCyclePlan`, `BuildBehaviorCyclePlan`, `ApplyPatchToLocalSettings`, `CycleSettingItem` solely powering `/settings`. |
| `src/tui/TuiRender.cpp` | 897 | Dock composition (queued prompts, pending image chips, top border with embedded spinner + scroll-overflow indicator, multiline editor view, 2-line footer with git branch/tokens/cache-hit%/cost/context%/model/provider), 80 ms spinner timer, live `!` user-bash tail buffer. |
| `src/tui/TuiNavigation.cpp` | 478 | **100% fullscreen-only:** SGR mouse wheel/drag/double-click/triple-click handling, scrollbar drag, click-to-toggle tool/thinking cards, fullscreen transcript search input routing, `JumpToPrompt`, flash banner timer, unused `SetFlashDurationForTest` (L108). |
| `src/tui/TuiController.hpp` | 465 | `TuiController` class: 29 `OverlayHost` overrides, ~85 data members, 5 dead `*ForTest` hooks (L100–109). |
| `src/tui/TuiProviders.cpp` | 436 | **100% `/provider` overlay backend:** owns dedicated `pike::HttpClient` + `pike::frontend::ProviderManager`, async endpoint probe, login/logout/add/remove/reload orchestration. |

### Cluster 3: Rendering Engines, Viewport, Transcript, Markdown, Tool Cards, Theme — 8,688 LOC (18 files, 26.5%)

| File(s) | LOC (H / C) | Key Symbols & Responsibilities |
|---|---:|---|
| `src/tui/ToolRenderers.{hpp,cpp}` | 1,590 (74 / 1,516) | `RenderBoxedLines` (L113), hand-rolled word-level LCS DP intra-line diff engine (`kMaxLcsDpCells`, L165, L340–952, ~615 LOC) + unified/numbered diff parsers, 10 per-tool renderers (`RenderReadCard` L956, `RenderEditCard` L1003, `RenderBashCard` L1144, `write`, `bash_stop`, `grep`, `find`, `ls`, `tool_search`, `generic`). |
| `src/tui/FullscreenViewport.{hpp,cpp}` | 1,466 (237 / 1,229) | **100% fullscreen-only:** scroll/follow-end (~90 LOC), scrollbar thumb & drag math (~160 LOC), grapheme-aware mouse drag/word/line selection + reverse-video highlight (~280 LOC), full UTF-8 transcript search corpus/indexer/matcher/highlighter + floating search box with clickable `↑`/`↓` buttons (~630 LOC), flash banner (~40 LOC). |
| `src/tui/Theme.{hpp,cpp}` | 1,385 (194 / 1,191) | 56 `ThemeToken`s; hand-rolled OKLab/OKHSL/OKLCH color-space math (`RgbToOkhsl` L219, `OklchToRgb` L242, `WcagContrast` L254, `OkhslToRgb` L783, ~260 LOC); `kDarkThemeJson`/`kLightThemeJson` (L429–500); `ParseOscColorResponse` (L703) + `Theme::System` adaptive derivation (L886); Glaze JSON custom theme loader with `vars`/validation/dual `light`/`dark`. |
| `src/tui/MarkdownRenderer.{hpp,cpp}` | 1,094 (22 / 1,072) | `md4c` `md_parse` callback driver (L1057, ~700 LOC), hand-rolled `HighlightCodeLine` pseudo syntax highlighter (L83, ~107 LOC), GFM table column-width solver & box-drawing renderer with narrow fallback (~225 LOC), OSC 8 hyperlinks. |
| `src/tui/TranscriptView.{hpp,cpp}` | 1,011 (155 / 856) | Per-record width/generation line cache, renders all `ConversationRecord` variants, OSC 133 semantic prompt markers, `CardSpan` regions for fullscreen click-to-toggle, live streaming assistant/thinking tail, inline image layout. |
| `src/tui/DifferentialRenderer.{hpp,cpp}` | 865 (195 / 670) | Dual-mode renderer (`kFullscreen` alt-screen + `kRegular` primary-screen scrollback with clear-and-replay), `CompositeOverlay`, Synchronized Output (`?2026h/l`), Kitty keyboard + modifyOtherKeys + DA1 handshake, OSC 7501/0/9;4, Kitty graphics image ID diff/deletion. |
| `src/tui/StartupHeader.{hpp,cpp}` | 513 (37 / 476) | Compact/expanded startup banner displaying version, keybinding hints, scoped models, context files, skills, prompts, themes, MCP servers, and startup diagnostics. |
| `src/tui/InlineImage.{hpp,cpp}` | 414 (58 / 356) | Kitty chunked graphics + iTerm2 inline image encoding, image dimension/extent parsing, `HideImagesUnderOverlay` clipping. |
| `src/tui/BuiltinToolCall.{hpp,cpp}` | 350 (77 / 273) | Tolerant Glaze decoders for 9 built-in tools (including legacy JSONL `file_path` and stringified `offset`/`limit` fallbacks), shared by `ToolRenderers` and `TreeOverlay`. |

### Cluster 4: Input, Keybindings, Prompt Editor, Completion & History — 4,388 LOC (10 files, 13.4%)

| File(s) | LOC (H / C) | Key Symbols & Responsibilities |
|---|---:|---|
| `src/tui/TerminalInput.{hpp,cpp}` | 1,333 (159 / 1,174) | Incremental raw-mode byte parser: Kitty CSI-u, xterm modifyOtherKeys, rxvt caret/shift `$`, double-bracket CSI, SS3, SGR mouse, OSC 10/11/4/7501 replies, DA1, bracketed paste, ESC disambiguation timer. |
| `src/tui/PromptEditor.{hpp,cpp}` | 1,255 (163 / 1,092) | Multiline UTF-8 buffer + soft-wrap layout (~550 LOC), atomic `[paste #N +M lines]` marker tracking/pruning/remapping (`FindValidPasteMarker`, ~270 LOC), 60-entry Emacs kill-ring with paste remapping + 200-snapshot undo (`PushUndoSnapshot`, ~180 LOC), `JumpForward`/`JumpBackward` (L1018/L1052, ~70 LOC). |
| `src/tui/Keybindings.{hpp,cpp}` | 856 (81 / 775) | 90 configurable action IDs (`kSupportedKeybindings`), Glaze `keybindings.json` parser, conflict detector, `CanonicalKeyId`/`NormalizeKeyId`, `/hotkeys` table formatter. |
| `src/tui/Completion.{hpp,cpp}` | 777 (115 / 662) | 25 slash command SSOT table, `FuzzyMatch` with `SwapAlphaNumeric`, `@path` / `@"path"` workspace filesystem crawler with 2 s TTL cache, 2 dead `*ForTest` hooks (`ClearFileCompletionCacheForTest` L598, `FileCompletionWalkCountForTest` L603). |
| `src/tui/InputHistory.{hpp,cpp}` | 167 (67 / 100) | Lean process-local prompt history ring with draft preservation. |

### Cluster 5: Unicode, Text Layout & Sanitization — 2,758 LOC (7 files, 8.4%)

| File(s) | LOC (H / C) | Key Symbols & Responsibilities |
|---|---:|---|
| `src/tui/Unicode.{hpp,cpp}` + `UnicodeTables.cpp` | 1,828 (86 / 238 / 1,504) | 3-stage lookup tables generated from `utf8proc v2.12.0` (Unicode 18.0.0) by `scripts/generate_unicode_tables.py` + UAX #29 stateful grapheme break + `ToLower` runs. |
| `src/tui/TextLayout.{hpp,cpp}` | 555 (59 / 496) | ANSI-aware `VisibleWidth`, `StripAnsi`, `WrapAnsiText`, `SliceByColumn`, `TruncateToWidth`, `PadToWidth`, `FormatHyperlink` (fan-in: 18 files). |
| `src/tui/TerminalSanitize.{hpp,cpp}` | 375 (73 / 302) | Streaming ECMA-48 `CtrlStrip` + BiDi/C1/combining-mark Zalgo-cap sanitizer (fan-in: 12 files). Security boundary against hostile tool/model output. |

### Cluster 6: Public Seam, OS Host & Auxiliaries — 2,964 LOC (12 files, 9.1%)

| File(s) | LOC (H / C) | Key Symbols & Responsibilities |
|---|---:|---|
| `include/pike/tui/TuiApp.hpp` | 35 | Public entry `RunTui(const TuiOptions&)` + `TuiOptions`. |
| `include/pike/tui/TuiSession.hpp` + `src/tui/TuiSession.cpp` | 164 (107 / 57) | Public ADR-0011 test/host seam: `TerminalPort`, `ClipboardPaste`, `TerminalSize`, and `TuiSession` wrapper over `TuiController`. |
| `src/tui/TuiApp.cpp` | 1,133 | `TerminalSignalWatcher` (L412), `PosixTerminalPort` (L481), `RunTuiChannelLoop` (L1011), `RunTui` (L1085) (~550 LOC) **plus ~580 LOC** of async Wayland/X11 clipboard MIME probing (`wl-paste`, `xclip`, `xsel` at L277–320, L524–950). |
| `src/tui/TerminalCapabilities.{hpp,cpp}` | 663 (111 / 552) | Env/config terminal capability detection + OSC 0/9;4/52/9/7501 formatters (`FormatOsc52Clipboard` L509, OSC 7501 L448–505, `ReplaceControlCharacters` L29 duplicating `TerminalSanitize`). |
| `src/tui/GitStatus.{hpp,cpp}` | 576 (104 / 472) | Linux `inotify` watcher + `.git` worktree/commondir parser + async `git` reftable fallback via `ProcDriver` solely to show `(branch)` in footer line 1. |
| `src/tui/KeepAwake.{hpp,cpp}` | 233 (85 / 148) | Turn-scoped `systemd-inhibit` subprocess manager (`KeepAwakeConfig` carries unused test hooks at `KeepAwake.hpp:30,68`). |
| `src/tui/TerminalSession.{hpp,cpp}` | 160 (42 / 118) | `RawTerminal` RAII termios guard + `QueryTerminalSize` (`TIOCGWINSZ`). |

### Adjacent Coupling Files (Outside `pike_tui`)

| File | LOC | Coupling to `pike_tui` |
|---|---:|---|
| `src/app/main.cpp` | 162 | Sole binary caller of `pike_tui`: includes `pike/tui/TuiApp.hpp` (L9), populates `TuiOptions` (L65–81), calls `pike::tui::RunTui` (L152–153) when interactive TTY mode is selected. Zero private TUI coupling. |
| `tests/tui/VirtualTerminal.hpp` | 439 | Implements `pike::tui::TerminalPort` with a 2D main+alt ANSI/VT grid interpreter and OSC/host call recorder (`AltScreen`, `OscPayloads`, `KeepAwakeHistory`, `EditExternally`, `SuspendProcess`). |
| `tests/tui/TuiSessionTest.cpp` | 942 | 9 `TEST_CASE`s exercising `TuiSession` + `VirtualTerminal`: startup/resize/quit (regular & fullscreen), editing/paste/history/external-editor/clipboard, OSC 52 `/copy`, bash sanitization + `/jobs`, tab completion + 5 overlays (`/settings`, `/model`, `/tree`, `/resume`, `/provider`) + OAuth + suspend, fullscreen scroll/scrollbar-drag/prompt-jump, fullscreen mouse drag/double/triple-click selection, fullscreen UTF-8 transcript search, bash error cards + JSONL reload, built-in tool cards + `/tree` previews. |
| `tests/tui/TuiE2ETest.cpp` | 314 | 9 PTY E2E `TEST_CASE`s: non-TTY usage, fullscreen exit transcript print, `--tui-mode regular` clear-and-replay, Escape interrupt, `--session` + `-r` picker, Project Trust prompt, Ctrl+G external editor, slow MCP startup, terminal resize repaint. |

---

## 3. Deletion-Test Classification

Each component is classified into:
- **(a) User-facing feature** — directly visible UX capability (candidates for product scope cuts or CLI delegation).
- **(b) Self-rolled infrastructure** — internal machinery built in-tree (candidates for deletion via library replacement or simpler algorithm).
- **(c) Shallow glue / boilerplate / dead residue** — plumbing, pass-through layers, or unreferenced test hooks (candidates for direct deletion/flattening).

| Component / Files | LOC | Class | Deletion Test Verdict |
|---|---:|---|---|
| `TreeOverlay.cpp` | 1,647 | (a) Feature | **Cut.** Niche DAG tree browser + 3-way branch summarizer; `/fork` / CLI session tools cover linear workflows. |
| `ProviderOverlay.cpp` + `TuiProviders.cpp` | 1,468 | (a) Feature | **Cut.** Duplicates `pike provider` CLI; also forces `HttpClient` and `ProviderManager` into `pike_tui`. |
| `SettingsOverlay.cpp` + `TuiCommands.cpp` settings cycler (L1314–1816) | ~1,353 | (a) Feature + (c) Glue | **Cut.** 500 LOC of manual cycle-plan boilerplate mirroring `settings.json`; users edit config directly or use targeted slash commands. |
| `SessionOverlay.cpp` + `TuiController.cpp` `trash` spawner (L1788–1940) | ~1,430 | (a) Feature + (b) Infra | **Slim heavily (-1,080 LOC) or Cut.** Regex shorthand translator, 3-tier scorer, threaded forest, inline rename/trash duplicate `pike session` CLI; a 350 LOC recent-list picker suffices for `-r`/`/resume` (or `/resume <id>` in Scenario B). |
| `SelectorOverlays.cpp` (`/scoped-models`, `/mcp`) | ~595 | (a) Feature | **Cut.** `/mcp <subcmd>` and `pike mcp` already exist; `/scoped-models` is a multi-select sub-editor for Ctrl+P cycling. Keep `/model` + `/thinking` in Scenario A (~450 LOC). |
| `OverlayController.{hpp,cpp}` | 1,784 | (c) Glue | **Shrink (-1,130 LOC) or Cut.** 29-method `OverlayHost` virtual surface and ~65 pre-ADR-0011 accessors evaporate once 8 of 13 overlays are removed. |
| `FullscreenViewport.{hpp,cpp}` + `TuiNavigation.cpp` + fullscreen branches | ~2,450 | (b) Infra + (a) Feature | **Cut (Reopen ADR-0004).** Re-implements scrollbar, mouse selection, and transcript find that terminals already provide in `regular` mode. |
| `UnicodeTables.cpp` + `Unicode.cpp` + `Unicode.hpp` | 1,828 | (b) Infra | **Replace (-1,650 LOC).** Generated from `utf8proc v2.12.0`; link `utf8proc` directly (already allowlisted in `check_architecture_rules.py:134`). |
| `Theme.{hpp,cpp}` + OSC 10/11/4 plumbing | ~1,505 | (b) Infra + (a) Feature | **Replace (-1,220 LOC).** Drop OKLab/OKHSL/OKLCH math, JSON theme loader, OSC color queries; keep 16-token dark/light/ANSI presets. |
| `Keybindings.{hpp,cpp}` | 856 | (b) Infra + (a) Feature | **Replace (-780 LOC).** 90-action JSON rebinding + conflict checker is overkill; static key dispatch table (~80 LOC) suffices. |
| `ToolRenderers.{hpp,cpp}` (LCS diff + 10 cards) + `BuiltinToolCall.{hpp,cpp}` | 1,940 | (b) Infra + (a) Feature | **Slim (-950 to -1,490 LOC).** Drop ~615 LOC word-level LCS DP intra-line diff; unify card formatters and drop legacy stringified JSONL fallbacks. |
| `GitStatus.{hpp,cpp}` | 576 | (b) Infra | **Cut.** Full `inotify` + worktree + `git` subprocess driver solely for `(branch)` in the footer. |
| `TuiApp.cpp` Wayland/X11 clipboard probe (L277–320, L524–950) | ~520 | (b) Infra | **Cut (or isolate).** Complex async `wl-paste`/`xclip`/`xsel` MIME negotiation; terminal bracketed paste handles text paste natively. |
| `InlineImage.{hpp,cpp}` | 414 | (a) Feature | **Cut.** Kitty/iTerm2 terminal graphics encoding + overlay clipping for rare inline image output. |
| `KeepAwake.{hpp,cpp}` | 233 | (b) Infra | **Cut.** `systemd-inhibit` wrapper + unused `KeepAwakeConfig` test hooks. |
| `TerminalCapabilities.{hpp,cpp}` (OSC 7501/9;4 + dup sanitizer) | ~280 | (b) Infra + (c) Glue | **Slim.** Drop niche OSC 7501 program status, OSC 9;4 progress bar + keepalive timer, and duplicate `ReplaceControlCharacters`. |
| `PromptEditor.{hpp,cpp}` (paste markers, kill-ring, jump) | ~575 | (a) Feature | **Slim.** Keep multiline UTF-8 + soft-wrap + simple undo; drop atomic `[paste #N]` marker tracking/remapping, 60-entry kill-ring, and `JumpForward`/`JumpBackward`. |
| `TerminalInput.{hpp,cpp}` (mouse, OSC replies, rxvt) | ~480 | (b) Infra | **Slim.** Drop SGR mouse, OSC 10/11/4/7501 parsers, and rxvt quirks once fullscreen/OSC-theme are removed. |
| `MarkdownRenderer.{hpp,cpp}` (highlighter + table solver) | ~340 | (b) Infra | **Slim.** Keep `md4c` streaming markdown; drop hand-rolled `HighlightCodeLine` (~107 LOC) and box-drawing table column solver (~225 LOC). |
| `StartupHeader.{hpp,cpp}` | 513 | (a) Feature | **Slim (-360 LOC) or Fold.** Replace verbose multi-section banner with a 3–4 line startup summary. |
| `Completion.{hpp,cpp}` (`SwapAlphaNumeric` + `*ForTest`) | ~275 | (b) Infra + (c) Glue | **Slim.** Prefix/substring match replaces fuzzy-swap; delete dead `ClearFileCompletionCacheForTest`/`FileCompletionWalkCountForTest`. |
| Dead `*ForTest` hooks in `TuiController.{hpp,cpp}`, `TuiNavigation.cpp` | ~70 | (c) Dead Residue | **Delete immediately.** Zero callers anywhere in `src/` or `tests/` post-ADR-0011 (`SetClockForTest`, `SetProgressKeepaliveIntervalForTest`, `SetFlashDurationForTest`, `SetTrashCommandForTest`, `SetTrashTimeoutForTest`). |
| `TextLayout.{hpp,cpp}`, `TerminalSanitize.{hpp,cpp}`, `InputHistory.{hpp,cpp}`, `TerminalSession.{hpp,cpp}`, `include/pike/tui/*`, `TuiSession.cpp` | 1,456 | Core Keep | **Keep.** High fan-in, security-critical sanitization, public seam, and lean POSIX termios RAII. |

---

## 4. Architectural Coupling Map

### 4.1 ADR-0004 (`docs/adr/0004-line-buffered-differential-terminal-renderer.md`)

ADR-0004 currently codifies five design commitments inside `pike_tui`:
1. **Dual screen modes** (`fullscreen` default via `?1049h` alt-screen + `regular` via primary screen clear-and-replay). Dropping fullscreen to standardize on `regular` mode **reopens ADR-0004** (specifically the default mode and viewport scrolling model), eliminating `FullscreenViewport`, `TuiNavigation`, mouse capture, and alt-screen transition choreography (~2,450 LOC).
2. **Line-buffered differential rendering + Synchronized Output (`?2026h/l`)** in `DifferentialRenderer`. Remains fully valid and much simpler (~600 LOC) when single-mode `regular` is kept.
3. **Inline terminal graphics** (Kitty/iTerm2 passthrough + `HideImagesUnderOverlay`). Reopening ADR-0004 to drop inline image rendering removes `InlineImage.{hpp,cpp}` (414 LOC) and Kitty image ID tracking in `DifferentialRenderer`.
4. **Declarative JSON themes + OSC 10/11/4 adaptive `system` theme** (`Theme.cpp`). Reopening ADR-0004 to drop custom JSON themes and OSC color probing saves ~1,220 LOC.
5. **Declarative `keybindings.json`** (`Keybindings.cpp`). Reopening ADR-0004 to use fixed keybindings saves ~780 LOC.

### 4.2 `Session Channel`, `Read Model`, and Lower-Layer Side-Channels

All non-`tui` includes across the 60 `pike_tui` files reveal that the core session boundary is clean, **except for four feature-driven side-channels**:

- **Canonical boundary (KEEP — red line):**
  - `pike/frontend/SessionChannel.hpp` — `Submit`, `Snapshot`, `Subscribe`, `SubscribeCatalogUpdated`, `SwitchModel`, `CycleModel`, `CycleThinkingLevel`, `RefreshModels`, `ReloadProviders`, `SetScopedModels`, `AvailableModels`, `ProviderStatuses`, `ScopedModels`.
  - `pike/session/ReadModel.hpp`, `ConversationRecord.hpp`, `SessionCommand.hpp`, `PromptQueue.hpp` — event-driven transcript projection and command submission.
- **Side-channels that disappear or shrink under cuts:**
  1. **`pike/frontend/ProviderManager.hpp` + `pike/support/HttpClient.hpp`** (`TuiController.hpp`, `OverlayController.hpp`, `TuiProviders.cpp`) — exists **solely** for `/provider` overlay probing/editing. Deleting `ProviderOverlay` + `TuiProviders` removes HTTP client ownership from `pike_tui` completely.
  2. **`pike/session/SessionDirectory.hpp`** (`OverlayController.hpp`, `TuiCommands.cpp`, `TuiController.cpp`) — direct disk session enumeration/rename/delete for `/resume`. Slimming `/resume` to read-only list (or CLI-only management) removes rename/trash side effects from the TUI.
  3. **`pike/config/ProjectTrust.hpp`** (`OverlayController.cpp`, `TuiController.cpp`) — used only for the startup/manual `/trust` consent prompt (keep for security parity, tiny footprint).
  4. **`pike/tools/BashDetailsWire.hpp` + `pike/tools/ToolPipeline.hpp`** (`ToolRenderers.cpp`) — structured bash card details and `StripLeadingWorkspaceCdForDisplay`; low-cost, clean read-only coupling.
- **`pike/support/ProcDriver.hpp` subprocess fan-out (4 callers):** `GitStatus` (`git` reftable), `KeepAwake` (`systemd-inhibit`), `TuiApp.cpp` (`wl-paste`/`xclip`/`xsel`), `TuiController.cpp` (`trash`). Cutting L1 + L7 removes **all four** `ProcDriver` dependencies from `pike_tui`!
- **Third-party headers:** `md4c.h` (`MarkdownRenderer.cpp` only) and `glaze/glaze.hpp` (`BuiltinToolCall.cpp`, `Keybindings.cpp`, `Theme.cpp`, `ToolRenderers.cpp`). Cutting JSON `Keybindings` and JSON `Theme` removes Glaze from two of those four files.

### 4.3 `Terminal Port`, `TuiSession`, and ADR-0011 Test Seam

- **Public seam (`include/pike/tui/` = 142 LOC):**
  - `TuiApp.hpp` (35 LOC): `TuiOptions`, `RunTui`.
  - `TuiSession.hpp` (107 LOC): `TerminalSize`, `ClipboardPaste`, `TerminalPort` (8 virtual methods: `WriteOutput`, `QuerySize`, `ReadClipboardAsync`, `EditExternally`, `SetKeepAwake`, `NotifyTurnComplete`, `SuspendProcess`, `RequestExit`), and `TuiSession` (`Start`, `Stop`, `SendInputBytes`, `Resize`, `HandleSuspendSignal`, `HandleEof`, `ShowOAuthPrompt`, `ExitRequested`, `ExitCode`).
- **Impact of cuts on `TerminalPort` & `tests/tui/` (1,695 LOC):**
  - `TerminalPort` stays intact as the ADR-0011 public seam. If `KeepAwake` and clipboard probing are cut in L7, `SetKeepAwake` and `ReadClipboardAsync` can optionally be retired from `TerminalPort` (or left as no-ops during transition).
  - **Test updates required if L1 + L2 are accepted:**
    - `tests/tui/TuiSessionTest.cpp` (942 LOC): 3 full `TEST_CASE`s (L424–734, ~310 LOC) exclusively test fullscreen scrolling, scrollbar drag, mouse selection, and fullscreen transcript search; 2 subcases (L361–393) test `/settings`, `/tree`, `/provider` overlays; L893–906 & L937–941 test `/tree` previews. All other `TEST_CASE`s (editing, bracketed paste, history, external editor, OSC 52, bash sanitization, `/jobs`, `/name`, `/new`, OAuth, suspend/resume, bash error cards + JSONL reload, tool cards) remain directly valid.
    - `tests/tui/TuiE2ETest.cpp` (314 LOC): 1 `TEST_CASE` (L101–119) asserts fullscreen `?1049h`/`?1049l` exit behavior; the remaining 8 E2E tests work in `regular` mode (`--tui-mode regular` is already tested at L121–150).

---

## 5. Ranked Cut, Consolidation, and Replacement Levers

Levers are ranked by LOC-saved-to-UX-cost ratio and accounted **without double-counting** across levers.

| Rank | Lever | Target Files / Symbols | Est. Net Savings | UX / ADR-0004 / Red-Line Trade-off |
|---|---|---|---:|---|
| **L1** | **Cut heavy CLI-duplicated & power-user overlays + settings cycler** | Delete `TreeOverlay.cpp` (1,647), `ProviderOverlay.cpp` (1,032), `TuiProviders.cpp` (436), `SettingsOverlay.cpp` (853), `TuiCommands.cpp` settings cycler (~500), `/scoped-models` & `/mcp` in `SelectorOverlays.cpp` (~595), `trash` spawner in `TuiController.cpp` (~170); slim `SessionOverlay.cpp` (-910), `OverlayController.{hpp,cpp}` (-1,130), `TuiController` `OverlayHost` glue (-250). | **~6,800 – 7,370 LOC** | **Low–Medium UX cost.** `pike provider`, `pike session`, `pike mcp`, `/mcp <subcmd>`, and `settings.json` already exist. Keeps `/model`, `/thinking`, slim `/resume`, `/trust`. Removes `HttpClient` + `ProviderManager` from `pike_tui`. |
| **L2** | **Drop Fullscreen alt-screen engine; standardize on `regular` primary screen** | Delete `FullscreenViewport.{hpp,cpp}` (1,466), `TuiNavigation.cpp` (478); remove alt-screen/mouse/hit-test branches in `DifferentialRenderer` (-250), `TranscriptView` + `TuiController` + `TuiRender` (-250). | **~2,450 LOC** | **Reopens ADR-0004.** Trades custom alt-screen scrollbar/search/mouse-select for native terminal scrollback, native mouse copy, and native terminal find. *(Alternative: keep minimal alt-screen scroll without search/mouse-select -> saves ~1,100 LOC instead.)* |
| **L3** | **Replace self-rolled Unicode tables with `utf8proc`** | Delete `UnicodeTables.cpp` (1,504) (+ `scripts/generate_unicode_tables.py` bonus); shrink `Unicode.cpp` (238 -> ~90 LOC wrapper over `utf8proc_charwidth`, `utf8proc_grapheme_break_stateful`, `utf8proc_tolower`). | **~1,650 LOC** | **Zero UX loss.** Pure C99, MIT, `-fno-exceptions -fno-rtti`. `utf8proc.h` is **already allowlisted** in `scripts/check_architecture_rules.py:134`. |
| **L4** | **Replace 56-token OKHSL/JSON/OSC `Theme` engine with fixed 16-token palette** | Shrink `Theme.{hpp,cpp}` (1,385 -> ~360): drop OKLab/OKHSL/OKLCH math (~260), JSON loader + embedded JSON (~300), `ParseOscColorResponse` + `Theme::System` (~150); drop OSC 10/11/4/997 handling in `TuiController` (~120). | **~1,220 LOC** | **Reopens ADR-0004.** Drops custom theme JSON files and OSC terminal color auto-synthesis; retains crisp built-in `dark`, `light`, and `ansi16` palettes. |
| **L5** | **Drop customizable `keybindings.json` / 90-action `KeybindingsManager`** | Delete `Keybindings.{hpp,cpp}` (856); replace with ~80 LOC static keybinding table in `TuiController.cpp`. | **~780 LOC** | **Reopens ADR-0004.** Drops user-remappable `keybindings.json`; retains standard readline/Emacs + Pike shortcuts. |
| **L6** | **Drop word-level LCS diff + consolidate `ToolRenderers` & `BuiltinToolCall`** | Remove `kMaxLcsDpCells` LCS DP + unified/numbered diff parsers in `ToolRenderers.cpp` (L340–952, ~615 LOC); unify 10 per-tool cards and legacy JSONL `file_path`/stringified fallbacks (-335 LOC). | **~950 LOC** | **Low UX cost.** Edit cards show standard line-level colored `+/-` diffs instead of intra-line word highlights; keeps concise structured headers for `read`/`edit`/`bash`/`grep`/`find`/`ls`. |
| **L7** | **Cut OS host auxiliaries & niche terminal protocols** | Delete `GitStatus.{hpp,cpp}` (576), `InlineImage.{hpp,cpp}` (414 + ~80 hooks), `KeepAwake.{hpp,cpp}` (233), Wayland/X11 clipboard probes in `TuiApp.cpp` (~520), OSC 7501/9;4 + dup sanitizer in `TerminalCapabilities` (-280). | **~2,100 LOC** | **Medium UX trade-off (itemizable).** Drops footer `(branch)` auto-watch, inline Kitty/iTerm2 images, `systemd-inhibit`, Ctrl+V clipboard image paste (bracketed text paste stays), and OSC 7501/9;4. Removes all `ProcDriver` usage from `pike_tui`. |
| **L8** | **Slim `PromptEditor`, `TerminalInput`, `MarkdownRenderer`, `StartupHeader`, `Completion`, and dead `*ForTest`** | Slim `PromptEditor` (-495: drop paste markers, kill-ring, jump), `TerminalInput` (-480: drop mouse/OSC-color/rxvt), `MarkdownRenderer` (-340: drop `HighlightCodeLine` + GFM table width solver), `StartupHeader` (-360), `Completion` (-275: drop fuzzy-swap + `*ForTest`), dead `*ForTest` in `TuiController` (-70). | **~2,020 LOC** | **Low–Medium UX cost.** Keeps multiline UTF-8 editing, soft-wrap, undo, `md4c` streaming markdown, Kitty CSI-u + bracketed paste, and slash/`@` completion. |

---

## 6. Target Scenarios

### Scenario A — Balanced Interactive TUI (Target `<=15k LOC` -> **~13,350 LOC**)

Applies **L1 + L2 + L3 + L4 + L5 + L6 + L7 + L8** with balanced retention:

- **What survives:**
  - Single-mode primary-screen `regular` `DifferentialRenderer` with Synchronized Output (`?2026h/l`), native terminal scrollback, native mouse selection, and OSC 133 prompt marks.
  - `md4c` streaming Markdown renderer (headings, bold/italic, lists, blockquotes, fenced code blocks, OSC 8 links), structured `ToolRenderers` (`read`, `edit`, `bash`, `grep`, `find`, `ls`, generic) with line-level colored diffs, and `TerminalSanitize` injection protection.
  - Multiline UTF-8 `PromptEditor` with soft-wrap, undo, bracketed paste, `InputHistory`, external editor (`Ctrl+G`), and slash/`@path` `Completion`.
  - Focused modal pickers: `/model`, `/thinking`, slim `/resume` (recent list + substring filter), and `/trust` consent prompt.
  - Core slash commands (`/help`, `/model`, `/thinking`, `/resume`, `/new`, `/name`, `/compact`, `/jobs`, `/mcp <subcmd>`, `/copy`, `/trust`, `/quit`, `!`).
  - `utf8proc` for Unicode width/graphemes/case-folding; fixed dark/light/ANSI16 `Theme`; full ADR-0011 `TerminalPort` + `TuiSession` public seam.
- **Resulting footprint by cluster:**
  - Cluster 1 (Overlays: `/model`, `/thinking`, slim `/resume`, `/trust`, completion dock): **~1,450 LOC** (down from 7,815)
  - Cluster 2 (`TuiController`, `TuiCommands`, `TuiRender`): **~3,550 LOC** (down from 6,128)
  - Cluster 3 (`DifferentialRenderer` regular-only, `TranscriptView`, `MarkdownRenderer`, `ToolRenderers`, `BuiltinToolCall`, `Theme`, `StartupHeader`): **~3,700 LOC** (down from 8,688)
  - Cluster 4 (`TerminalInput`, `PromptEditor`, `Completion`, `InputHistory`): **~2,280 LOC** (down from 4,388)
  - Cluster 5 (`Unicode` via `utf8proc`, `TextLayout`, `TerminalSanitize`): **~1,110 LOC** (down from 2,758)
  - Cluster 6 (`include/pike/tui/*`, `TuiSession`, `TuiApp`, `TerminalSession`, `TerminalCapabilities`): **~1,260 LOC** (down from 2,964)
  - **Total: ~13,350 LOC** (**-19,391 LOC / -59.2%**), leaving **~1,650 LOC of budget headroom** below the 15k cap (enough to selectively restore clipboard image paste ~520 LOC or a slim fullscreen scroll mode if #59 requires it).

### Scenario B — Aggressive Lean Core TUI (Target `<=10k LOC` -> **~8,350 LOC**)

Starts from Scenario A (~13,350 LOC) and removes all modal UI chrome and secondary formatting layers:

- **Additional cuts beyond Scenario A (-5,000 LOC):**
  1. **Zero modal overlay framework (-1,250 LOC):** Delete `OverlayController`, `SelectorOverlays`, and `SessionOverlay`. `/model <id>`, `/thinking <level>`, and `/resume <id-prefix>` use slash-command arguments + Tab completion; `/trust` becomes a ~120 LOC inline `[y/N]` prompt in `TuiController`.
  2. **Slim controller & slash commands (-1,100 LOC):** Drop `OverlayHost` inheritance entirely and trim secondary slash commands (`/clone`, `/export`, `/import`, `/fork`, `!`/`!!` live shell streaming) in favor of CLI subcommands.
  3. **Minimal Markdown, unified tool cards, simpler transcript (-1,440 LOC):** Streamline `MarkdownRenderer` to ~250 LOC (plain fenced blocks + inline emphasis/headings), unify `ToolRenderers` + `BuiltinToolCall` to ~450 LOC (single compact card template + line diff), slim `TranscriptView` to ~550 LOC (drop per-card collapse toggles), fold `StartupHeader` into 3 lines in `TuiRender`.
  4. **Minimal input & slash-only completion (-860 LOC):** Trim `TerminalInput` to standard VT/xterm + bracketed paste (~550 LOC), minimal multiline `PromptEditor` (~480 LOC), slash-only `Completion` dropping the `@path` filesystem crawler (~220 LOC).
  5. **Drop OSC 52 `/copy` + OSC 9 notifications (-150 LOC):** Slim `TerminalCapabilities` to ~200 LOC.
- **Resulting footprint by cluster:**
  - Cluster 1: **0 LOC** | Cluster 2: **~2,450 LOC** | Cluster 3: **~2,260 LOC** | Cluster 4: **~1,420 LOC** | Cluster 5: **~1,110 LOC** | Cluster 6: **~1,110 LOC**
  - **Total: ~8,350 LOC** (**-24,391 LOC / -74.5%**), leaving **~1,650 LOC headroom** below 10k while keeping every red line intact (`Headless Core`, `Session Channel`, `Read Model`, `-fno-exceptions -fno-rtti`, `Terminal Port` + `TuiSession` offline tests, `TerminalSanitize`, `utf8proc`).

---

## 7. Open Decisions for #59

1. **Screen mode (ADR-0004 reopen):** Standardize on primary-screen `regular` mode (saves ~2,450 LOC, relies on native terminal scrollback/copy/find) vs. retain a stripped-down fullscreen alt-screen viewport without search/scrollbar-drag/mouse-selection (saves ~1,100 LOC, costs ~1,350 LOC of headroom).
2. **Surviving modal overlays:** Keep minimal `/model`, `/thinking`, slim `/resume`, and `/trust` (Scenario A, ~1,450 LOC) vs. go command-argument + Tab-completion only with inline `/trust` (Scenario B, ~0 LOC modal framework).
3. **`utf8proc` packaging:** Fetch via `cmake/Dependencies.cmake` tag-keyed FetchContent cache (consistent with `md4c` and `glaze`) vs. system `pkg-config`/`find_library`.
4. **Clipboard image paste (`TuiApp.cpp` ~520 LOC):** Drop Wayland/X11 `wl-paste`/`xclip`/`xsel` probing (users attach images via file paths or `@path`) vs. keep within Scenario A's 1,650 LOC headroom.
5. **`TerminalPort` surface cleanup:** Retire `SetKeepAwake` (and optionally `ReadClipboardAsync`) from `include/pike/tui/TuiSession.hpp` and `tests/tui/VirtualTerminal.hpp` alongside L7 cuts.
