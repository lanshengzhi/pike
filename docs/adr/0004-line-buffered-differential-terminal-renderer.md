# Line-Buffered Differential Terminal Renderer

Status: accepted

## Context

Pike's interactive TUI requires both `fullscreen` (alternate-screen scrollable viewport) and `regular` (primary-screen native scrollback with deterministic clear-and-replay on session switches, visibility toggles, and `SIGWINCH`), alongside Synchronized Output framing, OSC 10/11/4 terminal color queries, OSC 8 hyperlinks, OSC 52 clipboard integration, and Kitty/iTerm2 inline image passthrough clipped cleanly beneath modal overlays.

## Decision

Implement `pike_tui` on an exception-free C++23 **line-buffered differential terminal renderer**:

- **Cached width-bounded line views:** Concrete views (such as `TranscriptView`) render width-bounded ANSI lines (`std::vector<std::string>`) with per-record width/generation caching directly into `DifferentialRenderer`, using compact generated Unicode 18.0.0 property tables (`src/tui/Unicode.hpp`, ~24 KiB) for UAX #29 grapheme width/slicing and `md4c` for Markdown rendering.
- **Synchronized differential writes:** Frames emit minimal line diffs wrapped in Synchronized Output Mode.
- **Dual screen modes & declarative customization:** Supports `fullscreen` (default alternate-screen viewport with scrollbar, mouse selection, and transcript search) and `regular` (primary-screen native scrollback with state-driven clear-and-replay), declarative `snake_case` themes (including `system` OSC 10/11/4 adaptation) and keybindings, plus Kitty/iTerm2 image clipping under floating overlays.
- **Preserved reactor & layering boundaries:** Terminal input, timers, and `signalfd` (`SIGWINCH`, `SIGTSTP`) run on the single-threaded `EventLoop` ([ADR-0001](./0001-single-threaded-epoll-coroutines-and-offload-pool.md)), and `pike_tui` communicates with `pike_session` solely via `SessionChannel` ([ADR-0002](./0002-three-stage-message-model-and-single-read-model.md)).

## Considered Options

- **Cell-grid DOM TUI frameworks.** Rejected: obscure line-level ANSI diffing, complicate primary-screen native scrollback replay, and interfere with Kitty/iTerm2 graphics escape passthrough.
- **External curses libraries (`ncurses` / `notcurses`).** Rejected: fight the single-threaded `epoll` reactor's ownership of terminal I/O, timers, and `signalfd` signals.

## Consequences

`md4c` and the generated Unicode layout tables stay confined strictly to `pike_tui` (enforced by `scripts/check_architecture_rules.py` and `cmake/ArchitectureBoundary.cmake`), and `DifferentialRenderer` remains testable deterministically against virtual terminal buffers without a live TTY.
