# Align External Contract with pi Except Local Gateway and In-Process TS Runtime

Status: accepted

## Context

Pike began as a C++23 coding-agent runtime with its own CLI flags, slash commands, MCP configuration schema, XDG paths, and workspace-confined file tools, while borrowing core semantics (branched sessions, compaction, steering/follow-up queues, and [ADR-0007](./0007-cancellation-first-class-terminal-outcome.md) cancellation outcomes) from `pi` (`/home/lansy/Work/github/pi`). Maintaining a partial dialect creates unnecessary cognitive and integration friction for operators, models, and downstream hosts switching between `pi` and `pike`.

At the same time, Pike's core engineering invariants remain non-negotiable: a self-contained, single-threaded Linux C++23 binary (`-fno-exceptions -fno-rtti`, [ADR-0001](./0001-single-threaded-epoll-reactor-and-nested-pump.md), [ADR-0002](./0002-self-contained-dependencies-and-embedded-quickjs.md)), strict `SessionCommand` / `ReadModel` layering ([ADR-0004](./0004-three-stage-message-model-and-single-read-model.md)), Agentic Ergonomics ([ADR-0005](./0005-agentic-ergonomics.md)), offline deterministic verification, and delegating upstream inference to a local Model Gateway ([ADR-0011](./0011-local-model-gateway-contract.md)).

## Decision

Pike targets full external behavioral and format parity with `pi` across CLI flags, interactive TUI, slash commands, built-in tools, Codemode, MCP configuration and Tool Exposure, settings, themes, keybindings, Project Trust, Context Files, Skills, Prompt Templates, JSON/RPC machine modes, and session files — with exactly **two explicit architectural boundaries**:

1. **Inference and provider layer delegated to a local Model Gateway ([ADR-0011](./0011-local-model-gateway-contract.md)).** Pike does not implement in-process provider accounts, OAuth/API-key credential stores, provider catalogs, or upstream model routing (`/login`, `/logout`, `auth.json`, `models.json`, custom providers, virtual-model routers). All online inference flows through a single local Model Gateway.
2. **No in-process Node.js or TypeScript runtime ([ADR-0002](./0002-self-contained-dependencies-and-embedded-quickjs.md)).** TypeScript extensions (`extensions/`), npm-installed Pi Packages, and the in-process TypeScript SDK (`createAgentSession`) sit outside Pike's single-binary boundary. Programmatic hosting uses `--mode rpc`; extensibility uses MCP servers, Skills, Prompt Templates, Themes, and Codemode (with optional git/local resource directories for skills, prompts, and themes, never executable JS/TS extension hooks).

### Independent directory namespace with 100% format parity

Pike keeps its own directory and environment namespace so Pike and `pi` can coexist cleanly on the same machine without colliding, while every file format inside those directories matches `pi` verbatim:

- **Agent Directory**: defaults to `~/.pike/agent`, overridable via `PIKE_AGENT_DIR` (retiring the legacy `$XDG_CONFIG_HOME/pike` and `$XDG_DATA_HOME/pike` split). Holds `settings.json`, `keybindings.json`, `mcp.json`, `trust.json`, `AGENTS.override.md` / `AGENTS.md` / `CLAUDE.md`, `SYSTEM.md`, `APPEND_SYSTEM.md`, `skills/`, `prompts/`, `themes/`, and `sessions/`.
- **Project directory**: `.pike/` under the working directory (mirroring `.pi/`), holding `.pike/settings.json`, `.pike/mcp.json`, `.pike/SYSTEM.md`, `.pike/APPEND_SYSTEM.md`, `.pike/skills/`, `.pike/prompts/`, and `.pike/themes/`. Project `.agents/skills` directories in the working directory and ancestors are discovered identically to `pi`.
- **Sessions**: stored in `pi` JSONL v3 format ([ADR-0009](./0009-pi-jsonl-v3-session-format.md)) under `<agent-dir>/sessions/--<encoded-cwd>--/<timestamp>_<session-id>.jsonl`, overridable via `PIKE_SESSION_DIR` or `--session-dir`.
- **Process markers and shell tool environment**: CLI and RPC entry points export `AI_AGENT=pike` and `PIKE_CODING_AGENT=true`. Commands executed by the LLM-callable `bash` tool receive `PIKE_SESSION_ID`, `PIKE_SESSION_FILE`, `PIKE_MODEL`, `PIKE_REASONING_LEVEL` (and `PIKE_PROVIDER` when reported by the Model Gateway), resolved per command and never injected into user `!`/`!!` commands.

### Security model: unconfined file tools and Project Trust

- **Retire default workspace-root confinement in `ToolPipeline`.** Built-in file tools (`read`, `write`, `edit`, `grep`, `find`, `ls`) resolve relative paths against the working directory, expand `~`, and access paths permitted to the OS user (preserving regular-file checks). Because `bash` already runs with the OS user's permissions, confining only file tools created friction without establishing a real security boundary; real isolation belongs at the OS user, container, or VM layer, matching `pi`'s security model.
- **Adopt `pi` Project Trust.** Trust-gated project resources (`.pike/settings.json`, `.pike/mcp.json`, `.pike/skills`, `.pike/prompts`, `.pike/themes`, `.pike/SYSTEM.md`, `.pike/APPEND_SYSTEM.md`, and project `.agents/skills`) load only after Project Trust is granted via `--approve`, a saved decision in `<agent-dir>/trust.json` (`/trust`), or `defaultProjectTrust: "always"`. As in `pi`, `sessionDir` is read before trust resolution and Context Files (`AGENTS.override.md`, `AGENTS.md`, `CLAUDE.md`) load regardless of trust unless `--no-context-files` is set.

## Considered options

- **Share `~/.pi/agent` and `.pi/` directly.** Rejected: sharing live state directories couples upgrades, trust decisions, and settings (especially `pi`-only provider/extension entries) across two independent runtimes. Keeping `~/.pike/agent` and `.pike/` with 100% identical file formats lets operators copy, symlink, or pass `--session <path>` directly between tools without accidental cross-contamination.
- **Implement a QuickJS-ng subset for extensions.** Rejected: it would neither run existing `pi` TypeScript extensions nor avoid maintaining a bespoke extension API dialect.
- **Bundle a Node/Bun sidecar process for `pi` extensions.** Rejected: breaks [ADR-0002](./0002-self-contained-dependencies-and-embedded-quickjs.md)'s zero-runtime-dependency build and forces cross-process custom UI rendering that undermines the C++23 runtime's simplicity and startup latency.
- **Keep workspace-root confinement on file tools.** Rejected: contradicts `pi`, fails to isolate the process while `bash` is unconfined, and pushes models to shell out to `bash` for cross-repo or `/tmp` reads.

## Consequences

- Legacy `pike` `0.1.0` dialects (XDG paths, `{"servers": [...]}` `mcp.json`, `bash.timeout_ms`, `/clear`, `/session` as picker, `pike models`/`pike sessions`) are retired in favor of `pi`-aligned interfaces as each roadmap slice lands.
- Open issue `#18` (written against the pre-alignment XDG/snake_case/no-trust model) is superseded by this boundary and must be rewritten to match `pi` configuration, Project Trust, and resource discovery before implementation.
- Built-in default tools align to `pi` (`read`, `bash`, `edit`, `write`), with `grep`, `find`, `ls` built in and `codemode` / `tool_search` opt-in via `--tools` / `defaultTools` or activated automatically when MCP Tool Exposure requires them.
- `ToolPipeline` separates registered tools from the active model-declared set to support `--tools`, `--exclude-tools`, `--no-tools`, MCP Tool Exposure (`codemode`, `deferred`, `direct`, `hidden`), and `tool_search`.
