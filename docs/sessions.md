# Save and recover Pike sessions

A session holds a tree of conversation records. Reopening it restores the active branch. Files, processes and external services have their own state.

## Start a session and find it again

Ordinary [terminal and print runs](usage.md) start a new session by default. Pike reserves the Session ID before the first request. A second writer for that ID in the same Session Store gets `Busy` immediately. Default workspace directories share reservations under the sessions root. An explicit session directory has its own reservations. A private lock file can remain after the writer exits. Pike creates the JSONL history lazily, so an empty session or an early failure may leave nothing to list. Session JSONL files (new sessions, forks, imports and exports) are created with private `0600` permissions. Use `--no-session` for in-memory history.

Try this in a fresh workspace with an unused ID. The mock replies are canned.

```sh
PIKE_PROVIDER=mock pike -p --session-id demo-run -n 'Notes' 'Draft a plan'
PIKE_PROVIDER=mock pike -p --session demo-run 'Refine it'
pike session list
pike session search 'Draft' --all
```

- `-n` or `--name` sets the display name. In the terminal, `/name Notes` renames the session, `/session` shows its ID, file path and usage, and `/new` starts another session. The name applies to every branch and survives a return to the root.
- `pike session list` and `pike session search QUERY` normally use the current directory. Add `--all` to search across workspaces. Use `--limit N` to bound search results. Both commands report unreadable files on stderr alongside healthy results. A warning about an unreadable file means search coverage is incomplete.
- Pike looks under `sessions/--<encoded-cwd>--/` in the [data directory](configuration.md). To use a separate directory, pass `--session-dir DIR` for both runs and management commands. It takes precedence over `PIKE_SESSION_DIR`.

## Continue in the right workspace

| To do this | Use |
| --- | --- |
| Continue the most recently updated session for this workspace, creating one if none exists | `pike -c` or `pike --continue` |
| Pick from saved sessions in a terminal | `pike -r`, `pike --resume` or `/resume` in the UI |
| Open an existing session, failing if missing | `pike --session ID` or `pike --session /path/to/session.jsonl` |
| Reuse an exact ID or create it if absent | `pike --session-id ID` |
| Continue from a script | `pike -p --session ID 'Next question'` |

An exact ID takes precedence over a prefix. When damaged history makes recency uncertain, `--continue` reports the damage. Use an explicit ID or path to open a healthy session. `--session` and `--fork` require a unique match across the lookup directories. If several histories match, Pike lists their IDs and paths and stops. Use the full `.jsonl` path (the Session Locator) to select one. Opening a file directly appends new work to that file.

A new agent session uses the launch directory unless `PIKE_WORKSPACE` overrides it. Reopening a session uses its recorded `cwd`. Check the workspace before submitting work. If the TUI picker finds that directory missing, it offers to cancel, continue temporarily in the fallback directory or fork there with a new ID. Continuing leaves the saved directory unchanged.

## Branch or copy a conversation

| Action | What happens |
| --- | --- |
| `/tree` | Choose a point in the same session and send a prompt to branch from there. Pike remembers the selected branch on reopen. Other branches remain available. |
| `/tree root` | Move before the first record. The next prompt starts with fresh context in the same session. |
| `/fork` | Select a user message. Pike switches to a new session containing the history **before** that message and puts its text in the editor for revision. |
| `pike --fork ID` | Open a new session with the source's active branch in the launch workspace. The source stays intact. |
| `/clone` | Switch to a new session with the entire tree and the same active position. |

The [Host Protocol's `fork_session`](host-protocol.md#fork-a-session) copies committed history through the chosen entry or turn, even while the source runs. **The source stays attached.** Open the returned `session_locator` separately to work on the copy.

Copies inherit context and usage from the records they include. `/session` totals can include other branches. Adding totals across copies can count earlier work twice.

`/compact` summarizes older context for the model while preserving the tree. Switching branches restores recorded model and thinking choices. Explicit launch choices take precedence on initial resume.

## Export, import or delete

```sh
pike session export demo-run notes.jsonl
pike session import notes.jsonl
```

Only import histories you trust. Imported records can influence provider selection and the instructions sent to a model.

Choose an unused output path. Export writes the tree as Pike JSONL v4, with a `session` header followed by one record per line. Import preserves the recorded workspace and keeps a valid ID if available in the destination. Pike assigns a new ID on collision. Use the path printed by import to reopen the copy.

In the UI, `/export` writes `pike-session-<session-id>.jsonl` in the session workspace. Use `/export notes.jsonl` to choose a path. The filename suffix has no effect on the format. `/import notes.jsonl` switches to the imported session. Treat exports as sensitive. They can include prompts, file contents, command output and inactive branches.

`pike session delete ID` removes the saved session file. Use its full path if the ID is ambiguous. Shared media blobs and separately exported files remain.

## Keep media with a session

Pike saves attached images and PDFs in the Media Blob Store under `blobs/` in the data directory. JSONL carries references. When moving a session between profiles, copy the referenced blobs too, preserving their digest filenames. `--session-dir` leaves the blob location unchanged.

Pike checks the SHA-256 of stored bytes on replay. If a blob is missing or its content differs from the reference, Pike substitutes `[Attachment unavailable: filename]`. Attach the original file again to restore the shared blob for all sessions that reference it. A model change or media budget can also replace an attachment with text.

## Recover after an interruption

1. **Review pending input.** During a run, Esc or Ctrl+C in the editor interrupts work and restores queued text. Alt+Up retrieves queued text without interrupting. Check attachments before resubmitting. Input still queued after an interrupt or error does not start a run on its own. A new ordinary prompt releases Held Input in order; `resume_run` never sends Held Input. Inspect the queue and clear unwanted messages before continuing (clearing also discards queued input waiting for a Lifecycle Hook). Switching branches or models requires clearing or submitting pending queued prompts first. Reopening the file cannot recover uncommitted input.
2. **Check what happened.** Review the branch, changed files and external operations before retrying. Streamed output can precede a commit. Pike saves tool results after the batch finishes. If Pike is killed during a command, even a completed write earlier in the batch can lack a saved result. On the next request, Pike tells the model that each missing result has an unknown outcome and the call may have taken effect. Opening or resuming the session never repeats those calls automatically.

   Persisted `tool_result` records carry a typed `effect` (`not_started`, `definitely_no_effect`, `took_effect` or `unknown`, defaulting to `unknown` when absent). Pike preserves the result of an interrupted call and warns the model when its effect is unknown. Workspace `write` and `edit` use [atomic replacement](tools.md#workspace-file-replacement-and-cancellation) as their cancellation boundary. `definitely_no_effect` means the target was not replaced, `took_effect` means it was, and `unknown` after a bounded wait means a late write may still land. Check file bytes before repeating the write. Switching branches cannot undo external effects.
3. **Continue the task.** Send a prompt describing the remaining work. In the [Host Protocol](host-protocol.md#queue-interruption-and-recovery), `prompt_dropped: true` means the admitted prompt never reached history. `resume_run` starts a fresh run to continue unfinished work only (an unanswered prompt, custom message, completed tool results, unresolved tool calls, blocked stop-hook context, or an aborted/failed attempt with work left — not a completed or length-truncated answer) without appending a user prompt or sending Held Input. Resend dropped input explicitly.

If Pike reports `Busy`, close the session in the other client or Resident Daemon before reopening it for writing. Listing, searching and snapshot forks can still work.

A newline ends each committed JSONL record. Readers report an incomplete final line and ignore it. When opening for writing, Pike validates the complete prefix, trims the incomplete tail under the exclusive lock and reports the line number.

Pike refuses to continue a history with a damaged or unsupported committed record and names the first affected line. To inspect the original bytes, run `pike session export /path/to/history.jsonl copy.jsonl` with an unused destination and read the copy in a text editor. A damaged export preserves the original bytes for inspection. Import requires a valid history.
