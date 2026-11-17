# AGENTS.md — Pike Operational Playbook

`pike` is a zero-debt C++23 coding-agent runtime optimized for [**Agentic Ergonomics**](./docs/agents/agentic-ergonomics.md): zero-hallucination interfaces, sub-second incremental builds, pinpoint CLI test filtering, and high-SNR failure diagnostics.

## Core Documents & Tracker
- **Domain Glossary:** [`GLOSSARY.md`](./GLOSSARY.md) (sole vocabulary authority; keep free of implementation details).
- **Agentic Ergonomics Standard:** [`docs/agents/agentic-ergonomics.md`](./docs/agents/agentic-ergonomics.md) (six dimensions, review evidence, lifecycle gates).
- **Architecture Decision Records:** [`docs/adr/`](./docs/adr/).
- **Issue Tracker:** GitHub Issues via `gh` (`lanshengzhi/pike`). See [`docs/agents/issue-tracker.md`](./docs/agents/issue-tracker.md).
- **Triage Labels:** Canonical roles to tracker labels. See [`docs/agents/triage-labels.md`](./docs/agents/triage-labels.md).
- **Architecture Spec & Task Graph:** GitHub Issue `#16` (`gh issue view 16`), with historical tracer-bullet child tickets `#1`–`#15`. For model gateway changes, read [ADR-0006](./docs/adr/0006-magpie-inference-gateway.md).

## Verification Loop Commands

Always use `./scripts/check.sh` for low-noise, high-SNR feedback:

```bash
./scripts/check.sh                        # Incremental build + full doctest suite (1-line summary on pass)
./scripts/check.sh "*SseParser*"          # Build + run only matching doctest test cases
./scripts/check.sh "*Session*" "*chunk*"  # Filter by test case and subcase pattern
./build/dev/pike_tests -tc="*Result*"     # Direct binary execution for sub-10ms iteration
```

## Engineering Rules
1. **No Exceptions / No RTTI:** All targets compile with `-fno-exceptions -fno-rtti`. Return `pike::Result<T>` or `pike::Status` and propagate with `PIKE_TRY` / `PIKE_ASSIGN_OR_RETURN`.
2. **Header Hygiene:** Never include `<curl/curl.h>`, `<sqlite3.h>`, or `<quickjs.h>` in public `.hpp` files. Keep heavy third-party headers confined to `.cpp` translation units.
3. **Cross-Worktree Build Cache:** `CMakeLists.txt` defaults `FETCHCONTENT_BASE_DIR` to `~/.cache/pike-fetchcontent` and enables `ccache` so concurrent `git worktree` subagents reuse fetched and compiled dependencies.
4. **Single-Threaded Determinism:** All I/O runs on the single-threaded `epoll` `EventLoop`. Never introduce worker thread pools, mutexes, or condition variables into `pike_support`, `pike_ai`, `pike_tools`, or `pike_session`.
5. **Strict Layering:**
   - `pike_ai` knows nothing about `ConversationRecord`, branches, compaction, or `UserBash`.
   - `pike_session` (Headless Core) knows nothing about `FTXUI` or terminal escape codes.
   - Frontends (`pike_frontend_cli`, `pike_frontend_tui`) communicate with `pike_session` solely via `SessionCommand` and `ReadModel` (`Base` + `Patch`).
6. **Offline Deterministic Testing:** Drive unit and E2E tests via `MockAdapter` (`PIKE_PROVIDER=mock`) and recorded `.sse` fixtures—never require live API keys or external daemon processes in automated tests.
7. **Agentic Ergonomics:** Follow [`docs/agents/agentic-ergonomics.md`](./docs/agents/agentic-ergonomics.md). New public concepts update `GLOSSARY.md`; hard-to-reverse decisions get an ADR; PR evidence covers the six dimensions. Never turn an emergent, cross-module property into a local coding-style rule.
