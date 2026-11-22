#include "pike/tui/TuiApp.hpp"

#include "TuiAppInternal.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <signal.h>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/wait.h>
#include <type_traits>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tui {

namespace detail {

std::string TrimAscii(std::string_view text) {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && (text[begin] == ' ' || text[begin] == '\t' ||
                         text[begin] == '\r' || text[begin] == '\n')) {
    ++begin;
  }
  while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                         text[end - 1] == '\r' || text[end - 1] == '\n')) {
    --end;
  }
  return std::string{text.substr(begin, end - begin)};
}

std::string OneLine(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    out += (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
  }
  return out;
}

std::string ShortSessionId(std::string_view id) {
  if (id.size() <= 8) {
    return std::string{id};
  }
  return std::string{id.substr(0, 8)};
}

std::string ShortenHomePath(std::string_view path) {
  const char* home = std::getenv("HOME");
  if (home != nullptr && home[0] != '\0') {
    const std::string_view h{home};
    if (path == h) {
      return "~";
    }
    if (path.size() > h.size() && path.starts_with(h) &&
        path[h.size()] == '/') {
      return "~" + std::string{path.substr(h.size())};
    }
  }
  return std::string{path};
}

std::string ResultMessage(const pike::Error& error) {
  return std::string{pike::ErrorCodeName(error.code)} + ": " + error.message;
}

FullscreenExitOutput ParseExitOutput(std::string_view value) {
  return value == "resume-hint" ? FullscreenExitOutput::kResumeHint
                                : FullscreenExitOutput::kTranscript;
}

ScrollbarMode ParseScrollbarMode(std::string_view value) {
  if (value == "always") return ScrollbarMode::kAlways;
  if (value == "never") return ScrollbarMode::kNever;
  return ScrollbarMode::kAuto;
}

std::optional<pike::session::ProjectTrustAction> ParseProjectTrustAction(
    std::string_view arg) {
  if (arg == "approve" || arg == "trust" || arg == "yes") {
    return pike::session::ProjectTrustAction::kTrust;
  }
  if (arg == "parent") {
    return pike::session::ProjectTrustAction::kTrustParent;
  }
  if (arg == "session") {
    return pike::session::ProjectTrustAction::kTrustSessionOnly;
  }
  if (arg == "deny" || arg == "untrust" || arg == "no") {
    return pike::session::ProjectTrustAction::kUntrust;
  }
  if (arg == "deny-session") {
    return pike::session::ProjectTrustAction::kUntrustSessionOnly;
  }
  if (arg == "clear" || arg == "reset") {
    return pike::session::ProjectTrustAction::kClear;
  }
  return std::nullopt;
}

namespace {

constexpr std::chrono::hours kLifetime{24 * 365};

TuiMode ParseTuiMode(std::string_view value) {
  return value == "regular" ? TuiMode::kRegular : TuiMode::kFullscreen;
}

int ParseWheelScrollLines(std::string_view value) {
  if (value.empty() || value == "auto") {
    return 0;
  }
  char* end = nullptr;
  const std::string owned{value};
  const long v = std::strtol(owned.c_str(), &end, 10);
  if (end != owned.c_str() && *end == '\0' && v > 0 && v <= 50) {
    return static_cast<int>(v);
  }
  return 0;
}

std::optional<pike::config::ProjectTrustOption> PromptProjectTrustOnTty(
    std::string_view cwd,
    const std::vector<pike::config::ProjectTrustOption>& options) {
  if (options.empty()) {
    return std::nullopt;
  }
  std::fprintf(
      stderr,
      "Project %.*s contains project-local configuration or resources.\n"
      "Trust this project?\n",
      static_cast<int>(cwd.size()), cwd.data());
  for (std::size_t i = 0; i < options.size(); ++i) {
    std::fprintf(stderr, "  %zu) %s\n", i + 1, options[i].label.c_str());
  }
  std::fprintf(stderr, "Select [1-%zu] (Ctrl+D to decline): ", options.size());
  std::fflush(stderr);

  char line[64];
  if (std::fgets(line, sizeof(line), stdin) == nullptr) {
    std::fprintf(stderr, "\n");
    return std::nullopt;
  }
  const std::string trimmed = TrimAscii(line);
  if (trimmed.empty()) {
    return std::nullopt;
  }
  char* end = nullptr;
  const unsigned long choice = std::strtoul(trimmed.c_str(), &end, 10);
  if (end == trimmed.c_str() || *end != '\0' || choice < 1 ||
      choice > options.size()) {
    return std::nullopt;
  }
  return options[static_cast<std::size_t>(choice - 1)];
}

std::vector<std::string> SplitShellArgs(std::string_view cmd) {
  std::vector<std::string> out;
  std::string current;
  char quote = '\0';
  for (std::size_t i = 0; i < cmd.size(); ++i) {
    const char c = cmd[i];
    if (quote != '\0') {
      if (c == quote) {
        quote = '\0';
      } else {
        current.push_back(c);
      }
      continue;
    }
    if (c == '\'' || c == '"') {
      quote = c;
    } else if (c == ' ' || c == '\t') {
      if (!current.empty()) {
        out.push_back(std::move(current));
        current.clear();
      }
    } else {
      current.push_back(c);
    }
  }
  if (!current.empty()) {
    out.push_back(std::move(current));
  }
  return out;
}

// SIGWINCH via signalfd keeps resize handling on the single-threaded epoll
// EventLoop (ADR-0001).
class ResizeWatcher {
 public:
  ResizeWatcher(pike::EventLoop& loop,
                std::move_only_function<void()> on_resize)
      : loop_(loop) {
    sigemptyset(&mask_);
    sigaddset(&mask_, SIGWINCH);
    if (::sigprocmask(SIG_BLOCK, &mask_, &previous_) != 0) {
      return;
    }
    blocked_ = true;
    fd_ = ::signalfd(-1, &mask_, SFD_NONBLOCK | SFD_CLOEXEC);
    if (fd_ < 0) {
      return;
    }
    const pike::Status registered = loop.RegisterFd(
        fd_, EPOLLIN,
        [fd = fd_, callback = std::move(on_resize)](std::uint32_t) mutable {
          signalfd_siginfo info{};
          while (::read(fd, &info, sizeof(info)) ==
                 static_cast<ssize_t>(sizeof(info))) {
          }
          callback();
        });
    if (!registered.has_value()) {
      (void)::close(fd_);
      fd_ = -1;
    }
  }

  ~ResizeWatcher() {
    if (fd_ >= 0) {
      (void)loop_.RemoveFd(fd_);
      (void)::close(fd_);
      fd_ = -1;
    }
    if (blocked_) {
      (void)::sigprocmask(SIG_SETMASK, &previous_, nullptr);
    }
  }

  ResizeWatcher(const ResizeWatcher&) = delete;
  ResizeWatcher& operator=(const ResizeWatcher&) = delete;
  ResizeWatcher(ResizeWatcher&&) = delete;
  ResizeWatcher& operator=(ResizeWatcher&&) = delete;

 private:
  pike::EventLoop& loop_;
  int fd_{-1};
  bool blocked_{false};
  sigset_t mask_{};
  sigset_t previous_{};
};

}  // namespace

// ---- TuiApp lifecycle, configuration & ReadModel -------------------------

TuiApp::TuiApp(pike::frontend::FrontendRuntime& runtime,
               RawTerminal& raw_terminal, DifferentialRenderer& renderer,
               const TuiOptions& options)
    : runtime_(runtime),
      raw_terminal_(raw_terminal),
      renderer_(renderer),
      cli_tui_mode_(options.tui_mode),
      cli_use_theme_(options.use_theme),
      open_resume_picker_(options.open_resume_picker) {
  if (!options.initial_prompt.empty()) {
    editor_.SetText(options.initial_prompt, kEditorEnd);
    ResetHistoryCursor(history_cursor_, history_);
  }
}

int TuiApp::Run() {
  status_message_ =
      "type a prompt  |  Enter sends, Ctrl+J newline  |  !shell  |  "
      "/hotkeys  |  Ctrl+D exits";
  base_ = runtime_.Session().Snapshot();
  ApplySettingsAndResources(/*is_reload=*/false);

  // Query terminal colors for `system` theme (non-blocking; replies arrive
  // through stdin and update the theme live if supported by the terminal).
  if (active_theme_selector_.empty() || active_theme_selector_ == "system" ||
      active_theme_selector_.find('/') != std::string::npos) {
    renderer_.WriteRaw(TerminalColorQuerySequence());
  }

  subscription_ = runtime_.Session().Subscribe(
      0,
      [this](const pike::session::ReadModelEvent& event) { OnEvent(event); });

  if (open_resume_picker_) {
    OpenSessionSelector(/*all_dirs=*/false);
  } else {
    Render();
  }

  const pike::Status registered = runtime_.Loop().RegisterFd(
      STDIN_FILENO, EPOLLIN, [this](std::uint32_t /*events*/) { OnInput(); });
  if (!registered.has_value()) {
    renderer_.Finish(base_.persisted ? base_.session_id : std::string_view{});
    std::fprintf(stderr, "%s\n", pike::FormatError(registered.error()).c_str());
    return 2;
  }

  ResizeWatcher resize_watcher{runtime_.Loop(), [this]() { OnResize(); }};
  lifetime_op_ = runtime_.Loop().CreateOp();
  const pike::Status pumped = runtime_.Loop().RunUntil(
      lifetime_op_, pike::EventLoop::Now() + kLifetime);
  (void)runtime_.Loop().RemoveFd(STDIN_FILENO);
  renderer_.Finish(base_.persisted ? base_.session_id : std::string_view{});
  if (!pumped.has_value() && !exit_requested_) {
    std::fprintf(stderr, "%s\n", pike::FormatError(pumped.error()).c_str());
    return 1;
  }
  return exit_code_;
}

void TuiApp::ApplySettingsAndResources(bool is_reload) {
  const pike::config::Settings& s = base_.resources.settings;
  caps_ = DetectTerminalCapabilities(s);
  renderer_.SetCapabilities(caps_);
  renderer_.SetExitOutput(ParseExitOutput(s.fullscreen_exit_output));
  renderer_.SetScrollbarMode(ParseScrollbarMode(s.fullscreen_scrollbar));
  renderer_.SetCopyOnSelect(s.fullscreen_copy_on_select);
  renderer_.SetWheelScrollLines(
      ParseWheelScrollLines(s.fullscreen_wheel_scroll_lines));

  if (!is_reload) {
    hide_thinking_ = s.hide_thinking_block;
    const std::string mode_str =
        !cli_tui_mode_.empty() ? cli_tui_mode_ : s.tui_mode;
    renderer_.SetMode(ParseTuiMode(mode_str));
  }

  // Reload keybindings from ReadResources.
  std::string kb_err;
  if (base_.resources.keybindings.exists &&
      !base_.resources.keybindings.raw_json.empty()) {
    keybindings_.LoadFromJsonString(base_.resources.keybindings.raw_json,
                                    &kb_err);
  } else if (!base_.resources.keybindings.file_path.empty()) {
    keybindings_.LoadFromFile(base_.resources.keybindings.file_path, &kb_err);
  } else {
    keybindings_.ResetDefaults();
  }

  // Resolve active theme: CLI `--use-theme` > runtime selection > settings >
  // "system".
  if (!is_reload) {
    if (!cli_use_theme_.empty()) {
      active_theme_selector_ = cli_use_theme_;
    } else if (s.theme.has_value() && !s.theme->empty()) {
      active_theme_selector_ = *s.theme;
    } else {
      active_theme_selector_ = "system";
    }
  } else if (cli_use_theme_.empty() && s.theme.has_value() &&
             !s.theme->empty()) {
    active_theme_selector_ = *s.theme;
  }

  std::string theme_diag;
  theme_ = Theme::Resolve(active_theme_selector_, base_.resources.themes,
                          terminal_colors_, caps_.true_color, &theme_diag);
  transcript_.Invalidate();
  if (!kb_err.empty()) {
    status_message_ = kb_err;
  } else if (!theme_diag.empty() && !is_reload) {
    status_message_ = theme_diag;
  }
}

void TuiApp::HandleTerminalColorReply(std::string_view raw_seq) {
  const auto parsed = ParseOscColorResponse(raw_seq);
  if (!parsed.has_value() || !parsed->rgb.has_value()) {
    return;
  }
  if (parsed->target == -1) {
    terminal_colors_.foreground = *parsed->rgb;
  } else if (parsed->target == -2) {
    terminal_colors_.background = *parsed->rgb;
  } else if (parsed->target >= 0 && parsed->target < 16) {
    pending_palette_[static_cast<std::size_t>(parsed->target)] = *parsed->rgb;
    bool all_present = true;
    for (const auto& slot : pending_palette_) {
      if (!slot.has_value()) {
        all_present = false;
        break;
      }
    }
    if (all_present) {
      terminal_colors_.palette.resize(16);
      for (std::size_t i = 0; i < 16; ++i) {
        terminal_colors_.palette[i] = pending_palette_[i].value_or(RgbColor{});
      }
    }
  }
  if (active_theme_selector_ == "system" ||
      active_theme_selector_.find('/') != std::string::npos) {
    theme_ = Theme::Resolve(active_theme_selector_, base_.resources.themes,
                            terminal_colors_, caps_.true_color);
    transcript_.Invalidate();
    renderer_.RequestFullRedraw();
    Render();
  }
}

void TuiApp::HandleRecordAppended(
    const pike::session::RecordAppended& payload) {
  if (std::holds_alternative<pike::session::UserPromptRecord>(payload.record)) {
    pending_prompt_.clear();
  } else if (std::holds_alternative<pike::session::UserBashRecord>(
                 payload.record)) {
    status_message_ = "shell command finished";
  } else if (std::holds_alternative<pike::session::CompactionBoundaryRecord>(
                 payload.record)) {
    status_message_ = "compaction boundary recorded";
  }
}

void TuiApp::HandleRunFinished(const pike::session::RunFinished& payload) {
  interrupt_retries_ = 0;
  switch (payload.outcome) {
    case pike::session::RunOutcome::kCompleted:
      status_message_ = "ready";
      break;
    case pike::session::RunOutcome::kAborted:
      status_message_ = "aborted";
      transcript_.AddNotice(TranscriptNotice{
          .kind = TranscriptNotice::Kind::kAborted,
          .body = payload.error_message,
      });
      break;
    case pike::session::RunOutcome::kError:
      status_message_ = payload.error_code + ": " + payload.error_message;
      transcript_.AddNotice(TranscriptNotice{
          .kind = TranscriptNotice::Kind::kError,
          .title = payload.error_code,
          .body = payload.error_message,
      });
      break;
  }
}

void TuiApp::HandleSessionReplaced(
    const pike::session::SessionReplaced& payload) {
  pending_prompt_.clear();
  interrupt_retries_ = 0;
  transcript_.ClearNotices();
  transcript_.Invalidate();
  renderer_.ClearSelection();
  renderer_.RequestFullRedraw();
  if (!payload.forked_editor_text.empty()) {
    editor_.SetText(payload.forked_editor_text, kEditorEnd);
  }
  if (payload.reason == "new") {
    status_message_ = "new session";
  } else if (payload.reason == "fork") {
    status_message_ = "forked session " + ShortSessionId(payload.session_id);
  } else if (payload.reason == "clone") {
    status_message_ = "cloned session " + ShortSessionId(payload.session_id);
  } else if (payload.reason == "import") {
    status_message_ = "imported session " + ShortSessionId(payload.session_id);
  } else {
    status_message_ = "session " + ShortSessionId(payload.session_id);
  }
}

void TuiApp::OnEvent(const pike::session::ReadModelEvent& event) {
  if (const auto* base = std::get_if<pike::session::ReadModelBase>(&event)) {
    base_ = *base;
    Render();
    return;
  }

  const auto* patch = std::get_if<pike::session::ReadModelPatch>(&event);
  if (patch == nullptr) {
    return;
  }

  if (const auto* finished =
          std::get_if<pike::session::RunFinished>(&patch->payload)) {
    if (!pending_prompt_.empty()) {
      transcript_.AddNotice(TranscriptNotice{
          .kind = TranscriptNotice::Kind::kInfo,
          .title = "",
          .body = "you> " + pending_prompt_,
      });
      pending_prompt_.clear();
    }
    if (finished->outcome != pike::session::RunOutcome::kCompleted &&
        !base_.streaming_text.empty()) {
      transcript_.AddNotice(TranscriptNotice{
          .kind = TranscriptNotice::Kind::kPartialAssistant,
          .body = base_.streaming_text,
      });
    }
  }

  pike::session::ApplyReadModelPatchInPlace(base_, *patch);

  std::visit(
      [this](const auto& payload) {
        using T = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<T, pike::session::RecordAppended>) {
          HandleRecordAppended(payload);
        } else if constexpr (std::is_same_v<T, pike::session::BranchSwitched>) {
          transcript_.ClearNotices();
          transcript_.Invalidate();
          renderer_.RequestFullRedraw();
          status_message_ =
              payload.active_cursor.empty()
                  ? "switched to root"
                  : "switched to " + ShortSessionId(payload.active_cursor);
        } else if constexpr (std::is_same_v<T, pike::session::PromptAdmitted>) {
          interrupt_retries_ = 0;
          pending_prompt_ = payload.prompt;
          status_message_ = "running";
        } else if constexpr (std::is_same_v<
                                 T, pike::session::InterruptRequested>) {
          status_message_ = "stopping";
        } else if constexpr (std::is_same_v<T, pike::session::RunFinished>) {
          HandleRunFinished(payload);
        } else if constexpr (std::is_same_v<T,
                                            pike::session::SessionReplaced>) {
          HandleSessionReplaced(payload);
        } else if constexpr (std::is_same_v<T,
                                            pike::session::SessionExported>) {
          status_message_ =
              "exported " + payload.format + ": " + payload.output_path;
        } else if constexpr (std::is_same_v<T,
                                            pike::session::ResourcesReloaded>) {
          ApplySettingsAndResources(/*is_reload=*/true);
          renderer_.RequestFullRedraw();
          status_message_ =
              "reloaded resources (trust=" +
              std::string{payload.resources.project_trusted ? "trusted"
                                                            : "untrusted"} +
              ", context=" +
              std::to_string(payload.resources.context_files.size()) +
              ", skills=" + std::to_string(payload.resources.skills.size()) +
              ", prompts=" +
              std::to_string(payload.resources.prompt_templates.size()) + ")";
        } else if constexpr (std::is_same_v<T,
                                            pike::session::McpStateUpdated>) {
          if (!payload.status_message.empty()) {
            status_message_ = payload.status_message;
          }
          if (overlay_ == Overlay::kMcp) {
            PopulateMcpItems();
          }
        } else if constexpr (std::is_same_v<
                                 T, pike::session::SessionSettingsChanged>) {
          if (payload.user_settings.has_value()) {
            ApplySettingsAndResources(/*is_reload=*/true);
            if (overlay_ == Overlay::kSettings) {
              PopulateSettingsItems();
            }
          }
        } else if constexpr (std::is_same_v<T, pike::session::SessionClosed>) {
          status_message_ = "session closed";
        } else if constexpr (std::is_same_v<T, pike::session::ToolStarted>) {
          status_message_ = "tool " + payload.tool.tool_name + " running";
        } else if constexpr (
            std::is_same_v<T, pike::session::ToolCompleted> ||
            std::is_same_v<T, pike::session::QueuedPromptsChanged> ||
            std::is_same_v<T, pike::session::AssistantTextDelta> ||
            std::is_same_v<T, pike::session::AssistantReasoningDelta> ||
            std::is_same_v<T, pike::session::ToolOutputDelta> ||
            std::is_same_v<T, pike::session::ToolPhaseChanged> ||
            std::is_same_v<T, pike::session::RecoveryRetryScheduled> ||
            std::is_same_v<T, pike::session::RecoveryRetryCountdown> ||
            std::is_same_v<T, pike::session::RecoveryRetryStarted> ||
            std::is_same_v<T, pike::session::CompactionStarted> ||
            std::is_same_v<T, pike::session::CompactionFinished>) {
          // Projected directly in `base_`.
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled read model patch");
        }
      },
      patch->payload);

  Render();
}

// ---- Input, Mouse & Editor Keys ------------------------------------------

void TuiApp::OnResize() {
  renderer_.SetSize(TerminalColumns(STDOUT_FILENO),
                    TerminalRows(STDOUT_FILENO));
  transcript_.InvalidateAll();
  Render();
}

void TuiApp::OnInput() {
  char buffer[4096];
  const ssize_t bytes = ::read(STDIN_FILENO, buffer, sizeof(buffer));
  if (bytes > 0) {
    const bool hold_esc = caps_.escape_timeout_ms > 0;
    const std::vector<InputEvent> events = input_parser_.Feed(
        std::string_view(buffer, static_cast<std::size_t>(bytes)), hold_esc);
    for (const InputEvent& event : events) {
      OnEventInput(event);
      if (exit_requested_) {
        return;
      }
    }
    if (input_parser_.HasPendingEscape() && !esc_timer_pending_) {
      esc_timer_pending_ = true;
      (void)runtime_.Loop().ScheduleTimerAfter(
          pike::EventLoop::Milliseconds{caps_.escape_timeout_ms}, [this]() {
            esc_timer_pending_ = false;
            if (exit_requested_) {
              return;
            }
            for (const InputEvent& ev : input_parser_.FlushPendingEscape()) {
              OnEventInput(ev);
              if (exit_requested_) {
                return;
              }
            }
          });
    }
    return;
  }
  if (bytes == 0) {
    RequestExit(0);
    return;
  }
  if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
    return;
  }
  RequestExit(1);
}

void TuiApp::OnEventInput(const InputEvent& event) {
  if (event.key == Key::kTerminalColorReply) {
    HandleTerminalColorReply(event.text);
    return;
  }
  if (event.key == Key::kTerminalDeviceAttributes) {
    return;
  }
  if (event.key == Key::kTerminalColorScheme) {
    if (active_theme_selector_ == "system" &&
        !terminal_colors_.background.has_value()) {
      const ThemeAppearance hint = event.text == "light"
                                       ? ThemeAppearance::kLight
                                       : ThemeAppearance::kDark;
      theme_ = Theme::System(terminal_colors_, caps_.true_color, hint);
      transcript_.InvalidateAll();
      renderer_.RequestFullRedraw();
      Render();
    }
    return;
  }
  if (event.key == Key::kMouse) {
    HandleMouse(event.mouse);
    return;
  }
  OnKey(event);
}

void TuiApp::HandleMouse(const MouseEvent& m) {
  if (renderer_.mode() != TuiMode::kFullscreen) {
    return;
  }
  if (m.kind == MouseEventKind::kWheel) {
    const int mult = m.alt ? 5 : 1;
    renderer_.ScrollBy(m.wheel_delta * renderer_.wheel_step() * mult);
    Render();
    return;
  }
  if (overlay_ != Overlay::kNone && overlay_ != Overlay::kComplete) {
    return;
  }
  if (m.kind == MouseEventKind::kPress && m.button == 0) {
    renderer_.BeginSelection(m.x, m.y);
    Render();
  } else if (m.kind == MouseEventKind::kDrag && m.button == 0) {
    renderer_.UpdateSelection(m.x, m.y);
    Render();
  } else if (m.kind == MouseEventKind::kRelease && m.button == 0) {
    const auto selected = renderer_.FinishSelection();
    if (selected.has_value() && !selected->empty() &&
        renderer_.copy_on_select()) {
      auto copied = CopyToClipboard(*selected, caps_, STDOUT_FILENO);
      status_message_ = copied.has_value()
                            ? "copied selection (" +
                                  std::to_string(selected->size()) + " bytes)"
                            : ResultMessage(copied.error());
    }
    Render();
  }
}

bool TuiApp::HandleFullscreenScrollKey(const InputEvent& event) {
  if (renderer_.mode() != TuiMode::kFullscreen) {
    return false;
  }
  if (keybindings_.Matches(event, "tui.altScreen.pageUp")) {
    renderer_.ScrollPage(-1);
  } else if (keybindings_.Matches(event, "tui.altScreen.pageDown")) {
    renderer_.ScrollPage(1);
  } else if (keybindings_.Matches(event, "tui.altScreen.top")) {
    renderer_.ScrollToTop();
  } else if (keybindings_.Matches(event, "tui.altScreen.bottom")) {
    renderer_.ScrollToBottom();
  } else {
    return false;
  }
  Render();
  return true;
}

bool TuiApp::HandleAppShortcutKey(const InputEvent& event) {
  if (keybindings_.Matches(event, "app.interrupt")) {
    if (base_.status == pike::session::SessionStatus::kRunning ||
        runtime_.Session().HasActiveWork()) {
      InterruptRun();
    } else if (renderer_.SelectedText().has_value()) {
      renderer_.ClearSelection();
      Render();
    }
    return true;
  }
  if (keybindings_.Matches(event, "app.thinking.cycle")) {
    CycleThinkingLevel();
    return true;
  }
  if (keybindings_.Matches(event, "app.model.cycleForward")) {
    CycleModel(+1);
    return true;
  }
  if (keybindings_.Matches(event, "app.model.cycleBackward")) {
    CycleModel(-1);
    return true;
  }
  if (keybindings_.Matches(event, "app.model.select")) {
    OpenModelSelector();
    return true;
  }
  if (keybindings_.Matches(event, "app.tools.expand")) {
    expand_tools_ = !expand_tools_;
    transcript_.Invalidate();
    renderer_.RequestFullRedraw();
    status_message_ =
        expand_tools_ ? "tool outputs expanded" : "tool outputs collapsed";
    Render();
    return true;
  }
  if (keybindings_.Matches(event, "app.thinking.toggle")) {
    hide_thinking_ = !hide_thinking_;
    transcript_.Invalidate();
    renderer_.RequestFullRedraw();
    status_message_ =
        hide_thinking_ ? "thinking blocks hidden" : "thinking blocks shown";
    Render();
    return true;
  }
  if (keybindings_.Matches(event, "app.editor.external")) {
    OpenExternalEditor();
    return true;
  }
  if (keybindings_.Matches(event, "app.message.copy")) {
    CopySelectionOrLastAssistant();
    return true;
  }
  if (keybindings_.Matches(event, "app.message.followUp")) {
    AdmitFollowUp();
    return true;
  }
  if (keybindings_.Matches(event, "app.message.dequeue")) {
    DequeuePromptsToEditor();
    return true;
  }
  if (keybindings_.Matches(event, "app.session.new")) {
    StartNewSession();
    return true;
  }
  if (keybindings_.Matches(event, "app.session.tree")) {
    OpenTreeSelector();
    return true;
  }
  if (keybindings_.Matches(event, "app.session.fork")) {
    OpenForkSelector();
    return true;
  }
  if (keybindings_.Matches(event, "app.session.resume")) {
    OpenSessionSelector(/*all_dirs=*/false);
    return true;
  }
  if (keybindings_.Matches(event, "app.exit")) {
    if (editor_.empty()) {
      RequestExit(0);
    } else {
      editor_.DeleteAtCursor();
      AfterEditorEdit();
    }
    return true;
  }
  return false;
}

void TuiApp::HandleEditorKey(const InputEvent& event) {
  if (keybindings_.Matches(event, "tui.input.submit")) {
    SubmitEditor();
    return;
  }
  if (keybindings_.Matches(event, "tui.input.newLine")) {
    editor_.InsertNewline();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.input.tab")) {
    RefreshCompletion(/*allow_exact=*/true);
    Render();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.deleteCharBackward")) {
    editor_.Backspace();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.deleteCharForward")) {
    editor_.DeleteAtCursor();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.cursorLeft")) {
    editor_.MoveLeft();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.cursorRight")) {
    editor_.MoveRight();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.cursorLineStart")) {
    editor_.MoveHome();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.cursorLineEnd")) {
    editor_.MoveEnd();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.deleteToLineStart")) {
    editor_.EraseToLineStart();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.deleteToLineEnd")) {
    editor_.EraseToLineEnd();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.deleteWordBackward")) {
    editor_.ErasePreviousWord();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.cursorUp")) {
    if (editor_.AtFirstVisualLine(editor_wrap_width_)) {
      if (const auto recalled =
              HistoryPrevious(history_, history_cursor_, editor_.text());
          recalled.has_value()) {
        editor_.SetText(*recalled, kEditorEnd);
        Render();
      }
      return;
    }
    editor_.MoveUp(editor_wrap_width_);
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.cursorDown")) {
    if (editor_.AtLastVisualLine(editor_wrap_width_)) {
      if (const auto recalled =
              HistoryNext(history_, history_cursor_, editor_.text());
          recalled.has_value()) {
        editor_.SetText(*recalled, kEditorEnd);
        Render();
      }
      return;
    }
    editor_.MoveDown(editor_wrap_width_);
    AfterEditorEdit();
    return;
  }
  if (event.key == Key::kText) {
    editor_.InsertText(event.text);
    AfterEditorEdit();
  }
}

void TuiApp::OnKey(const InputEvent& event) {
  if (keybindings_.Matches(event, "app.clear") || event.key == Key::kCtrlC) {
    if (base_.status == pike::session::SessionStatus::kRunning ||
        runtime_.Session().HasActiveWork()) {
      InterruptRun();
    } else if (overlay_ != Overlay::kNone) {
      CloseOverlay();
      Render();
    } else if (!editor_.empty()) {
      ClearEditor();
      status_message_ = "input cleared";
      Render();
    } else {
      status_message_ = "Ctrl+D exits";
      Render();
    }
    return;
  }

  if (overlay_ != Overlay::kNone && HandleOverlayKey(event)) {
    return;
  }
  if (HandleFullscreenScrollKey(event) || HandleAppShortcutKey(event)) {
    return;
  }
  HandleEditorKey(event);
}

void TuiApp::AfterEditorEdit() {
  RefreshCompletion(/*allow_exact=*/false);
  Render();
}

void TuiApp::ClearEditor() {
  editor_.Clear();
  editor_scroll_ = 0;
  ResetHistoryCursor(history_cursor_, history_);
  CloseCompletion();
}

void TuiApp::CloseOverlay() {
  overlay_ = Overlay::kNone;
  overlay_filter_.clear();
  pending_delete_session_.clear();
  completion_items_.clear();
  completion_index_ = 0;
  completion_request_ = CompletionRequest{};
}

void TuiApp::CloseCompletion() {
  if (overlay_ == Overlay::kComplete) {
    CloseOverlay();
  }
}

// ---- Clipboard, External Editor & Exit -----------------------------------

void TuiApp::CopySelectionOrLastAssistant() {
  if (const auto sel = renderer_.SelectedText();
      sel.has_value() && !sel->empty()) {
    auto res = CopyToClipboard(*sel, caps_, STDOUT_FILENO);
    status_message_ =
        res.has_value()
            ? "copied selection (" + std::to_string(sel->size()) + " bytes)"
            : ResultMessage(res.error());
    Render();
    return;
  }
  CopyLastAssistantMessage();
}

void TuiApp::CopyLastAssistantMessage() {
  std::string last_text;
  std::unordered_map<std::string_view, const pike::session::ReadRecord*> by_id;
  for (const auto& rec : base_.records) {
    by_id.emplace(rec.id, &rec);
  }
  for (auto it = base_.lineage.rbegin(); it != base_.lineage.rend(); ++it) {
    const auto found = by_id.find(*it);
    if (found == by_id.end()) continue;
    if (const auto* a = std::get_if<pike::session::AssistantTurnRecord>(
            &found->second->record)) {
      if (!a->text.empty()) {
        last_text = a->text;
        break;
      }
    }
  }
  if (last_text.empty()) {
    status_message_ = "no assistant message to copy";
    Render();
    return;
  }
  auto res = CopyToClipboard(last_text, caps_, STDOUT_FILENO);
  status_message_ = res.has_value()
                        ? "copied last assistant message (" +
                              std::to_string(last_text.size()) + " bytes)"
                        : ResultMessage(res.error());
  Render();
}

void TuiApp::OpenExternalEditor() {
  std::string editor_cmd;
  if (base_.resources.settings.external_editor.has_value() &&
      !base_.resources.settings.external_editor->empty()) {
    editor_cmd = *base_.resources.settings.external_editor;
  } else if (const char* visual = std::getenv("VISUAL");
             visual != nullptr && visual[0] != '\0') {
    editor_cmd = visual;
  } else if (const char* ed = std::getenv("EDITOR");
             ed != nullptr && ed[0] != '\0') {
    editor_cmd = ed;
  } else {
    status_message_ = "no external editor configured ($VISUAL / $EDITOR)";
    Render();
    return;
  }

  const std::vector<std::string> parts = SplitShellArgs(editor_cmd);
  if (parts.empty()) {
    status_message_ = "invalid external editor command";
    Render();
    return;
  }

  char dir_tmpl[] = "/tmp/pike-editor-XXXXXX";
  if (::mkdtemp(dir_tmpl) == nullptr) {
    status_message_ = "failed to create temp dir for external editor";
    Render();
    return;
  }
  const std::string tmp_dir{dir_tmpl};
  const std::string tmp_file = tmp_dir + "/prompt.md";
  {
    std::FILE* f = std::fopen(tmp_file.c_str(), "wb");
    if (f == nullptr) {
      std::error_code ec;
      std::filesystem::remove_all(tmp_dir, ec);
      status_message_ = "failed to create temp file for external editor";
      Render();
      return;
    }
    const std::string& content = editor_.text();
    [[maybe_unused]] const std::size_t written =
        std::fwrite(content.data(), 1, content.size(), f);
    std::fclose(f);
  }

  renderer_.Suspend();
  raw_terminal_.Suspend();

  const pid_t pid = ::fork();
  int exit_status = -1;
  if (pid == 0) {
    std::vector<std::string> args = parts;
    args.push_back(tmp_file);
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (std::string& a : args) {
      argv.push_back(a.data());
    }
    argv.push_back(nullptr);
    ::execvp(argv[0], argv.data());
    _exit(127);
  } else if (pid > 0) {
    int st = 0;
    while (::waitpid(pid, &st, 0) < 0) {
      if (errno != EINTR) break;
    }
    if (WIFEXITED(st)) {
      exit_status = WEXITSTATUS(st);
    }
  }

  (void)raw_terminal_.Resume();
  renderer_.Resume();

  if (exit_status == 0) {
    if (std::FILE* f = std::fopen(tmp_file.c_str(), "rb"); f != nullptr) {
      std::string updated;
      char buf[4096];
      while (const std::size_t n = std::fread(buf, 1, sizeof(buf), f)) {
        updated.append(buf, n);
        if (n < sizeof(buf)) break;
      }
      std::fclose(f);
      if (updated.ends_with('\n')) {
        updated.pop_back();
      }
      editor_.SetText(std::move(updated), kEditorEnd);
      status_message_ = "loaded prompt from external editor";
    }
  } else {
    status_message_ =
        "external editor exited with code " + std::to_string(exit_status);
  }

  std::error_code ec;
  std::filesystem::remove_all(tmp_dir, ec);
  Render();
}

void TuiApp::RequestExit(int code) {
  if (exit_requested_) return;
  exit_requested_ = true;
  exit_code_ = code;
  if (lifetime_op_ != 0) {
    runtime_.Loop().Complete(lifetime_op_);
  }
}

}  // namespace detail

int RunTui(const TuiOptions& options) {
  auto startup_prompt_allowed = std::make_shared<bool>(true);
  pike::config::ResourceLoaderOptions resources = options.resources;
  resources.has_ui = true;
  if (!resources.trust_prompt) {
    resources.trust_prompt =
        [startup_prompt_allowed](
            std::string_view cwd,
            const std::vector<pike::config::ProjectTrustOption>& choices)
        -> std::optional<pike::config::ProjectTrustOption> {
      if (!*startup_prompt_allowed) {
        return std::nullopt;
      }
      return detail::PromptProjectTrustOnTty(cwd, choices);
    };
  }
  auto runtime = pike::frontend::FrontendRuntime::Open(
      pike::frontend::FrontendRuntime::Options{
          .session = options.session,
          .resources = std::move(resources),
          .tools = options.tools,
          .model_pattern = options.model_pattern,
          .model_scope_patterns = options.model_scope_patterns,
          .thinking_level = options.thinking_level,
          .offline = options.offline,
          .verbose = options.verbose,
      },
      [](std::string_view server_name, std::string_view url) {
        std::fprintf(stderr,
                     "MCP server '%.*s' requires OAuth authorization; open:\n"
                     "%.*s\n",
                     static_cast<int>(server_name.size()), server_name.data(),
                     static_cast<int>(url.size()), url.data());
      });
  *startup_prompt_allowed = false;
  if (!runtime.has_value()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(runtime.error()).c_str());
    return 2;
  }

  auto raw = RawTerminal::Enable();
  if (!raw.has_value()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(raw.error()).c_str());
    return 2;
  }

  DifferentialRenderer renderer{STDOUT_FILENO, TuiMode::kFullscreen};
  renderer.SetSize(TerminalColumns(STDOUT_FILENO), TerminalRows(STDOUT_FILENO));
  detail::TuiApp app{**runtime, *raw, renderer, options};
  return app.Run();
}

}  // namespace pike::tui
