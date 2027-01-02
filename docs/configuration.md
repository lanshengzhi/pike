# Configuring Pike

## Choose a profile

Run `pike --agent-dir /path/to/profile` to put Pike's configuration, data and state under one directory. Use the same directory on later invocations to find the same credentials and sessions. A separate profile still has access to the working directory and inherited environment.

With no explicit directory, Pike chooses each root independently. The override in the table takes precedence over `PIKE_AGENT_DIR`, followed by the XDG location and finally the home fallback.

| Root | Override | XDG location | Home fallback |
| --- | --- | --- | --- |
| Configuration | `PIKE_CONFIG_DIR` | `$XDG_CONFIG_HOME/pike` | `~/.config/pike` |
| Data | `PIKE_DATA_DIR` | `$XDG_DATA_HOME/pike` | `~/.local/share/pike` |
| State | `PIKE_STATE_DIR` | `$XDG_STATE_HOME/pike` | `~/.local/state/pike` |

Keep the data directory private. It holds sessions, media blobs and separate `provider-credentials.json` and `mcp-credentials.json` stores. Stored MCP credentials are written to a `0600` file, synchronized with `fsync` and published by atomic rename. The state directory holds per-session [Output Spill](tools.md#output-spill) artifacts under `artifacts/` and the model catalog cache. See [session management](sessions.md) before moving or deleting data.

## Configure a model provider

Run `pike provider list` to inspect the configured providers. For a built-in provider such as Anthropic, run `pike provider login anthropic` and follow the prompt. Use `--oauth` for OAuth login where supported. For a custom endpoint, `pike provider add` starts the setup wizard. See `pike provider --help` for noninteractive options. Keep secrets out of command arguments, project files and logs.

Use `pike --list-models --offline` to inspect locally available model information. Choose a listed model with `pike --model <provider/model>`. A catalog entry alone cannot establish that the credentials work or the endpoint will accept a request. See [provider credential selection](adr/0015-provider-credential-order.md) when multiple credentials are available. Use `pike provider logout <name>` to remove a stored login.

## Set defaults and review project resources

Edit `config.json` in the configuration directory. For example, to start with a small set of built-in tools, use this JSON object in a fresh profile or add the field to the existing object.

```json
{
  "default_tools": ["read", "grep", "find"]
}
```

Pike reads user defaults and can merge a trusted workspace's `.pike/config.json`. Project tool modifiers can change the inherited list. Review the resulting [tool selection](tools.md) before use. Explicit startup choices, branch history and live session overrides also affect what a session uses. See [Session Settings](adr/0012-session-settings-precedence.md) for when changes take effect.

The configuration directory also contains `keybindings.json`, `mcp.json`, `hooks.json` and the `skills/`, `prompts/` and `themes/` directories. Project resources under `.pike/` can supply instructions or launch programs. Review them before granting trust. Pike saves explicit decisions in `trust.json` and synchronizes the staged file with `fsync` before atomic rename.

A saved grant covers its directory and descendants until a more specific decision applies. A grant below a refusal starts a new trusted range. `--approve` grants the current directory for this run and keeps any continuous ancestor chain already trusted by saved decisions, without crossing a refusal or undecided parent. `--no-approve` blocks project loading for the entire process, including later `/trust` commands. Invalid trust data (malformed, oversized, symlinked or multiply linked `trust.json`, or noncanonical keys for paths that exist) blocks project loading; stale keys for paths that no longer exist are ignored. Set `default_project_trust` to `ask` for an interactive prompt or `never` to suppress it. Headless runs skip undecided projects.

Pike loads user Context Files first, then project Context Files from the highest continuously trusted directory down to the current directory. It searches project `.agents/skills` in the opposite direction, starting at the current directory. Both searches stop at the Git worktree root (including linked worktrees, `.git` directory symlinks and `gitdir:` files). Outside Git, only the current directory is eligible. Pike skips project resources if it cannot determine the boundary within 64 directory levels. Project symlinks and configured project directories resolve only inside the owning authorized range, never into a refused path or multiply linked file. User Skills, user resources and explicit paths remain available independently and may still use directory symlinks.

Project file reads are size-bounded: 64 KiB per Context File, 1 MiB per project `SYSTEM.md`/append prompt, `config.json`, `hooks.json` or `mcp.json`, and 4 MiB per Skill, prompt template or theme file. Files exceeding a limit are skipped with a diagnostic rather than loaded.

Project Trust and permission to execute an individual tool are separate decisions. Use `--no-context-files` to disable `AGENTS.md` and `CLAUDE.md` discovery, `--no-hooks` to disable Lifecycle Hooks and `--no-mcp` to disable MCP loading. See [command-line use](usage.md) for inspection and scripting.

Set `compaction.enabled` to `false` in `config.json` to disable automatic compaction, including recovery from a structured context overflow. Manual `/compact` remains available. See [session recovery](sessions.md#branch-or-copy-a-conversation).

TUI preferences live under `"tui"` in `config.json` (and `/settings` in the UI). `"mode"` selects `"fullscreen"` (default) or `"regular"`. `"external_editor"` sets the command for `Ctrl+G` (falling back to `$VISUAL` then `$EDITOR` when unset). `"fullscreen_exit_output"` selects `"transcript"` (default) or `"resume_hint"`; transcript output applies only to normal operator exits, never to process signals (`SIGINT`/`SIGTERM`/`SIGHUP`), disconnects or other abnormal exits (see [keyboard keys versus process signals](usage.md#keyboard-keys-versus-process-signals)).

## MCP configuration

Pike discovers MCP servers from `mcp.json` in the configuration directory and, with Project Trust, from `.pike/mcp.json` in the workspace. `PIKE_MCP_CONFIG` selects one explicit file instead, and that file must exist when set. Print (`-p`, `--mode json`) and stdio `pike --mode host` refuse to start when a loaded `mcp.json` has malformed JSON or invalid server definitions: they write the configuration error to stderr and exit `2`, even though server connections would otherwise start in the background. A missing user or project `mcp.json` is ignored, `--no-mcp` skips loading MCP configuration, and an untrusted project's `.pike/mcp.json` is not read. A configured server failing to connect after a valid load does not stop startup.

When Pike stops local stdio MCP servers, it closes their input in parallel. A server has 500 ms to exit before Pike sends `SIGTERM` to its process group. Pike sends `SIGKILL` after another 2 s if needed. These fixed limits apply separately from the connection timeout. Several unresponsive servers share the same shutdown window (L6 Q113, L4 Q229).

## Limit inference request time

An inference request ends after 120 s of complete silence or 300 s per single transfer (L4 Q195, L6 Q124). Valid activity includes origin response headers, complete SSE comments and heartbeats, and valid decoded stream events such as progress, text, reasoning, tool fragments and usage. Partial bytes, incomplete comment lines, TCP keepalive packets and malformed events do not count. Activity never extends the per-transfer limit or a caller's own deadline. After the first provisional successful terminal marker (such as a Chat `finish_reason`, Anthropic `stop_reason` or `message_stop`, Responses `response.completed` or Gemini `finishReason`), the HTTP body must complete normally within a nonrenewable 5 s semantic tail. Valid usage, `[DONE]` (for protocols that use it), consistent repeated terminal evidence and harmless heartbeats are allowed during that tail; later errors or conflicting terminal evidence fail the request.

Set `gateway.idle_timeout_ms` (default `120000`) and `gateway.request_timeout_ms` (default `300000`) in `config.json`:

```json
{
  "gateway": {
    "idle_timeout_ms": 120000,
    "request_timeout_ms": 300000
  }
}
```

Both values must be positive, safely representable integer milliseconds. Pike rejects zero, negative, fractional, overflowing and `"disabled"` values with a settings warning and keeps the default (or an inherited valid value) for that key. Limits cannot be disabled. Connection (`10 s`), discovery (`10 s` complete request and its shorter connect limits) and the `5 s` semantic tail are internal and cannot be configured in settings. Replies longer than five minutes need a higher `gateway.request_timeout_ms`. Model Discovery keeps its own shorter timeouts and ignores `gateway.*` settings.

The former top-level `http_idle_timeout_ms` key and the TUI "HTTP idle timeout" setting are removed (L4 Q198). `http_idle_timeout_ms` in `config.json` is treated as an unknown key: it emits a warning and does not configure inference timeouts. Reloading settings applies to new inference requests, not requests already in flight.
