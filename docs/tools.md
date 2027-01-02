# Choosing tools and services

## Choose the tools for a run

Start with `pike --tools read,grep` to offer only those built-ins, or `pike --tools +ls,-write` to adjust the default selection in order. The built-in defaults are `read`, `bash`, `edit`, `write`, `grep`, `find` and `codemode`. A fixed selection accepts `*` patterns. Quote them to prevent shell expansion. Modifiers use exact names.

- `--no-tools` starts empty before applying explicit additions.
- `--no-builtin-tools` skips the built-in defaults and keeps dynamic tools such as MCP tools eligible.
- `--exclude-tools` excludes names across routes. Use it when a tool must also be unavailable through helpers.
- Set `default_tools` in [configuration](configuration.md) to choose a starting list or apply ordered modifiers.

Tool Selection affects declarations and access through helpers. Execution Policy governs an operation at dispatch. Pike starts local headless runs with full access by default. An approval can cover a single call or grant a scope for the session. Inspect the requested operation and its targets before granting access. Recheck grants when the workspace or an MCP service changes. Project Trust controls which project resources Pike loads. None of these controls confines a shell or an external service at the OS level. Each tool result records a typed `effect` (`not_started`, `definitely_no_effect`, `took_effect` or `unknown`) from actual execution state rather than result text.

## Read text in pages

Use `offset` to select a one-based line or directory entry. For files, `-1` selects the last line. Use `column_offset` to skip Unicode code points on the first selected line, starting at zero. Both coordinates have a maximum magnitude of 2,147,483,647. Pike rejects an explicit zero line offset and a column beyond the line.

A page ends at the first partial line. Follow the displayed continuation or copy `next_read` from the tool details. In Codemode, request `structured: true` and pass `next_offset` and `next_column_offset` as `offset` and `column_offset`. Use zero when the column is absent. Keep the same `limit` and `anchored` options. A nonzero continuation column means the next fragment belongs to the last returned line. Join those fragments without inserting a newline. A cursor at the start of a line means no part of that line was delivered on the previous page.

The `page_stop` and `past_eof` fields distinguish an empty file, a page at EOF and an offset beyond EOF. Both EOF positions return zero lines. A large tail read can omit the total and use a negative continuation offset. If the reverse scan cannot locate the requested line, Pike reports an incomplete scan. Choose a narrower tail range or a forward offset.

## Search files and list directories

`grep` counts each matching physical line once. `context` adds up to 32 lines on each side, merges overlaps and uses no match slots. A limit notice means Pike found another matching line. Results follow case-sensitive relative-path byte order and then line number. `find`, `ls` and directory `read` use the same path order before adding any directory suffix.

`grep` accepts single-line PCRE2 patterns or `literal: true`. The first hit anchors an excerpt of up to 500 Unicode code points and 2 KiB. Omission markers show clipped sides. A hit that spans more than the excerpt is marked as partial. In Codemode, `structured: true` includes `byte_offset` (zero-based), `excerpt_clipped` and `partial_match` on clipped hits. `more_matches` or `more_results` signals an additional hit and `records_clipped` signals an output limit. Text previews fit within 50 KiB and structured search results within 1 MiB, including JSON.

| Tool | Default `limit` | Maximum `limit` |
| --- | ---: | ---: |
| `grep` | 100 | 1,000 |
| `find` | 1,000 | 4,096 |
| `ls` | 500 | 4,096 |

Use a positive integer for `limit`. Patterns and globs take up to 4 KiB. Brace expansion allows four levels and 32 alternatives. `grep` and `find` apply `.gitignore` and `.ignore` plus `.rgignore` or `.fdignore` respectively. Each ignore source may use up to 256 KiB, with 4 MiB and 16,384 rules across a search.

`grep` and `find` use one pool worker per search. With two or more workers, one stays available for general work. `grep` reads in 64 KiB chunks and searches complete lines up to 8 MiB. It inspects up to 64 MiB per file and 256 MiB per search. Tree traversal allows 131,072 entries, 128 directory levels and 16 MiB of path and traversal state. A directory can contain up to 65,536 entries. If a scan or listing exceeds these bounds, an ignore source fails or an I/O error prevents complete inspection, Pike reports the failure. A successful empty result means the requested scope was inspected.

## Inspect MCP services

Run `pike mcp list --offline` to read static configuration without connecting. `pike mcp --help` describes adding a stdio command or Streamable HTTP endpoint, selecting the project file and managing MCP login. A configured stdio service can start a local program. Check the command, endpoint and project source before connecting. `mcp.json` startup validation is covered in [MCP configuration](configuration.md#mcp-configuration); it can refuse Print or `pike --mode host` startup even when server connections would start in the background.

Use the server's exposure setting to choose how its tools reach the model.

| Exposure | How to use it |
| --- | --- |
| `codemode` (default) | Call eligible tools from a Codemode script. |
| `direct` | Offer eligible tools directly to the model. |
| `deferred` | Discover tools with `tool_search`. Eligible results become available for direct calls on the next inference. |
| `hidden` | Keep the tools out of model use. |

To restrict discovery to one server, use `pike --tools 'read,tool_search,mcp__docs__*'`. Omitting all `mcp__` entries can still leave indirect calls through selected helpers. An exact addition such as `--tools +mcp__docs__lookup` takes effect when the tool registers, including a deferred one. Hidden tools and explicit exclusions take precedence. On resume, Pike reapplies the current built-in selection and restores eligible MCP promotions in recorded order.

`list_mcp_resources` and `list_mcp_resource_templates` report each queried server in name order. The structured `servers` array gives the `server`, its `status` (`ok` or `error`) and any `error` or `nextCursor`. A partial list includes the available records and the failures. If every server fails, the tool fails and an awaited Codemode call throws. To continue, pass the corresponding `server` and `cursor` together. A single-server result also includes `nextCursor` at the top level.

Streamable HTTP reconnects use the last accepted, complete GET event for `Last-Event-ID`. An unfinished event cannot advance the position. For a POST response, Pike waits for the stream to close within the request deadline and at most five seconds after the reply. Duplicate replies, conflicting replies, malformed endings and failed finalization surface as tool failures.

## Run a script or a Hook

`--codemode-mode only` limits direct declarations while keeping eligible operations available through the selected `codemode` tool. Each nested operation goes through the tool pipeline. The JavaScript worker runs in a separate process and inherits Pike's environment. On Linux it sets `no_new_privs`, and on x86-64 and aarch64 installs a seccomp-BPF syscall allowlist before reading scripts, denying worker file, socket and process syscalls (except in AddressSanitizer builds, where the filter is disabled). Keep unrelated secrets out of that environment. See [Codemode boundaries](adr/0002-codemode-parity-boundaries.md) and [execution policy](adr/0004-execution-policy-and-tool-approval-gate.md) for the security assumptions.

A script's public error diagnostic in its tool result is limited to 4 KiB (4096 bytes) of UTF-8 shared by message, stack frames and source location, and the omission notice. Oversized text is cut on a character boundary and an omission notice saying it was cut is included within the 4 KiB limit; short errors keep their full message and source position unchanged. The separate `error_message` summary field on failed tool records is bounded to 1 KiB of UTF-8 and also carries that cut notice when its summary is cut. Worker stderr is retained internally up to 16 KiB and never expands a public error diagnostic past the 4 KiB bound. These limits are internal with no setting or directive option. Cutting the error text does not change the script outcome or typed tool effect, and side effects of nested tool calls that already ran are still reported.

A Script Execution may receive at most 64 MiB cumulative logical results from nested tool calls and discovery replies, counting JSON structure and UTF-8 bytes. A plain-text result that would exceed that batch allowance is replaced by a bounded omission summary naming its Output Spill file, which holds the full text; a structured JSON result is never cut mid-value and fails delivery as a catchable script error with the same summary and recovery path. The tool's effect is still reported independently of result delivery. Small batches keep their full results unchanged.

`tools.edit_many` validates every target before the first write, so a planning failure changes nothing. If publishing a later file fails, `edit_many` stops without compensating rollback and reports written, unwritten and unknown files.

Use `pike hooks list` to inspect Lifecycle Hooks. `--hooks /absolute/path/to/hooks.json` replaces discovery for a run. `--no-hooks` disables Hooks. Treat Hook programs as trusted code. They can inspect or change inputs and results. See [Lifecycle Hooks](adr/0013-lifecycle-hooks.md) for ordering and failure behavior, and the [Host Protocol](host-protocol.md) for handling approvals, MCP questions and credential renewal.

All Hook text contributed to one outward result (denial or ask explanations, feedback, context, replacement text, combined matching definitions, nested script feedback, separators and `<hook_context>` wrappers) shares one 10,000-byte UTF-8 aggregate allowance. Small batches are emitted unchanged. An over-budget batch writes its combined verbatim text to one Output Spill file and emits a UTF-8-safe head and tail preview with the omitted byte count and recovery path. The former per-hook `additional_context_limit` setting is retired; configuration files that still set it are rejected as having an unknown field.

## Workspace file replacement and cancellation

`write`, `edit` and each published entry of `edit_many` stage a temporary file alongside the target and publish it by [Atomic Replacement](../GLOSSARY.md) (`rename`). Ordinary workspace writes need process-crash consistency, not a per-write stable-media flush: they do not call `fsync`, so power loss can lose recent changes while a process crash leaves a complete old or new file. There is no durability setting. [Project Trust and stored MCP credentials](configuration.md) keep their `fsync` synchronization before atomic rename.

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
