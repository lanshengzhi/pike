# FTXUI DOM Rasterization with Main-Screen Scrollback Flow

Status: superseded by [ADR-0010](./0010-line-buffered-differential-terminal-renderer.md) (FTXUI remains linked in `pike_frontend_tui` until the ADR-0010 implementation slice lands)

Pike uses `ftxui::screen` and `ftxui::dom` strictly as a pure, exception-free, in-memory layout and rasterization engine for the active bottom region (editor, status bar, tool cards, and selectors), while intentionally excluding `ftxui::component`'s `ScreenInteractive` event loop. The single-threaded `epoll` reactor owns terminal input and commits finalized conversation blocks permanently into the terminal's native main-screen scrollback buffer, preserving native scrolling, mouse selection, and terminal image protocols.
