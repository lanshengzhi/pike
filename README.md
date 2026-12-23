# pike

[![verification](https://github.com/lanshengzhi/pike/actions/workflows/verify.yml/badge.svg)](https://github.com/lanshengzhi/pike/actions/workflows/verify.yml)

**pike** is a deterministic, standalone, Linux-native C++23 coding-agent runtime. It combines a single-threaded `epoll` reactor, zero-exception `Task<T>` coroutines, an `eventfd`-backed `OffloadPool`, direct multi-provider streaming, cache-monotonic context compilation, append-only JSONL session persistence, MCP (`stdio` and Streamable HTTP), and a differential TUI.

## Requirements

- Linux (`epoll`, `eventfd`, `pidfd`, `timerfd`, POSIX)
- CMake ≥ 3.25, Ninja, and a C++23 compiler (GCC ≥ 13, or Clang ≥ 19 with libstdc++)
- System `libcurl` development headers (e.g. `libcurl4-openssl-dev`) and glibc `libutil`
- Network on first configure only (`FetchContent` caches third-party sources in `$XDG_CACHE_HOME/pike-fetchcontent`, overridable via `-DFETCHCONTENT_BASE_DIR`); `ccache`, `mold`, and `ld.lld` are auto-detected

## Build & Quick Start

```bash
cmake --preset dev
cmake --build build/dev

# Offline sanity check (no network required)
PIKE_PROVIDER=mock ./build/dev/pike -p "hello"
PIKE_PROVIDER=mock ./build/dev/pike --mode json "hello"
printf '{"type":"request","id":"1","command":"initialize","params":{"protocol_version":1}}\n' | PIKE_PROVIDER=mock ./build/dev/pike --mode host --no-session

# Model catalog, provider auth, MCP, probe, generate & session management
./build/dev/pike --list-models
./build/dev/pike provider list
./build/dev/pike provider login anthropic --oauth     # or API key via --api-key-stdin / masked prompt
./build/dev/pike provider logout anthropic
./build/dev/pike mcp list --offline                  # inspect static mcp.json without connecting (--no-connect)
./build/dev/pike probe --json
PIKE_PROVIDER=mock ./build/dev/pike generate --json --prompt "hello"
./build/dev/pike session list --all
./build/dev/pike --model anthropic/claude-sonnet-4-5
```

Other presets in [CMakePresets.json](CMakePresets.json): `gcc`, `release`, `sanitize`. To install the built binary:

```bash
cmake --preset release
cmake --build build/release --target pike
cmake --install build/release --prefix ~/.local
```

### Runtime & TUI Highlights

- **Providers, OAuth & text generation**: Native Anthropic Messages, OpenAI Responses, OpenAI Chat Completions, and Gemini adapters with declarative `providers.<name>.compat` (and per-model `compat`) wire overrides, configurable `thinking_budgets`, native PDF `DocumentBlock` + `output_schema`, `pike provider` credential/OAuth commands (`list`, `add`, `remove`, `login [--oauth]`, `logout`, `test`, `print-api-key`, `print-bearer-token`), and direct `pike generate --json` / `daemon_generate_text` (with optional read-only `investigate` mode).
- **MCP & Codemode**: `stdio` and Streamable HTTP (`POST` + persistent `GET` SSE) servers with live `notifications/tools/list_changed` & `notifications/message`, OAuth auto-discovery/DCR/HTTP `403` step-up, `deferred`/`direct`/`codemode`/`hidden` exposure modes, and `pike mcp list --offline` (`--no-connect`).
- **Host Protocol & Execution Policy**: Unified `attachments[]` backed by a content-addressed **Media Blob Store**, read-only `extra_read_roots` alongside writable `extra_roots`, structured `invoked_skills[]` + Headless Slash Command Registry, top-level `shell_path` / `shell_command_prefix` for `bash`, and offline-first `pike probe --json` / `daemon_probe`.
- **Differential TUI**: Multi-language syntax highlighting, live edit diff previews, bash elapsed timer, auto wheel velocity (`tui.fullscreen_wheel_scroll_lines: "auto"`), `.gitignore`-aware file completion, CLI `@file` launch, and missing-cwd recovery.

### Tool selection

Pike starts with `read,bash,edit,write,grep,find,codemode`. Use `--tools read,grep` for a fixed selection or `--tools +ls,-write` to adjust defaults in order. Only the first form accepts `*` patterns. Settings in `default_tools` can combine a base list and exact modifiers. `--no-tools` starts empty and `--no-builtin-tools` skips built-in defaults. Both allow explicit additions. An exact modifier such as `--tools +mcp__docs__lookup` activates the named tool when its server registers it, including deferred tools. Hidden tools and explicit exclusions still take precedence.

MCP servers default to `codemode`. Set a server’s exposure to `deferred` to enable discovery with `tool_search`. Search results become directly callable on the next model turn unless codemode-only mode suppresses the declaration. Use `--tools read,tool_search,mcp__docs__*` to restrict discovery to one server. A list without an `mcp__` entry keeps indirect MCP tools reachable through selected helpers. Use `--exclude-tools` for a persistent exclusion across all routes. Resuming a session applies the current built-in selection and restores eligible MCP promotions in their recorded order. Print mode fails on malformed local MCP configuration even when connections start in the background.

See [the host protocol](docs/host-protocol.md#mcp-runtime-exposure-modes-and-live-transport-adr-0005) for the wire format and [ADR-0005](docs/adr/0005-ephemeral-mcp-and-immutable-session-genesis.md) for provider capabilities.

### XDG Configuration & State Paths

- **Config (`$PIKE_CONFIG_DIR`, `$PIKE_AGENT_DIR`, or `$XDG_CONFIG_HOME/pike`, default `~/.config/pike`):** `config.json`, `trust.json`, `mcp.json`, `keybindings.json`, `skills/`, `prompts/`, `themes/` (plus trusted workspace `.pike/config.json` and `.pike/*` resources). Passing `--agent-dir <dir>` unifies config, data, and state under one directory. All Pike-owned JSON contracts use `snake_case`.
- **Data (`$PIKE_DATA_DIR`, `$PIKE_AGENT_DIR`, or `$XDG_DATA_HOME/pike`, default `~/.local/share/pike`):** `sessions/--<encoded-cwd>--/`, `blobs/` (content-addressed **Media Blob Store**), `mcp-credentials.json`, `provider-credentials.json`.
- **State (`$PIKE_STATE_DIR`, `$PIKE_AGENT_DIR`, or `$XDG_STATE_HOME/pike`, default `~/.local/state/pike`):** `artifacts/`, `model-catalog-cache.json`.

Run `./build/dev/pike --help` for the complete CLI reference, or `/hotkeys` inside the TUI for active keybindings.

## Verification

```bash
./scripts/install-lint-tools.sh           # Once per machine: pinned clang-format / clang-tidy for the gate
./scripts/check.sh                        # Full gate: lint/format/architecture checks + build + full suite
./scripts/check.sh "*Task*"               # Fast targeted loop: incremental build + filtered doctest cases
./build/dev/pike_tests -tc="*Result*"     # Direct binary iteration
```

Sanitizer coverage:

```bash
./scripts/check.sh --sanitize
```

Record a live stream as an offline fixture (credential headers are redacted automatically):

```bash
PIKE_TRACE=/tmp/session.sse ./build/dev/pike -p "diagnose this"
PIKE_PROVIDER=mock PIKE_MOCK_SSE=/tmp/session.sse ./build/dev/pike -p "replay"
```

## Documentation

Source code, `CMakeLists.txt`, and `scripts/check_*.py` are the single source of truth for flags, schemas, and module wiring. Narrative docs cover only invariants, vocabulary, and architectural boundaries:

- [AGENTS.md](AGENTS.md) — build, verification, and agent-skill workflow pointers.
- [GLOSSARY.md](GLOSSARY.md) — canonical domain vocabulary.
- [CODING_STANDARDS.md](CODING_STANDARDS.md) — non-mechanical code review judgement calls.
- [docs/host-protocol.md](docs/host-protocol.md) — Versioned snake_case Host Protocol, scoped history projection, and daemon attachment contract.

## Limitations and Non-Goals

- **Linux only.** Windows and macOS are out of scope; the core targets `epoll` and Linux/POSIX primitives directly.
- **No in-process scripting runtime.** Extensibility uses MCP, Skills, Prompt Templates, Themes, and machine JSON/RPC protocols (while `codemode` runs in a process-isolated QuickJS worker).

## License

This repository does not contain a `LICENSE` file yet. Add one before distributing or accepting external contributions.
