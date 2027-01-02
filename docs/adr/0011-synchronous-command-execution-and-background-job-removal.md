# ADR-0011: Foreground Command Execution

- Status: accepted

A `bash` call waits for its foreground command and returns one result. This keeps interactive and headless callers on the same contract and avoids making every frontend track detached jobs or wake a Prompt Run to collect their results. The cost is that a long command can hold up the run. Pike imposes no default timeout because elapsed time alone cannot distinguish a stalled command from a slow build. The caller can supply a positive timeout in seconds or interrupt the run.

On timeout or interruption Pike signals the command’s process group and can escalate to a forced kill after a grace period. On interruption Pike bounds the wait for cleanup, so it can report an Aborted outcome before every process exits.

Shell exit alone need not close the output pipes. If descendants keep them open beyond a bounded drain period, Pike reports an Orphaned Pipe with the shell’s exit status and targets the remaining group members for cleanup. Waiting indefinitely would let a descendant hold the call open after the shell finished.

Overflowing output can be saved to an Output Spill file in a private per-Session directory (`0700`) under Pike-generated names. Each file is a `0600` regular file created exclusively, refusing symbolic links and existing files at the target name and a symbolic link at the session spill directory. Names never derive from the Tool Call ID, so repeated or similar call IDs cannot overwrite an earlier released spill; the trade-off is opaque filenames that callers follow through `spill_path` instead of guessing a call ID. A later call never replaces or removes a released spill, and a spill failure is reported without changing the command's status.

A process group cannot guarantee cleanup of every descendant. A process can leave the group, and a shell can background work with redirected output so the call finishes while that work continues. Pike supplies no job handle for such work. Completion of the call alone cannot establish that all effects have ceased.
