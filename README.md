# pike

[![verification](https://github.com/lanshengzhi/pike/actions/workflows/verify.yml/badge.svg)](https://github.com/lanshengzhi/pike/actions/workflows/verify.yml)

**pike** is a deterministic, single-threaded C++23 coding-agent runtime for Linux. It targets external behavioral and format parity with `pi` (`settings.json`, `keybindings.json`, `themes/*.json`, JSONL v3 sessions, CLI/JSON/RPC modes, interactive TUI, built-in tools, Codemode, and MCP), while delegating upstream inference to a local Model Gateway (`magpie` by default) and excluding an in-process Node.js/TypeScript runtime.

## Requirements

- Linux (`epoll`, `pidfd`, `timerfd`, POSIX)
- CMake ≥ 3.25, Ninja, and a C++23 compiler (GCC ≥ 13, or Clang ≥ 19 with libstdc++)
- System `libcurl` development headers (e.g. `libcurl4-openssl-dev`) and glibc `libutil`
- Network on first configure only (`FetchContent` caches third-party sources in `$XDG_CACHE_HOME/pike-fetchcontent`, overridable via `-DFETCHCONTENT_BASE_DIR`); `ccache` and `ld.lld` are auto-detected
- A running local Model Gateway (`magpie serve`) for online inference; offline mock and tests need none

## Build & Quick Start

```bash
cmake --preset dev
cmake --build build/dev

# Offline sanity check (no gateway required)
PIKE_PROVIDER=mock ./build/dev/pike -p "hello"

# Online with magpie
./build/dev/pike --list-models
./build/dev/pike --model provider/model
```

Other presets in [CMakePresets.json](CMakePresets.json): `release`, `clang`, `sanitize`. To install the built binary:

```bash
cmake --preset release
cmake --build build/release --target pike
cmake --install build/release --prefix ~/.local
```

- Run `./build/dev/pike --help` for the complete CLI reference.
- Run `/hotkeys` inside the TUI for active keybindings, or inspect `spec/pi/schemas/` and `spec/pi/parity/` for `settings.json`, `keybindings.json`, and `themes/*.json` schemas.

## Verification

```bash
./scripts/check.sh                        # Full gate: lint/format/parity/architecture checks + build + full suite
./scripts/check.sh "*SseParser*"          # Fast targeted loop: incremental build + filtered doctest cases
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

Source code, `CMakeLists.txt`, `spec/pi/`, and `scripts/check_*.py` are the single source of truth for flags, schemas, and module wiring. Narrative docs cover only invariants, vocabulary, and architectural boundaries:

- [AGENTS.md](AGENTS.md) — operational playbook, verification commands, and engineering rules.
- [GLOSSARY.md](GLOSSARY.md) — authoritative domain vocabulary.
- [docs/adr/](docs/adr/) — architecture decision records.

## Limitations and Non-Goals

- **Linux only.** Windows and macOS are out of scope; the core targets `epoll` and POSIX primitives directly.
- **Local Model Gateway boundary.** Provider accounts, credentials, and upstream routing live in the gateway, not in Pike ([ADR-0011](docs/adr/0011-local-model-gateway-contract.md)). `/model` uses the startup catalog snapshot.
- **No in-process TypeScript runtime.** Extensibility uses `--mode rpc`, MCP, Skills, Prompt Templates, Themes, and embedded QuickJS-ng Codemode ([ADR-0008](docs/adr/0008-pi-external-parity-and-runtime-boundaries.md)).

## License

This repository does not contain a `LICENSE` file yet. Add one before distributing or accepting external contributions.
