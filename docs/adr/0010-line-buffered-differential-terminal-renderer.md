# Line-Buffered Differential Terminal Renderer

Status: accepted (supersedes [ADR-0003](./0003-ftxui-dom-with-main-screen-scrollback-flow.md))

## Context

[ADR-0003](./0003-ftxui-dom-with-main-screen-scrollback-flow.md) adopted `ftxui::screen`/`ftxui::dom` for the active bottom region and treated finalized conversation blocks in native terminal scrollback as permanently immutable, forbidding alternate-screen rendering.

Full interactive parity with `pi` ([ADR-0008](./0008-pi-external-parity-and-runtime-boundaries.md)) conflicts with both constraints:

1. `pi` defaults to `--tui-mode fullscreen` (alternate screen with scrollable transcript, scrollbar, mouse-wheel scrolling, copy-on-select, and exit transcript/resume-hint output) while also supporting `--tui-mode regular` (main-screen flow).
2. Even in `regular` (main-screen) mode, `/new`, `/resume`, `/tree`, `/fork`, `Ctrl+O` (expand/collapse tool outputs), `Ctrl+T` (expand/collapse thinking), and `SIGWINCH` width changes require state-driven full clear-and-replay (`\x1b[2J\x1b[H\x1b[3J`) from the live transcript state rather than permanently immutable scrollback.
3. `pi`'s interactive UI also requires `themes/*.json` (including the default `system` theme querying OSC 10/11/4 terminal colors), customizable `keybindings.json`, modal overlays, OSC 8 hyperlinks, OSC 52 clipboard, and inline terminal images (Kitty Graphics Protocol and iTerm2) clipped cleanly beneath overlays.

FTXUI's cell-grid `Screen` rasterizer does not expose line-level ANSI diffing, synchronized output framing, raw graphics escape passthrough, or overlay image clipping, making it an architectural obstacle once both `fullscreen` and `regular` modes are required.

## Decision

Supersede [ADR-0003](./0003-ftxui-dom-with-main-screen-scrollback-flow.md) and replace `FTXUI` in `pike_frontend_tui` with an exception-free C++23 **line-buffered differential terminal renderer** modeled directly on `pi-tui`:

- **Line-oriented cached views.** Concrete views (such as `TranscriptView`) render width-bounded ANSI lines (`std::vector<std::string>`) with per-record width/generation caching and explicit invalidation directly into `DifferentialRenderer` (no virtual `Component`/`Container` hierarchy), reusing `utf8proc` for grapheme/display-width measurement (`visibleWidth`, truncation, column slicing, ANSI-preserving wrapping) and `md4c` for Markdown rendering.
- **Synchronized differential output.** Frame updates wrap writes in Synchronized Output Mode (`\x1b[?2026h` ... `\x1b[?2026l`) and emit minimal line diffs.
- **Dual screen modes matching `pi`.**
  - **Fullscreen Mode (`--tui-mode fullscreen`, default):** renders inside the alternate screen buffer with a scrollable transcript viewport, scrollbar (`fullscreenScrollbar`), mouse-wheel scrolling (`fullscreenWheelScrollLines`), selection copy (`fullscreenCopyOnSelect`), floating overlays, and configurable exit output (`fullscreenExitOutput`: `transcript` or `resume-hint`).
  - **Main-Screen Mode (`--tui-mode regular`):** renders on the primary screen so finalized output flows into native terminal scrollback during streaming, with deterministic clear-and-replay (`\x1b[2J\x1b[H\x1b[3J`) on session/branch switches, visibility toggles (`Ctrl+O` / `Ctrl+T`), and terminal resize.
- **Themes, keybindings, and terminal capabilities.** Supports `pi`-compatible theme files (`system` via OSC 10/11/4 queries, `dark`, `light`, and custom JSON themes), `keybindings.json` (`/hotkeys`), OSC 8 hyperlinks, OSC 52 clipboard, Kitty/iTerm2 inline images with overlay clipping, turn-completion terminal notifications (`PIKE_NOTIFY`), turn-scoped Linux idle-sleep inhibition (`PIKE_KEEP_AWAKE`), and terminal-capability env overrides (`PIKE_IMAGE_PROTOCOL`, `PIKE_TRUE_COLOR`, `PIKE_HYPERLINKS`, `PIKE_CLIPBOARD_OSC52`, `PIKE_HARDWARE_CURSOR`, `PIKE_TUI_ESC_TIMEOUT`).
- **Preserved core invariants.** Terminal input, timers, and `SIGWINCH` remain owned by the single-threaded `epoll` `EventLoop` ([ADR-0001](./0001-single-threaded-epoll-reactor-and-nested-pump.md)), and `pike_frontend_tui` still communicates with `pike_session` exclusively through `SessionCommand` and `ReadModel` ([ADR-0004](./0004-three-stage-message-model-and-single-read-model.md)).

## Considered options

- **Keep FTXUI DOM and bolt on main-screen clear-and-replay.** Rejected: leaves `fullscreen` mode, inline Kitty/iTerm2 image passthrough with overlay clipping, and line-level diff performance mismatched with `pi`, requiring extensive workarounds around FTXUI's cell screen.
- **Adopt a heavier third-party C++ TUI framework (Notcurses / ncurses).** Rejected: introduces external system library dependencies contrary to [ADR-0002](./0002-self-contained-dependencies-and-embedded-quickjs.md) and fights the single-threaded `epoll` reactor's ownership of terminal I/O.

## Consequences

- Once the line-buffered renderer replaces `TerminalRenderer` in `pike_frontend_tui`, `FTXUI` is removed from `CMakeLists.txt`, `cmake/Dependencies.cmake`, `docs/module-dependencies.md`, `scripts/check_architecture_rules.py`, and [ADR-0002](./0002-self-contained-dependencies-and-embedded-quickjs.md), shrinking build time and FetchContent footprint.
- Until that implementation slice lands, `FTXUI` remains linked in `pike_frontend_tui` so `scripts/check_architecture_rules.py` stays synchronized with the build.
- `GLOSSARY.md` replaces `Main-Screen Scrollback Flow` with `Fullscreen Mode` and `Main-Screen Mode`.
- All TUI behavior remains deterministically testable offline through the existing headless PTY harness and pure component-render unit tests.
