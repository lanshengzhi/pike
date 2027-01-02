# Choosing tools and services

## Choose the tools for a run

Start with `pike --tools read,grep` to offer only those built-ins, or `pike --tools +ls,-write` to adjust the default selection in order. The built-in defaults are `read`, `bash`, `edit`, `write`, `grep`, `find` and `codemode`. A fixed selection accepts `*` patterns. Quote them to prevent shell expansion. Modifiers use exact names.

- `--no-tools` starts empty before applying explicit additions.
- `--no-builtin-tools` skips the built-in defaults and keeps dynamic tools such as MCP tools eligible.
- `--exclude-tools` excludes names across routes, including names matched by a pattern.
- Set `default_tools` in [configuration](configuration.md) to choose a starting list or apply ordered modifiers.

Tool Selection affects declarations and access through helpers. Execution Policy governs an operation at dispatch. Pike starts local headless runs with full access by default. An approval can cover a single call or grant a scope for the session. Inspect the requested operation and its targets before granting access. Recheck grants when the workspace or an MCP service changes. Project Trust controls which project resources Pike loads. None of these controls confines a shell or an external service at the OS level. Each tool result records a typed `effect` (`not_started`, `definitely_no_effect`, `took_effect` or `unknown`) from actual execution state rather than result text.

## Read text in pages

Use `offset` to select a one-based line or directory entry. For files, `-1` selects the last line. Use `column_offset` to skip Unicode code points on the first selected line, starting at zero. Both coordinates have a maximum magnitude of 2,147,483,647. Pike rejects an explicit zero line offset and a column beyond the line.

A page ends at the first partial line. Follow the displayed continuation or copy `next_read` from the tool details. In Codemode, request `structured: true` and pass `next_offset` and `next_column_offset` as `offset` and `column_offset`. Use zero when the column is absent. Keep the same `limit` and `anchored` options. A nonzero continuation column means the next fragment belongs to the last returned line. Join those fragments without inserting a newline. A cursor at the start of a line means no part of that line was delivered on the previous page.

The `page_stop` and `past_eof` fields distinguish an empty file, a page at EOF and an offset beyond EOF. Both EOF positions return zero lines. A large tail read can omit the total and use a negative continuation offset. If the reverse scan cannot locate the requested line, Pike reports an incomplete scan. Choose a narrower tail range or a forward offset.

## Inspect MCP services

Run `pike mcp list --offline` to read static configuration without connecting. `pike mcp --help` describes adding a stdio command or Streamable HTTP endpoint, selecting the project file and managing MCP login. A configured stdio service can start a local program. Check the command, endpoint and project source before connecting. `mcp.json` startup validation is covered in [MCP configuration](configuration.md#mcp-configuration); it can refuse Print or `pike --mode host` startup even when server connections would start in the background.

Use the server's exposure setting to choose how its tools reach the model.

| Exposure | How to use it |
| --- | --- |
| `codemode` (default) | Call eligible tools from a Codemode script. |
| `direct` | Offer eligible tools directly to the model. |
| `deferred` | Discover tools with `tool_search`. Eligible results become available for direct calls on the next inference. |
| `hidden` | Keep the tools out of model use. |

A fixed `--tools` list limits direct calls, discovery, promotion and calls through helpers. Select both the entry and its target. For example, `pike --tools codemode,read` lets a script read files. `pike --tools tool_call,mcp__docs__lookup` lets the wrapper invoke the selected MCP tool by name. A service can still connect with an empty selection. Use `--no-mcp` to disable MCP loading.

To restrict discovery to one server, use `pike --tools 'read,tool_search,mcp__docs__*'`. An exact addition such as `--tools +mcp__docs__lookup` takes effect when the tool registers, including a deferred one. Hidden tools and explicit exclusions take precedence. On resume, Pike reapplies the current built-in selection and restores eligible MCP promotions in recorded order.

Select resource helpers by their own names. For example, `pike --tools codemode,read_mcp_resource` lets a script request a resource from a visible service.

`list_mcp_resources` and `list_mcp_resource_templates` report each queried server in name order. The structured `servers` array gives the `server`, its `status` (`ok` or `error`) and any `error` or `nextCursor`. A partial list includes the available records and the failures. If every server fails, the tool fails and an awaited Codemode call throws. To continue, pass the corresponding `server` and `cursor` together. A single-server result also includes `nextCursor` at the top level.

Streamable HTTP reconnects use the last accepted, complete GET event for `Last-Event-ID`. An unfinished event cannot advance the position. For a POST response, Pike waits for the stream to close within the request deadline and at most five seconds after the reply. Duplicate replies, conflicting replies, malformed endings and failed finalization surface as tool failures.

## Run a script or a Hook

`--codemode-mode only` limits direct declarations while keeping eligible operations available through the selected `codemode` tool. Each nested operation goes through the tool pipeline. The JavaScript worker runs in a separate process and inherits Pike's environment. On Linux it sets `no_new_privs`, and on x86-64 and aarch64 installs a seccomp-BPF syscall allowlist before reading scripts, denying worker file, socket and process syscalls (except in AddressSanitizer builds, where the filter is disabled). Keep unrelated secrets out of that environment. See [Codemode boundaries](adr/0002-codemode-parity-boundaries.md) and [execution policy](adr/0004-execution-policy-and-tool-approval-gate.md) for the security assumptions.

Each script gets a fresh Worker. Pike checks text, console output, images and return values against the Worker’s output limits. An invalid Worker message ends the script with `worker_failed` and discards its Script Store changes. Nested calls that already ran can still have effects. A promise left unsettled with no pending calls reports `script_error` with a stalled-script diagnostic.

`store(key, value)` accepts nonempty UTF-8 keys of up to 256 bytes without control characters. Pike reserves `_overflow` for truncated JSON returns. Values are JSON up to 256 KiB each, with at most 64 levels of nesting and integers in JavaScript’s safe range. Numbers must round-trip without losing decimal digits. Invalid values raise a catchable error before the Store changes. The branch can hold up to 1,024 keys and 1 MiB including keys. Each script can touch up to 2,048 distinct keys. Use `store(key, undefined)` to delete an entry. Storing `null` keeps the entry.

A script's public error diagnostic in its tool result is limited to 4 KiB (4096 bytes) of UTF-8 shared by message, stack frames and source location, and the omission notice. Oversized text is cut on a character boundary and an omission notice saying it was cut is included within the 4 KiB limit; short errors keep their full message and source position unchanged. The separate `error_message` summary field on failed tool records is bounded to 1 KiB of UTF-8 and also carries that cut notice when its summary is cut. Worker stderr is retained internally up to 16 KiB and never expands a public error diagnostic past the 4 KiB bound. These limits are internal with no setting or directive option. Cutting the error text does not change the script outcome or typed tool effect, and side effects of nested tool calls that already ran are still reported.

A Script Execution may receive at most 64 MiB cumulative logical results from nested tool calls and discovery replies, counting JSON structure and UTF-8 bytes. A plain-text result that would exceed that batch allowance is replaced by a bounded omission summary naming its Output Spill file, which holds the full text; a structured JSON result is never cut mid-value and fails delivery as a catchable script error with the same summary and recovery path. The tool's effect is still reported independently of result delivery. Small batches keep their full results unchanged.

`tools.read_many` requires `read`. `tools.edit_many` requires `edit` for each entry with `edits` and `write` for each entry with `content`. Pike checks the whole selection and validates every target before the first write, so a planning failure changes nothing. If publishing a later file fails, `edit_many` stops without compensating rollback and reports written, unwritten and unknown files.

Use `pike hooks list` to inspect Lifecycle Hooks. `--hooks /absolute/path/to/hooks.json` replaces discovery for a run. `--no-hooks` disables Hooks. Treat Hook programs as trusted code. They can inspect or change inputs and results. See [Lifecycle Hooks](adr/0013-lifecycle-hooks.md) for ordering and failure behavior, and the [Host Protocol](host-protocol.md) for handling approvals, MCP questions and credential renewal.

A `hooks.json` file can contain up to 1 MiB. Across applicable files Pike accepts up to 128 definitions and 64 per event. Invalid entries, unknown fields and unknown events fail the load. For example, this guard checks whole-file writes, including those in `edit_many`.

```json
{
  "hooks": {
    "pre_tool_use": [
      {"match": ["write"], "command": ["./check-write"], "timeout_ms": 2000}
    ]
  }
}
```

For tool events, `match` is a nonempty array of exact tool names, `mcp__service__*` for one MCP service, `mcp__*` for all MCP services, or `*` for all tools. Omitting `match` selects every operation. Pike checks exact MCP names against discovered tools and service groups against declared services before the first prompt and on reload. Host mode requires `--hooks PATH` to activate Hooks. A batch invokes a matching Hook once with all targets. Partial edits match `edit` and `read_many` matches `read`. A synchronous pre-tool check must succeed before execution. Set `on_error` to `warn` for advisory prompt or stop checks. Use `async: true` for observers that cannot affect the operation.

Configure Landlock per Hook with `"sandbox": {"writable_paths": ["."]}`. Paths resolve against the event working directory. An empty list allows no ordinary filesystem writes. List a private temporary directory explicitly when needed. If Pike cannot apply the requested isolation, it fails the check before launching the command.

All Hook text contributed to one outward result (denial or ask explanations, feedback, context, replacement text, combined matching definitions, nested script feedback, separators and `<hook_context>` wrappers) shares one 10,000-byte UTF-8 aggregate allowance. Small batches are emitted unchanged. An over-budget batch writes its combined verbatim text to one Output Spill file and emits a UTF-8-safe head and tail preview with the omitted byte count and recovery path. The former per-hook `additional_context_limit` setting is retired; configuration files that still set it are rejected as having an unknown field.

## Workspace file replacement and cancellation

For `write`, `edit` and each `edit_many` entry, Pike records the target's **File Version** at authorization, before any approval prompt. It checks the version again just before publishing the staged file. An in-place change can update ctime even when the writer restores mtime and keeps the same size. A mismatch stops publication for that file and removes the staged copy. Review the current file before retrying.

Pike publishes a missing file's staged copy with `renameat2(RENAME_NOREPLACE)`. If another writer creates the file first, that file wins. For an existing file, another writer can still change it in the brief interval between the final check and [Atomic Replacement](../GLOSSARY.md).

`write`, `edit` and each published entry of `edit_many` stage a temporary file alongside the target. Ordinary workspace writes need process-crash consistency, not a per-write stable-media flush: they do not call `fsync`, so power loss can lose recent changes while a process crash leaves a complete old or new file. There is no durability setting. [Project Trust and stored MCP credentials](configuration.md) keep their `fsync` synchronization before atomic rename.

For single-target `write` and `edit`, atomic replacement is the cancellation boundary:

- **Before replacement:** cancellation stops the write, unlinks its staged temporary file and reports `success: false` with `effect` `definitely_no_effect` (`error_code` `Cancelled`). The target's bytes are unchanged and no later completion replaces the file.
- **After or during replacement that completes:** cancellation cannot undo a completed rename. The call reports the write (`success: true`, `effect` `took_effect`), even when the operator interrupted the **Prompt Run**.
- **Stuck past the bounded wait:** if cancellation arrives while publication is in flight and the filesystem does not settle within 2 seconds, Pike reports `success: false` with `effect` `unknown` and a `Timeout` error rather than claiming definite cancellation or no effect. A late replacement may still change the file afterwards; Pike reports at most one outcome for the call. Check the target's bytes before issuing a new write.

`edit_many` applies the same per-entry boundary to each staged file:

- Stopping before the first entry is published (validation failure or cancellation) reports `success: false` with `effect` `definitely_no_effect`.
- Stopping or failing after earlier entries were published stops without rollback and reports `success: false` with `effect` `took_effect`, naming the files in `written` and `unwritten` (`unknown: none`).
- A filesystem stuck past the 2-second settle wait reports `effect` `unknown` with a `Timeout` error that discloses files may have been written. It deliberately does not list files as `unwritten`, because a late in-flight replacement may still land after the report.

Interrupting a Prompt Run still ends that run with an Aborted (`aborted`) `run_finished` outcome; each direct tool result's own `effect` and `success` record what happened to that file. When a Codemode script is interrupted while a nested call is still running, script teardown aborts the script and conservatively aggregates `effect` `unknown` for that unfinished call rather than claiming no effect, while the worker still honors cancellation before publication. Settling unawaited script calls with bounded script-side waits belongs to follow-up work.

## Command Execution

The `bash` tool runs a foreground command. Its optional `timeout` is in seconds. On timeout or interruption Pike sends `SIGTERM` to the process group and sends `SIGKILL` two seconds later, even if the shell exits first. The operator shell uses the same grace period. An interrupted call can return while cleanup continues.

After normal exit or escalation, Pike waits up to 200 ms for output pipes to close. If a writer keeps a pipe open, Pike closes the reader, targets the owned group for cleanup and warns that output may be incomplete. A fully redirected background program can continue after normal exit. A program that leaves the group can survive cleanup.

A command that exits with code 137 reports that code. A command killed by `SIGKILL` reports signal 9. A lost exit status gives an unknown result. A pre-tool Hook with a lost status blocks the call.

## Output Spill

When Bash output, Codemode script output, `grep` output or Lifecycle Hook context exceeds its inline budget, Pike can save the overflow to an Output Spill file and return a bounded preview with a recovery path (`spill_path` or a `read` hint). These four writers place spill files in a private `0700` session directory under the state `artifacts/` directory (`<state>/artifacts/<session-id>/`), or in a private `mkdtemp` (`0700`) directory under the system temp directory when no artifacts directory is configured. MCP tools save temporary artifacts separately under `mcp-...` names.

Pike generates each spill file's random name component and creates it exclusively at `0600` (Hook context spill files also carry a sanitized label prefix before the generated component). File names never derive from a Tool Call ID, so repeated call IDs or different IDs that sanitize to the same text never overwrite an earlier spill. Existing files and symbolic links at the target file name, and a symbolic link at the session spill directory itself, are refused rather than followed or truncated. A later call never replaces or removes a spill file released by an earlier one, and released spill files stay readable by their own Session through `read` under Execution Policy. If a spill write fails partway, Pike unlinks the partial file and reports the spill failure with the result without changing command, tool or script success status.
