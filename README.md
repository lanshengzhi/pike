# pike

[![verification](https://github.com/lanshengzhi/pike/actions/workflows/verify.yml/badge.svg)](https://github.com/lanshengzhi/pike/actions/workflows/verify.yml)

**pike** is a deterministic, zero-daemon-capable, Linux-native C++23 coding-agent runtime ([ADR-0014](docs/adr/0014-zero-legacy-coding-engine-architecture.md)). It combines a single-threaded `epoll` reactor, zero-exception C++23 `Task<T>` coroutines, a controlled `eventfd`-backed `OffloadPool`, direct native multi-provider streaming (`anthropic`, `openai`, `gemini`, `openrouter`, and custom OpenAI-compatible endpoints), a multi-session `WorkspaceEngine` with first-class `explore` / `worker` (isolated `git worktree`) / `reviewer` subagents (`delegate_agent`, `wait_agents`), cache-monotonic context compilation, ACID SQLite WAL session persistence with FTS5 `session_search`, kernel-enforced `Landlock`/namespace sandboxing, persistent PTY sessions (`exec_command`, `write_stdin`, `manage_process`) with `>16 KiB` artifact spillover, suspendable `PolicyGate` approvals (`[y]/[a]/[n]`, `/approve`, `/reject`), Git shadow-index workspace checkpoints (`/undo`), embedded `tree-sitter` symbol navigation (`repo_outline`, `read_symbol`), atomic multi-file `apply_patch`, LSP stdio diagnostics, MCP (`stdio` & Streamable HTTP with `tool_search` deferred discovery), a native ACP JSON-RPC 2.0 server (`pike acp`), an optional local `AF_UNIX` multi-client daemon (`pike daemon` / `--connect`), and a thin-channel differential TUI.

## Requirements

- Linux (`epoll`, `eventfd`, `pidfd`, `timerfd`, POSIX)
- CMake ≥ 3.25, Ninja, and a C++23 compiler (GCC ≥ 13, or Clang ≥ 19 with libstdc++)
- System `libcurl` development headers (e.g. `libcurl4-openssl-dev`) and glibc `libutil`
- Network on first configure only (`FetchContent` caches third-party sources in `$XDG_CACHE_HOME/pike-fetchcontent`, overridable via `-DFETCHCONTENT_BASE_DIR`); `ccache` and `ld.lld` are auto-detected

## Build & Quick Start

```bash
cmake --preset dev
cmake --build build/dev

# Offline sanity check (no network required)
PIKE_PROVIDER=mock ./build/dev/pike exec "hello"
PIKE_PROVIDER=mock ./build/dev/pike exec --json "hello"

# Session management & built-in multi-provider catalog (resolves ANTHROPIC_API_KEY, OPENAI_API_KEY, GEMINI_API_KEY, OPENROUTER_API_KEY lazily)
./build/dev/pike models
./build/dev/pike session list --all
./build/dev/pike --model anthropic/claude-sonnet-4-5

# Standard ACP JSON-RPC 2.0 server (stdio) or local AF_UNIX workspace daemon
./build/dev/pike acp
./build/dev/pike daemon --idle-timeout-ms 300000
./build/dev/pike --connect
```

Other presets in [CMakePresets.json](CMakePresets.json): `release`, `clang`, `sanitize`. To install the built binary:

```bash
cmake --preset release
cmake --build build/release --target pike
cmake --install build/release --prefix ~/.local
```

### XDG Configuration & State Paths

- **Config (`$PIKE_CONFIG_DIR` or `$XDG_CONFIG_HOME/pike`, default `~/.config/pike`):** `config.json` (pure `snake_case`), `trust.json`, `mcp.json`, `keybindings.json`, `skills/`, `prompts/`, `themes/` (plus trusted workspace `.pike/config.json` and `.pike/*` resources).
- **Data (`$PIKE_DATA_DIR` or `$XDG_DATA_HOME/pike`, default `~/.local/share/pike`):** `pike.db`, `sessions/`, `mcp-credentials.json`.
- **State (`$PIKE_STATE_DIR` or `$XDG_STATE_HOME/pike`, default `~/.local/state/pike`):** `artifacts/`, `snapshots/`.
- **Runtime (`$PIKE_RUNTIME_DIR` or `$XDG_RUNTIME_DIR/pike`):** `daemon.sock`.

Run `./build/dev/pike --help` for the complete CLI reference, or `/hotkeys` inside the TUI for active keybindings.

## Verification

```bash
./scripts/check.sh                        # Full gate: lint/format/architecture checks + build + full suite
./scripts/check.sh "*Task*"               # Fast targeted loop: incremental build + filtered doctest cases
./build/dev/pike_tests -tc="*Result*"     # Direct binary iteration
```

Sanitizer coverage:

```bash
cmake --preset sanitize
PIKE_BUILD_DIR=build/sanitize PIKE_SKIP_LINT=1 ./scripts/check.sh
```

Record a live stream as an offline fixture (credential headers are redacted automatically):

```bash
PIKE_TRACE=/tmp/session.sse ./build/dev/pike -p "diagnose this"
PIKE_PROVIDER=mock PIKE_MOCK_SSE=/tmp/session.sse ./build/dev/pike -p "replay"
```

## Documentation

Source code, `CMakeLists.txt`, and `scripts/check_*.py` are the single source of truth for flags, schemas, and module wiring. Narrative docs cover only invariants, vocabulary, and architectural boundaries:

- [AGENTS.md](AGENTS.md) — operational playbook, verification commands, and engineering rules.
- [GLOSSARY.md](GLOSSARY.md) — authoritative domain vocabulary.
- [docs/adr/](docs/adr/) — architecture decision records.

## Limitations and Non-Goals

- **Linux only.** Windows and macOS are out of scope; the core targets `epoll` and Linux/POSIX primitives directly.
- **No in-process scripting runtime.** Extensibility uses MCP, Skills, Prompt Templates, Themes, and machine JSON/RPC protocols ([ADR-0014](docs/adr/0014-zero-legacy-coding-engine-architecture.md)).

## License

This repository does not contain a `LICENSE` file yet. Add one before distributing or accepting external contributions.
