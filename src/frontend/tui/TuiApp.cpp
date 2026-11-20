#include "pike/tui/TuiApp.hpp"

#include "pike/ai/ProviderAdapter.hpp"
#include "pike/frontend/AppWiring.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/AlwaysFalse.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include "Completion.hpp"
#include "InputHistory.hpp"
#include "PromptEditor.hpp"
#include "TerminalInput.hpp"
#include "TerminalRenderer.hpp"
#include "TerminalSession.hpp"

#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/string.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits.h>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <type_traits>
#include <unistd.h>
#include <signal.h>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tui {
namespace {

using ftxui::Element;
using ftxui::Elements;

constexpr std::chrono::hours kLifetime{24 * 365};

// ---- Small text helpers -------------------------------------------------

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

std::string TruncateAscii(std::string_view text, std::size_t max_bytes) {
  if (text.size() <= max_bytes) {
    return std::string{text};
  }
  return std::string{text.substr(0, max_bytes)} + "...";
}

std::string OneLine(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    out += (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
  }
  return out;
}

std::string TailBytes(std::string_view text, std::size_t max_bytes) {
  if (text.size() <= max_bytes) {
    return std::string{text};
  }
  std::size_t start = text.size() - max_bytes;
  while (start < text.size() &&
         (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80) {
    ++start;
  }
  return "...\n" + std::string{text.substr(start)};
}

std::vector<std::string> WrapText(std::string_view text, int width) {
  if (width < 1) {
    width = 1;
  }
  std::vector<std::string> lines;
  std::string line;
  int line_width = 0;
  const std::vector<std::string> glyphs = ftxui::Utf8ToGlyphs(text);
  for (const std::string& glyph : glyphs) {
    if (glyph == "\n") {
      lines.push_back(std::move(line));
      line.clear();
      line_width = 0;
      continue;
    }
    const int glyph_width = ftxui::string_width(glyph);
    if (line_width > 0 && line_width + glyph_width > width) {
      lines.push_back(std::move(line));
      line.clear();
      line_width = 0;
    }
    line += glyph;
    line_width += glyph_width;
  }
  lines.push_back(std::move(line));
  return lines;
}

std::vector<std::string> TailLines(std::string_view text, int width,
                                   int max_lines) {
  std::vector<std::string> wrapped = WrapText(text, width);
  if (static_cast<int>(wrapped.size()) <= max_lines) {
    return wrapped;
  }
  std::vector<std::string> tail(
      wrapped.end() - static_cast<std::ptrdiff_t>(max_lines), wrapped.end());
  if (!tail.empty()) {
    tail.front() = "..." + tail.front();
  }
  return tail;
}

Element LinesElement(const std::vector<std::string>& lines) {
  Elements elements;
  elements.reserve(lines.size());
  for (const std::string& line : lines) {
    elements.push_back(ftxui::text(line));
  }
  return ftxui::vbox(std::move(elements));
}

// Renders multi-line text (prompts, shell output) as one paragraph per
// logical line so committed blocks keep the user's line breaks.
Element ParagraphLines(std::string_view text) {
  Elements rows;
  std::size_t start = 0;
  while (true) {
    const std::size_t separator = text.find('\n', start);
    if (separator == std::string_view::npos) {
      rows.push_back(ftxui::paragraph(text.substr(start)) | ftxui::flex);
      break;
    }
    rows.push_back(ftxui::paragraph(text.substr(start, separator - start)) |
                   ftxui::flex);
    start = separator + 1;
  }
  return ftxui::vbox(std::move(rows));
}

// The editor grows with its content but never crowds out the streaming /
// tool-card region or the status line.
int EditorVisibleLineCap(int terminal_rows) {
  return std::clamp(terminal_rows - 6, 1, 8);
}

int CompletionVisibleRows(int terminal_rows, int editor_lines) {
  return std::clamp(terminal_rows - 2 - editor_lines, 1, 6);
}

std::string ShortSessionId(std::string_view id) {
  if (id.size() <= 8) {
    return std::string{id};
  }
  return std::string{id.substr(0, 8)};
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

// ---- TUI state machine --------------------------------------------------

// SIGWINCH via signalfd keeps resize handling on the same epoll reactor
// instead of a signal handler racing the renderer.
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
        fd_, EPOLLIN, [fd = fd_, callback = std::move(on_resize)](
                          std::uint32_t) {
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

 private:
  pike::EventLoop& loop_;
  int fd_{-1};
  bool blocked_{false};
  sigset_t mask_{};
  sigset_t previous_{};
};

class TuiApp {
 public:
  // `coordinator` is the already-opened initial session (journal open,
  // history create/load/fork all happened inside pike_session via
  // SessionCoordinator::Open). `journal_path` is the same path override the
  // session was opened with (empty = default resolution) and is reused for
  // session switching and listing; the TUI never names JournalWriter or
  // ConversationHistory (ADR-0004).
  TuiApp(pike::EventLoop& loop, pike::ai::ProviderAdapter& adapter,
         pike::tools::ToolPipeline& pipeline,
         std::unique_ptr<pike::session::SessionCoordinator> coordinator,
         pike::session::SessionCoordinator::Config config,
         std::string journal_path, std::vector<std::string> model_ids,
         std::string provider, std::string workspace_root,
         TerminalRenderer& renderer)
      : loop_(loop),
        adapter_(adapter),
        pipeline_(pipeline),
        config_(std::move(config)),
        journal_path_(std::move(journal_path)),
        model_ids_(std::move(model_ids)),
        provider_(std::move(provider)),
        workspace_root_(std::move(workspace_root)),
        renderer_(renderer),
        coordinator_(std::move(coordinator)) {}

  void SetInitialPrompt(std::string prompt) {
    editor_.SetText(std::move(prompt), kEditorEnd);
    ResetHistoryCursor(history_cursor_, history_);
  }

  int Run() {
    status_message_ =
        "type a prompt  |  Enter sends, Ctrl+J newline  |  !shell  |  "
        "/ and @ auto-complete  |  Ctrl+D exits";
    base_ = coordinator_->Snapshot();
    committed_.clear();
    pending_prompt_.clear();
    subscription_ = coordinator_->Subscribe(
        0, [this](const pike::session::ReadModelEvent& event) {
          OnEvent(event);
        });

    const pike::Status registered = loop_.RegisterFd(
        STDIN_FILENO, EPOLLIN,
        [this](std::uint32_t /*events*/) { OnInput(); });
    if (!registered.has_value()) {
      renderer_.Finish();
      std::fprintf(stderr, "%s\n", pike::FormatError(registered.error()).c_str());
      return 2;
    }

    ResizeWatcher resize_watcher{loop_, [this]() { OnResize(); }};
    lifetime_op_ = loop_.CreateOp();
    const pike::Status pumped =
        loop_.RunUntil(lifetime_op_, pike::EventLoop::Now() + kLifetime);
    (void)loop_.RemoveFd(STDIN_FILENO);
    renderer_.Finish();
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
  };

  enum class Overlay : std::uint8_t {
    kNone = 0,
    kModel,
    kSession,
    kComplete,
  };

  // Opens a new durable session inside pike_session and re-subscribes. On
  // failure the previous coordinator stays active (the new one already
  // attached the pipeline's single observer slot, so the destructive
  // handoff below only runs on success).
  void OpenCoordinator(const pike::session::SessionOpenSpec& spec,
                       bool clear_screen) {
    auto opened = pike::session::SessionCoordinator::Open(
        loop_, adapter_, pipeline_, config_, spec);
    if (!opened.has_value()) {
      status_message_ = ResultMessage(opened.error());
      RenderActive();
      return;
    }
    coordinator_.reset();
    subscription_ = pike::session::ReadModelSubscription{};
    base_ = {};
    committed_.clear();
    pending_prompt_.clear();
    interrupt_retries_ = 0;
    if (clear_screen) {
      renderer_.ClearScreen();
    }
    coordinator_ = std::move(*opened);
    subscription_ = coordinator_->Subscribe(
        0, [this](const pike::session::ReadModelEvent& event) {
          OnEvent(event);
        });
  }

  // ---- ReadModel projection -> scrollback ------------------------------

  void OnEvent(const pike::session::ReadModelEvent& event) {
    std::vector<Element> blocks;

    if (const auto* base =
            std::get_if<pike::session::ReadModelBase>(&event)) {
      base_ = *base;
      CollectLineageBlocks(blocks);
      CommitAndRender(blocks);
      return;
    }

    const auto* patch =
        std::get_if<pike::session::ReadModelPatch>(&event);
    if (patch == nullptr) {
      return;
    }

    const auto* finished =
        std::get_if<pike::session::RunFinished>(&patch->payload);
    // A run that ends before its first record (e.g. adapter failure) still
    // leaves a finalized user prompt that belongs in scrollback exactly once.
    if (finished != nullptr && !pending_prompt_.empty()) {
      blocks.push_back(UserPromptBlock(pending_prompt_));
      pending_prompt_.clear();
    }
    if (finished != nullptr &&
        finished->outcome != pike::session::RunOutcome::kCompleted &&
        !base_.streaming_text.empty()) {
      blocks.push_back(AssistantBlock(base_.streaming_text, true));
    }

    base_ = pike::session::ApplyReadModelPatch(base_, *patch);

    std::visit(
        [this, &blocks](const auto& payload) {
          using T = std::decay_t<decltype(payload)>;
          if constexpr (std::is_same_v<T, pike::session::RecordAppended>) {
            if (std::holds_alternative<pike::session::UserPromptRecord>(
                    payload.record)) {
              pending_prompt_.clear();
            }
            if (committed_.insert(payload.record_id).second) {
              if (auto block = RecordBlock(payload.record)) {
                blocks.push_back(std::move(*block));
              }
            }
          } else if constexpr (std::is_same_v<T, pike::session::ToolCompleted>) {
            if (committed_.insert(payload.record_id).second) {
              if (auto block = RecordBlock(payload.record)) {
                blocks.push_back(std::move(*block));
              }
            }
          } else if constexpr (std::is_same_v<T, pike::session::BranchSwitched>) {
            blocks.push_back(BranchSeparator(payload.active_cursor));
            CollectLineageBlocks(blocks);
          } else if constexpr (std::is_same_v<T, pike::session::PromptAdmitted>) {
            interrupt_retries_ = 0;
            pending_prompt_ = payload.prompt;
            status_message_ = "running";
          } else if constexpr (std::is_same_v<T, pike::session::InterruptRequested>) {
            status_message_ = "stopping";
          } else if constexpr (std::is_same_v<T, pike::session::RunFinished>) {
            interrupt_retries_ = 0;
            switch (payload.outcome) {
              case pike::session::RunOutcome::kCompleted:
                status_message_ = "ready";
                break;
              case pike::session::RunOutcome::kAborted:
                // An aborted run is not a failure: one distinct dim line in
                // scrollback plus the single-word status, never an error
                // status line (ADR-0007). The detail is the preserved
                // in-flight error when one raced with the interrupt.
                status_message_ = "aborted";
                blocks.push_back(AbortedBlock(payload.error_message));
                break;
              case pike::session::RunOutcome::kError:
                status_message_ =
                    payload.error_code + ": " + payload.error_message;
                blocks.push_back(ErrorBlock(payload.error_code,
                                            payload.error_message));
                break;
            }
          } else if constexpr (std::is_same_v<T, pike::session::SessionClosed>) {
            status_message_ = "session closed";
          } else if constexpr (std::is_same_v<T, pike::session::ToolStarted>) {
            status_message_ = "tool " + payload.tool.tool_name + " running";
          } else if constexpr (
              std::is_same_v<T, pike::session::QueuedPromptsChanged> ||
              std::is_same_v<T, pike::session::AssistantTextDelta> ||
              std::is_same_v<T, pike::session::AssistantReasoningDelta> ||
              std::is_same_v<T, pike::session::ToolOutputDelta> ||
              std::is_same_v<T, pike::session::ToolPhaseChanged> ||
              std::is_same_v<T, pike::session::RecoveryRetryScheduled> ||
              std::is_same_v<T, pike::session::RecoveryRetryCountdown> ||
              std::is_same_v<T, pike::session::RecoveryRetryStarted> ||
              std::is_same_v<T, pike::session::CompactionStarted>) {
            // The read model already reflects these patches.
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled read model patch");
          }
        },
        patch->payload);

    CommitAndRender(blocks);
  }

  void CollectLineageBlocks(std::vector<Element>& blocks) {
    for (const std::string& id : base_.lineage) {
      if (committed_.contains(id)) {
        continue;
      }
      const auto found = std::find_if(
          base_.records.begin(), base_.records.end(),
          [&id](const pike::session::ReadRecord& record) {
            return record.id == id;
          });
      if (found == base_.records.end()) {
        continue;
      }
      committed_.insert(id);
      if (auto block = RecordBlock(found->record)) {
        blocks.push_back(std::move(*block));
      }
    }
  }

  void CommitAndRender(const std::vector<Element>& blocks) {
    if (!blocks.empty()) {
      renderer_.CommitBlocks(blocks);
    }
    RenderActive();
  }

  // Renders one Conversation Record into scrollback. Run outcome markers
  // render nothing: the RunFinished patch already projects the terminal
  // line, and the marker is journal bookkeeping (ADR-0007).
  std::optional<Element> RecordBlock(
      const pike::session::ConversationRecord& record) {
    return std::visit(
        [this](const auto& value) -> std::optional<Element> {
          using T = std::decay_t<decltype(value)>;
          if constexpr (std::is_same_v<T, pike::session::UserPromptRecord>) {
            return UserPromptBlock(value.text);
          } else if constexpr (std::is_same_v<T,
                                              pike::session::AssistantTurnRecord>) {
            Elements rows;
            rows.push_back(AssistantBlock(value.text, false));
            if (!value.reasoning.empty()) {
              rows.push_back(ReasoningBlock(value.reasoning));
            }
            return ftxui::vbox(std::move(rows));
          } else if constexpr (std::is_same_v<T,
                                              pike::session::ToolExecutionRecord>) {
            return ToolBlock(value);
          } else if constexpr (std::is_same_v<T,
                                              pike::session::UserBashRecord>) {
            return UserBashBlock(value);
          } else if constexpr (std::is_same_v<T,
                                              pike::session::BranchSummaryRecord>) {
            return SummaryBlock("branch", value.summary);
          } else if constexpr (std::is_same_v<T,
                                              pike::session::CompactionBoundaryRecord>) {
            return SummaryBlock("compact", value.summary);
          } else if constexpr (std::is_same_v<T, pike::session::RunOutcomeRecord>) {
            return std::nullopt;
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled conversation record");
          }
        },
        record);
  }

  Element UserPromptBlock(std::string_view text) {
    return ftxui::hbox({
        ftxui::text("you> ") | ftxui::bold |
            ftxui::color(ftxui::Color::Cyan),
        ParagraphLines(text) | ftxui::flex,
    });
  }

  Element AssistantBlock(std::string_view text, bool partial) {
    const std::string prefix = partial ? "assistant> [partial] " : "assistant> ";
    return ftxui::hbox({
        ftxui::text(prefix) | ftxui::bold |
            ftxui::color(ftxui::Color::Green),
        ftxui::paragraph(text) | ftxui::flex,
    });
  }

  Element ReasoningBlock(std::string_view text) {
    return ftxui::hbox({
        ftxui::text("thinking> ") | ftxui::dim,
        ftxui::paragraph(text) | ftxui::dim | ftxui::flex,
    });
  }

  Element ToolBlock(const pike::session::ToolExecutionRecord& tool) {
    Elements rows;
    rows.push_back(ftxui::hbox({
        ftxui::text("tool> " + tool.tool_name) | ftxui::bold |
            ftxui::color(tool.success ? ftxui::Color::Yellow
                                      : ftxui::Color::Red),
        ftxui::text(tool.success ? " [ok]" : " [failed]") |
            ftxui::color(tool.success ? ftxui::Color::Green
                                      : ftxui::Color::Red),
    }));
    if (!tool.arguments_json.empty()) {
      rows.push_back(ftxui::text("  " + TruncateAscii(
                                          OneLine(tool.arguments_json), 200)) |
                     ftxui::dim);
    }
    const std::string preview = TailBytes(tool.content, 2000);
    if (!preview.empty()) {
      rows.push_back(ftxui::separatorLight());
      rows.push_back(ftxui::paragraph(preview));
    }
    return ftxui::vbox(std::move(rows)) | ftxui::border;
  }

  Element UserBashBlock(const pike::session::UserBashRecord& shell) {
    Elements rows;
    rows.push_back(ftxui::hbox({
        ftxui::text("shell> ") | ftxui::bold |
            ftxui::color(shell.success ? ftxui::Color::Cyan
                                       : ftxui::Color::Red),
        ParagraphLines(shell.command) | ftxui::flex,
        ftxui::text("  [exit " + std::to_string(shell.exit_code) + "]") |
            ftxui::dim,
    }));
    if (!shell.output.empty()) {
      rows.push_back(ftxui::paragraph(TailBytes(shell.output, 2000)) |
                     ftxui::dim);
    }
    return ftxui::vbox(std::move(rows));
  }

  Element SummaryBlock(std::string_view kind, std::string_view summary) {
    return ftxui::hbox({
        ftxui::text(std::string{kind} + "> ") | ftxui::bold |
            ftxui::color(ftxui::Color::Magenta),
        ftxui::paragraph(summary) | ftxui::flex,
    });
  }

  Element ErrorBlock(std::string_view code, std::string_view message) {
    return ftxui::hbox({
        ftxui::text("error> ") | ftxui::bold | ftxui::color(ftxui::Color::Red),
        ftxui::text(std::string{code}) |
            ftxui::color(ftxui::Color::Red),
        ftxui::text(": " + std::string{message}) | ftxui::flex,
    });
  }

  Element AbortedBlock(std::string_view detail) {
    // An aborted run is not a failure: one dim line, no error styling and no
    // error status line (ADR-0007). The detail is the preserved in-flight
    // error when one raced with the interrupt, otherwise the interrupt site.
    return ftxui::hbox({
        ftxui::text("aborted> ") | ftxui::bold |
            ftxui::color(ftxui::Color::Yellow),
        ftxui::text(detail.empty() ? std::string{"Operation aborted"}
                                  : std::string{detail}) |
            ftxui::flex,
    }) | ftxui::dim;
  }

  Element BranchSeparator(std::string_view cursor) {
    return ftxui::text("--- branch " + ShortSessionId(cursor) + " ---") |
           ftxui::dim;
  }

  // ---- Active bottom region --------------------------------------------

  void RenderActive() {
    const int width = renderer_.width();
    const int rows = TerminalRows(STDOUT_FILENO);
    const int wrap_width = std::max(1, width - 2);
    editor_wrap_width_ = wrap_width;

    const EditorLayout layout =
        LayoutEditor(editor_.text(), editor_.cursor(), wrap_width);
    const int total_lines =
        std::max(1, static_cast<int>(layout.lines.size()));
    const int editor_lines =
        std::min(total_lines, EditorVisibleLineCap(rows));
    const int completion_rows =
        overlay_ == Overlay::kComplete && !completion_items_.empty()
            ? CompletionVisibleRows(rows, editor_lines)
            : 0;
    const int upper_budget =
        std::max(1, rows - 2 - (editor_lines - 1) - completion_rows);

    Elements region;
    if (overlay_ == Overlay::kModel || overlay_ == Overlay::kSession) {
      region.push_back(SelectorElement(std::max(1, rows - 2)));
      region.push_back(ftxui::text("") | ftxui::dim);
    } else {
      Elements upper;
      BuildActiveUpper(upper, upper_budget, width);
      if (!upper.empty()) {
        region.push_back(ftxui::vbox(std::move(upper)) |
                         ftxui::size(ftxui::HEIGHT, ftxui::LESS_THAN,
                                     upper_budget));
      }
      editor_scroll_ = AdjustEditorScroll(
          editor_scroll_, static_cast<int>(layout.cursor_line), editor_lines,
          total_lines);
      region.push_back(EditorElement(layout, editor_lines));
      if (completion_rows > 0) {
        region.push_back(CompletionElement(completion_rows));
      }
    }
    region.push_back(StatusElement(width));
    renderer_.Render(ftxui::vbox(std::move(region)));
  }

  // Shared overlay body: a windowed, inverted-selection item list.
  void AppendItemRows(Elements& rows, const std::vector<std::string>& labels,
                      std::size_t selected, int visible_rows) {
    const int count = static_cast<int>(labels.size());
    if (count == 0) {
      rows.push_back(ftxui::text("(none)") | ftxui::dim);
      return;
    }
    int start = 0;
    if (count > visible_rows) {
      start = std::clamp(static_cast<int>(selected) - visible_rows / 2, 0,
                         count - visible_rows);
    }
    const int end = std::min(count, start + visible_rows);
    for (int i = start; i < end; ++i) {
      const bool is_selected = static_cast<std::size_t>(i) == selected;
      Element line = ftxui::text(
          std::string{is_selected ? "> " : "  "} +
          labels[static_cast<std::size_t>(i)]);
      if (is_selected) {
        line = line | ftxui::inverted;
      }
      rows.push_back(std::move(line));
    }
  }

  Element SelectorElement(int budget) {
    Elements selector;
    selector.push_back(ftxui::hbox({
        ftxui::text(overlay_ == Overlay::kModel ? "Select model"
                                                : "Select session") |
            ftxui::bold,
        ftxui::text("  (up/down, Enter, Esc)") | ftxui::dim,
    }));
    std::vector<std::string> labels;
    labels.reserve(selector_items_.size());
    for (const SelectorItem& item : selector_items_) {
      labels.push_back(item.label);
    }
    AppendItemRows(selector, labels, selector_index_, std::max(1, budget - 1));
    return ftxui::vbox(std::move(selector));
  }

  // Slash/@path completion list. Enter accepts a candidate instead of
  // submitting the editor, so completion can never fire a prompt by accident.
  Element CompletionElement(int visible_rows) {
    Elements rows;
    rows.push_back(ftxui::hbox({
        ftxui::text(completion_request_.kind ==
                            CompletionRequest::Kind::kSlashCommand
                        ? "commands"
                        : "paths") |
            ftxui::bold,
        ftxui::text("  (up/down, Enter, Esc)") | ftxui::dim,
    }));
    std::vector<std::string> labels;
    labels.reserve(completion_items_.size());
    for (const CompletionItem& item : completion_items_) {
      labels.push_back(item.label);
    }
    AppendItemRows(rows, labels, completion_index_,
                   std::max(1, visible_rows - 1));
    return ftxui::vbox(std::move(rows));
  }

  void BuildActiveUpper(Elements& upper, int budget, int width) {
    if (base_.status != pike::session::SessionStatus::kRunning &&
        base_.active_tools.empty()) {
      return;
    }

    int remaining = budget;
    const auto take = [&remaining](int wanted) {
      const int granted = std::clamp(wanted, 0, std::max(0, remaining));
      remaining -= granted;
      return granted;
    };

    if (base_.status == pike::session::SessionStatus::kRunning &&
        !base_.prompt.empty() && take(1) == 1) {
      upper.push_back(ftxui::hbox({
          ftxui::text("run> ") | ftxui::dim,
          ftxui::text(TruncateAscii(OneLine(base_.prompt),
                                    static_cast<std::size_t>(
                                        std::max(1, width - 8)))) |
              ftxui::dim,
      }));
    }

    if (!base_.streaming_reasoning.empty()) {
      const int lines = take(std::min(2, remaining));
      if (lines > 0) {
        const std::vector<std::string> tail = TailLines(
            TailBytes(base_.streaming_reasoning, 16384),
            std::max(1, width - 10), lines);
        upper.push_back(ftxui::hbox({
            ftxui::text("thinking> ") | ftxui::dim,
            LinesElement(tail) | ftxui::dim,
        }));
      }
    }

    if (!base_.streaming_text.empty()) {
      const int lines = take(std::min(8, remaining));
      if (lines > 0) {
        upper.push_back(ftxui::hbox({
            ftxui::text("streaming> ") | ftxui::dim,
            LinesElement(TailLines(TailBytes(base_.streaming_text, 16384),
                                   std::max(1, width - 11), lines)),
        }));
      }
    }

    const int max_cards = std::min<int>(
        2, static_cast<int>(base_.active_tools.size()));
    for (int i = 0; i < max_cards && remaining > 1; ++i) {
      const pike::session::ActiveToolExecution& tool =
          base_.active_tools[base_.active_tools.size() - 1 -
                             static_cast<std::size_t>(i)];
      const int card_budget = take(std::min(4, remaining));
      if (card_budget < 2) {
        break;
      }
      Elements card;
      card.push_back(ftxui::hbox({
          ftxui::text("tool ") | ftxui::bold,
          ftxui::text(tool.tool_name) | ftxui::bold |
              ftxui::color(ftxui::Color::Yellow),
          ftxui::text(tool.running ? " [running]" : " [done]") | ftxui::dim,
      }));
      card.push_back(ftxui::text(
                         "  " + TruncateAscii(OneLine(tool.arguments_json),
                                              static_cast<std::size_t>(
                                                  std::max(1, width - 6)))) |
                     ftxui::dim);
      const std::string& stream =
          !tool.stdout_tail.empty() ? tool.stdout_tail : tool.stderr_tail;
      if (!stream.empty() && card_budget > 2) {
        const std::vector<std::string> tail = TailLines(
            stream, std::max(1, width - 4), card_budget - 2);
        card.push_back(LinesElement(tail) | ftxui::dim);
      }
      upper.push_back(ftxui::vbox(std::move(card)) | ftxui::border);
    }
  }

  // Multi-line editor view: one row per visual line, a "> " gutter on the
  // first line, and the caret on its own visual line. The visible window is
  // scrolled so the caret stays on screen for long buffers and after resize.
  Element EditorElement(const EditorLayout& layout, int visible_lines) {
    const std::string& text = editor_.text();
    const std::size_t caret = editor_.cursor();
    Elements rows;
    for (int i = 0; i < visible_lines; ++i) {
      const int index = editor_scroll_ + i;
      if (index >= static_cast<int>(layout.lines.size())) {
        break;
      }
      const EditorLine& line = layout.lines[static_cast<std::size_t>(index)];
      const bool caret_here =
          static_cast<std::size_t>(index) == layout.cursor_line;
      const ftxui::Decorator gutter_style =
          line.begin == 0
              ? (ftxui::bold | ftxui::color(ftxui::Color::Cyan))
              : ftxui::dim;

      const std::string before =
          caret_here ? text.substr(line.begin, caret - line.begin)
                     : text.substr(line.begin, line.end - line.begin);
      Elements cells;
      cells.push_back(ftxui::text(line.begin == 0 ? "> " : "  ") |
                      gutter_style);
      cells.push_back(ftxui::text(before));
      if (caret_here) {
        std::size_t next = caret;
        std::string at{" "};
        if (caret < text.size() && text[caret] != '\n') {
          next = NextCodepoint(text, caret);
          at = text.substr(caret, next - caret);
        }
        cells.push_back(ftxui::focusCursorBar(ftxui::text(at)));
        if (next < line.end) {
          cells.push_back(ftxui::text(text.substr(next, line.end - next)));
        }
      }
      rows.push_back(ftxui::hbox(std::move(cells)));
    }
    return ftxui::vbox(std::move(rows)) |
           ftxui::size(ftxui::HEIGHT, ftxui::EQUAL, visible_lines);
  }

  Element StatusElement(int /*width*/) {
    std::string status = "pike";
    const std::string model =
        config_.model.empty()
            ? (provider_ == "mock" ? "mock" : "(default)")
            : config_.model;
    status += "  model=" + model;
    status += "  session=" + ShortSessionId(base_.session_id);
    status += "  " + StatusName(base_.status);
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
      if (!base_.recovery.error_code.empty()) {
        status += " (" + base_.recovery.error_code + ")";
      }
    }
    if (!status_message_.empty()) {
      status += "  |  " + status_message_;
    }
    return ftxui::text(OneLine(status)) | ftxui::dim |
           ftxui::size(ftxui::HEIGHT, ftxui::EQUAL, 1);
  }

  void OnResize() {
    renderer_.SetWidth(TerminalColumns(STDOUT_FILENO));
    RenderActive();
  }

  // ---- Input ------------------------------------------------------------

  void OnInput() {
    char buffer[4096];
    const ssize_t bytes = ::read(STDIN_FILENO, buffer, sizeof(buffer));
    if (bytes > 0) {
      for (const InputEvent& event : input_parser_.Feed(
               std::string_view(buffer, static_cast<std::size_t>(bytes)))) {
        OnKey(event);
        if (exit_requested_) {
          return;
        }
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

  void OnKey(const InputEvent& event) {
    if (event.key == Key::kCtrlC) {
      if (base_.status == pike::session::SessionStatus::kRunning) {
        InterruptRun();
      } else if (overlay_ != Overlay::kNone) {
        CloseOverlay();
        RenderActive();
      } else if (!editor_.empty()) {
        ClearEditor();
        status_message_ = "input cleared";
        RenderActive();
      } else {
        status_message_ = "Ctrl+D exits";
        RenderActive();
      }
      return;
    }

    if (overlay_ != Overlay::kNone && HandleOverlayKey(event)) {
      return;
    }

    switch (event.key) {
      case Key::kCtrlC:
        return;  // handled above
      case Key::kEnter:
        SubmitEditor();
        return;
      case Key::kNewline:
        editor_.InsertNewline();
        AfterEditorEdit();
        return;
      case Key::kTab:
        RefreshCompletion(/*allow_exact=*/true);
        RenderActive();
        return;
      case Key::kAltEnter:
        AdmitFollowUp();
        return;
      case Key::kEscape:
        if (base_.status == pike::session::SessionStatus::kRunning) {
          InterruptRun();
        }
        return;
      case Key::kCtrlD:
        if (editor_.empty()) {
          RequestExit(0);
        } else {
          editor_.DeleteAtCursor();
          AfterEditorEdit();
        }
        return;
      case Key::kCtrlL:
        renderer_.ClearScreen();
        RenderActive();
        return;
      case Key::kBackspace:
        editor_.Backspace();
        AfterEditorEdit();
        return;
      case Key::kDelete:
        editor_.DeleteAtCursor();
        AfterEditorEdit();
        return;
      case Key::kLeft:
        editor_.MoveLeft();
        AfterEditorEdit();
        return;
      case Key::kRight:
        editor_.MoveRight();
        AfterEditorEdit();
        return;
      case Key::kHome:
        editor_.MoveHome();
        AfterEditorEdit();
        return;
      case Key::kEnd:
        editor_.MoveEnd();
        AfterEditorEdit();
        return;
      case Key::kCtrlU:
        editor_.EraseToLineStart();
        AfterEditorEdit();
        return;
      case Key::kCtrlW:
        editor_.ErasePreviousWord();
        AfterEditorEdit();
        return;
      case Key::kUp:
        // Up recalls history from the first visual line and otherwise moves
        // the caret between wrapped/literal lines. Both behaviours are keyed
        // off the same deterministic layout, so they never fight.
        if (editor_.AtFirstVisualLine(editor_wrap_width_)) {
          const std::optional<std::string> recalled =
              HistoryPrevious(history_, history_cursor_, editor_.text());
          if (recalled.has_value()) {
            editor_.SetText(*recalled, kEditorEnd);
            RenderActive();
          }
          return;
        }
        editor_.MoveUp(editor_wrap_width_);
        AfterEditorEdit();
        return;
      case Key::kDown:
        // Down walks back to the draft from the last visual line.
        if (editor_.AtLastVisualLine(editor_wrap_width_)) {
          const std::optional<std::string> recalled =
              HistoryNext(history_, history_cursor_, editor_.text());
          if (recalled.has_value()) {
            editor_.SetText(*recalled, kEditorEnd);
            RenderActive();
          }
          return;
        }
        editor_.MoveDown(editor_wrap_width_);
        AfterEditorEdit();
        return;
      case Key::kText:
        editor_.InsertText(event.text);
        AfterEditorEdit();
        return;
    }
  }

  // Renders after an editor mutation and re-derives the completion overlay
  // from the new caret context.
  void AfterEditorEdit() {
    RefreshCompletion(/*allow_exact=*/false);
    RenderActive();
  }

  void ClearEditor() {
    editor_.Clear();
    editor_scroll_ = 0;
    ResetHistoryCursor(history_cursor_, history_);
    CloseCompletion();
  }

  void CloseOverlay() {
    overlay_ = Overlay::kNone;
    completion_items_.clear();
    completion_index_ = 0;
    completion_request_ = CompletionRequest{};
  }

  void CloseCompletion() {
    if (overlay_ != Overlay::kComplete) {
      return;
    }
    CloseOverlay();
  }

  // Recomputes the completion overlay from the caret context. `allow_exact`
  // keeps an exact-match candidate visible (Tab), which is how a directory is
  // expanded into its children.
  void RefreshCompletion(bool allow_exact) {
    if (overlay_ == Overlay::kModel || overlay_ == Overlay::kSession) {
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
            : CompleteFilePaths(request->token, workspace_root_,
                                completion_limits_);
    if (items.empty()) {
      CloseCompletion();
      return;
    }
    // Only surface completions that actually change the token; a fully typed
    // command or path must leave Enter free to submit the prompt.
    if (!allow_exact &&
        std::none_of(items.begin(), items.end(),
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
    if (completion_items_.empty()) {
      return;
    }
    const std::size_t count = completion_items_.size();
    if (delta < 0) {
      completion_index_ = (completion_index_ + count - 1) % count;
    } else {
      completion_index_ = (completion_index_ + 1) % count;
    }
    RenderActive();
  }

  // Inserts the selected candidate and never submits: accepting a completion
  // is an editor edit, so a stray Enter cannot start a Prompt Run.
  void AcceptCompletion() {
    if (overlay_ != Overlay::kComplete || completion_items_.empty()) {
      return;
    }
    const CompletionItem item = completion_items_[completion_index_];
    std::string text = editor_.text();
    const std::size_t begin =
        std::min(completion_request_.replace_begin, text.size());
    const std::size_t end = std::min(
        std::max(completion_request_.replace_end, begin), text.size());
    const std::string insert =
        completion_request_.kind == CompletionRequest::Kind::kFilePath
            ? "@" + item.insert
            : item.insert;
    text.replace(begin, end - begin, insert);
    editor_.SetText(std::move(text), begin + insert.size());
    CloseOverlay();
    // A directory re-opens on its children; a complete file/command stays
    // closed.
    RefreshCompletion(/*allow_exact=*/false);
    RenderActive();
  }

  // Alt+Enter queues Follow-Up work while a run is active; at idle it starts
  // a run just like Enter. Slash commands and !shell keep their ordinary
  // idle-only behavior through the same editor admission path.
  void AdmitFollowUp() {
    SubmitEditorPrompt(pike::session::PromptDelivery::kFollowUp);
  }

  void SubmitEditor() {
    SubmitEditorPrompt(pike::session::PromptDelivery::kSteer);
  }

  void SubmitEditorPrompt(pike::session::PromptDelivery delivery) {
    const std::string line = TrimAscii(editor_.text());
    if (line.empty()) {
      return;
    }
    if (line.front() == '/') {
      HandleSlash(line);
      return;
    }
    if (line.front() == '!') {
      HandleShell(line.substr(1));
      return;
    }

    const bool queued =
        base_.status == pike::session::SessionStatus::kRunning;
    ClearEditor();
    status_message_ =
        queued
            ? (delivery == pike::session::PromptDelivery::kFollowUp
                   ? "follow-up queued"
                   : "steering queued")
            : std::string{};
    // A run that ends aborted during Submit has already rendered its distinct
    // dim line and "aborted" status through the RunFinished patch; the raw
    // layer-0 kCancelled error must not overwrite that with an error status
    // line (ADR-0007).
    const std::uint64_t prompt_runs_before = base_.prompt_runs;
    auto submitted = coordinator_->Submit(
        pike::session::SessionCommand{pike::session::SubmitPrompt{
            .prompt = line, .delivery = delivery}});
    if (!submitted.has_value()) {
      editor_.SetText(line, kEditorEnd);
      const bool run_ended_aborted =
          base_.prompt_runs == prompt_runs_before + 1 &&
          base_.last_outcome == pike::session::RunOutcome::kAborted;
      if (!run_ended_aborted) {
        status_message_ = ResultMessage(submitted.error());
      }
      RefreshCompletion(/*allow_exact=*/false);
      RenderActive();
      return;
    }
    // Only successfully admitted prompts enter the process-local history.
    history_.Add(line);
    ResetHistoryCursor(history_cursor_, history_);
  }

  void HandleSlash(const std::string& line) {
    const std::size_t space = line.find(' ');
    const std::string command =
        space == std::string::npos ? line : line.substr(0, space);
    const std::string argument =
        space == std::string::npos ? std::string{} : TrimAscii(line.substr(space + 1));
    if (command == "/exit" || command == "/quit") {
      RequestExit(0);
      return;
    }
    if (command == "/help") {
      status_message_ = "/model /session /compact /clear /exit  |  !command";
      ClearEditor();
      RenderActive();
      return;
    }
    if (base_.status == pike::session::SessionStatus::kRunning) {
      status_message_ = "a run is active; Esc/Ctrl+C interrupts";
      RenderActive();
      return;
    }
    if (command == "/model") {
      if (argument.empty()) {
        OpenModelSelector();
      } else {
        SelectModel(argument);
      }
      ClearEditor();
      return;
    }
    if (command == "/session") {
      if (argument.empty()) {
        OpenSessionSelector();
      } else {
        SwitchSession(argument);
      }
      ClearEditor();
      return;
    }
    if (command == "/compact") {
      auto submitted = coordinator_->Submit(
          pike::session::SessionCommand{
              pike::session::CompactSession{.instructions = argument}});
      if (!submitted.has_value()) {
        status_message_ = ResultMessage(submitted.error());
      } else {
        status_message_ = "compaction boundary recorded";
      }
      ClearEditor();
      RenderActive();
      return;
    }
    if (command == "/clear") {
      ClearEditor();
      (void)coordinator_->Submit(
          pike::session::SessionCommand{pike::session::CloseSession{}});
      StartNewSession();
      return;
    }
    status_message_ = "unknown command " + command;
    ClearEditor();
    RenderActive();
  }

  void HandleShell(std::string command) {
    command = TrimAscii(command);
    if (command.empty()) {
      status_message_ = "usage: !<shell command>";
      RenderActive();
      return;
    }
    if (base_.status != pike::session::SessionStatus::kIdle) {
      status_message_ = "a run is active; Esc/Ctrl+C interrupts";
      RenderActive();
      return;
    }
    ClearEditor();
    status_message_ = "running shell command";
    auto submitted = coordinator_->Submit(pike::session::SessionCommand{
        pike::session::RunUserBash{.command = std::move(command)}});
    if (!submitted.has_value()) {
      status_message_ = ResultMessage(submitted.error());
    } else {
      status_message_ = "shell command finished";
    }
    RenderActive();
  }

  void InterruptRun() {
    status_message_ = "stopping";
    auto submitted = coordinator_->Submit(
        pike::session::SessionCommand{pike::session::InterruptRun{}});
    if (!submitted.has_value()) {
      status_message_ = ResultMessage(submitted.error());
    }
    RenderActive();
    // A tool may still be inside ProcDriver's exec-confirmation pump when the
    // keystroke arrives, before it is registered for cancellation. Retry for a
    // bounded window so interrupt admission cannot be lost in that gap.
    if (base_.status == pike::session::SessionStatus::kRunning &&
        interrupt_retries_ < 50) {
      ++interrupt_retries_;
      (void)loop_.ScheduleTimerAfter(pike::EventLoop::Milliseconds{10},
                                     [this]() {
                                       if (!exit_requested_ &&
                                           base_.status ==
                                               pike::session::SessionStatus::
                                                   kRunning) {
                                         InterruptRun();
                                       }
                                     });
    }
  }

  void OpenModelSelector() {
    overlay_ = Overlay::kModel;
    selector_items_.clear();
    selector_index_ = 0;
    for (const std::string& model : model_ids_) {
      if (model.empty()) {
        continue;
      }
      selector_items_.push_back(SelectorItem{.label = model, .value = model});
    }
    if (selector_items_.empty()) {
      selector_items_.push_back(
          SelectorItem{.label = "mock (built-in)", .value = "mock"});
    }
    for (std::size_t i = 0; i < selector_items_.size(); ++i) {
      if (selector_items_[i].value == config_.model) {
        selector_index_ = i;
        break;
      }
    }
    RenderActive();
  }

  void SelectModel(const std::string& model) {
    auto submitted = coordinator_->Submit(
        pike::session::SessionCommand{pike::session::SwitchModel{.model = model}});
    if (!submitted.has_value()) {
      status_message_ = ResultMessage(submitted.error());
    } else {
      config_.model = model == "mock" ? std::string{} : model;
      status_message_ = "model=" + model;
    }
    overlay_ = Overlay::kNone;
    RenderActive();
  }

  void OpenSessionSelector() {
    overlay_ = Overlay::kSession;
    selector_items_.clear();
    selector_index_ = 0;
    selector_items_.push_back(
        SelectorItem{.label = "+ new session", .value = "@new"});
    auto sessions = pike::session::ListPersistedSessions(journal_path_);
    if (!sessions.has_value()) {
      status_message_ = ResultMessage(sessions.error());
    } else {
      for (const pike::session::SessionSummary& session : *sessions) {
        const std::string title =
            session.title.empty() ? "(untitled)" : session.title;
        selector_items_.push_back(SelectorItem{
            .label = ShortSessionId(session.session_id) + "  " + title +
                     "  [" + std::to_string(session.record_count) + "]",
            .value = session.session_id,
        });
        if (session.session_id == base_.session_id) {
          selector_index_ = selector_items_.size() - 1;
        }
      }
    }
    RenderActive();
  }

  // Returns true when the overlay consumed the key. Completing lets ordinary
  // editing keys fall through so the candidate list refines as you type.
  bool HandleOverlayKey(const InputEvent& event) {
    if (overlay_ == Overlay::kComplete) {
      switch (event.key) {
        case Key::kUp:
          MoveCompletion(-1);
          return true;
        case Key::kDown:
          MoveCompletion(1);
          return true;
        case Key::kEnter:
          AcceptCompletion();
          return true;
        case Key::kEscape:
          CloseCompletion();
          RenderActive();
          return true;
        case Key::kTab:
          RefreshCompletion(/*allow_exact=*/true);
          RenderActive();
          return true;
        default:
          return false;
      }
    }

    switch (event.key) {
      case Key::kEscape:
        overlay_ = Overlay::kNone;
        RenderActive();
        return true;
      case Key::kUp:
        if (!selector_items_.empty()) {
          selector_index_ = (selector_index_ + selector_items_.size() - 1) %
                            selector_items_.size();
          RenderActive();
        }
        return true;
      case Key::kDown:
        if (!selector_items_.empty()) {
          selector_index_ =
              (selector_index_ + 1) % selector_items_.size();
          RenderActive();
        }
        return true;
      case Key::kEnter: {
        if (selector_items_.empty()) {
          overlay_ = Overlay::kNone;
          RenderActive();
          return true;
        }
        const SelectorItem selected = selector_items_[selector_index_];
        if (overlay_ == Overlay::kModel) {
          overlay_ = Overlay::kNone;
          SelectModel(selected.value);
        } else {
          overlay_ = Overlay::kNone;
          if (selected.value == "@new") {
            StartNewSession();
          } else if (selected.value != base_.session_id) {
            SwitchSession(selected.value);
          } else {
            status_message_ = "session unchanged";
            RenderActive();
          }
        }
        return true;
      }
      default:
        // Model/session selectors are modal.
        return true;
    }
  }

  void SwitchSession(const std::string& session_id) {
    status_message_ = "session " + ShortSessionId(session_id);
    OpenCoordinator(pike::session::SessionOpenSpec::Resume(session_id),
                    /*clear_screen=*/true);
  }

  void StartNewSession() {
    status_message_ = "new session";
    OpenCoordinator(pike::session::SessionOpenSpec::New("pike tui"),
                    /*clear_screen=*/true);
  }

  void RequestExit(int code) {
    if (exit_requested_) {
      return;
    }
    exit_requested_ = true;
    exit_code_ = code;
    if (lifetime_op_ != 0) {
      loop_.Complete(lifetime_op_);
    }
  }

  pike::EventLoop& loop_;
  pike::ai::ProviderAdapter& adapter_;
  pike::tools::ToolPipeline& pipeline_;
  pike::session::SessionCoordinator::Config config_;
  // Journal path override the active session was opened with (empty =
  // default resolution); reused for switching and listing only.
  std::string journal_path_;
  std::vector<std::string> model_ids_;
  std::string provider_;
  // Workspace root the built-in tools run inside; also bounds @path
  // completion traversal so the editor never scans outside it.
  std::string workspace_root_;
  TerminalRenderer& renderer_;

  std::unique_ptr<pike::session::SessionCoordinator> coordinator_{};
  pike::session::ReadModelSubscription subscription_{};
  pike::session::ReadModelBase base_{};
  std::set<std::string> committed_{};

  PromptEditor editor_{};
  InputHistory history_{};
  HistoryCursor history_cursor_{};
  int editor_scroll_{0};
  // Display columns available to the editor body, refreshed on every render
  // and reused by the key handler for visual-line motion and history edges.
  int editor_wrap_width_{78};
  std::string status_message_{};
  std::string pending_prompt_{};

  Overlay overlay_{Overlay::kNone};
  std::vector<SelectorItem> selector_items_{};
  std::size_t selector_index_{0};
  CompletionRequest completion_request_{};
  std::vector<CompletionItem> completion_items_{};
  std::size_t completion_index_{0};
  FileSearchLimits completion_limits_{};

  TerminalInputParser input_parser_{};
  pike::OpId lifetime_op_{0};
  int interrupt_retries_{0};
  bool exit_requested_{false};
  int exit_code_{0};
};

}  // namespace

int RunTui(const TuiOptions& options) {
  pike::EventLoop loop;

  auto provider = pike::frontend::BuildProvider(loop);
  if (!provider.has_value()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(provider.error()).c_str());
    return 2;
  }

  auto workspace = pike::frontend::ResolveWorkspaceRoot();
  if (!workspace.has_value()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(workspace.error()).c_str());
    return 2;
  }

  auto mcp_config = pike::tools::LoadMcpConfig();
  if (!mcp_config.has_value()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(mcp_config.error()).c_str());
    return 2;
  }
  auto mcp = pike::frontend::StartMcpServers(
      loop, provider->transport, *mcp_config,
      [](std::string_view server_name, std::string_view url) {
        std::fprintf(stderr,
                     "MCP server '%.*s' requires OAuth authorization; open:\n"
                     "%.*s\n",
                     static_cast<int>(server_name.size()), server_name.data(),
                     static_cast<int>(url.size()), url.data());
      });
  if (!mcp.has_value()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(mcp.error()).c_str());
    return 2;
  }

  std::string workspace_root = std::move(*workspace);
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace_root}};
  const pike::Status registered =
      pike::frontend::RegisterMcpClients(pipeline, *mcp);
  if (!registered.has_value()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(registered.error()).c_str());
    return 2;
  }

  // Session lifecycle (journal path resolution, journal open, history
  // create/load/fork) happens inside pike_session; the TUI only receives a
  // coordinator plus the path override to reuse for switching/listing
  // (ADR-0004).
  const pike::session::SessionOpenSpec open_spec{
      .title = "pike tui",
      .resume_session_id = options.resume_session_id,
      .fork_record_id = options.fork_record_id,
  };
  pike::session::SessionCoordinator::Config coordinator_config{
      .system_prompt =
          pike::frontend::BuildSystemPrompt(pike::frontend::HasMcpTools(*mcp)),
      .model = provider->model,
  };
  auto coordinator = pike::session::SessionCoordinator::Open(
      loop, *provider->adapter, pipeline, coordinator_config, open_spec);
  if (!coordinator.has_value()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(coordinator.error()).c_str());
    return 2;
  }

  auto raw = RawTerminal::Enable();
  if (!raw.has_value()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(raw.error()).c_str());
    return 2;
  }

  TerminalRenderer renderer{STDOUT_FILENO};
  renderer.SetWidth(TerminalColumns(STDOUT_FILENO));
  {
    TuiApp app{loop,
               *provider->adapter,
               pipeline,
               std::move(*coordinator),
               std::move(coordinator_config),
               open_spec.journal_path,
               std::move(provider->model_ids),
               std::move(provider->provider),
               std::move(workspace_root),
               renderer};
    app.SetInitialPrompt(options.initial_prompt);
    return app.Run();
  }
}

}  // namespace pike::tui
