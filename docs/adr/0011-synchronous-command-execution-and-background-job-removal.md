# ADR-0011: Foreground Command Execution

- Status: accepted

A `bash` call waits for its foreground command and returns one result. This keeps interactive and headless callers on the same contract and avoids making every frontend track detached jobs or wake a Prompt Run to collect their results. The cost is that a long command can hold up the run. Pike imposes no default timeout because elapsed time alone cannot distinguish a stalled command from a slow build. The caller can supply a positive timeout in seconds or interrupt the run.

On timeout or interruption Pike closes command input, sends `SIGTERM` to the process group and sends `SIGKILL` after the grace period, even if the leader has exited and the pipes have closed. Pike reserves the leader's identity until the last group signal. An interruption can produce an Aborted outcome while cleanup continues.

After normal shell exit or final escalation, Pike drains open output pipes for up to 200 ms. If a pipe stays open, Pike targets the owned group for cleanup, closes the reader and warns that output may be incomplete. An Orphaned Pipe preserves the shell’s outcome. Pike reports a signal by its number and a lost exit status as unknown.

Overflowing output can be saved to an Output Spill file in a private per-Session directory (`0700`) under Pike-generated names. Each file is a `0600` regular file created exclusively, refusing symbolic links and existing files at the target name and a symbolic link at the session spill directory. Names never derive from the Tool Call ID, so repeated or similar call IDs cannot overwrite an earlier released spill; the trade-off is opaque filenames that callers follow through `spill_path` instead of guessing a call ID. A later call never replaces or removes a released spill, and a spill failure is reported without changing the command's status.

A process group cannot guarantee cleanup of every descendant. A process can leave the group, and a shell can background work with redirected output so the call finishes while that work continues. Pike supplies no job handle for such work. Completion of the call alone cannot establish that all effects have ceased.
