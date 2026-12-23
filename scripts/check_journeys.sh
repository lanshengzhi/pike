#!/usr/bin/env bash
# Core user journeys: a fast, offline, deterministic acceptance pass over the
# real `pike` binary. It complements, and never replaces, ./scripts/check.sh.
#
#   ./scripts/check_journeys.sh          build and run every journey
#   ./scripts/check_journeys.sh --list   print the checklist without running it
#
# The `journey` calls below are the only copy of the checklist and its filters.
# Each one is a separate check.sh run that must match exactly one test case, so
# a renamed test or subcase cannot hide behind another journey's matches.
set -uo pipefail

CHECK_SH="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)/check.sh"
list_only=0
case "$*" in
  "") ;;
  --list) list_only=1 ;;
  *) echo "usage: $0 [--list]" >&2; exit 2 ;;
esac
count=0

# journey <user action> <observable result> <test case> [<subcase>]
# Patterns are doctest wildcards; a comma would split one into alternatives.
journey() {
  local action="$1" result="$2" output rc rerun
  shift 2
  count=$((count + 1))
  rerun="./scripts/check.sh$(printf " '%s'" "$@")"
  if [[ ${list_only} -eq 1 ]]; then
    printf '%d. %s\n   expect: %s\n   rerun:  %s\n' "${count}" "${action}" "${result}" "${rerun}"
    return
  fi
  output="$("${CHECK_SH}" "$@" 2>&1)"
  rc=$?
  if [[ ${rc} -eq 0 && "${output}" != *"PASS: pike_tests (1/1 test cases,"* ]]; then
    output+=$'\n'"FAIL: a journey must match exactly one test case"
    rc=1
  fi
  if [[ ${rc} -ne 0 ]]; then
    printf '%s\nFAIL: journey %d: %s\n  expect: %s\n  rerun:  %s\n' \
      "${output}" "${count}" "${action}" "${result}" "${rerun}" >&2
    exit "${rc}"
  fi
  printf 'ok %d. %s\n' "${count}" "${action}"
}

journey "Ask the CLI to read, edit and verify a file" \
  "the file changes on disk, bash sees the change, tool results reach the model" \
  "Print mode E2E: tools loop*" "multi-turn read/edit/bash*"
journey "Accept, decline and interrupt tool approvals over Host Protocol" \
  "accepted bash runs, decline feedback is returned, interrupt cancels the pending approval" \
  "Host Protocol E2E: bidirectional tool_approval*" "tool_approval accept*"
journey "Interrupt, steer and resume a run over Host Protocol" \
  "an uncommitted prompt is dropped, steering applies, resume adds no user record" \
  "Host Protocol E2E: steering*"
journey "Exit, then resume or continue a saved session from the CLI" \
  "the next request carries the earlier conversation; export and import preserve it" \
  "Session E2E:*" "named session:*"
journey "Roll a session back, then restart the host" \
  "the Branch Head and session name roll back, and the rollback survives restart" \
  "Host Protocol E2E: branch_rollback*"
journey "Start the daemon, run warm turns, list sessions and stop it" \
  "turn two sees turn one, ephemeral sessions are reaped, exit is clean and the socket is removed" \
  "Daemon E2E: start*"
journey "Send a prompt in the fullscreen TUI and quit" \
  "the reply renders, then the main screen and cursor are restored" \
  "TUI E2E: non-TTY*" "non-TTY usage and fullscreen*"
journey "Press Escape during a slow tool in the TUI" \
  "the run shows aborted without an error or a further reply" \
  "TUI E2E: non-TTY*" "Escape interrupts slow tool*"

[[ ${list_only} -eq 1 ]] || printf 'PASS: %d core journeys (not the finish gate: ./scripts/check.sh)\n' "${count}"
