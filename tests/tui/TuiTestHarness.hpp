#pragma once

#include "DifferentialRenderer.hpp"
#include "MockProviderEnvironment.hpp"
#include "OverlayController.hpp"
#include "TerminalHost.hpp"
#include "TerminalInput.hpp"
#include "TestUtils.hpp"
#include "TextLayout.hpp"
#include "TuiController.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/tui/TuiApp.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::test {

class FakeTerminalHost : public tui::detail::TerminalHost {
 public:
  std::vector<std::string> clipboard_writes{};
  std::string external_editor_cmd{};
  std::string external_editor_initial{};
  Result<std::string> external_editor_result{std::string{"edited prompt"}};
  std::vector<bool> keep_awake_calls{};
  bool keep_awake_active{false};
  int notify_turn_complete_count{0};
  int suspend_process_count{0};
  std::optional<int> exit_code{};

  Status CopyToClipboard(std::string_view text,
                         const tui::TerminalCapabilities&) override {
    clipboard_writes.emplace_back(text);
    return Ok();
  }

  Result<std::string> EditExternally(std::string_view editor_cmd,
                                     std::string_view initial_text) override {
    external_editor_cmd = editor_cmd;
    external_editor_initial = initial_text;
    return external_editor_result;
  }

  void SetKeepAwake(bool active) override {
    keep_awake_active = active;
    keep_awake_calls.push_back(active);
  }
  void NotifyTurnComplete() override { ++notify_turn_complete_count; }
  void SuspendProcess() override { ++suspend_process_count; }
  void RequestExit(int code) override { exit_code = code; }
};

class FakeClipboardHost final : public FakeTerminalHost {
 public:
  using ClipboardResult = tui::detail::ClipboardReadResult;
  using ReadCallback = std::function<void(ClipboardResult)>;
  bool defer_reads{false};
  int read_calls{0};
  std::vector<ClipboardResult> queued_results{};
  std::vector<ReadCallback> pending_callbacks{};

  void ReadClipboardAsync(ReadCallback callback) override {
    ++read_calls;
    if (defer_reads) {
      pending_callbacks.push_back(std::move(callback));
      return;
    }
    ClipboardResult next;
    if (!queued_results.empty()) {
      next = std::move(queued_results.front());
      queued_results.erase(queued_results.begin());
    }
    if (callback) {
      callback(std::move(next));
    }
  }

  void ResolveNext(ClipboardResult result) {
    REQUIRE(!pending_callbacks.empty());
    auto callback = std::move(pending_callbacks.front());
    pending_callbacks.erase(pending_callbacks.begin());
    if (callback) {
      callback(std::move(result));
    }
  }
};

class RecordingOverlayHost : public tui::detail::OverlayHost {
 public:
  void OnSelectModel(const std::string&) override {}
  void OnSelectDefaultModel(const std::string&, const std::string&) override {}
  void OnSelectThinking(ai::ThinkingLevel) override {}
  void OnSaveDefaultThinking(ai::ThinkingLevel) override {}
  void OnApplyScopedModels(const std::optional<std::vector<std::string>>&,
                           bool) override {}
  void OnCycleSetting(const std::string&) override {}
  void OnPreviewTheme(const std::string&) override {}
  void OnApplyTheme(const std::string&) override {}
  void OnSetModelThinkingLevel(
      const std::string&, const std::string&,
      const std::optional<ai::ThinkingLevel>&) override {}
  void OnSwitchBranch(const tui::detail::BranchSwitchRequest&) override {}
  void OnSetEntryLabel(const std::string&,
                       const std::optional<std::string>&) override {}
  void OnCopyTreeNode(const std::string&) override {}
  void OnForkSession(const std::string&) override {}
  void OnSetProjectTrust(const std::string&) override {}
  void OnMcpSubcommand(const std::string&) override {}
  void OnSessionSelected(const std::string&) override {}
  void OnToggleSessionScope(bool) override {}
  void OnRenameSession(const std::string&, const std::string&, bool) override {}
  void OnDeleteSession(const std::string&, bool) override {}
  void OnAcceptCompletion(const tui::CompletionRequest&,
                          const tui::CompletionItem&, bool) override {}
  void OnRefreshCompletion(bool) override {}
  void OnStatusMessage(std::string message) override {
    status_messages.push_back(std::move(message));
  }
  void OnRequestRender() override { ++render_requests; }

  std::vector<std::string> status_messages{};
  int render_requests{0};
};

template <typename Host = FakeTerminalHost>
struct TuiTestSession {
  explicit TuiTestSession(const tui::TuiOptions& options, int columns = 100,
                          int rows = 24,
                          tui::DifferentialRenderer::OutputSink sink = {})
      : runtime(OpenRuntime(options)),
        renderer(MakeRenderer(columns, rows, std::move(sink))),
        controller(*runtime, renderer, host, options) {}

  std::unique_ptr<frontend::FrontendRuntime> runtime;
  tui::DifferentialRenderer renderer;
  Host host{};
  tui::detail::TuiController controller;

 private:
  static std::unique_ptr<frontend::FrontendRuntime> OpenRuntime(
      const tui::TuiOptions& options) {
    auto opened = frontend::FrontendRuntime::Open(options.runtime);
    REQUIRE(opened.has_value());
    return std::move(*opened);
  }

  static tui::DifferentialRenderer MakeRenderer(
      int columns, int rows, tui::DifferentialRenderer::OutputSink sink) {
    if (!sink) {
      sink = [](std::string_view) {};
    }
    tui::DifferentialRenderer renderer{-1, tui::TuiMode::kFullscreen,
                                       std::move(sink)};
    renderer.SetSize(columns, rows);
    return renderer;
  }
};

inline void TypeText(tui::detail::TuiController& controller,
                     std::string_view text) {
  for (const char c : text) {
    controller.HandleInputEvent(
        tui::InputEvent{.key = tui::Key::kText, .text = std::string(1, c)});
  }
}

inline void PressKey(tui::detail::TuiController& controller, tui::Key key,
                     bool shift = false, bool ctrl = false, bool alt = false) {
  controller.HandleInputEvent(
      tui::InputEvent{.key = key, .shift = shift, .ctrl = ctrl, .alt = alt});
}

struct OverlayDriver {
  tui::detail::OverlayController& overlays;
  const tui::KeybindingsManager& keys;
  const session::ReadModelBase& state;
  tui::detail::OverlayHost& host;

  void Type(std::string_view text) const {
    for (const char c : text) {
      overlays.HandleKey(
          tui::InputEvent{.key = tui::Key::kText, .text = std::string(1, c)},
          keys, state, host);
    }
  }

  void Feed(tui::TerminalInputParser& parser, std::string_view bytes) const {
    for (const auto& event : parser.Feed(bytes)) {
      overlays.HandleKey(event, keys, state, host);
    }
  }
};

inline std::string JoinLines(const std::vector<std::string>& lines,
                             bool trailing_newline = false) {
  std::string out;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (i != 0) {
      out.push_back('\n');
    }
    out += lines[i];
  }
  if (trailing_newline && !lines.empty()) {
    out.push_back('\n');
  }
  return out;
}

inline std::string JoinScreenLines(const std::vector<std::string>& lines) {
  std::vector<std::string> plain;
  plain.reserve(lines.size());
  for (const auto& line : lines) {
    plain.push_back(tui::StripAnsi(line));
  }
  return JoinLines(plain);
}

}  // namespace pike::test
