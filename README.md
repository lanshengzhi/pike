# Pike

[![verification](https://github.com/lanshengzhi/pike/actions/workflows/verify.yml/badge.svg)](https://github.com/lanshengzhi/pike/actions/workflows/verify.yml)

Pike is a Linux coding agent. Work interactively in a terminal, send a prompt from a shell script, or drive a session from another application over the Host Protocol. Pike can read and change files, run commands and call MCP services. Review [project trust](docs/configuration.md) and [tool permissions](docs/tools.md) before running it in an unfamiliar workspace.

## Build and try it

Install CMake 3.25 or newer, Ninja, a C++23 compiler, libcurl development headers (e.g. `libcurl4-openssl-dev`) and glibc with `libutil`. The `dev` preset uses Clang 19 or newer with libstdc++. For GCC 13 or newer, use the `gcc` preset and `build/gcc` instead. The first configure needs network access to fetch missing dependencies. CMake caches them under `$XDG_CACHE_HOME/pike-fetchcontent` or `~/.cache/pike-fetchcontent`.

From the repository root, build the executable and ask the built-in mock for a reply. This example needs no model credentials and saves no session.

```sh
cmake --preset dev
cmake --build build/dev --target pike
PIKE_PROVIDER=mock ./build/dev/pike --no-session --no-approve --no-hooks --no-mcp -p "hello"
```

Expect `Hello from the pike mock adapter.` on stdout.

Every `pike` build by default protects the Pike process's memory and environment from other same-user programs by disabling dumping at startup; if that fails, `pike` exits `2` before doing work. The trade-off is no core dumps or same-user debugger attach on protected builds, and secrets in files readable by the same user are not covered. For local debugging with core dumps or `gdb`/`lldb`/`strace`, configure explicitly with `-DPIKE_PROCESS_DUMPABLE=ON` (a CMake option, never an environment variable). See [process memory and environment](docs/usage.md#process-memory-and-environment).

## Install

```sh
cmake --preset release
cmake --build build/release --target pike
cmake --install build/release --prefix ~/.local
```

Put `~/.local/bin` on your `PATH`, or use `./build/dev/pike` in place of `pike` in the guides. See [CMake presets](CMakePresets.json) for the available builds.

## Use Pike

- **Terminal** — [configure a provider](docs/configuration.md), then run `pike` in your project. Type `/hotkeys` for the active bindings.
- **Shell** — [choose an invocation](docs/usage.md) for a final answer, an event stream or direct generation. `pike --help` lists the main options. Use a command's own help for details.
- **Application** — [initialize the Host Protocol](docs/host-protocol.md) to send commands, answer interaction requests and follow session state.
- **Sessions** — [continue, branch, export and recover work](docs/sessions.md).
- **Tools** — [choose tools and configure MCP, Codemode and Hooks](docs/tools.md). Shell commands and external services need their own isolation.

## Verification

Run `./scripts/check.sh` for the full gate. [Development instructions](AGENTS.md) cover setup and targeted checks. [Benchmarks](scripts/bench/README.md) run separately.

See the [glossary](GLOSSARY.md) for domain terms, [architecture decisions](docs/adr/) for design rationale and [coding standards](CODING_STANDARDS.md) for review guidance.

## License

This repository has no license file. Resolve licensing before distributing Pike or accepting external contributions.
