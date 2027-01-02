# Choosing tools and services

## Choose the tools for a run

Start with `pike --tools read,grep` to offer only those built-ins, or `pike --tools +ls,-write` to adjust the default selection in order. The built-in defaults are `read`, `bash`, `edit`, `write`, `grep`, `find` and `codemode`. A fixed selection accepts `*` patterns. Quote them to prevent shell expansion. Modifiers use exact names.

- `--no-tools` starts empty before applying explicit additions.
- `--no-builtin-tools` skips the built-in defaults and keeps dynamic tools such as MCP tools eligible.
- `--exclude-tools` excludes names across routes. Use it when a tool must also be unavailable through helpers.
- Set `default_tools` in [configuration](configuration.md) to choose a starting list or apply ordered modifiers.

Tool Selection affects declarations and access through helpers. Execution Policy governs an operation at dispatch. Pike starts local headless runs with full access by default. An approval can cover a single call or grant a scope for the session. Inspect the requested operation and its targets before granting access. Recheck grants when the workspace or an MCP service changes. Project Trust controls which project resources Pike loads. None of these controls confines a shell or an external service at the OS level. Each tool result records a typed `effect` (`not_started`, `definitely_no_effect`, `took_effect` or `unknown`) from actual execution state rather than result text.

## Inspect MCP services

Run `pike mcp list --offline` to read static configuration without connecting. `pike mcp --help` describes adding a stdio command or Streamable HTTP endpoint, selecting the project file and managing MCP login. A configured stdio service can start a local program. Check the command, endpoint and project source before connecting. Malformed or invalid `mcp.json` content fails Print and stdio Host startup with exit code `2`, even when connections would start in the background; a missing `mcp.json` or `--no-mcp` still starts, and server connection failures are reported without refusing startup.

Use the server's exposure setting to choose how its tools reach the model.

| Exposure | How to use it |
| --- | --- |
| `codemode` (default) | Call eligible tools from a Codemode script. |
| `direct` | Offer eligible tools directly to the model. |
| `deferred` | Discover tools with `tool_search`. Eligible results become available for direct calls on the next inference. |
| `hidden` | Keep the tools out of model use. |

To restrict discovery to one server, use `pike --tools 'read,tool_search,mcp__docs__*'`. Omitting all `mcp__` entries can still leave indirect calls through selected helpers. An exact addition such as `--tools +mcp__docs__lookup` takes effect when the tool registers, including a deferred one. Hidden tools and explicit exclusions take precedence. On resume, Pike reapplies the current built-in selection and restores eligible MCP promotions in recorded order.

## Run a script or a Hook

`--codemode-mode only` limits direct declarations while keeping eligible operations available through the selected `codemode` tool. Each nested operation goes through the tool pipeline. The JavaScript worker runs in a separate process and inherits Pike's environment. On Linux it sets `no_new_privs`, and on x86-64 and aarch64 installs a seccomp-BPF syscall allowlist before reading scripts, denying worker file, socket and process syscalls (except in AddressSanitizer builds, where the filter is disabled). Keep unrelated secrets out of that environment. See [Codemode boundaries](adr/0002-codemode-parity-boundaries.md) and [execution policy](adr/0004-execution-policy-and-tool-approval-gate.md) for the security assumptions.

`tools.edit_many` validates every target before the first write, so a planning failure changes nothing. If publishing a later file fails, `edit_many` stops without compensating rollback and reports written, unwritten and unknown files.

Use `pike hooks list` to inspect Lifecycle Hooks. `--hooks /absolute/path/to/hooks.json` replaces discovery for a run. `--no-hooks` disables Hooks. Treat Hook programs as trusted code. They can inspect or change inputs and results. See [Lifecycle Hooks](adr/0013-lifecycle-hooks.md) for ordering and failure behavior, and the [Host Protocol](host-protocol.md) for handling approvals, MCP questions and credential renewal.
