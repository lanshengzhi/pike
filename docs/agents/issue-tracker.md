# Issue tracker: GitHub

Issues and specs for `lanshengzhi/pike` live as GitHub issues. Use the `gh` CLI for all operations (`gh` infers the repo from `git remote -v`).

## Conventions

- **Create an issue**: `gh issue create --title "..." --body "..."` (use a heredoc for multi-line bodies).
- **Read an issue**: `gh issue view <number> --json number,title,body,labels,comments`.
- **List issues**: `gh issue list --state open --json number,title,body,labels,comments --jq '[.[] | {number, title, body, labels: [.labels[].name], comments: [.comments[].body]}]'` with `--label` and `--state` filters as needed.
- **Make a sub-issue**: `gh issue create --parent <parent> ...`, or `gh issue edit <parent> --add-sub-issue <child>`.
- **Blocking (native issue dependencies)**: `gh issue create --blocked-by <n>,<n> ...`, or `gh issue edit <child> --add-blocked-by <blocker>`. A ticket is unblocked when every blocker is closed.
- **Count open blockers**: `gh api repos/lanshengzhi/pike/issues/<n> --jq .issue_dependencies_summary.blocked_by` (`0` means startable), or `gh issue view <n> --json blockedBy --jq '[.blockedBy.nodes[] | select(.state == "OPEN")] | length'`.
- **Comment**: `gh issue comment <number> --body "..."`.
- **Apply / remove labels**: `gh issue edit <number> --add-label "..."` / `--remove-label "..."`.
- **Close**: post the explanation with `gh issue comment <number> --body "..."`, then run `gh issue close <number>` (calling `gh issue close --comment` on an already-closed issue drops the comment while exiting `0`).

## Pull requests as a triage surface

**PRs as a request surface: no.**

## Skill operation mapping

- **"Publish to the issue tracker"** → create a GitHub issue.
- **"Fetch the relevant ticket"** → read via **Read an issue** above.

## Wayfinding operations

Used by `/wayfinder`. The **map** is a single issue with sub-issues as child tickets.

- **Map**: one issue labelled `wayfinder:map` holding the Notes / Decisions-so-far / Fog body (`gh issue create --label wayfinder:map`).
- **Child ticket**: a sub-issue of the map labelled `wayfinder:<type>` (`research` / `prototype` / `grilling` / `task`), assigned to the driving dev once claimed.
- **Blocking**: native dependencies per **Blocking** above.
- **Frontier query**: list the map's open sub-issues, excluding any with an open blocker (see **Count open blockers**) or an assignee; first in map order wins.
- **Claim**: `gh issue edit <n> --add-assignee @me` (the session's first write).
- **Resolve**: `gh issue comment <n> --body "<answer>"`, then `gh issue close <n>`, then append a gist + link context pointer to the map's Decisions-so-far.
