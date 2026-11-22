#include "pike/tui/TuiApp.hpp"

#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/Settings.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/AlwaysFalse.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include "Completion.hpp"
#include "DifferentialRenderer.hpp"
#include "InputHistory.hpp"
#include "Keybindings.hpp"
#include "PromptEditor.hpp"
#include "TerminalCapabilities.hpp"
#include "TerminalInput.hpp"
#include "TerminalSession.hpp"
#include "TextLayout.hpp"
#include "Theme.hpp"
#include "TranscriptView.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <set>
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
namespace {

constexpr std::chrono::hours kLifetime{24 * 365};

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

std::string ToLowerAscii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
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

std::string StatusName(pike::session::SessionStatus status) {
  switch (status) {
    case pike::session::SessionStatus::kIdle:
      return "idle";
    case pike::session::SessionStatus::kRunning:
      return "running";
    case pike::session::SessionStatus::kClosed:
      return "closed";
  }
  return "unknown";
}

std::string ResultMessage(const pike::Error& error) {
  return std::string{pike::ErrorCodeName(error.code)} + ": " + error.message;
}

TuiMode ParseTuiMode(std::string_view value) {
  return value == "regular" ? TuiMode::kRegular : TuiMode::kFullscreen;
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

int EditorVisibleLineCap(int terminal_rows) {
  return std::clamp(terminal_rows - 6, 1, 8);
}

int CompletionVisibleRows(int terminal_rows, int editor_lines) {
  return std::clamp(terminal_rows - 4 - editor_lines, 1, 6);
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
  ResizeWatcher(pike::EventLoop& loop, std::function<void()> on_resize)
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
        [fd = fd_, callback = std::move(on_resize)](std::uint32_t) {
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

class TuiApp {
 public:
  TuiApp(pike::frontend::FrontendRuntime& runtime, RawTerminal& raw_terminal,
         DifferentialRenderer& renderer, const TuiOptions& options)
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

  int Run() {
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
      std::fprintf(stderr, "%s\n",
                   pike::FormatError(registered.error()).c_str());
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

 private:
  struct SelectorItem {
    std::string label{};
    std::string value{};
    std::string detail{};
    bool checked{false};
  };

  enum class Overlay : std::uint8_t {
    kNone = 0,
    kModel,
    kThinking,
    kScopedModels,
    kSettings,
    kSession,
    kTree,
    kTreeLabelInput,
    kFork,
    kTrust,
    kMcp,
    kHotkeys,
    kComplete,
  };

  // ---- Configuration, Theme, Keybindings --------------------------------

  void ApplySettingsAndResources(bool is_reload) {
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

  void HandleTerminalColorReply(std::string_view raw_seq) {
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
          terminal_colors_.palette[i] =
              pending_palette_[i].value_or(RgbColor{});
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

  // ---- ReadModel event handling -----------------------------------------

  void HandleRecordAppended(const pike::session::RecordAppended& payload) {
    if (std::holds_alternative<pike::session::UserPromptRecord>(
            payload.record)) {
      pending_prompt_.clear();
    } else if (std::holds_alternative<pike::session::UserBashRecord>(
                   payload.record)) {
      status_message_ = "shell command finished";
    } else if (std::holds_alternative<pike::session::CompactionBoundaryRecord>(
                   payload.record)) {
      status_message_ = "compaction boundary recorded";
    }
  }

  void HandleRunFinished(const pike::session::RunFinished& payload) {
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

  void HandleSessionReplaced(const pike::session::SessionReplaced& payload) {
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
      status_message_ =
          "imported session " + ShortSessionId(payload.session_id);
    } else {
      status_message_ = "session " + ShortSessionId(payload.session_id);
    }
  }

  void OnEvent(const pike::session::ReadModelEvent& event) {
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
          } else if constexpr (std::is_same_v<T,
                                              pike::session::BranchSwitched>) {
            transcript_.ClearNotices();
            transcript_.Invalidate();
            renderer_.RequestFullRedraw();
            status_message_ =
                payload.active_cursor.empty()
                    ? "switched to root"
                    : "switched to " + ShortSessionId(payload.active_cursor);
          } else if constexpr (std::is_same_v<T,
                                              pike::session::PromptAdmitted>) {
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
          } else if constexpr (std::is_same_v<
                                   T, pike::session::ResourcesReloaded>) {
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
          } else if constexpr (std::is_same_v<T,
                                              pike::session::SessionClosed>) {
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
              std::is_same_v<T, pike::session::CompactionFinished> ||
              std::is_same_v<T, pike::session::SessionSettingsChanged>) {
            // Projected directly in `base_`.
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled read model patch");
          }
        },
        patch->payload);

    Render();
  }

  // ---- Frame Rendering --------------------------------------------------

  void Render() {
    const int width = renderer_.columns();
    const int rows = renderer_.rows();
    const int content_w =
        renderer_.mode() == TuiMode::kRegular ? std::max(1, width - 1) : width;

    const pike::config::Settings& s = base_.resources.settings;
    const TranscriptRenderOptions t_opts{
        .expand_tools = expand_tools_,
        .hide_thinking = hide_thinking_,
        .show_images = s.terminal.show_images,
        .image_width_cells = static_cast<int>(s.terminal.image_width_cells),
        .code_block_indent = s.markdown.code_block_indent,
        .caps = caps_,
    };

    FrameInput frame;
    frame.theme = &theme_;

    // Build bottom dock first so fullscreen scrollbar calculation knows the
    // exact transcript viewport height and wraps cleanly without right-edge
    // truncation.
    BuildDock(frame.dock_lines, frame.dock_cursor, content_w, rows);

    transcript_.BindFrame(&base_, &theme_, &t_opts);
    Component& transcript_comp = transcript_;
    int transcript_w = content_w;
    if (renderer_.mode() == TuiMode::kFullscreen) {
      const ScrollbarMode sb_mode = ParseScrollbarMode(s.fullscreen_scrollbar);
      if (sb_mode == ScrollbarMode::kAlways) {
        transcript_w = std::max(1, content_w - 1);
      }
      frame.transcript_lines = transcript_comp.Render(transcript_w);
      if (sb_mode == ScrollbarMode::kAuto) {
        const int dock_h =
            std::min(static_cast<int>(frame.dock_lines.size()), rows);
        const int transcript_h = std::max(0, rows - dock_h);
        if (static_cast<int>(frame.transcript_lines.size()) > transcript_h &&
            content_w > 1) {
          frame.transcript_lines = transcript_comp.Render(content_w - 1);
        }
      }
    } else {
      frame.transcript_lines = transcript_comp.Render(transcript_w);
    }

    // Build floating overlay if active (except inline completion which sits in
    // the dock right below the editor).
    if (overlay_ != Overlay::kNone && overlay_ != Overlay::kComplete) {
      frame.overlay = BuildModalOverlay(content_w, rows);
    }

    renderer_.RenderFrame(frame);
  }

  void AppendStreamingDock(std::vector<std::string>& dock, int width) {
    if (base_.status != pike::session::SessionStatus::kRunning &&
        base_.active_tools.empty()) {
      return;
    }
    if (!base_.prompt.empty()) {
      dock.push_back(
          theme_.Dim("run> " + TruncateToWidth(OneLine(base_.prompt),
                                               std::max(1, width - 6))));
    }
    if (!base_.streaming_reasoning.empty() && !hide_thinking_) {
      const auto wrapped =
          WrapAnsiText(theme_.Dim(theme_.Fg(ThemeToken::kThinkingText,
                                            base_.streaming_reasoning)),
                       std::max(1, width - 10));
      const std::size_t keep = std::min<std::size_t>(2, wrapped.size());
      for (std::size_t i = wrapped.size() - keep; i < wrapped.size(); ++i) {
        dock.push_back((i == wrapped.size() - keep
                            ? theme_.Dim("thinking> ")
                            : std::string{"          "}) +
                       wrapped[i]);
      }
    }
    if (!base_.streaming_text.empty()) {
      const auto wrapped =
          WrapAnsiText(base_.streaming_text, std::max(1, width - 11));
      const std::size_t keep = std::min<std::size_t>(6, wrapped.size());
      for (std::size_t i = wrapped.size() - keep; i < wrapped.size(); ++i) {
        dock.push_back((i == wrapped.size() - keep
                            ? theme_.Dim("streaming> ")
                            : std::string{"           "}) +
                       wrapped[i]);
      }
    }
    const std::size_t max_cards =
        std::min<std::size_t>(2, base_.active_tools.size());
    for (std::size_t i = 0; i < max_cards; ++i) {
      const pike::session::ActiveToolExecution& tool =
          base_.active_tools[base_.active_tools.size() - 1 - i];
      dock.push_back(theme_.Fg(ThemeToken::kBorderAccent, "│ ") +
                     theme_.Bold(theme_.Fg(ThemeToken::kWarning,
                                           "tool " + tool.tool_name)) +
                     theme_.Dim(tool.running ? " [running]" : " [done]"));
      if (!tool.arguments_json.empty()) {
        dock.push_back(
            theme_.Fg(ThemeToken::kBorderAccent, "│ ") +
            theme_.Dim("  " + TruncateToWidth(OneLine(tool.arguments_json),
                                              std::max(1, width - 5))));
      }
      const std::string& stream =
          !tool.stdout_tail.empty() ? tool.stdout_tail : tool.stderr_tail;
      if (!stream.empty()) {
        const auto wrapped =
            WrapAnsiText(theme_.Dim(stream), std::max(1, width - 4));
        const std::size_t keep = std::min<std::size_t>(2, wrapped.size());
        for (std::size_t k = wrapped.size() - keep; k < wrapped.size(); ++k) {
          dock.push_back(theme_.Fg(ThemeToken::kBorderAccent, "│ ") +
                         wrapped[k]);
        }
      }
    }
  }

  void AppendQueuedDock(std::vector<std::string>& dock, int width) {
    for (std::size_t i = 0;
         i < std::min<std::size_t>(3, base_.queued_prompts.size()); ++i) {
      const pike::session::QueuedPrompt& qp = base_.queued_prompts[i];
      const std::string tag =
          qp.delivery == pike::session::PromptDelivery::kFollowUp
              ? "[follow-up] "
              : "[steer] ";
      dock.push_back(theme_.Dim(
          theme_.Fg(ThemeToken::kAccent, tag) +
          TruncateToWidth(OneLine(qp.text), std::max(1, width - 28)) +
          "  (Alt+Up restore)"));
    }
  }

  int AppendEditorDock(std::vector<std::string>& dock,
                       CursorPosition& cursor_out, int wrap_width, int rows,
                       bool bash_mode) {
    const EditorLayout layout =
        LayoutEditor(editor_.text(), editor_.cursor(), wrap_width);
    const int total_lines = std::max(1, static_cast<int>(layout.lines.size()));
    const int visible_lines = std::min(total_lines, EditorVisibleLineCap(rows));
    editor_scroll_ =
        AdjustEditorScroll(editor_scroll_, static_cast<int>(layout.cursor_line),
                           visible_lines, total_lines);

    const std::string& text = editor_.text();
    const std::size_t caret = editor_.cursor();
    const ThemeToken gutter_tok =
        bash_mode ? ThemeToken::kBashMode : ThemeToken::kAccent;

    for (int i = 0; i < visible_lines; ++i) {
      const int idx = editor_scroll_ + i;
      if (idx >= static_cast<int>(layout.lines.size())) {
        break;
      }
      const EditorLine& line = layout.lines[static_cast<std::size_t>(idx)];
      const bool caret_here =
          static_cast<std::size_t>(idx) == layout.cursor_line;
      const std::string gutter =
          line.begin == 0
              ? theme_.Bold(theme_.Fg(gutter_tok, bash_mode ? "! " : "> "))
              : theme_.Dim("  ");

      std::string row_str = gutter;
      if (caret_here) {
        const std::string before = text.substr(line.begin, caret - line.begin);
        row_str += before;
        cursor_out.visible = true;
        cursor_out.row = static_cast<int>(dock.size());
        cursor_out.col = 2 + VisibleWidth(before);

        std::size_t next = caret;
        std::string at = " ";
        if (caret < text.size() && text[caret] != '\n') {
          next = NextCodepoint(text, caret);
          at = text.substr(caret, next - caret);
        }
        row_str += caps_.hardware_cursor ? at : theme_.Inverse(at);
        if (next < line.end) {
          row_str += text.substr(next, line.end - next);
        }
      } else {
        row_str += text.substr(line.begin, line.end - line.begin);
      }
      dock.push_back(std::move(row_str));
    }
    return visible_lines;
  }

  void AppendCompletionDock(std::vector<std::string>& dock, int width, int rows,
                            int visible_lines) {
    if (overlay_ != Overlay::kComplete || completion_items_.empty()) {
      return;
    }
    const int comp_rows = CompletionVisibleRows(rows, visible_lines);
    const std::string hdr =
        theme_.Bold(completion_request_.kind ==
                            CompletionRequest::Kind::kSlashCommand
                        ? "commands"
                        : "paths") +
        theme_.Dim("  (up/down, Enter, Esc)");
    dock.push_back(TruncateToWidth(hdr, width));
    const int list_rows = std::max(1, comp_rows - 1);
    const int count = static_cast<int>(completion_items_.size());
    const int start =
        count > list_rows
            ? std::clamp(static_cast<int>(completion_index_) - list_rows / 2, 0,
                         count - list_rows)
            : 0;
    for (int i = start; i < std::min(count, start + list_rows); ++i) {
      const bool sel = static_cast<std::size_t>(i) == completion_index_;
      const std::string text_line = TruncateToWidth(
          std::string{sel ? "> " : "  "} +
              completion_items_[static_cast<std::size_t>(i)].label,
          width);
      dock.push_back(
          sel ? theme_.Bg(ThemeToken::kSelectedBg, theme_.Inverse(text_line))
              : text_line);
    }
  }

  void BuildDock(std::vector<std::string>& dock, CursorPosition& cursor_out,
                 int width, int rows) {
    const int wrap_width = std::max(1, width - 2);
    editor_wrap_width_ = wrap_width;

    AppendStreamingDock(dock, width);
    AppendQueuedDock(dock, width);

    const bool bash_mode =
        !editor_.text().empty() && editor_.text().front() == '!';
    const ThemeToken rule_token =
        bash_mode ? ThemeToken::kBashMode
                  : theme_.ThinkingBorderToken(base_.thinking_level);
    std::string rule;
    rule.reserve(static_cast<std::size_t>(width) * 3);
    for (int i = 0; i < width; ++i) {
      rule += "─";
    }
    dock.push_back(theme_.Fg(rule_token, rule));

    const int visible_lines =
        AppendEditorDock(dock, cursor_out, wrap_width, rows, bash_mode);
    AppendCompletionDock(dock, width, rows, visible_lines);

    if (!status_message_.empty()) {
      dock.push_back(theme_.Fg(
          ThemeToken::kDim, TruncateToWidth(OneLine(status_message_), width)));
    }
    dock.push_back(BuildFooterLine(width));
  }

  std::string BuildFooterLine(int width) {
    const std::string_view active_model = runtime_.ActiveModel();
    const std::string model =
        active_model.empty()
            ? (runtime_.ProviderName() == "mock" ? "mock" : "(default)")
            : std::string{active_model};

    const auto model_info = runtime_.Session().CurrentModelInfo();
    const SessionUsageSummary usage = ComputeSessionUsage(base_, model_info);

    std::string status = "pike";
    status += "  model=" + model;
    if (!base_.thinking_level.empty() && base_.thinking_level != "off") {
      status += " [" + base_.thinking_level + "]";
    }
    status += "  session=" + ShortSessionId(base_.session_id);
    if (!base_.session_name.empty()) {
      status += "(" + base_.session_name + ")";
    }
    status += "  " + StatusName(base_.status);

    if (usage.total_tokens > 0 || usage.total_cost_usd > 0.0) {
      status += "  ↑" + FormatCompactCount(usage.input_tokens) + " ↓" +
                FormatCompactCount(usage.output_tokens);
      if (usage.cache_read_tokens > 0) {
        status += " R" + FormatCompactCount(usage.cache_read_tokens);
      }
      if (usage.total_cost_usd > 0.0) {
        char cost_buf[32];
        std::snprintf(cost_buf, sizeof(cost_buf), " $%.3f",
                      usage.total_cost_usd);
        status += cost_buf;
      }
      if (usage.context_window > 0 && usage.context_tokens > 0) {
        const int pct = static_cast<int>(std::min<std::int64_t>(
            100, (usage.context_tokens * 100) / usage.context_window));
        status += " ctx " + FormatCompactCount(usage.context_tokens) + "/" +
                  FormatCompactCount(usage.context_window) + "(" +
                  std::to_string(pct) + "%)";
      }
    }

    if (base_.status == pike::session::SessionStatus::kRunning) {
      status += "  Esc/Ctrl+C interrupt";
    }
    if (base_.recovery.phase == pike::session::RecoveryPhase::kRetryScheduled) {
      status += "  retry " + std::to_string(base_.recovery.retry_attempt) +
                "/" + std::to_string(base_.recovery.retry_budget) + " in " +
                std::to_string(base_.recovery.retry_remaining_ms) + "ms";
    } else if (base_.recovery.phase ==
               pike::session::RecoveryPhase::kCompacting) {
      status += "  compacting";
    }
    if (!base_.cwd.empty()) {
      status += "  " + ShortenHomePath(base_.cwd);
    }

    return theme_.Fg(ThemeToken::kMuted,
                     TruncateToWidth(OneLine(status), width));
  }

  std::pair<std::string, std::string> OverlayHeaderMeta() const {
    switch (overlay_) {
      case Overlay::kModel:
        return {"Select model", "type to filter, up/down, Enter, Esc"};
      case Overlay::kThinking:
        return {"Thinking level (current: " + base_.thinking_level + ")",
                "up/down, Enter, Esc"};
      case Overlay::kScopedModels:
        return {
            "Scoped models",
            "Enter/Space toggle, Ctrl+A all, Ctrl+X clear, Ctrl+S save, Esc"};
      case Overlay::kSettings:
        return {"Settings", "up/down, Enter change, Esc close"};
      case Overlay::kSession:
        return {session_all_dirs_ ? "Select session (all directories)"
                                  : "Select session",
                "Tab scope, Ctrl+D delete, type filter, Enter, Esc"};
      case Overlay::kTree:
        return {"Session tree", "up/down, Enter switch, Shift+L label, Esc"};
      case Overlay::kTreeLabelInput:
        return {"Edit bookmark label", "Enter save (empty clears), Esc cancel"};
      case Overlay::kFork:
        return {"Fork from message", "up/down, Enter, Esc"};
      case Overlay::kTrust:
        return {"Project trust (" +
                    std::string{base_.resources.project_trusted ? "trusted"
                                                                : "untrusted"} +
                    ")",
                "up/down, Enter, Esc"};
      case Overlay::kMcp:
        return {"MCP servers", "Enter toggle, r reconnect, e exposure, Esc"};
      case Overlay::kHotkeys:
        return {"Hotkeys", "up/down scroll, Esc close"};
      case Overlay::kNone:
      case Overlay::kComplete:
        return {"", ""};
    }
    return {"", ""};
  }

  void AppendSelectorBody(std::vector<std::string>& lines, int inner_w,
                          int max_h) {
    const std::vector<std::size_t> visible_indices = FilteredSelectorIndices();
    const int body_rows =
        std::max(1, max_h - (overlay_filter_.empty() ? 4 : 5));
    if (visible_indices.empty()) {
      const std::string fitted =
          PadToWidth(TruncateToWidth(theme_.Dim("(none)"), inner_w), inner_w);
      lines.push_back(theme_.Fg(ThemeToken::kBorderAccent, "│ ") + fitted +
                      theme_.Fg(ThemeToken::kBorderAccent, " │"));
      return;
    }
    const int count = static_cast<int>(visible_indices.size());
    selector_index_ =
        std::min(selector_index_, static_cast<std::size_t>(count - 1));
    const int start =
        count > body_rows
            ? std::clamp(static_cast<int>(selector_index_) - body_rows / 2, 0,
                         count - body_rows)
            : 0;
    for (int i = start; i < std::min(count, start + body_rows); ++i) {
      const bool sel = static_cast<std::size_t>(i) == selector_index_;
      const SelectorItem& item =
          selector_items_[visible_indices[static_cast<std::size_t>(i)]];
      std::string row_text = std::string{sel ? "> " : "  "};
      if (overlay_ == Overlay::kScopedModels) {
        row_text += item.checked ? "[x] " : "[ ] ";
      }
      row_text += item.label;
      if (!item.detail.empty()) {
        row_text += "  " + item.detail;
      }
      const std::string fitted =
          PadToWidth(TruncateToWidth(row_text, inner_w), inner_w);
      lines.push_back(
          theme_.Fg(ThemeToken::kBorderAccent, "│ ") +
          (sel ? theme_.Bg(ThemeToken::kSelectedBg, theme_.Inverse(fitted))
               : fitted) +
          theme_.Fg(ThemeToken::kBorderAccent, " │"));
    }
  }

  OverlaySpec BuildModalOverlay(int screen_width, int screen_height) {
    const int box_w = std::clamp(screen_width - 4, 24, 92);
    const int inner_w = std::max(10, box_w - 4);
    const int max_h = std::clamp(screen_height - 4, 6, 24);
    const auto [title, hint] = OverlayHeaderMeta();

    auto border_line = [&](const char* left, const char* right) {
      std::string s = left;
      for (int i = 0; i < box_w - 2; ++i) s += "─";
      s += right;
      return theme_.Fg(ThemeToken::kBorderAccent, s);
    };
    auto wrap_row = [&](std::string_view content) {
      const std::string fitted =
          PadToWidth(TruncateToWidth(content, inner_w), inner_w);
      return theme_.Fg(ThemeToken::kBorderAccent, "│ ") + fitted +
             theme_.Fg(ThemeToken::kBorderAccent, " │");
    };

    std::vector<std::string> lines;
    lines.push_back(border_line("┌", "┐"));
    lines.push_back(
        wrap_row(theme_.Bold(theme_.Fg(ThemeToken::kAccent, title))));
    if (!overlay_filter_.empty() || overlay_ == Overlay::kTreeLabelInput) {
      const std::string prefix =
          overlay_ == Overlay::kTreeLabelInput ? "label: " : "filter: ";
      lines.push_back(wrap_row(
          theme_.Fg(ThemeToken::kWarning, prefix + overlay_filter_ + "_")));
    }

    if (overlay_ == Overlay::kTreeLabelInput) {
      lines.push_back(wrap_row(theme_.Dim("Target: " + label_target_id_)));
    } else if (overlay_ == Overlay::kHotkeys) {
      const int body_rows = std::max(1, max_h - 4);
      const int total = static_cast<int>(hotkey_lines_.size());
      hotkey_scroll_ =
          std::clamp(hotkey_scroll_, 0, std::max(0, total - body_rows));
      for (int i = hotkey_scroll_;
           i < std::min(total, hotkey_scroll_ + body_rows); ++i) {
        lines.push_back(wrap_row(hotkey_lines_[static_cast<std::size_t>(i)]));
      }
    } else {
      AppendSelectorBody(lines, inner_w, max_h);
    }

    lines.push_back(wrap_row(theme_.Dim(hint)));
    lines.push_back(border_line("└", "┘"));

    return OverlaySpec{
        .lines = std::move(lines),
        .width = box_w,
        .max_height = max_h,
        .row = -1,
        .col = -1,
    };
  }

  std::vector<std::size_t> FilteredSelectorIndices() const {
    std::vector<std::size_t> out;
    const std::string needle = ToLowerAscii(overlay_filter_);
    for (std::size_t i = 0; i < selector_items_.size(); ++i) {
      if (needle.empty() ||
          ToLowerAscii(selector_items_[i].label).find(needle) !=
              std::string::npos ||
          ToLowerAscii(selector_items_[i].value).find(needle) !=
              std::string::npos) {
        out.push_back(i);
      }
    }
    return out;
  }

  void OnResize() {
    renderer_.SetSize(TerminalColumns(STDOUT_FILENO),
                      TerminalRows(STDOUT_FILENO));
    transcript_.InvalidateAll();
    Render();
  }

  // ---- Input & Mouse ----------------------------------------------------

  void OnInput() {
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

  void OnEventInput(const InputEvent& event) {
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

  void HandleMouse(const MouseEvent& m) {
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

  bool HandleFullscreenScrollKey(const InputEvent& event) {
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

  bool HandleAppShortcutKey(const InputEvent& event) {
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

  void HandleEditorKey(const InputEvent& event) {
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

  void OnKey(const InputEvent& event) {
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

  void AfterEditorEdit() {
    RefreshCompletion(/*allow_exact=*/false);
    Render();
  }

  void ClearEditor() {
    editor_.Clear();
    editor_scroll_ = 0;
    ResetHistoryCursor(history_cursor_, history_);
    CloseCompletion();
  }

  void CloseOverlay() {
    overlay_ = Overlay::kNone;
    overlay_filter_.clear();
    pending_delete_session_.clear();
    completion_items_.clear();
    completion_index_ = 0;
    completion_request_ = CompletionRequest{};
  }

  void CloseCompletion() {
    if (overlay_ == Overlay::kComplete) {
      CloseOverlay();
    }
  }

  // ---- Interactive Actions ----------------------------------------------

  void DequeuePromptsToEditor() {
    if (base_.queued_prompts.empty()) {
      status_message_ = "no queued prompts to restore";
      Render();
      return;
    }
    std::string combined;
    for (const pike::session::QueuedPrompt& qp : base_.queued_prompts) {
      if (!combined.empty()) combined += "\n\n";
      combined += qp.text;
    }
    if (!editor_.empty()) {
      combined += "\n\n" + editor_.text();
    }
    auto cleared = runtime_.Session().Submit(
        pike::session::SessionCommand{pike::session::ClearQueuedPrompts{}});
    if (!cleared.has_value()) {
      status_message_ = ResultMessage(cleared.error());
      Render();
      return;
    }
    editor_.SetText(std::move(combined), kEditorEnd);
    status_message_ = "restored queued prompts to editor";
    Render();
  }

  std::vector<pike::ai::ThinkingLevel> AvailableThinkingLevels() const {
    std::vector<pike::ai::ThinkingLevel> levels{
        pike::ai::ThinkingLevel::kOff,
    };
    const auto info = runtime_.Session().CurrentModelInfo();
    if (info.has_value() && !info->reasoning_levels.empty()) {
      for (const pike::ai::ThinkingLevel lvl : info->reasoning_levels) {
        if (lvl != pike::ai::ThinkingLevel::kOff) {
          levels.push_back(lvl);
        }
      }
      return levels;
    }
    const pike::ai::ThinkingLevel max_lvl = info.has_value()
                                                ? info->thinking.max_level
                                                : pike::ai::ThinkingLevel::kMax;
    static constexpr pike::ai::ThinkingLevel kAll[] = {
        pike::ai::ThinkingLevel::kMinimal, pike::ai::ThinkingLevel::kLow,
        pike::ai::ThinkingLevel::kMedium,  pike::ai::ThinkingLevel::kHigh,
        pike::ai::ThinkingLevel::kXHigh,   pike::ai::ThinkingLevel::kMax,
    };
    for (const pike::ai::ThinkingLevel lvl : kAll) {
      if (static_cast<int>(lvl) <= static_cast<int>(max_lvl)) {
        levels.push_back(lvl);
      }
    }
    return levels;
  }

  void SetThinkingLevel(pike::ai::ThinkingLevel level) {
    auto res = runtime_.Session().Submit(pike::session::SessionCommand{
        pike::session::SetThinkingLevel{.level = level}});
    if (!res.has_value()) {
      status_message_ = ResultMessage(res.error());
    } else {
      status_message_ =
          "thinking=" + std::string{pike::ai::ThinkingLevelName(level)};
    }
    Render();
  }

  void CycleThinkingLevel() {
    const auto levels = AvailableThinkingLevels();
    if (levels.size() <= 1) {
      status_message_ = "model does not support thinking levels";
      Render();
      return;
    }
    const pike::ai::ThinkingLevel current =
        pike::ai::ParseThinkingLevel(base_.thinking_level)
            .value_or(pike::ai::ThinkingLevel::kOff);
    std::size_t idx = 0;
    for (std::size_t i = 0; i < levels.size(); ++i) {
      if (levels[i] == current) {
        idx = i;
        break;
      }
    }
    SetThinkingLevel(levels[(idx + 1) % levels.size()]);
  }

  void CycleModel(int delta) {
    if (base_.status == pike::session::SessionStatus::kRunning) {
      status_message_ = "cannot switch model while a run is active";
      Render();
      return;
    }
    std::vector<std::string> ids;
    if (!runtime_.ScopedModels().empty()) {
      for (const auto& sm : runtime_.ScopedModels()) {
        ids.push_back(sm.model.id);
      }
    } else {
      ids = runtime_.ModelIds();
    }
    if (ids.size() <= 1) {
      status_message_ = "only one model available";
      Render();
      return;
    }
    const std::string_view active = runtime_.ActiveModel();
    std::size_t idx = 0;
    for (std::size_t i = 0; i < ids.size(); ++i) {
      if (ids[i] == active) {
        idx = i;
        break;
      }
    }
    const std::size_t next =
        (idx + ids.size() + static_cast<std::size_t>(delta >= 0 ? 1 : -1)) %
        ids.size();
    SelectModel(ids[next]);
  }

  void CopySelectionOrLastAssistant() {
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

  void CopyLastAssistantMessage() {
    std::string last_text;
    std::unordered_map<std::string_view, const pike::session::ReadRecord*>
        by_id;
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

  void OpenExternalEditor() {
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
      (void)std::fwrite(content.data(), 1, content.size(), f);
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

  // ---- Completion -------------------------------------------------------

  void RefreshCompletion(bool allow_exact) {
    if (overlay_ != Overlay::kNone && overlay_ != Overlay::kComplete) {
      return;
    }
    const std::optional<CompletionRequest> request =
        DetectCompletion(editor_.text(), editor_.cursor());
    if (!request.has_value()) {
      CloseCompletion();
      return;
    }
    std::vector<CompletionItem> items =
        request->kind == CompletionRequest::Kind::kSlashCommand
            ? CompleteSlashCommands(request->token)
            : CompleteFilePaths(request->token,
                                std::string{runtime_.WorkspaceRoot()},
                                completion_limits_);
    if (request->kind == CompletionRequest::Kind::kSlashCommand) {
      for (const pike::session::ReadPromptTemplate& tmpl :
           base_.resources.prompt_templates) {
        const std::string cmd = "/" + tmpl.name;
        if (cmd.starts_with(request->token)) {
          items.push_back(CompletionItem{
              .label = cmd + "  " + tmpl.description,
              .insert = cmd,
              .directory = false,
          });
        }
      }
      if (base_.resources.enable_skill_commands) {
        for (const pike::session::ReadSkill& skill : base_.resources.skills) {
          const std::string cmd = "/skill:" + skill.name;
          if (cmd.starts_with(request->token)) {
            items.push_back(CompletionItem{
                .label = cmd + "  " + skill.description,
                .insert = cmd,
                .directory = false,
            });
          }
        }
      }
    }
    if (items.empty()) {
      CloseCompletion();
      return;
    }
    if (!allow_exact && std::none_of(items.begin(), items.end(),
                                     [&request](const CompletionItem& item) {
                                       return item.insert != request->token;
                                     })) {
      CloseCompletion();
      return;
    }
    const bool same_request =
        overlay_ == Overlay::kComplete &&
        request->kind == completion_request_.kind &&
        request->token == completion_request_.token &&
        request->replace_begin == completion_request_.replace_begin;
    completion_request_ = *request;
    completion_items_ = std::move(items);
    if (!same_request || completion_index_ >= completion_items_.size()) {
      completion_index_ = 0;
    }
    overlay_ = Overlay::kComplete;
  }

  void MoveCompletion(int delta) {
    if (completion_items_.empty()) return;
    const std::size_t count = completion_items_.size();
    completion_index_ = delta < 0 ? (completion_index_ + count - 1) % count
                                  : (completion_index_ + 1) % count;
    Render();
  }

  void AcceptCompletion() {
    if (overlay_ != Overlay::kComplete || completion_items_.empty()) return;
    const CompletionItem item = completion_items_[completion_index_];
    std::string text = editor_.text();
    const std::size_t begin =
        std::min(completion_request_.replace_begin, text.size());
    const std::size_t end =
        std::min(std::max(completion_request_.replace_end, begin), text.size());
    const std::string insert =
        completion_request_.kind == CompletionRequest::Kind::kFilePath
            ? "@" + item.insert
            : item.insert;
    text.replace(begin, end - begin, insert);
    editor_.SetText(std::move(text), begin + insert.size());
    CloseOverlay();
    RefreshCompletion(/*allow_exact=*/false);
    Render();
  }

  // ---- Prompt Submission & Slash Commands -------------------------------

  void AdmitFollowUp() {
    SubmitEditorPrompt(pike::session::PromptDelivery::kFollowUp);
  }

  void SubmitEditor() {
    SubmitEditorPrompt(pike::session::PromptDelivery::kSteer);
  }

  bool IsPromptTemplateOrSkillInvocation(std::string_view line) const {
    if (!line.starts_with('/')) return false;
    const std::size_t space = line.find_first_of(" \t\r\n");
    const std::string_view cmd =
        space == std::string_view::npos ? line : line.substr(0, space);
    if (cmd.starts_with("/skill:")) {
      if (!base_.resources.enable_skill_commands) return false;
      const std::string_view skill_name = cmd.substr(7);
      for (const pike::session::ReadSkill& s : base_.resources.skills) {
        if (s.name == skill_name) return true;
      }
      return false;
    }
    const std::string_view tmpl_name = cmd.substr(1);
    for (const pike::session::ReadPromptTemplate& pt :
         base_.resources.prompt_templates) {
      if (pt.name == tmpl_name) return true;
    }
    return false;
  }

  void SubmitPromptLine(const std::string& line,
                        pike::session::PromptDelivery delivery) {
    const bool queued = base_.status == pike::session::SessionStatus::kRunning;
    ClearEditor();
    status_message_ =
        queued ? (delivery == pike::session::PromptDelivery::kFollowUp
                      ? "follow-up queued"
                      : "steering queued")
               : std::string{};
    const std::uint64_t prompt_runs_before = base_.prompt_runs;
    auto submitted = runtime_.Session().Submit(pike::session::SessionCommand{
        pike::session::SubmitPrompt{.prompt = line, .delivery = delivery}});
    if (!submitted.has_value()) {
      editor_.SetText(line, kEditorEnd);
      const bool run_ended_aborted =
          base_.prompt_runs == prompt_runs_before + 1 &&
          base_.last_outcome == pike::session::RunOutcome::kAborted;
      if (!run_ended_aborted) {
        status_message_ = ResultMessage(submitted.error());
      }
      RefreshCompletion(/*allow_exact=*/false);
      Render();
      return;
    }
    history_.Add(line);
    ResetHistoryCursor(history_cursor_, history_);
    Render();
  }

  void SubmitEditorPrompt(pike::session::PromptDelivery delivery) {
    const std::string line = TrimAscii(editor_.text());
    if (line.empty()) return;
    if (line.front() == '/') {
      HandleSlash(line, delivery);
      return;
    }
    if (line.front() == '!') {
      if (line.size() >= 2 && line[1] == '!') {
        HandleShell(line.substr(2), /*exclude_from_context=*/true);
      } else {
        HandleShell(line.substr(1), /*exclude_from_context=*/false);
      }
      return;
    }
    SubmitPromptLine(line, delivery);
  }

  bool HandleImmediateSlash(const std::string& command,
                            const std::string& argument) {
    if (command == "/exit" || command == "/quit") {
      RequestExit(0);
      return true;
    }
    if (command == "/help") {
      status_message_ =
          "/new /resume /model /thinking /scoped-models /settings /tree /fork "
          "/clone /name /session /compact /copy /export /import /trust /mcp "
          "/reload /hotkeys /quit";
      ClearEditor();
      Render();
      return true;
    }
    if (command == "/hotkeys") {
      ClearEditor();
      OpenHotkeysOverlay();
      return true;
    }
    if (command == "/copy") {
      ClearEditor();
      CopyLastAssistantMessage();
      return true;
    }
    if (command == "/settings") {
      ClearEditor();
      OpenSettingsOverlay();
      return true;
    }
    if (command == "/scoped-models") {
      ClearEditor();
      OpenScopedModelsOverlay();
      return true;
    }
    if (command == "/thinking") {
      ClearEditor();
      if (argument.empty()) {
        OpenThinkingSelector();
      } else if (const auto parsed = pike::ai::ParseThinkingLevel(argument)) {
        SetThinkingLevel(*parsed);
      } else {
        status_message_ =
            "usage: /thinking [off|minimal|low|medium|high|xhigh|max]";
        Render();
      }
      return true;
    }
    return false;
  }

  bool HandleSessionSlash(const std::string& command,
                          const std::string& argument) {
    if (command == "/model") {
      ClearEditor();
      argument.empty() ? OpenModelSelector() : SelectModelByPattern(argument);
      return true;
    }
    if (command == "/new") {
      ClearEditor();
      StartNewSession();
      return true;
    }
    if (command == "/resume") {
      ClearEditor();
      argument.empty() ? OpenSessionSelector(/*all_dirs=*/false)
                       : SwitchSession(argument);
      return true;
    }
    if (command == "/name") {
      ClearEditor();
      if (argument.empty()) {
        status_message_ = base_.session_name.empty()
                              ? "session has no name (use /name <name>)"
                              : "session name: " + base_.session_name;
      } else {
        auto res = runtime_.Session().Submit(pike::session::SessionCommand{
            pike::session::SetSessionName{.name = argument}});
        status_message_ = res.has_value() ? "session named: " + argument
                                          : ResultMessage(res.error());
      }
      Render();
      return true;
    }
    if (command == "/session") {
      ClearEditor();
      ShowSessionStats();
      return true;
    }
    if (command == "/tree") {
      ClearEditor();
      if (argument.empty()) {
        OpenTreeSelector();
      } else {
        const std::string target =
            argument == "root" ? std::string{} : argument;
        auto res = runtime_.Session().Submit(pike::session::SessionCommand{
            pike::session::SwitchBranch{.record_id = target}});
        if (!res.has_value()) {
          status_message_ = ResultMessage(res.error());
        }
        Render();
      }
      return true;
    }
    if (command == "/fork") {
      ClearEditor();
      if (argument.empty()) {
        OpenForkSelector();
      } else {
        auto res = runtime_.Session().Submit(
            pike::session::SessionCommand{pike::session::ForkSession{
                .entry_id = argument, .at_entry = false}});
        if (!res.has_value()) {
          status_message_ = ResultMessage(res.error());
          Render();
        }
      }
      return true;
    }
    if (command == "/clone") {
      ClearEditor();
      auto res = runtime_.Session().Submit(
          pike::session::SessionCommand{pike::session::CloneSession{}});
      if (!res.has_value()) {
        status_message_ = ResultMessage(res.error());
        Render();
      }
      return true;
    }
    return false;
  }

  bool HandleWorkspaceSlash(const std::string& command,
                            const std::string& argument) {
    if (command == "/import") {
      ClearEditor();
      if (argument.empty()) {
        status_message_ = "usage: /import <path.jsonl>";
        Render();
        return true;
      }
      auto res = runtime_.Session().Submit(pike::session::SessionCommand{
          pike::session::ImportSession{.input_path = argument}});
      if (!res.has_value()) {
        status_message_ = ResultMessage(res.error());
        Render();
      }
      return true;
    }
    if (command == "/export") {
      ClearEditor();
      auto res = runtime_.Session().Submit(pike::session::SessionCommand{
          pike::session::ExportSession{.output_path = argument}});
      if (!res.has_value()) {
        status_message_ = ResultMessage(res.error());
      }
      Render();
      return true;
    }
    if (command == "/compact") {
      ClearEditor();
      auto submitted = runtime_.Session().Submit(pike::session::SessionCommand{
          pike::session::CompactSession{.instructions = argument}});
      status_message_ = submitted.has_value()
                            ? "compaction boundary recorded"
                            : ResultMessage(submitted.error());
      Render();
      return true;
    }
    if (command == "/reload") {
      ClearEditor();
      auto res = runtime_.Session().Submit(
          pike::session::SessionCommand{pike::session::ReloadResources{}});
      if (!res.has_value()) {
        status_message_ = ResultMessage(res.error());
      }
      Render();
      return true;
    }
    if (command == "/trust") {
      ClearEditor();
      if (argument.empty()) {
        OpenTrustSelector();
        return true;
      }
      const auto action = ParseProjectTrustAction(argument);
      if (!action.has_value()) {
        status_message_ =
            "usage: /trust [approve|parent|session|deny|deny-session|clear]";
        Render();
        return true;
      }
      auto res = runtime_.Session().Submit(pike::session::SessionCommand{
          pike::session::SetProjectTrust{.action = *action}});
      if (!res.has_value()) {
        status_message_ = ResultMessage(res.error());
      }
      Render();
      return true;
    }
    if (command == "/mcp") {
      ClearEditor();
      if (argument.empty()) {
        OpenMcpOverlay();
      } else {
        HandleMcpSubcommand(argument);
      }
      return true;
    }
    return false;
  }

  void HandleSlash(const std::string& line,
                   pike::session::PromptDelivery delivery) {
    const std::size_t space = line.find_first_of(" \t\r\n");
    const std::string command =
        space == std::string::npos ? line : line.substr(0, space);
    const std::string argument = space == std::string::npos
                                     ? std::string{}
                                     : TrimAscii(line.substr(space + 1));

    if (HandleImmediateSlash(command, argument)) {
      return;
    }

    static constexpr std::string_view kIdleBuiltins[] = {
        "/model",   "/new",    "/resume", "/name",   "/session",
        "/tree",    "/fork",   "/clone",  "/import", "/export",
        "/compact", "/reload", "/trust",  "/mcp",
    };
    const bool is_idle_builtin =
        std::find(std::begin(kIdleBuiltins), std::end(kIdleBuiltins),
                  command) != std::end(kIdleBuiltins);
    if (is_idle_builtin &&
        base_.status == pike::session::SessionStatus::kRunning) {
      status_message_ = "a run is active; Esc/Ctrl+C interrupts";
      Render();
      return;
    }

    if (HandleSessionSlash(command, argument) ||
        HandleWorkspaceSlash(command, argument)) {
      return;
    }

    if (IsPromptTemplateOrSkillInvocation(line)) {
      SubmitPromptLine(line, delivery);
      return;
    }
    status_message_ = "unknown command " + command;
    ClearEditor();
    Render();
  }

  void ShowSessionStats() {
    const auto model_info = runtime_.Session().CurrentModelInfo();
    const SessionUsageSummary u = ComputeSessionUsage(base_, model_info);
    char cost_buf[32];
    std::snprintf(cost_buf, sizeof(cost_buf), "$%.4f", u.total_cost_usd);

    std::string body = "ID: " + base_.session_id;
    if (!base_.session_name.empty()) {
      body += "  (" + base_.session_name + ")";
    }
    body +=
        "\nFile: " + (base_.session_file.empty() ? std::string{"(in-memory)"}
                                                 : base_.session_file);
    body += "\nModel: " +
            (base_.model.empty() ? std::string{runtime_.ActiveModel()}
                                 : base_.model) +
            "  Thinking: " + base_.thinking_level;
    body += "\nMessages: user=" + std::to_string(u.user_messages) +
            " assistant=" + std::to_string(u.assistant_messages) +
            " tools=" + std::to_string(u.tool_results) +
            " bash=" + std::to_string(u.bash_commands) +
            " total_records=" + std::to_string(base_.records.size());
    body += "\nTokens: in=" + std::to_string(u.input_tokens) +
            " out=" + std::to_string(u.output_tokens) +
            " cacheRead=" + std::to_string(u.cache_read_tokens) +
            " cacheWrite=" + std::to_string(u.cache_write_tokens) +
            " total=" + std::to_string(u.total_tokens) + "  Cost: " + cost_buf;
    if (u.context_window > 0) {
      const int pct = static_cast<int>(std::min<std::int64_t>(
          100, (u.context_tokens * 100) / u.context_window));
      body += "\nContext: " + FormatCompactCount(u.context_tokens) + " / " +
              FormatCompactCount(u.context_window) + " (" +
              std::to_string(pct) + "%)";
    }
    transcript_.AddNotice(TranscriptNotice{
        .kind = TranscriptNotice::Kind::kInfo,
        .title = "Session statistics",
        .body = std::move(body),
    });
    status_message_ = "session " + base_.session_id +
                      "  records=" + std::to_string(base_.records.size());
    Render();
  }

  void HandleMcpSubcommand(const std::string& argument) {
    pike::session::ManageMcp mcp_cmd;
    if (argument == "status") {
      mcp_cmd.action = pike::session::McpAction::kStatus;
    } else {
      const std::size_t sp1 = argument.find_first_of(" \t");
      const std::string sub =
          sp1 == std::string::npos ? argument : argument.substr(0, sp1);
      const std::string rest = sp1 == std::string::npos
                                   ? std::string{}
                                   : TrimAscii(argument.substr(sp1 + 1));
      if (sub == "reconnect") {
        mcp_cmd.action = pike::session::McpAction::kReconnect;
        mcp_cmd.server = rest;
      } else if (sub == "enable" && !rest.empty()) {
        mcp_cmd.action = pike::session::McpAction::kEnable;
        mcp_cmd.server = rest;
      } else if (sub == "disable" && !rest.empty()) {
        mcp_cmd.action = pike::session::McpAction::kDisable;
        mcp_cmd.server = rest;
      } else if (sub == "logout" && !rest.empty()) {
        mcp_cmd.action = pike::session::McpAction::kLogout;
        mcp_cmd.server = rest;
      } else if (sub == "exposure") {
        const std::size_t sp2 = rest.find_first_of(" \t");
        if (sp2 == std::string::npos) {
          status_message_ =
              "usage: /mcp exposure <server> "
              "<codemode|deferred|direct|hidden>";
          Render();
          return;
        }
        mcp_cmd.action = pike::session::McpAction::kSetExposure;
        mcp_cmd.server = rest.substr(0, sp2);
        mcp_cmd.exposure = TrimAscii(rest.substr(sp2 + 1));
      } else {
        status_message_ =
            "usage: /mcp [status|reconnect [srv]|enable <srv>|disable "
            "<srv>|exposure <srv> <mode>|logout <srv>]";
        Render();
        return;
      }
    }
    auto res = runtime_.Session().Submit(
        pike::session::SessionCommand{std::move(mcp_cmd)});
    if (!res.has_value()) {
      status_message_ = ResultMessage(res.error());
    }
    Render();
  }

  void HandleShell(std::string command, bool exclude_from_context) {
    command = TrimAscii(command);
    if (command.empty()) {
      status_message_ = "usage: !<shell command> or !!<shell command>";
      Render();
      return;
    }
    if (base_.status != pike::session::SessionStatus::kIdle) {
      status_message_ = "a run is active; Esc/Ctrl+C interrupts";
      Render();
      return;
    }
    ClearEditor();
    status_message_ = "running shell command";
    auto submitted = runtime_.Session().Submit(
        pike::session::SessionCommand{pike::session::RunUserBash{
            .command = std::move(command),
            .exclude_from_context = exclude_from_context}});
    if (!submitted.has_value()) {
      status_message_ = ResultMessage(submitted.error());
    }
    Render();
  }

  void InterruptRun() {
    status_message_ = "stopping";
    auto submitted = runtime_.Session().Submit(
        pike::session::SessionCommand{pike::session::InterruptRun{}});
    if (!submitted.has_value()) {
      status_message_ = ResultMessage(submitted.error());
    }
    Render();
    if (base_.status == pike::session::SessionStatus::kRunning &&
        interrupt_retries_ < 50) {
      ++interrupt_retries_;
      (void)runtime_.Loop().ScheduleTimerAfter(
          pike::EventLoop::Milliseconds{10}, [this]() {
            if (!exit_requested_ &&
                base_.status == pike::session::SessionStatus::kRunning) {
              InterruptRun();
            }
          });
    }
  }

  // ---- Overlays ---------------------------------------------------------

  void OpenModelSelector() {
    overlay_ = Overlay::kModel;
    overlay_filter_.clear();
    selector_items_.clear();
    selector_index_ = 0;

    std::set<std::string> scoped_ids;
    for (const auto& sm : runtime_.ScopedModels()) {
      scoped_ids.insert(sm.model.id);
    }

    if (!runtime_.AvailableModels().empty()) {
      for (const pike::ai::ModelInfo& m : runtime_.AvailableModels()) {
        std::string detail;
        if (!m.provider.empty()) detail += m.provider;
        if (m.context_window > 0) {
          if (!detail.empty()) detail += " ";
          detail += FormatCompactCount(m.context_window);
        }
        if (m.SupportsReasoning()) {
          if (!detail.empty()) detail += " ";
          detail += "[thinking]";
        }
        if (scoped_ids.contains(m.id)) {
          if (!detail.empty()) detail += " ";
          detail += "*";
        }
        selector_items_.push_back(SelectorItem{
            .label = m.id, .value = m.id, .detail = std::move(detail)});
      }
    } else {
      for (const std::string& id : runtime_.ModelIds()) {
        if (!id.empty()) {
          selector_items_.push_back(SelectorItem{.label = id, .value = id});
        }
      }
    }
    if (selector_items_.empty()) {
      selector_items_.push_back(
          SelectorItem{.label = "mock (built-in)", .value = "mock"});
    }
    const std::string_view active = runtime_.ActiveModel();
    for (std::size_t i = 0; i < selector_items_.size(); ++i) {
      if (selector_items_[i].value == active) {
        selector_index_ = i;
        break;
      }
    }
    Render();
  }

  void SelectModel(const std::string& model) {
    auto submitted = runtime_.SwitchModel(model);
    if (!submitted.has_value()) {
      status_message_ = ResultMessage(submitted.error());
    } else {
      status_message_ = "model=" + model;
    }
    CloseOverlay();
    Render();
  }

  void SelectModelByPattern(const std::string& pattern) {
    if (!runtime_.AvailableModels().empty()) {
      const auto res = pike::ai::ResolveCliModel(
          pattern, runtime_.AvailableModels(), std::nullopt);
      if (!res.error.empty()) {
        status_message_ = res.error;
        Render();
        return;
      }
      if (res.model.has_value()) {
        SelectModel(res.model->id);
        if (res.thinking_level.has_value()) {
          SetThinkingLevel(*res.thinking_level);
        }
        return;
      }
    }
    SelectModel(pattern);
  }

  void OpenThinkingSelector() {
    overlay_ = Overlay::kThinking;
    overlay_filter_.clear();
    selector_items_.clear();
    selector_index_ = 0;
    const auto levels = AvailableThinkingLevels();
    for (const pike::ai::ThinkingLevel lvl : levels) {
      const std::string name{pike::ai::ThinkingLevelName(lvl)};
      selector_items_.push_back(SelectorItem{.label = name, .value = name});
      if (name == base_.thinking_level) {
        selector_index_ = selector_items_.size() - 1;
      }
    }
    Render();
  }

  void OpenScopedModelsOverlay() {
    overlay_ = Overlay::kScopedModels;
    overlay_filter_.clear();
    selector_items_.clear();
    selector_index_ = 0;

    std::set<std::string> enabled;
    for (const auto& sm : runtime_.ScopedModels()) {
      enabled.insert(sm.model.id);
    }
    if (!runtime_.AvailableModels().empty()) {
      for (const pike::ai::ModelInfo& m : runtime_.AvailableModels()) {
        selector_items_.push_back(SelectorItem{
            .label = m.id,
            .value = m.id,
            .detail = m.provider,
            .checked = enabled.contains(m.id),
        });
      }
    } else {
      for (const std::string& id : runtime_.ModelIds()) {
        selector_items_.push_back(SelectorItem{
            .label = id,
            .value = id,
            .checked = enabled.contains(id),
        });
      }
    }
    Render();
  }

  void ApplyScopedModels(bool persist) {
    std::vector<pike::ai::ScopedModel> scoped;
    std::vector<std::string> patterns;
    for (const SelectorItem& item : selector_items_) {
      if (!item.checked) continue;
      patterns.push_back(item.value);
      pike::ai::ModelInfo info{.id = item.value};
      for (const auto& m : runtime_.AvailableModels()) {
        if (m.id == item.value) {
          info = m;
          break;
        }
      }
      scoped.push_back(pike::ai::ScopedModel{.model = std::move(info)});
    }
    runtime_.SetScopedModels(std::move(scoped));
    if (persist && !base_.resources.agent_dir.empty()) {
      pike::config::UserSettingsPatch patch;
      patch.enabled_models = patterns;
      auto saved =
          pike::config::UpdateUserSettings(base_.resources.agent_dir, patch);
      if (!saved.has_value()) {
        status_message_ = ResultMessage(saved.error());
      } else {
        auto reloaded = runtime_.Session().Submit(
            pike::session::SessionCommand{pike::session::ReloadResources{}});
        status_message_ = reloaded.has_value()
                              ? "saved " + std::to_string(patterns.size()) +
                                    " scoped model(s)"
                              : ResultMessage(reloaded.error());
      }
    } else {
      status_message_ =
          std::to_string(patterns.size()) + " scoped model(s) active";
    }
  }

  void OpenSettingsOverlay() {
    overlay_ = Overlay::kSettings;
    overlay_filter_.clear();
    PopulateSettingsItems();
    selector_index_ =
        std::min(selector_index_,
                 selector_items_.empty() ? 0 : selector_items_.size() - 1);
    Render();
  }

  void PopulateSettingsItems() {
    selector_items_.clear();
    const pike::config::Settings& s = base_.resources.settings;
    auto add = [&](std::string key, std::string label, std::string value) {
      selector_items_.push_back(SelectorItem{
          .label = std::move(label),
          .value = std::move(key),
          .detail = "[" + value + "]",
      });
    };
    add("theme", "Theme", active_theme_selector_);
    add("thinking", "Thinking level", base_.thinking_level);
    add("tuiMode", "TUI mode",
        renderer_.mode() == TuiMode::kFullscreen ? "fullscreen" : "regular");
    add("fullscreenExitOutput", "Fullscreen exit output",
        s.fullscreen_exit_output);
    add("fullscreenScrollbar", "Fullscreen scrollbar", s.fullscreen_scrollbar);
    add("fullscreenCopyOnSelect", "Copy on select",
        renderer_.copy_on_select() ? "true" : "false");
    add("hideThinkingBlock", "Hide thinking blocks",
        hide_thinking_ ? "true" : "false");
    add("steeringMode", "Steering queue mode", base_.steering_mode);
    add("followUpMode", "Follow-up queue mode", base_.follow_up_mode);
    add("autoCompaction", "Auto compaction",
        base_.auto_compaction_enabled ? "true" : "false");
    add("autoRetry", "Auto retry", base_.auto_retry_enabled ? "true" : "false");
    add("showImages", "Inline images",
        s.terminal.show_images ? "true" : "false");
    add("showHardwareCursor", "Hardware cursor",
        caps_.hardware_cursor ? "true" : "false");
    add("clearOnShrink", "Clear on shrink",
        caps_.clear_on_shrink ? "true" : "false");
  }

  bool CycleDisplaySetting(const std::string& key,
                           pike::config::UserSettingsPatch& patch,
                           std::string& next_status) {
    const pike::config::Settings& s = base_.resources.settings;
    if (key == "theme") {
      std::vector<std::string> names{"system", "dark", "light"};
      for (const auto& t : base_.resources.themes) {
        if (std::find(names.begin(), names.end(), t.name) == names.end()) {
          names.push_back(t.name);
        }
      }
      std::size_t idx = 0;
      for (std::size_t i = 0; i < names.size(); ++i) {
        if (names[i] == active_theme_selector_) {
          idx = i;
          break;
        }
      }
      active_theme_selector_ = names[(idx + 1) % names.size()];
      patch.theme = active_theme_selector_;
      theme_ = Theme::Resolve(active_theme_selector_, base_.resources.themes,
                              terminal_colors_, caps_.true_color);
      transcript_.Invalidate();
      renderer_.RequestFullRedraw();
      next_status = "theme=" + active_theme_selector_;
      return true;
    }
    if (key == "tuiMode") {
      const TuiMode next = renderer_.mode() == TuiMode::kFullscreen
                               ? TuiMode::kRegular
                               : TuiMode::kFullscreen;
      renderer_.SetMode(next);
      const std::string mode_str =
          next == TuiMode::kFullscreen ? "fullscreen" : "regular";
      patch.tui_mode = mode_str;
      next_status = "tuiMode=" + mode_str;
      return true;
    }
    if (key == "fullscreenExitOutput") {
      const std::string next_out = s.fullscreen_exit_output == "transcript"
                                       ? "resume-hint"
                                       : "transcript";
      renderer_.SetExitOutput(ParseExitOutput(next_out));
      patch.fullscreen_exit_output = next_out;
      next_status = "fullscreenExitOutput=" + next_out;
      return true;
    }
    if (key == "fullscreenScrollbar") {
      std::string next_sb = "auto";
      if (s.fullscreen_scrollbar == "auto") {
        next_sb = "always";
      } else if (s.fullscreen_scrollbar == "always") {
        next_sb = "never";
      }
      renderer_.SetScrollbarMode(ParseScrollbarMode(next_sb));
      patch.fullscreen_scrollbar = next_sb;
      next_status = "fullscreenScrollbar=" + next_sb;
      return true;
    }
    if (key == "fullscreenCopyOnSelect") {
      const bool next = !renderer_.copy_on_select();
      renderer_.SetCopyOnSelect(next);
      patch.fullscreen_copy_on_select = next;
      next_status =
          std::string{"fullscreenCopyOnSelect="} + (next ? "true" : "false");
      return true;
    }
    if (key == "hideThinkingBlock") {
      hide_thinking_ = !hide_thinking_;
      patch.hide_thinking_block = hide_thinking_;
      transcript_.Invalidate();
      renderer_.RequestFullRedraw();
      next_status = std::string{"hideThinkingBlock="} +
                    (hide_thinking_ ? "true" : "false");
      return true;
    }
    if (key == "showImages") {
      const bool next = !s.terminal.show_images;
      patch.show_images = next;
      transcript_.Invalidate();
      renderer_.RequestFullRedraw();
      next_status = std::string{"showImages="} + (next ? "true" : "false");
      return true;
    }
    if (key == "showHardwareCursor") {
      caps_.hardware_cursor = !caps_.hardware_cursor;
      renderer_.SetCapabilities(caps_);
      patch.show_hardware_cursor = caps_.hardware_cursor;
      next_status = std::string{"showHardwareCursor="} +
                    (caps_.hardware_cursor ? "true" : "false");
      return true;
    }
    if (key == "clearOnShrink") {
      caps_.clear_on_shrink = !caps_.clear_on_shrink;
      renderer_.SetCapabilities(caps_);
      patch.clear_on_shrink = caps_.clear_on_shrink;
      next_status = std::string{"clearOnShrink="} +
                    (caps_.clear_on_shrink ? "true" : "false");
      return true;
    }
    return false;
  }

  bool CycleSessionSetting(const std::string& key,
                           pike::config::UserSettingsPatch& patch,
                           std::string& next_status) {
    if (key == "thinking") {
      CycleThinkingLevel();
      patch.default_thinking_level = base_.thinking_level;
      next_status = status_message_;
      return true;
    }
    if (key == "steeringMode") {
      const auto next = base_.steering_mode == "all"
                            ? pike::config::QueueDeliveryMode::kOneAtATime
                            : pike::config::QueueDeliveryMode::kAll;
      auto res = runtime_.Session().Submit(pike::session::SessionCommand{
          pike::session::SetQueueMode{.steering_mode = next}});
      if (!res.has_value()) {
        status_message_ = ResultMessage(res.error());
        return false;
      }
      patch.steering_mode = next;
      next_status =
          std::string{"steeringMode="} +
          (next == pike::config::QueueDeliveryMode::kAll ? "all"
                                                         : "one-at-a-time");
      return true;
    }
    if (key == "followUpMode") {
      const auto next = base_.follow_up_mode == "all"
                            ? pike::config::QueueDeliveryMode::kOneAtATime
                            : pike::config::QueueDeliveryMode::kAll;
      auto res = runtime_.Session().Submit(pike::session::SessionCommand{
          pike::session::SetQueueMode{.follow_up_mode = next}});
      if (!res.has_value()) {
        status_message_ = ResultMessage(res.error());
        return false;
      }
      patch.follow_up_mode = next;
      next_status =
          std::string{"followUpMode="} +
          (next == pike::config::QueueDeliveryMode::kAll ? "all"
                                                         : "one-at-a-time");
      return true;
    }
    if (key == "autoCompaction") {
      const bool next = !base_.auto_compaction_enabled;
      auto res = runtime_.Session().Submit(pike::session::SessionCommand{
          pike::session::SetAutoCompaction{.enabled = next}});
      if (!res.has_value()) {
        status_message_ = ResultMessage(res.error());
        return false;
      }
      patch.auto_compaction_enabled = next;
      next_status = std::string{"autoCompaction="} + (next ? "true" : "false");
      return true;
    }
    if (key == "autoRetry") {
      const bool next = !base_.auto_retry_enabled;
      auto res = runtime_.Session().Submit(pike::session::SessionCommand{
          pike::session::SetAutoRetry{.enabled = next}});
      if (!res.has_value()) {
        status_message_ = ResultMessage(res.error());
        return false;
      }
      patch.auto_retry_enabled = next;
      next_status = std::string{"autoRetry="} + (next ? "true" : "false");
      return true;
    }
    return false;
  }

  void CycleSettingItem(const std::string& key) {
    pike::config::UserSettingsPatch patch;
    std::string next_status;
    const bool need_persist = CycleDisplaySetting(key, patch, next_status) ||
                              CycleSessionSetting(key, patch, next_status);

    if (need_persist) {
      status_message_ = next_status;
      if (!base_.resources.agent_dir.empty()) {
        auto saved =
            pike::config::UpdateUserSettings(base_.resources.agent_dir, patch);
        if (!saved.has_value()) {
          status_message_ = ResultMessage(saved.error());
        } else {
          auto reloaded = runtime_.Session().Submit(
              pike::session::SessionCommand{pike::session::ReloadResources{}});
          if (!reloaded.has_value()) {
            status_message_ = ResultMessage(reloaded.error());
          } else if (!next_status.empty()) {
            status_message_ = next_status;
          }
        }
      }
    }
    PopulateSettingsItems();
    Render();
  }

  void OpenSessionSelector(bool all_dirs) {
    overlay_ = Overlay::kSession;
    session_all_dirs_ = all_dirs;
    overlay_filter_.clear();
    pending_delete_session_.clear();
    selector_items_.clear();
    selector_index_ = 0;

    selector_items_.push_back(
        SelectorItem{.label = "+ new session", .value = "@new"});
    auto sessions = all_dirs ? pike::session::ListAllPersistedSessions(
                                   std::string{runtime_.SessionDir()})
                             : pike::session::ListPersistedSessions(
                                   std::string{runtime_.SessionDir()},
                                   std::string{runtime_.WorkspaceRoot()});
    if (!sessions.has_value()) {
      status_message_ = ResultMessage(sessions.error());
    } else {
      for (const pike::session::SessionSummary& session : *sessions) {
        const std::string title =
            session.title.empty() ? "(untitled)" : session.title;
        std::string label = ShortSessionId(session.session_id) + "  " + title +
                            "  [" + std::to_string(session.record_count) + "]";
        std::string detail;
        if (all_dirs && !session.cwd.empty()) {
          detail = ShortenHomePath(session.cwd);
        }
        selector_items_.push_back(SelectorItem{
            .label = std::move(label),
            .value = session.path.empty() ? session.session_id : session.path,
            .detail = std::move(detail),
        });
        if (session.session_id == base_.session_id) {
          selector_index_ = selector_items_.size() - 1;
        }
      }
    }
    Render();
  }

  void OpenTreeSelector() {
    overlay_ = Overlay::kTree;
    overlay_filter_.clear();
    selector_items_.clear();
    selector_index_ = 0;

    std::unordered_map<std::string_view, std::string_view> labels_by_id;
    for (const auto& lbl : base_.labels) {
      labels_by_id.emplace(lbl.target_id, lbl.label);
    }

    // Build parent -> children map for indented tree traversal.
    std::unordered_map<std::string,
                       std::vector<const pike::session::ReadRecord*>>
        children;
    for (const pike::session::ReadRecord& rec : base_.records) {
      children[rec.parent_id].push_back(&rec);
    }

    selector_items_.push_back(SelectorItem{
        .label = base_.active_cursor.empty() ? "* (root)" : "  (root)",
        .value = "",
    });

    std::function<void(const std::string&, int)> visit =
        [&](const std::string& parent_id, int depth) {
          const auto it = children.find(parent_id);
          if (it == children.end()) return;
          for (const pike::session::ReadRecord* rec : it->second) {
            std::string preview{
                pike::session::ConversationRecordKind(rec->record)};
            if (const auto* u = std::get_if<pike::session::UserPromptRecord>(
                    &rec->record)) {
              preview += ": " + TruncateToWidth(OneLine(u->text), 46);
            } else if (const auto* a =
                           std::get_if<pike::session::AssistantTurnRecord>(
                               &rec->record)) {
              preview += ": " + TruncateToWidth(OneLine(a->text), 46);
            }
            const bool is_cur = (rec->id == base_.active_cursor);
            std::string indent(static_cast<std::size_t>(std::min(depth, 8) * 2),
                               ' ');
            std::string detail;
            if (const auto lit = labels_by_id.find(rec->id);
                lit != labels_by_id.end()) {
              detail = "[" + std::string{lit->second} + "]";
            }
            selector_items_.push_back(SelectorItem{
                .label = std::string{is_cur ? "* " : "  "} + indent +
                         ShortSessionId(rec->id) + "  " + preview,
                .value = rec->id,
                .detail = std::move(detail),
            });
            if (is_cur) {
              selector_index_ = selector_items_.size() - 1;
            }
            visit(rec->id, depth + 1);
          }
        };
    visit("", 0);
    Render();
  }

  void OpenForkSelector() {
    overlay_ = Overlay::kFork;
    overlay_filter_.clear();
    selector_items_.clear();
    selector_index_ = 0;
    for (const pike::session::ReadRecord& rec : base_.records) {
      if (const auto* u =
              std::get_if<pike::session::UserPromptRecord>(&rec.record)) {
        selector_items_.push_back(SelectorItem{
            .label = ShortSessionId(rec.id) + "  " +
                     TruncateToWidth(OneLine(u->text), 60),
            .value = rec.id,
        });
      }
    }
    if (selector_items_.empty()) {
      overlay_ = Overlay::kNone;
      status_message_ = "no user messages to fork";
    }
    Render();
  }

  void OpenTrustSelector() {
    overlay_ = Overlay::kTrust;
    overlay_filter_.clear();
    selector_items_.clear();
    selector_index_ = 0;
    selector_items_.push_back(
        SelectorItem{.label = "Trust (save to trust.json)", .value = "trust"});
    selector_items_.push_back(
        SelectorItem{.label = "Trust parent folder (save to trust.json)",
                     .value = "parent"});
    selector_items_.push_back(
        SelectorItem{.label = "Trust (this session only)", .value = "session"});
    selector_items_.push_back(SelectorItem{
        .label = "Do not trust (save to trust.json)", .value = "untrust"});
    selector_items_.push_back(SelectorItem{
        .label = "Do not trust (this session only)", .value = "deny-session"});
    selector_items_.push_back(
        SelectorItem{.label = "Clear saved decision", .value = "clear"});
    Render();
  }

  void PopulateMcpItems() {
    selector_items_.clear();
    for (const pike::session::ReadMcpServer& srv : base_.mcp_servers) {
      selector_items_.push_back(SelectorItem{
          .label = srv.name + " (" + srv.state + ")",
          .value = srv.name,
          .detail = srv.exposure + " tools=" + std::to_string(srv.tool_count),
          .checked = srv.enabled,
      });
    }
  }

  void OpenMcpOverlay() {
    overlay_ = Overlay::kMcp;
    overlay_filter_.clear();
    selector_index_ = 0;
    PopulateMcpItems();
    Render();
  }

  void OpenHotkeysOverlay() {
    overlay_ = Overlay::kHotkeys;
    hotkey_lines_ = keybindings_.FormatHotkeysLines();
    hotkey_scroll_ = 0;
    Render();
  }

  bool HandleCompletionOverlayKey(const InputEvent& event) {
    if (keybindings_.Matches(event, "tui.select.up")) {
      MoveCompletion(-1);
      return true;
    }
    if (keybindings_.Matches(event, "tui.select.down")) {
      MoveCompletion(1);
      return true;
    }
    if (keybindings_.Matches(event, "tui.select.confirm")) {
      AcceptCompletion();
      return true;
    }
    if (keybindings_.Matches(event, "tui.select.cancel")) {
      CloseCompletion();
      Render();
      return true;
    }
    if (keybindings_.Matches(event, "tui.input.tab")) {
      RefreshCompletion(/*allow_exact=*/true);
      Render();
      return true;
    }
    return false;
  }

  void HandleHotkeysOverlayKey(const InputEvent& event) {
    if (keybindings_.Matches(event, "tui.select.cancel")) {
      CloseOverlay();
    } else if (keybindings_.Matches(event, "tui.select.up")) {
      hotkey_scroll_ = std::max(0, hotkey_scroll_ - 1);
    } else if (keybindings_.Matches(event, "tui.select.down")) {
      ++hotkey_scroll_;
    } else if (keybindings_.Matches(event, "tui.select.pageUp")) {
      hotkey_scroll_ = std::max(0, hotkey_scroll_ - 10);
    } else if (keybindings_.Matches(event, "tui.select.pageDown")) {
      hotkey_scroll_ += 10;
    } else {
      return;
    }
    Render();
  }

  void HandleTreeLabelOverlayKey(const InputEvent& event) {
    if (keybindings_.Matches(event, "tui.select.cancel")) {
      overlay_ = Overlay::kTree;
      overlay_filter_.clear();
      Render();
      return;
    }
    if (keybindings_.Matches(event, "tui.select.confirm")) {
      const std::optional<std::string> lbl =
          overlay_filter_.empty() ? std::nullopt
                                  : std::optional<std::string>{overlay_filter_};
      auto res = runtime_.Session().Submit(
          pike::session::SessionCommand{pike::session::SetEntryLabel{
              .target_id = label_target_id_, .label = lbl}});
      status_message_ =
          res.has_value()
              ? (lbl.has_value() ? "label set: " + *lbl : "label cleared")
              : ResultMessage(res.error());
      OpenTreeSelector();
      return;
    }
    if (event.key == Key::kBackspace && !overlay_filter_.empty()) {
      overlay_filter_.resize(
          PreviousCodepoint(overlay_filter_, overlay_filter_.size()));
      Render();
    } else if (event.key == Key::kText) {
      overlay_filter_ += event.text;
      Render();
    }
  }

  bool HandleSessionOverlayKey(const InputEvent& event,
                               const std::vector<std::size_t>& visible) {
    if (keybindings_.Matches(event, "tui.input.tab")) {
      OpenSessionSelector(!session_all_dirs_);
      status_message_ = session_all_dirs_ ? "showing sessions from all dirs"
                                          : "showing current-dir sessions";
      Render();
      return true;
    }
    if (!keybindings_.Matches(event, "app.session.delete") &&
        event.key != Key::kCtrlD) {
      return false;
    }
    if (visible.empty()) {
      return true;
    }
    const SelectorItem& item = selector_items_[visible[selector_index_]];
    if (item.value == "@new" || !item.value.ends_with(".jsonl")) {
      return true;
    }
    if (!base_.session_file.empty() && item.value == base_.session_file) {
      status_message_ = "cannot delete active session";
      Render();
    } else if (pending_delete_session_ == item.value) {
      auto del = pike::session::DeletePersistedSession(item.value);
      pending_delete_session_.clear();
      status_message_ =
          del.has_value() ? "deleted session" : ResultMessage(del.error());
      OpenSessionSelector(session_all_dirs_);
    } else {
      pending_delete_session_ = item.value;
      status_message_ = "press Ctrl+D again to delete session";
      Render();
    }
    return true;
  }

  bool HandleScopedModelsOverlayKey(const InputEvent& event,
                                    const std::vector<std::size_t>& visible) {
    if (keybindings_.Matches(event, "app.models.enableAll")) {
      for (auto& item : selector_items_) item.checked = true;
      ApplyScopedModels(/*persist=*/false);
      Render();
      return true;
    }
    if (keybindings_.Matches(event, "app.models.clearAll")) {
      for (auto& item : selector_items_) item.checked = false;
      ApplyScopedModels(/*persist=*/false);
      Render();
      return true;
    }
    if (keybindings_.Matches(event, "app.models.save")) {
      ApplyScopedModels(/*persist=*/true);
      CloseOverlay();
      Render();
      return true;
    }
    if (keybindings_.Matches(event, "tui.select.confirm") ||
        (event.key == Key::kText && event.text == " ")) {
      if (!visible.empty()) {
        auto& item = selector_items_[visible[selector_index_]];
        item.checked = !item.checked;
        ApplyScopedModels(/*persist=*/false);
        Render();
      }
      return true;
    }
    return false;
  }

  bool HandleMcpOverlayKey(const InputEvent& event,
                           const std::vector<std::size_t>& visible) {
    if (visible.empty() || event.key != Key::kText) {
      return false;
    }
    const SelectorItem& item = selector_items_[visible[selector_index_]];
    if (event.text == "r") {
      HandleMcpSubcommand("reconnect " + item.value);
      return true;
    }
    if (event.text == "e") {
      std::string cur_exp = "codemode";
      for (const auto& s : base_.mcp_servers) {
        if (s.name == item.value) cur_exp = s.exposure;
      }
      std::string next_exp = "codemode";
      if (cur_exp == "codemode")
        next_exp = "deferred";
      else if (cur_exp == "deferred")
        next_exp = "direct";
      else if (cur_exp == "direct")
        next_exp = "hidden";
      HandleMcpSubcommand("exposure " + item.value + " " + next_exp);
      return true;
    }
    return false;
  }

  void ConfirmOverlaySelection(const SelectorItem& selected) {
    if (overlay_ == Overlay::kModel) {
      SelectModel(selected.value);
    } else if (overlay_ == Overlay::kThinking) {
      CloseOverlay();
      if (auto lvl = pike::ai::ParseThinkingLevel(selected.value)) {
        SetThinkingLevel(*lvl);
      }
    } else if (overlay_ == Overlay::kSettings) {
      CycleSettingItem(selected.value);
    } else if (overlay_ == Overlay::kTree) {
      CloseOverlay();
      auto res = runtime_.Session().Submit(pike::session::SessionCommand{
          pike::session::SwitchBranch{.record_id = selected.value}});
      if (!res.has_value()) {
        status_message_ = ResultMessage(res.error());
      }
      Render();
    } else if (overlay_ == Overlay::kFork) {
      CloseOverlay();
      auto res = runtime_.Session().Submit(
          pike::session::SessionCommand{pike::session::ForkSession{
              .entry_id = selected.value, .at_entry = false}});
      if (!res.has_value()) {
        status_message_ = ResultMessage(res.error());
        Render();
      }
    } else if (overlay_ == Overlay::kTrust) {
      CloseOverlay();
      const pike::session::ProjectTrustAction action =
          ParseProjectTrustAction(selected.value)
              .value_or(pike::session::ProjectTrustAction::kTrust);
      auto res = runtime_.Session().Submit(pike::session::SessionCommand{
          pike::session::SetProjectTrust{.action = action}});
      if (!res.has_value()) {
        status_message_ = ResultMessage(res.error());
        Render();
      }
    } else if (overlay_ == Overlay::kMcp) {
      HandleMcpSubcommand((selected.checked ? "disable " : "enable ") +
                          selected.value);
    } else if (overlay_ == Overlay::kSession) {
      CloseOverlay();
      if (selected.value == "@new") {
        StartNewSession();
      } else if (selected.value != base_.session_file &&
                 selected.value != base_.session_id) {
        SwitchSession(selected.value);
      } else {
        status_message_ = "session unchanged";
        Render();
      }
    }
  }

  bool HandleOverlayKey(const InputEvent& event) {
    if (overlay_ == Overlay::kComplete) {
      return HandleCompletionOverlayKey(event);
    }
    if (overlay_ == Overlay::kHotkeys) {
      HandleHotkeysOverlayKey(event);
      return true;
    }
    if (overlay_ == Overlay::kTreeLabelInput) {
      HandleTreeLabelOverlayKey(event);
      return true;
    }
    if (keybindings_.Matches(event, "tui.select.cancel")) {
      CloseOverlay();
      Render();
      return true;
    }

    const std::vector<std::size_t> visible = FilteredSelectorIndices();
    if (keybindings_.Matches(event, "tui.select.up")) {
      if (!visible.empty()) {
        selector_index_ =
            (selector_index_ + visible.size() - 1) % visible.size();
        pending_delete_session_.clear();
        Render();
      }
      return true;
    }
    if (keybindings_.Matches(event, "tui.select.down")) {
      if (!visible.empty()) {
        selector_index_ = (selector_index_ + 1) % visible.size();
        pending_delete_session_.clear();
        Render();
      }
      return true;
    }

    if (overlay_ == Overlay::kSession &&
        HandleSessionOverlayKey(event, visible)) {
      return true;
    }
    if (overlay_ == Overlay::kScopedModels &&
        HandleScopedModelsOverlayKey(event, visible)) {
      return true;
    }
    if (overlay_ == Overlay::kTree &&
        keybindings_.Matches(event, "app.tree.editLabel")) {
      if (!visible.empty() &&
          !selector_items_[visible[selector_index_]].value.empty()) {
        label_target_id_ = selector_items_[visible[selector_index_]].value;
        overlay_filter_.clear();
        overlay_ = Overlay::kTreeLabelInput;
        Render();
      }
      return true;
    }
    if (overlay_ == Overlay::kMcp && HandleMcpOverlayKey(event, visible)) {
      return true;
    }

    if (overlay_ == Overlay::kModel || overlay_ == Overlay::kSession) {
      if (event.key == Key::kBackspace && !overlay_filter_.empty()) {
        overlay_filter_.resize(
            PreviousCodepoint(overlay_filter_, overlay_filter_.size()));
        selector_index_ = 0;
        Render();
        return true;
      }
      if (event.key == Key::kText && !event.alt && !event.ctrl) {
        overlay_filter_ += event.text;
        selector_index_ = 0;
        Render();
        return true;
      }
    }

    if (keybindings_.Matches(event, "tui.select.confirm")) {
      if (visible.empty()) {
        CloseOverlay();
        Render();
      } else {
        ConfirmOverlaySelection(selector_items_[visible[selector_index_]]);
      }
    }
    return true;
  }

  void SwitchSession(const std::string& session_path_or_id) {
    auto res = runtime_.Session().Submit(
        pike::session::SessionCommand{pike::session::ResumeSession{
            .session_path_or_id = session_path_or_id}});
    if (!res.has_value()) {
      status_message_ = ResultMessage(res.error());
      Render();
    }
  }

  void StartNewSession() {
    auto res = runtime_.Session().Submit(
        pike::session::SessionCommand{pike::session::NewSession{}});
    if (!res.has_value()) {
      status_message_ = ResultMessage(res.error());
      Render();
    }
  }

  void RequestExit(int code) {
    if (exit_requested_) return;
    exit_requested_ = true;
    exit_code_ = code;
    if (lifetime_op_ != 0) {
      runtime_.Loop().Complete(lifetime_op_);
    }
  }

  pike::frontend::FrontendRuntime& runtime_;
  RawTerminal& raw_terminal_;
  DifferentialRenderer& renderer_;
  std::size_t selector_index_{0};
  std::size_t completion_index_{0};
  pike::OpId lifetime_op_{0};
  pike::session::ReadModelSubscription subscription_{};
  FileSearchLimits completion_limits_{};
  InputHistory history_{};
  std::vector<SelectorItem> selector_items_{};
  std::vector<std::string> hotkey_lines_{};
  std::vector<CompletionItem> completion_items_{};
  std::string cli_tui_mode_{};
  std::string cli_use_theme_{};
  TerminalColors terminal_colors_{};
  std::string active_theme_selector_{"system"};
  std::string status_message_{};
  std::string pending_prompt_{};
  std::string overlay_filter_{};
  std::string pending_delete_session_{};
  std::string label_target_id_{};
  TerminalInputParser input_parser_{};
  PromptEditor editor_{};
  HistoryCursor history_cursor_{};
  CompletionRequest completion_request_{};
  KeybindingsManager keybindings_{};
  TranscriptView transcript_{};
  Theme theme_{};
  pike::session::ReadModelBase base_{};
  int editor_scroll_{0};
  int editor_wrap_width_{78};
  int hotkey_scroll_{0};
  int interrupt_retries_{0};
  int exit_code_{0};
  TerminalCapabilities caps_{};
  bool expand_tools_{false};
  bool hide_thinking_{false};
  Overlay overlay_{Overlay::kNone};
  bool session_all_dirs_{false};
  bool esc_timer_pending_{false};
  bool open_resume_picker_{false};
  bool exit_requested_{false};
  std::array<std::optional<RgbColor>, 16> pending_palette_{};
};

}  // namespace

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
      return PromptProjectTrustOnTty(cwd, choices);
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
  TuiApp app{**runtime, *raw, renderer, options};
  return app.Run();
}

}  // namespace pike::tui
