# Literal Multi-Budget Read Projection Kernel with Zero-Codec Image Gate

Status: accepted

## Context

File reading is the most frequent workspace observation in a coding-agent session. Ad-hoc line streaming with byte-only truncation, pre-open `stat()` checks, and full-body duplication in structured tool details creates systemic failure modes:

- Silent truncation or empty past-EOF responses trigger blind retry loops.
- Pure byte caps penalize CJK text by ~3× in readable characters, while pure character caps allow ~3–4× token spikes on CJK files.
- Non-UTF-8 bytes can corrupt JSON wire frames, UTF-16 files fail unnecessarily, FIFOs or special files can stall execution or suffer TOCTOU races, and truncated or unsupported images can poison an entire conversation history with unrecoverable upstream provider errors.
- Duplicating full projected text or base64 image payloads into tool `details` bloats JSONL `Session Store` persistence and forces frontends to re-parse model-facing strings.

Pike needs a single, deterministic, offline-testable `read` architecture aligned with `OffloadPool` (`ADR-0001`), single `Read Model` / `Session Store` boundaries (`ADR-0002`, `ADR-0007`), `Aborted` cancellation semantics (`ADR-0003`), `Agentic Ergonomics` SSOT contracts (`ADR-0005`), and model capability metadata (`ADR-0008`).

## Decision

1. **Five-stage executor-agnostic projection kernel (`Acquire → Classify → Project → Render → Observe`):** Implement `read` as a pure, value-semantic C++23 module compiled under `-fno-exceptions -fno-rtti`, decoupled from `EventLoop` and `OffloadPool` via a synchronous `ByteSource` concept and a 64 KiB chunk-level `StopCheck` predicate bridged to `CancelToken`. Whole reads continue to dispatch on `OffloadPool` outside the kernel.
2. **Non-blocking OS acquisition and injectable confinement:** Open local regular files with `O_RDONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC` and validate `FileKind` via `fstat(fd)`—rejecting directories, FIFOs, Unix sockets, and device nodes with `UnsupportedFileKind` without blocking or TOCTOU pre-stat races. Allow external regular files and symlinks by default (`PathPolicy::Unrestricted`), while providing `PathPolicy::ConfinedToRoot` enforced by Linux `openat2` (`RESOLVE_BENEATH`).
3. **Single `snake_case` `ReadArgs` contract and coordinated `Read Budget`:** Derive tool parsing, validation, and schema generation from one `Wire Struct` (`path`, non-zero `line_offset`, 1-based `column_offset`, `limit`, `max_chars` in `1..=200000`, `raw`) with no legacy alias shims. Enforce coordinated `max_lines` (default `2,000`), `max_chars` (default `50,000`), O(1)-per-codepoint `max_est_tokens` (`ceil(max_chars / 4)`, CJK-fair), and a multi-line `per_line_soft_cap` (`2,000` codepoints, lifted on `limit == 1`, `column_offset > 1`, or `raw == true`). Use a unified `4 MiB` threshold: files `<= 4 MiB` compute exact `total_lines` and exact 1-based tail coordinates; files `> 4 MiB` stop in `O(page)` with a 1-byte lookahead peek for `has_more` and reverse-scan at most `8 MiB` with relative `-N→` tail coordinates.
4. **Resilient encoding and binary classification:** Classify from one 64 KiB header peek (magic signatures for images and binaries first, then UTF-16LE/BE BOM or alternating-NUL heuristic, then NUL / `> 10%` non-whitespace C0 controls). Stream-decode UTF-8 (replacing invalid sequences with `U+FFFD` and disclosing `lossy = true`) and 2-byte-aligned UTF-16LE/BE with no whole-file size cap, guaranteeing valid UTF-8 across model views and wire JSON.
5. **Fail-closed, zero-codec image gate and concurrent mutation guards:** Gate PNG, JPEG, GIF, and WebP reads strictly by magic bytes on `ModelInfo::SupportsImageInput()` (`ToolBatchContext::supports_image_input`, fail-closed when unknown), verify header dimensions and structural trailers (`IEND`, `EOI`, `0x3B`, RIFF length), run an optional host-injected `ImageProcessor` hook before enforcing `3.75 MiB` / `8,000 px` caps (returning `ImageTooLarge` with executable resize hints), and verify post-read `fstat(fd)` `FileIdentity` (advisory `mutated_during_read = true` on text; retry once then `ImageMutatedDuringRead` on images).
6. **Pure multi-sink rendering and body-free `details_json`:** Emit unpadded `{line}→{content}` (or `{line}:{col}→{content}` / `-{n}→{content}`) with zero-noise conditional `<read_meta>` to the model, and emit compact, body-free structured `details` (`canonical_path`, `file_kind`, `file_identity`, `page_hash`, `mutated_during_read`, `encoding`, `line_endings`, `bom`, `lossy`, `range_returned`, `page_stop`, `budget_used`, `next_read`, or `image_meta`) into `ToolExecutionRecord::details_json` for `Read Model`, JSONL `Session Store`, headless CLI, and TUI consumers. Use `Read Projection` and `PageStop` to preserve clean naming separation from `Read Model` and assistant-turn `stop_reason` (`ADR-0003`).

## Considered Options

- **Structural auto-summarization or multi-source readers (directories, PDFs, notebooks, URLs) inside `read`.** Rejected: couples a foundational tool to language parsers and heavy third-party codecs while breaking deterministic literal projection guarantees.
- **Byte-only 50 KiB budget or codepoint-only budget.** Rejected: byte caps penalize CJK text by ~3× in characters, while codepoint-only caps allow ~3–4× token spikes on CJK text; combining `max_lines`, `max_chars`, and an O(1)-per-codepoint token estimator keeps both readable and token-bounded.
- **Bundled image codec libraries (`libpng`, `libjpeg`, `libwebp`, `stb`) in the core kernel.** Rejected: adds heavy build and security surface; header/trailer verification, actionable resize hints, and an optional `ImageProcessor` hook preserve a lean core without foreclosing host-side auto-resizing later.
- **Coroutine-per-chunk I/O inside the kernel.** Rejected: regular-file page reads are bounded and sub-millisecond; a synchronous `ByteSource` concept with 64 KiB `StopCheck` avoids per-chunk coroutine frame overhead while letting runtimes dispatch whole reads onto `OffloadPool`.

## Consequences

- `read` remains strictly literal, deterministic, offline-testable, and free of third-party codec dependencies.
- Downstream consumers (`Read Model`, JSONL `Session Store`, `--mode json` / `--mode rpc`, and TUI) consume typed, body-free `details` (`FileIdentity`, `page_hash`, `next_read`, `PageStop`, encoding/BOM/line-ending/lossy metadata) without re-parsing model-facing strings or duplicating file content in persisted history.
- Structural code-outline or non-file readers remain separate tools.
