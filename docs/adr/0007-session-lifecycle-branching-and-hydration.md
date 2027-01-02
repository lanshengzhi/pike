# ADR-0007: Committed Session History and Recovery

- Status: accepted

Pike recovers a session from committed Conversation Records and their ancestry. Admission and streamed output can precede a commit. If an admitted prompt never reaches history, `prompt_dropped` tells the caller that [session recovery](../sessions.md) will omit it.

## What a commit protects

The Session Coordinator appends related records together before publishing them as history. An exclusive advisory lock keeps cooperating writers from advancing the same session independently. These are logical commits. A crash can leave a partial batch or a torn line, and a successful append does not guarantee survival of power loss.

If an append fails and Pike cannot confirm the previous file position, it blocks further writes and execution in that session. The operator can inspect or export the committed history and close the session. Reopen it to recover from disk before continuing. See [Session Q11 and Q37](https://github.com/lanshengzhi/pike/issues/224#issuecomment-8193135491).

A Turn ID ties the records of one Prompt Run together across model calls and tool batches. A cut by Turn ID selects the last committed record carrying that ID on the active branch, even if the run is still in progress. An Entry ID selects a particular record. Counting messages would give the wrong cut when a run consumes more input.

A branch switch appends a Branch Head together with any summary so reopening restores the selected ancestry, including a return to the root before Session Genesis. A rejected save preserves the previous cursor and settings. This keeps the Session Locator stable and preserves other branches. Replay recovers branch state such as preferences and the Script Store. Moving the cursor cannot undo file changes or other external effects.

The latest explicit rename supplies the name for the whole session, regardless of the selected ancestry. Listing, search and live views agree even when the cursor returns to the root. On reopening a compacted session, Pike reads the Turn IDs from the active ancestry before deferring older record bodies. This lets a host identify retained Prompt Runs on the first snapshot and request the content later. See [L2 Q39 and Q42](https://github.com/lanshengzhi/pike/issues/224#issuecomment-8193135491).

Context Compaction changes what the model sees while preserving the tree. A Compaction Boundary identifies the first retained record because a count can drift as records arrive during summarization or a fork omits labels. If that ID matches no earlier record, the Active Window keeps nothing before the boundary. A [scoped projection](0003-host-protocol-and-daemon-attachment.md) can omit committed records, so the session resolves cuts against history even when a client requests only metadata.

The planner limits the cut to older history before the current task and any unanswered input. This limit also applies to forced overflow recovery and to records retained by an earlier boundary. A later submission leaves a failed prompt unanswered. If there is no safe cut, Pike stops before the `pre_compact` Hook or summary request. [L6 Q102–104](https://github.com/lanshengzhi/pike/issues/229#issuecomment-8254041895)

## Recovery and pending input

Opening a session restores history. Pike retains the operator's original text alongside any expansion so edits to a Skill or Prompt Template cannot change a past prompt on replay. `resume_run` starts a fresh Prompt Run only when the active branch has unfinished work (an unanswered user prompt, custom message, completed tool results awaiting a response, unresolved tool calls, blocked stop-hook context, or a failed or aborted attempt with work left), omitting trailing failed or aborted assistant responses from the request without inventing a user prompt. It rejects empty branches, Session Genesis or configuration alone, external context alone, normal completed answers, and text answers cut off by length.

The assistant's calls reach history before execution. Pike appends results after the batch finishes, so a crash can leave a completed call without a committed result. The next inference pairs each such call with an explicit unknown outcome and warns that it may have taken effect. Recovery never runs the call again. Check external effects before requesting a new action. See [L6 Q90–91](https://github.com/lanshengzhi/pike/issues/229#issuecomment-8253811595) and [L2 Q16](https://github.com/lanshengzhi/pike/issues/224#issuecomment-8193135491).

The Prompt Queue belongs to the live session. Steering waits for the current response and its tool calls to finish. The same Prompt Run can consume Follow-Up Messages once tool work and steering are exhausted.

After an interrupt, failure or truncated reply, Held Input cannot start a run on its own. Submitting an ordinary prompt releases the hold. `resume_run` never sends Held Input. Callers can explicitly clear the queue, including as part of an interrupt; clearing also discards queued input waiting for a `user_prompt_submit` Lifecycle Hook. Switching branches or models requires deciding on Held Input first (clearing or submitting it). Reopening history cannot recover uncommitted input.

## Copies and external context

The [Host Protocol](../host-protocol.md) command `fork_session` copies the selected ancestry into a separate session while the source can keep running. The source stays attached. A clone preserves the whole tree and cursor. Import reads an external session file into the Session Store. Copying history alone cannot recreate a running process or its permissions.

For prior conversation supplied by an External Host, a Context Handoff keeps framing and messages in one record. This avoids fabricating native runs or changing the operator's first prompt. A repeated handoff ID on the active branch reuses the original record, so a caller can retry after losing the acknowledgement.
