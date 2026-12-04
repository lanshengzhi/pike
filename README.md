# pike

[![verification](https://github.com/lanshengzhi/pike/actions/workflows/verify.yml/badge.svg)](https://github.com/lanshengzhi/pike/actions/workflows/verify.yml)

**pike** is a deterministic, standalone, Linux-native C++23 coding-agent runtime ([ADR-0001](docs/adr/0001-single-threaded-epoll-coroutines-and-offload-pool.md)). It combines a single-threaded `epoll` reactor, zero-exception `Task<T>` coroutines, an `eventfd`-backed `OffloadPool`, direct multi-provider streaming, cache-monotonic context compilation, append-only JSONL session persistence, MCP (`stdio` and Streamable HTTP), and a differential TUI ([ADR-0004](docs/adr/0004-line-buffered-differential-terminal-renderer.md)).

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
printf '{"id":"1","type":"get_state"}\n' | PIKE_PROVIDER=mock ./build/dev/pike --mode rpc --no-session

# Model catalog & session management
./build/dev/pike --list-models
./build/dev/pike session list --all
./build/dev/pike --model anthropic/claude-sonnet-4-5
```

Other presets in [CMakePresets.json](CMakePresets.json): `gcc`, `release`, `sanitize`. To install the built binary:

```bash
cmake --preset release
cmake --build build/release --target pike
cmake --install build/release --prefix ~/.local
```

### XDG Configuration & State Paths

- **Config (`$PIKE_CONFIG_DIR`, `$PIKE_AGENT_DIR`, or `$XDG_CONFIG_HOME/pike`, default `~/.config/pike`):** `config.json`, `trust.json`, `mcp.json`, `keybindings.json`, `skills/`, `prompts/`, `themes/` (plus trusted workspace `.pike/config.json` and `.pike/*` resources). Passing `--agent-dir <dir>` unifies config, data, and state under one directory. All Pike-owned JSON contracts use `snake_case`.
- **Data (`$PIKE_DATA_DIR`, `$PIKE_AGENT_DIR`, or `$XDG_DATA_HOME/pike`, default `~/.local/share/pike`):** `sessions/--<encoded-cwd>--/`, `mcp-credentials.json`, `provider-credentials.json`.
- **State (`$PIKE_STATE_DIR`, `$PIKE_AGENT_DIR`, or `$XDG_STATE_HOME/pike`, default `~/.local/state/pike`):** `artifacts/`, `model-catalog-cache.json`.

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
- **No in-process scripting runtime.** Extensibility uses MCP, Skills, Prompt Templates, Themes, and machine JSON/RPC protocols ([ADR-0007](docs/adr/0007-native-runtime-boundaries-and-multi-session-hosting.md)).

## License

This repository does not contain a `LICENSE` file yet. Add one before distributing or accepting external contributions.
