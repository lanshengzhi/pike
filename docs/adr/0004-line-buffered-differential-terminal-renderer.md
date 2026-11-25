# Line-Buffered Differential Terminal Renderer

Status: accepted

## Context

Pike's interactive TUI requires both an alternate-screen scrollable viewport (`--tui-mode fullscreen`) and primary-screen native scrollback (`--tui-mode regular` with deterministic clear-and-replay on session switches, fold toggles, and `SIGWINCH`), alongside Synchronized Output framing, OSC 10/11/4 terminal color queries, OSC 8 hyperlinks, OSC 52 clipboard integration, and Kitty/iTerm2 inline image passthrough clipped cleanly beneath modal overlays. Cell-grid DOM frameworks obscure line-level ANSI diffing and graphics escape passthrough, while external curses libraries fight the single-threaded `epoll` reactor's ownership of terminal I/O and signals.

## Decision

Implement `pike_frontend_tui` on an exception-free C++23 **line-buffered differential terminal renderer**:

- **Cached width-bounded line views:** Concrete views (such as `TranscriptView`) render width-bounded ANSI lines (`std::vector<std::string>`) with per-record width/generation caching directly into `DifferentialRenderer`, using `utf8proc` for grapheme width/slicing and `md4c` for Markdown rendering.
- **Synchronized differential writes:** Frames emit minimal line diffs wrapped in Synchronized Output Mode (`\x1b[?2026h` ... `\x1b[?2026l`).
- **Dual screen modes & declarative customization:** Supports `fullscreen` (default alternate-screen viewport with scrollbar, mouse selection, and transcript search) and `regular` (primary-screen scrollback with state-driven `\x1b[2J\x1b[H\x1b[3J` replay), `snake_case` `themes/*.json` (including `system` OSC 10/11/4 adaptation) and `keybindings.json` (`/hotkeys`), plus Kitty/iTerm2 image clipping under floating overlays.
- **Preserved reactor & layering boundaries:** Terminal input, timers, and `signalfd` (`SIGWINCH`, `SIGTSTP`) run on the single-threaded `EventLoop` ([ADR-0001](./0001-single-threaded-epoll-coroutines-and-offload-pool.md)), and `pike_frontend_tui` communicates with `pike_session` solely via `SessionChannel` ([ADR-0002](./0002-three-stage-message-model-and-single-read-model.md)).
