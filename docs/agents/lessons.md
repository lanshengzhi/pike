# Short-Lived Lessons

Recent failure patterns not yet fully eliminated by automation. Read before
non-trivial changes to tooling, tests, or multi-agent workflows.

## Promotion & eviction rule

Keep this file short and scannable:

- When a lesson is enforced automatically by a test or `scripts/check_*.py` (or
  seen repeatedly and promoted into
  [CODING_STANDARDS.md](../../CODING_STANDARDS.md)), **remove it from here**.
- Never let this grow into an append-only archive; git history keeps old items.

## Active lessons

- **GCC middle-end warnings do not run under `-fsyntax-only`.**
  Under `-O3 -D_FORTIFY_SOURCE=3`, `g++ -fsyntax-only` exits `0` on
  `(void)::write(...)`, whereas `-c -o /dev/null` catches
  `-Werror=unused-result`. (Enforced for changed C++ files by
  [check_gcc_release.py](../../scripts/check_gcc_release.py); keep in mind when
  writing any new compiler check.)
- **Verify third-party runner flags against the pinned source, not memory.**
  In doctest v2.5.3, `parseOption` parses `=` form only (no space-separated
  `--first 3`), `--dt-list-test-cases` *does* apply `--first`/`--last` (shifting
  indices if not stripped), and `--order-by=rand` defaults `--rand-seed` to `0`.
- **Do not run multiple full `./scripts/check.sh` builds concurrently on one
  host.**
  Six/seven concurrent builds saturated 8 cores, thrashed the 2 GB `ccache` down
  to 13% hit rate, and triggered load-sensitive timing flakes tracked in
  [#353](https://github.com/lanshengzhi/pike/issues/353).
- **Put review and acceptance criteria directly in task briefs.**
  When a numbered brief omits a review step, agents treat it as optional even
  when a referenced skill file asks for it. Use the template in
  [review-checklist.md](review-checklist.md).
