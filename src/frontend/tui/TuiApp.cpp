#include "pike/tui/TuiApp.hpp"

#include "pike/ai/AnthropicAdapter.hpp"
#include "pike/ai/Catalog.hpp"
#include "pike/ai/HttpTransport.hpp"
#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/OpenAiCompatAdapter.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/session/ConversationHistory.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/JournalWriter.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHttpClient.hpp"
#include "pike/tools/McpStdioClient.hpp"
#include "pike/tools/ToolPipeline.hpp"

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

std::size_t PreviousCodepoint(std::string_view text, std::size_t index) {
  if (index == 0) {
    return 0;
  }
  --index;
  while (index > 0 &&
         (static_cast<unsigned char>(text[index]) & 0xC0) == 0x80) {
    --index;
  }
  return index;
}

std::size_t NextCodepoint(std::string_view text, std::size_t index) {
  if (index >= text.size()) {
    return text.size();
  }
  ++index;
  while (index < text.size() &&
         (static_cast<unsigned char>(text[index]) & 0xC0) == 0x80) {
    ++index;
  }
  return index;
}

struct EditorView {
  std::string before{};
  std::string at{" "};
  std::string after{};
};

EditorView WindowedEditor(std::string_view text, std::size_t cursor,
                          int available_width) {
  EditorView view;
  if (available_width < 1) {
    available_width = 1;
  }
  cursor = std::min(cursor, text.size());
  const std::size_t at_end = NextCodepoint(text, cursor);
  const std::string at_text =
      cursor < text.size() ? std::string{text.substr(cursor, at_end - cursor)}
                           : std::string{" "};
  const int at_width = std::max(1, ftxui::string_width(at_text));

  if (ftxui::string_width(text) + 1 <= available_width && cursor < text.size()) {
    view.before = std::string{text.substr(0, cursor)};
    view.at = at_text;
    view.after = std::string{text.substr(at_end)};
    return view;
  }
  if (cursor >= text.size() && ftxui::string_width(text) < available_width) {
    view.before = std::string{text};
    view.at = " ";
    view.after.clear();
    return view;
  }

  // Slide a one-line window so the cursor is always visible.
  std::size_t start = cursor;
  int before_width = 0;
  while (start > 0) {
    const std::size_t previous = PreviousCodepoint(text, start);
    const int width =
        ftxui::string_width(text.substr(previous, start - previous));
    if (before_width + width + at_width > available_width) {
      break;
    }
    before_width += width;
    start = previous;
  }

  std::size_t end = at_end;
  int total_width = before_width + at_width;
  while (end < text.size()) {
    const std::size_t next = NextCodepoint(text, end);
    const int width =
        ftxui::string_width(text.substr(end, next - end));
    if (total_width + width > available_width) {
      break;
    }
    total_width += width;
    end = next;
  }

  view.before = std::string{text.substr(start, cursor - start)};
  view.at = at_text;
  view.after = cursor < text.size()
                   ? std::string{text.substr(at_end, end - at_end)}
                   : std::string{};
  return view;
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

// ---- Provider construction ---------------------------------------------

struct ProviderBundle {
  std::optional<pike::ai::HttpTransport> transport{};
  std::unique_ptr<pike::ai::ProviderAdapter> adapter{};
  std::string model{};
  std::string provider{};
  std::vector<std::string> model_ids{};
};

pike::Result<ProviderBundle> BuildProvider(pike::EventLoop& loop) {
  ProviderBundle bundle;
  const char* provider_env = std::getenv("PIKE_PROVIDER");
  const std::string_view provider =
      provider_env != nullptr ? std::string_view{provider_env}
                              : std::string_view{};
  bundle.provider = std::string{provider};

  if (provider == "mock") {
    auto script = pike::ai::MockScriptFromEnv();
    if (!script.has_value()) {
      return std::unexpected(script.error());
    }
    bundle.adapter = std::make_unique<pike::ai::MockAdapter>(std::move(*script));
    bundle.model_ids.push_back("mock");
    return bundle;
  }

  if (provider == "openai") {
    auto catalog = pike::ai::LoadCatalog();
    if (!catalog.has_value()) {
      return std::unexpected(catalog.error());
    }
    const pike::ai::ModelEndpoint* endpoint =
        pike::ai::ResolveEndpoint(*catalog, {});
    if (endpoint == nullptr) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "PIKE_PROVIDER=openai but no model endpoint is configured (set "
          "PIKE_BASE_URL or add entries to $XDG_CONFIG_HOME/pike/models.json)");
    }
    bundle.model = endpoint->id;
    for (const pike::ai::ModelEndpoint& model : catalog->models) {
      bundle.model_ids.push_back(model.id);
    }
    auto created = pike::ai::OpenAiCompatAdapter::Create(
        loop, {.base_url = endpoint->base_url,
               .api_key = endpoint->api_key,
               .router = endpoint->router});
    if (!created.has_value()) {
      return std::unexpected(created.error());
    }
    bundle.adapter =
        std::make_unique<pike::ai::OpenAiCompatAdapter>(std::move(*created));
    return bundle;
  }

  if (provider == "anthropic") {
    const char* key = std::getenv("PIKE_API_KEY");
    if (key == nullptr || *key == '\0') {
      key = std::getenv("ANTHROPIC_API_KEY");
    }
    if (key == nullptr || *key == '\0') {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "PIKE_PROVIDER=anthropic requires PIKE_API_KEY or "
                        "ANTHROPIC_API_KEY");
    }
    const char* model_env = std::getenv("PIKE_MODEL");
    if (model_env == nullptr || *model_env == '\0') {
      model_env = std::getenv("ANTHROPIC_MODEL");
    }
    if (model_env == nullptr || *model_env == '\0') {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "PIKE_PROVIDER=anthropic requires PIKE_MODEL or "
                        "ANTHROPIC_MODEL");
    }
    bundle.model = model_env;
    bundle.model_ids.push_back(bundle.model);

    pike::ai::AnthropicAdapter::Config config;
    config.api_key = key;
    if (const char* base = std::getenv("PIKE_BASE_URL");
        base != nullptr && *base != '\0') {
      config.base_url = base;
    } else if (const char* base = std::getenv("ANTHROPIC_BASE_URL");
               base != nullptr && *base != '\0') {
      config.base_url = base;
    }
    auto transport = pike::ai::HttpTransport::Create(loop);
    if (!transport.has_value()) {
      return std::unexpected(transport.error());
    }
    bundle.transport.emplace(std::move(*transport));
    bundle.adapter = std::make_unique<pike::ai::AnthropicAdapter>(
        loop, *bundle.transport, std::move(config));
    return bundle;
  }

  if (provider.empty()) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "interactive mode requires PIKE_PROVIDER to select an adapter "
        "(this build supports: mock, openai, anthropic)");
  }
  return pike::Fail(pike::ErrorCode::kInvalidArgument,
                    "unsupported PIKE_PROVIDER '" + std::string{provider} +
                        "' (this build supports: mock, openai, anthropic)");
}

pike::Result<std::string> ResolveWorkspaceRoot() {
  if (const char* env = std::getenv("PIKE_WORKSPACE");
      env != nullptr && env[0] != '\0') {
    return std::string{env};
  }
  char cwd[PATH_MAX];
  if (::getcwd(cwd, sizeof(cwd)) == nullptr) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      std::string{"cannot resolve the working directory: "} +
                          std::strerror(errno));
  }
  return std::string{cwd};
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
        fd_, EPOLLIN, [this, fd = fd_, callback = std::move(on_resize)](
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
  TuiApp(pike::EventLoop& loop, pike::ai::ProviderAdapter& adapter,
         pike::tools::ToolPipeline& pipeline, pike::session::JournalWriter& journal,
         std::unique_ptr<pike::session::ConversationHistory> history,
         pike::session::SessionCoordinator::Config config,
         std::vector<std::string> model_ids, std::string provider,
         std::string fork_record_id, TerminalRenderer& renderer)
      : loop_(loop),
        adapter_(adapter),
        pipeline_(pipeline),
        journal_(journal),
        history_(std::move(history)),
        config_(std::move(config)),
        model_ids_(std::move(model_ids)),
        provider_(std::move(provider)),
        fork_record_id_(std::move(fork_record_id)),
        renderer_(renderer) {}

  void SetInitialPrompt(std::string prompt) {
    editor_ = std::move(prompt);
    editor_cursor_ = editor_.size();
  }

  int Run() {
    status_message_ = "type a prompt  |  !shell  |  /model /session /compact /clear  |  Ctrl+D exits";
    StartCoordinator();
    if (!fork_record_id_.empty()) {
      auto forked = coordinator_->Submit(pike::session::SessionCommand{
          pike::session::SwitchBranch{.record_id = fork_record_id_}});
      if (!forked.has_value()) {
        renderer_.Finish();
        std::fprintf(stderr, "%s\n", pike::FormatError(forked.error()).c_str());
        return 2;
      }
    }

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

  enum class Overlay : std::uint8_t { kNone = 0, kModel, kSession };

  void StartCoordinator() {
    coordinator_ = std::make_unique<pike::session::SessionCoordinator>(
        loop_, adapter_, pipeline_, *history_, config_);
    base_ = coordinator_->Snapshot();
    committed_.clear();
    pending_prompt_.clear();
  }

  void StartSession(
      std::unique_ptr<pike::session::ConversationHistory> history,
      bool clear_screen) {
    coordinator_.reset();
    subscription_ = pike::session::ReadModelSubscription{};
    history_ = std::move(history);
    base_ = {};
    committed_.clear();
    pending_prompt_.clear();
    interrupt_retries_ = 0;
    if (clear_screen) {
      renderer_.ClearScreen();
    }
    coordinator_ = std::make_unique<pike::session::SessionCoordinator>(
        loop_, adapter_, pipeline_, *history_, config_);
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
    // A run that aborts before its first record (e.g. adapter failure) still
    // leaves a finalized user prompt that belongs in scrollback exactly once.
    if (finished != nullptr && !pending_prompt_.empty()) {
      blocks.push_back(UserPromptBlock(pending_prompt_));
      pending_prompt_.clear();
    }
    if (finished != nullptr && !finished->success &&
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
              blocks.push_back(RecordBlock(payload.record));
            }
          } else if constexpr (std::is_same_v<T, pike::session::ToolCompleted>) {
            if (committed_.insert(payload.record_id).second) {
              blocks.push_back(RecordBlock(payload.record));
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
            if (payload.success) {
              status_message_ = "ready";
            } else {
              status_message_ =
                  payload.error_code + ": " + payload.error_message;
              blocks.push_back(ErrorBlock(payload.error_code,
                                          payload.error_message));
            }
          } else if constexpr (std::is_same_v<T, pike::session::SessionClosed>) {
            status_message_ = "session closed";
          } else if constexpr (std::is_same_v<T, pike::session::ToolStarted>) {
            status_message_ = "tool " + payload.tool.tool_name + " running";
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
      blocks.push_back(RecordBlock(found->record));
    }
  }

  void CommitAndRender(const std::vector<Element>& blocks) {
    if (!blocks.empty()) {
      renderer_.CommitBlocks(blocks);
    }
    RenderActive();
  }

  Element RecordBlock(const pike::session::ConversationRecord& record) {
    return std::visit(
        [this](const auto& value) -> Element {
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
          }
        },
        record);
  }

  Element UserPromptBlock(std::string_view text) {
    return ftxui::hbox({
        ftxui::text("you> ") | ftxui::bold |
            ftxui::color(ftxui::Color::Cyan),
        ftxui::paragraph(text) | ftxui::flex,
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
        ftxui::paragraph(shell.command) | ftxui::flex,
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

  Element BranchSeparator(std::string_view cursor) {
    return ftxui::text("--- branch " + ShortSessionId(cursor) + " ---") |
           ftxui::dim;
  }

  // ---- Active bottom region --------------------------------------------

  void RenderActive() {
    const int width = renderer_.width();
    const int rows = TerminalRows(STDOUT_FILENO);
    const int budget = std::max(1, rows - 2);

    Elements upper;
    Element editor = EmptyEditor();

    if (overlay_ != Overlay::kNone) {
      Elements selector;
      selector.push_back(ftxui::hbox({
          ftxui::text(overlay_ == Overlay::kModel ? "Select model"
                                                  : "Select session") |
              ftxui::bold,
          ftxui::text("  (up/down, Enter, Esc)") | ftxui::dim,
      }));
      const int visible_rows = std::max(1, budget - 1);
      const int count = static_cast<int>(selector_items_.size());
      int start = 0;
      if (count > visible_rows) {
        start = std::clamp(static_cast<int>(selector_index_) - visible_rows / 2,
                           0, count - visible_rows);
      }
      const int end = std::min(count, start + visible_rows);
      if (count == 0) {
        selector.push_back(ftxui::text("(none)") | ftxui::dim);
      }
      for (int i = start; i < end; ++i) {
        const bool selected = static_cast<std::size_t>(i) == selector_index_;
        Element line = ftxui::text(
            std::string{selected ? "> " : "  "} + selector_items_[i].label);
        if (selected) {
          line = line | ftxui::inverted;
        }
        selector.push_back(line);
      }
      upper = std::move(selector);
      editor = ftxui::text("") | ftxui::dim;
    } else {
      BuildActiveUpper(upper, budget, width);
      editor = EditorElement(width);
    }

    Elements rows_elements;
    if (!upper.empty()) {
      rows_elements.push_back(ftxui::vbox(std::move(upper)) |
                              ftxui::size(ftxui::HEIGHT, ftxui::LESS_THAN,
                                          budget));
    }
    rows_elements.push_back(editor);
    rows_elements.push_back(StatusElement(width));
    renderer_.Render(ftxui::vbox(std::move(rows_elements)));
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

  Element EmptyEditor() {
    return ftxui::text("> ") | ftxui::color(ftxui::Color::Cyan);
  }

  Element EditorElement(int width) {
    const int available = std::max(1, width - 2);
    const EditorView view =
        WindowedEditor(editor_, editor_cursor_, available);
    Element caret = ftxui::focusCursorBar(ftxui::text(view.at));
    return ftxui::hbox({
               ftxui::text("> ") | ftxui::bold |
                   ftxui::color(ftxui::Color::Cyan),
               ftxui::text(view.before),
               std::move(caret),
               ftxui::text(view.after),
           }) |
           ftxui::size(ftxui::HEIGHT, ftxui::EQUAL, 1);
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
      } else if (!editor_.empty()) {
        editor_.clear();
        editor_cursor_ = 0;
        status_message_ = "input cleared";
        RenderActive();
      } else {
        status_message_ = "Ctrl+D exits";
        RenderActive();
      }
      return;
    }

    if (overlay_ != Overlay::kNone) {
      OnOverlayKey(event);
      return;
    }

    switch (event.key) {
      case Key::kCtrlC:
        return;  // handled above
      case Key::kEnter:
        SubmitEditor();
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
          EraseAtCursor();
          RenderActive();
        }
        return;
      case Key::kCtrlL:
        renderer_.ClearScreen();
        RenderActive();
        return;
      case Key::kBackspace:
        if (editor_cursor_ > 0) {
          const std::size_t previous =
              PreviousCodepoint(editor_, editor_cursor_);
          editor_.erase(previous, editor_cursor_ - previous);
          editor_cursor_ = previous;
          RenderActive();
        }
        return;
      case Key::kDelete:
        EraseAtCursor();
        RenderActive();
        return;
      case Key::kLeft:
        if (editor_cursor_ > 0) {
          editor_cursor_ = PreviousCodepoint(editor_, editor_cursor_);
          RenderActive();
        }
        return;
      case Key::kRight:
        if (editor_cursor_ < editor_.size()) {
          editor_cursor_ = NextCodepoint(editor_, editor_cursor_);
          RenderActive();
        }
        return;
      case Key::kHome:
        editor_cursor_ = 0;
        RenderActive();
        return;
      case Key::kEnd:
        editor_cursor_ = editor_.size();
        RenderActive();
        return;
      case Key::kCtrlU:
        editor_.clear();
        editor_cursor_ = 0;
        RenderActive();
        return;
      case Key::kCtrlW:
        ErasePreviousWord();
        RenderActive();
        return;
      case Key::kUp:
      case Key::kDown:
        return;
      case Key::kText:
        editor_.insert(editor_cursor_, event.text);
        editor_cursor_ += event.text.size();
        RenderActive();
        return;
    }
  }

  void EraseAtCursor() {
    if (editor_cursor_ >= editor_.size()) {
      return;
    }
    const std::size_t next = NextCodepoint(editor_, editor_cursor_);
    editor_.erase(editor_cursor_, next - editor_cursor_);
  }

  void ErasePreviousWord() {
    std::size_t begin = editor_cursor_;
    while (begin > 0 &&
           (editor_[begin - 1] == ' ' || editor_[begin - 1] == '\t')) {
      --begin;
    }
    while (begin > 0 && editor_[begin - 1] != ' ' &&
           editor_[begin - 1] != '\t') {
      begin = PreviousCodepoint(editor_, begin);
    }
    editor_.erase(begin, editor_cursor_ - begin);
    editor_cursor_ = begin;
  }

  void SubmitEditor() {
    const std::string line = TrimAscii(editor_);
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
    if (base_.status != pike::session::SessionStatus::kIdle) {
      status_message_ = "a run is active; Esc/Ctrl+C interrupts";
      RenderActive();
      return;
    }

    editor_.clear();
    editor_cursor_ = 0;
    status_message_.clear();
    auto submitted = coordinator_->Submit(
        pike::session::SessionCommand{pike::session::SubmitPrompt{line}});
    if (!submitted.has_value()) {
      editor_ = line;
      editor_cursor_ = editor_.size();
      status_message_ = ResultMessage(submitted.error());
      RenderActive();
    }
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
      editor_.clear();
      editor_cursor_ = 0;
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
      editor_.clear();
      editor_cursor_ = 0;
      return;
    }
    if (command == "/session") {
      if (argument.empty()) {
        OpenSessionSelector();
      } else {
        SwitchSession(argument);
      }
      editor_.clear();
      editor_cursor_ = 0;
      return;
    }
    if (command == "/compact") {
      auto submitted = coordinator_->Submit(
          pike::session::SessionCommand{pike::session::CompactSession{}});
      if (!submitted.has_value()) {
        status_message_ = ResultMessage(submitted.error());
      } else {
        status_message_ = "compaction boundary recorded";
      }
      editor_.clear();
      editor_cursor_ = 0;
      RenderActive();
      return;
    }
    if (command == "/clear") {
      editor_.clear();
      editor_cursor_ = 0;
      (void)coordinator_->Submit(
          pike::session::SessionCommand{pike::session::CloseSession{}});
      StartNewSession();
      return;
    }
    status_message_ = "unknown command " + command;
    editor_.clear();
    editor_cursor_ = 0;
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
    editor_.clear();
    editor_cursor_ = 0;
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
    auto sessions = journal_.ListSessions();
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

  void OnOverlayKey(const InputEvent& event) {
    switch (event.key) {
      case Key::kEscape:
      case Key::kCtrlC:
        overlay_ = Overlay::kNone;
        RenderActive();
        return;
      case Key::kUp:
        if (!selector_items_.empty()) {
          selector_index_ = (selector_index_ + selector_items_.size() - 1) %
                            selector_items_.size();
          RenderActive();
        }
        return;
      case Key::kDown:
        if (!selector_items_.empty()) {
          selector_index_ =
              (selector_index_ + 1) % selector_items_.size();
          RenderActive();
        }
        return;
      case Key::kEnter: {
        if (selector_items_.empty()) {
          overlay_ = Overlay::kNone;
          RenderActive();
          return;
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
        return;
      }
      default:
        return;
    }
  }

  void SwitchSession(const std::string& session_id) {
    auto loaded =
        pike::session::ConversationHistory::Load(journal_, session_id);
    if (!loaded.has_value()) {
      status_message_ = ResultMessage(loaded.error());
      RenderActive();
      return;
    }
    status_message_ = "session " + ShortSessionId(session_id);
    StartSession(
        std::make_unique<pike::session::ConversationHistory>(std::move(*loaded)),
        true);
  }

  void StartNewSession() {
    auto created =
        pike::session::ConversationHistory::Create(journal_, "pike tui");
    if (!created.has_value()) {
      status_message_ = ResultMessage(created.error());
      RenderActive();
      return;
    }
    status_message_ = "new session";
    StartSession(
        std::make_unique<pike::session::ConversationHistory>(std::move(*created)),
        true);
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
  pike::session::JournalWriter& journal_;
  std::unique_ptr<pike::session::ConversationHistory> history_;
  pike::session::SessionCoordinator::Config config_;
  std::vector<std::string> model_ids_;
  std::string provider_;
  std::string fork_record_id_;
  TerminalRenderer& renderer_;

  std::unique_ptr<pike::session::SessionCoordinator> coordinator_{};
  pike::session::ReadModelSubscription subscription_{};
  pike::session::ReadModelBase base_{};
  std::set<std::string> committed_{};

  std::string editor_{};
  std::size_t editor_cursor_{0};
  std::string status_message_{};
  std::string pending_prompt_{};

  Overlay overlay_{Overlay::kNone};
  std::vector<SelectorItem> selector_items_{};
  std::size_t selector_index_{0};

  TerminalInputParser input_parser_{};
  pike::OpId lifetime_op_{0};
  int interrupt_retries_{0};
  bool exit_requested_{false};
  int exit_code_{0};
};

}  // namespace

int RunTui(const TuiOptions& options) {
  pike::EventLoop loop;

  auto provider = BuildProvider(loop);
  if (!provider.has_value()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(provider.error()).c_str());
    return 2;
  }

  auto workspace = ResolveWorkspaceRoot();
  if (!workspace.has_value()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(workspace.error()).c_str());
    return 2;
  }

  auto mcp_config = pike::tools::LoadMcpConfig();
  if (!mcp_config.has_value()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(mcp_config.error()).c_str());
    return 2;
  }
  std::vector<std::unique_ptr<pike::tools::McpStdioClient>> mcp_stdio_clients;
  std::vector<std::unique_ptr<pike::tools::McpHttpClient>> mcp_http_clients;
  for (const pike::tools::McpServerDefinition& server : mcp_config->servers) {
    if (server.transport == pike::tools::McpTransport::kStdio) {
      auto client = std::make_unique<pike::tools::McpStdioClient>(loop);
      auto started = client->Start(server.stdio);
      if (!started.has_value()) {
        std::fprintf(stderr, "%s\n",
                     pike::FormatError(started.error().ToError()).c_str());
        return 2;
      }
      mcp_stdio_clients.push_back(std::move(client));
      continue;
    }

    if (!provider->transport.has_value()) {
      auto created = pike::ai::HttpTransport::Create(loop);
      if (!created.has_value()) {
        std::fprintf(stderr, "%s\n",
                     pike::FormatError(created.error()).c_str());
        return 2;
      }
      provider->transport.emplace(std::move(*created));
    }
    const std::string server_name = server.http.name;
    auto client = std::make_unique<pike::tools::McpHttpClient>(
        loop, *provider->transport,
        [server_name](std::string_view url) {
          std::fprintf(stderr,
                       "MCP server '%s' requires OAuth authorization; open:\n"
                       "%.*s\n",
                       server_name.c_str(), static_cast<int>(url.size()),
                       url.data());
        });
    auto started = client->Start(server.http);
    if (!started.has_value()) {
      std::fprintf(stderr, "%s\n",
                   pike::FormatError(started.error().ToError()).c_str());
      return 2;
    }
    mcp_http_clients.push_back(std::move(client));
  }

  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = std::move(*workspace)}};
  for (const std::unique_ptr<pike::tools::McpStdioClient>& client :
       mcp_stdio_clients) {
    const pike::Status registered =
        pike::tools::RegisterMcpTools(pipeline, *client);
    if (!registered.has_value()) {
      std::fprintf(stderr, "%s\n",
                   pike::FormatError(registered.error()).c_str());
      return 2;
    }
  }
  for (const std::unique_ptr<pike::tools::McpHttpClient>& client :
       mcp_http_clients) {
    const pike::Status registered =
        pike::tools::RegisterMcpTools(pipeline, *client);
    if (!registered.has_value()) {
      std::fprintf(stderr, "%s\n",
                   pike::FormatError(registered.error()).c_str());
      return 2;
    }
  }

  auto db_path = pike::session::DefaultSessionDatabasePath();
  if (!db_path.has_value()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(db_path.error()).c_str());
    return 2;
  }
  auto journal = pike::session::JournalWriter::Open(*db_path);
  if (!journal.has_value()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(journal.error()).c_str());
    return 2;
  }

  std::unique_ptr<pike::session::ConversationHistory> history;
  if (!options.resume_session_id.empty()) {
    auto loaded = pike::session::ConversationHistory::Load(
        *journal, options.resume_session_id);
    if (!loaded.has_value()) {
      std::fprintf(stderr, "%s\n", pike::FormatError(loaded.error()).c_str());
      return 2;
    }
    history =
        std::make_unique<pike::session::ConversationHistory>(std::move(*loaded));
  } else {
    auto created =
        pike::session::ConversationHistory::Create(*journal, "pike tui");
    if (!created.has_value()) {
      std::fprintf(stderr, "%s\n", pike::FormatError(created.error()).c_str());
      return 2;
    }
    history = std::make_unique<pike::session::ConversationHistory>(
        std::move(*created));
  }

  std::string system_prompt =
      "You are pike, a deterministic coding-agent runtime. You can use the "
      "built-in workspace tools read_file, write_file, edit_file, bash, and "
      "codemode (JavaScript that calls those tools asynchronously).";
  if (!mcp_stdio_clients.empty() || !mcp_http_clients.empty()) {
    system_prompt +=
        " MCP server tools are available under the mcp__<server>__<tool> names.";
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
               *journal,
               std::move(history),
               pike::session::SessionCoordinator::Config{
                   .system_prompt = std::move(system_prompt),
                   .model = provider->model,
               },
               std::move(provider->model_ids),
               std::move(provider->provider),
               std::move(options.fork_record_id),
               renderer};
    app.SetInitialPrompt(options.initial_prompt);
    return app.Run();
  }
}

}  // namespace pike::tui
