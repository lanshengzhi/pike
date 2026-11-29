#include <doctest/doctest.h>

#include "DifferentialRenderer.hpp"
#include "Keybindings.hpp"
#include "OverlayController.hpp"
#include "TerminalHost.hpp"
#include "TerminalInput.hpp"
#include "TextLayout.hpp"
#include "Theme.hpp"
#include "TuiController.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/tui/TuiApp.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <variant>
#include <vector>

namespace {

using pike::frontend::FrontendRuntime;
using pike::session::AssistantTurnRecord;
using pike::session::BranchSummaryRecord;
using pike::session::CompactionBoundaryRecord;
using pike::session::ConversationRecord;
using pike::session::ModelChangeRecord;
using pike::session::ReadLabel;
using pike::session::ReadModelBase;
using pike::session::ReadRecord;
using pike::session::SessionCommand;
using pike::session::SwitchBranch;
using pike::session::ThinkingLevelChangeRecord;
using pike::session::ToolCallRecord;
using pike::session::ToolExecutionRecord;
using pike::session::UsageRecord;
using pike::session::UserBashRecord;
using pike::session::UserPromptRecord;
using pike::tui::DifferentialRenderer;
using pike::tui::InputEvent;
using pike::tui::Key;
using pike::tui::KeybindingsManager;
using pike::tui::OverlaySpec;
using pike::tui::StripAnsi;
using pike::tui::TerminalCapabilities;
using pike::tui::TerminalInputParser;
using pike::tui::Theme;
using pike::tui::TuiMode;
using pike::tui::TuiOptions;
using pike::tui::detail::BranchSwitchRequest;
using pike::tui::detail::BuildTreeNodes;
using pike::tui::detail::OverlayController;
using pike::tui::detail::OverlayHost;
using pike::tui::detail::OverlayKind;
using pike::tui::detail::TerminalHost;
using pike::tui::detail::TreeFilterMode;
using pike::tui::detail::TreeNode;
using pike::tui::detail::TuiController;

class ScopedEnv {
 public:
  ScopedEnv(std::string name, std::optional<std::string> value)
      : name_(std::move(name)) {
    if (const char* prev = std::getenv(name_.c_str()); prev != nullptr) {
      previous_ = prev;
    }
    if (value.has_value()) {
      ::setenv(name_.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }

  ~ScopedEnv() {
    if (previous_.has_value()) {
      ::setenv(name_.c_str(), previous_->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }

 private:
  std::string name_;
  std::optional<std::string> previous_;
};

class TempDir {
 public:
  TempDir() {
    std::string tmpl = "/tmp/pike-tree-overlay-XXXXXX";
    if (char* created = ::mkdtemp(tmpl.data()); created != nullptr) {
      path_ = created;
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }
  [[nodiscard]] const std::string& Path() const noexcept { return path_; }

 private:
  std::string path_;
};

bool WriteFile(const std::string& path, std::string_view content) {
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (f == nullptr) {
    return false;
  }
  const std::size_t n = std::fwrite(content.data(), 1, content.size(), f);
  std::fclose(f);
  return n == content.size();
}

std::string ReadFileText(const std::string& path) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) {
    return {};
  }
  std::string out;
  char buf[4096];
  while (const std::size_t n = std::fread(buf, 1, sizeof(buf), f)) {
    out.append(buf, n);
    if (n < sizeof(buf)) {
      break;
    }
  }
  std::fclose(f);
  return out;
}

std::string HelloFixturePath() {
  return std::string{PIKE_TEST_FIXTURE_DIR} + "/mock_openai_hello.sse";
}

class RecordingOverlayHost final : public OverlayHost {
 public:
  std::vector<BranchSwitchRequest> switch_requests{};
  std::vector<std::string> copied_texts{};
  std::vector<std::pair<std::string, std::optional<std::string>>> label_edits{};
  std::vector<std::string> status_messages{};
  int render_requests{0};

  void OnSelectModel(const std::string&) override {}
  void OnSelectDefaultModel(const std::string&, const std::string&) override {}
  void OnSelectThinking(pike::ai::ThinkingLevel) override {}
  void OnSaveDefaultThinking(pike::ai::ThinkingLevel) override {}
  void OnApplyScopedModels(const std::optional<std::vector<std::string>>&,
                           bool) override {}
  void OnCycleSetting(const std::string&) override {}
  void OnPreviewTheme(const std::string&) override {}
  void OnApplyTheme(const std::string&) override {}
  void OnSetModelThinkingLevel(
      const std::string&, const std::string&,
      const std::optional<pike::ai::ThinkingLevel>&) override {}
  void OnSwitchBranch(const BranchSwitchRequest& request) override {
    switch_requests.push_back(request);
  }
  void OnSetEntryLabel(const std::string& target_id,
                       const std::optional<std::string>& label) override {
    label_edits.emplace_back(target_id, label);
  }
  void OnCopyTreeNode(const std::string& text) override {
    copied_texts.push_back(text);
  }
  void OnForkSession(const std::string&) override {}
  void OnSetProjectTrust(const std::string&) override {}
  void OnMcpSubcommand(const std::string&) override {}
  void OnSessionSelected(const std::string&) override {}
  void OnToggleSessionScope(bool) override {}
  void OnRenameSession(const std::string&, const std::string&, bool) override {}
  void OnDeleteSession(const std::string&, bool) override {}
  void OnAcceptCompletion(const pike::tui::CompletionRequest&,
                          const pike::tui::CompletionItem&,
                          bool /*submit*/) override {}
  void OnRefreshCompletion(bool) override {}
  void OnStatusMessage(std::string message) override {
    status_messages.push_back(std::move(message));
  }
  void OnRequestRender() override { ++render_requests; }
};

class FakeTerminalHost final : public TerminalHost {
 public:
  std::vector<std::string> clipboard_writes{};

  pike::Status CopyToClipboard(std::string_view text,
                               const TerminalCapabilities&) override {
    clipboard_writes.emplace_back(text);
    return pike::Ok();
  }
  pike::Result<std::string> EditExternally(std::string_view,
                                           std::string_view) override {
    return std::string{};
  }
  void SetKeepAwake(bool) override {}
  void NotifyTurnComplete() override {}
  void SuspendProcess() override {}
  void RequestExit(int) override {}
};

void TypeText(TuiController& ctrl, std::string_view text) {
  for (const char c : text) {
    ctrl.HandleInputEvent(
        InputEvent{.key = Key::kText, .text = std::string(1, c)});
  }
}

void PressKey(TuiController& ctrl, Key key, bool shift_mod = false,
              bool ctrl_mod = false, bool alt_mod = false) {
  ctrl.HandleInputEvent(InputEvent{
      .key = key, .shift = shift_mod, .ctrl = ctrl_mod, .alt = alt_mod});
}

void FeedBytes(OverlayController& overlays, TerminalInputParser& parser,
               const KeybindingsManager& kb, const ReadModelBase& base,
               OverlayHost& host, std::string_view bytes) {
  for (const InputEvent& ev : parser.Feed(bytes)) {
    overlays.HandleKey(ev, kb, base, host);
  }
}

std::vector<std::string> RenderOverlayPlain(OverlayController& overlays,
                                            const ReadModelBase& base,
                                            int width = 96, int height = 24) {
  const Theme theme = Theme::Dark(/*true_color=*/true);
  const std::optional<OverlaySpec> spec =
      overlays.BuildModalOverlay(base, theme, width, height);
  REQUIRE(spec.has_value());
  std::vector<std::string> out;
  out.reserve(spec->lines.size());
  for (const std::string& line : spec->lines) {
    out.push_back(StripAnsi(line));
  }
  return out;
}

std::string JoinLines(const std::vector<std::string>& lines) {
  std::string out;
  for (const std::string& line : lines) {
    out += line;
    out.push_back('\n');
  }
  return out;
}

ReadModelBase MakeSampleTreeBase() {
  ReadModelBase base;
  base.records = {
      ReadRecord{
          .id = "u1",
          .parent_id = "",
          .record = ConversationRecord{UserPromptRecord{.text = "alpha root"}},
          .timestamp = "2026-11-23T14:05:00.000Z",
      },
      ReadRecord{
          .id = "a1",
          .parent_id = "u1",
          .record = ConversationRecord{AssistantTurnRecord{
              .text = "first branch reply",
              .tool_calls = {ToolCallRecord{
                  .id = "tc1",
                  .name = "read",
                  .arguments =
                      R"({"path":"src/main.cpp","offset":1,"limit":10})",
              }},
          }},
          .timestamp = "2026-11-23T14:06:00.000Z",
      },
      ReadRecord{
          .id = "t1",
          .parent_id = "a1",
          .record = ConversationRecord{ToolExecutionRecord{
              .tool_call_id = "tc1",
              .tool_name = "read",
              .content = "int main() { return 0; }",
          }},
          .timestamp = "2026-11-23T14:07:00.000Z",
      },
      ReadRecord{
          .id = "u_side",
          .parent_id = "u1",
          .record = ConversationRecord{UserPromptRecord{
              .text = "side branch question",
          }},
          .timestamp = "2026-11-23T14:08:00.000Z",
      },
      ReadRecord{
          .id = "a_side",
          .parent_id = "u_side",
          .record = ConversationRecord{AssistantTurnRecord{
              .text = "side branch answer",
          }},
          .timestamp = "2026-11-23T14:09:00.000Z",
      },
      ReadRecord{
          .id = "m_hidden",
          .parent_id = "a1",
          .record = ConversationRecord{ModelChangeRecord{
              .provider = "anthropic",
              .model_id = "claude-sonnet-4-5",
          }},
          .timestamp = "2026-11-23T14:10:00.000Z",
      },
      ReadRecord{
          .id = "th_labeled",
          .parent_id = "m_hidden",
          .record = ConversationRecord{ThinkingLevelChangeRecord{
              .thinking_level = "high",
          }},
          .timestamp = "2026-11-23T14:11:00.000Z",
      },
      ReadRecord{
          .id = "u2",
          .parent_id = "th_labeled",
          .record = ConversationRecord{UserPromptRecord{
              .text = "beta active leaf",
          }},
          .timestamp = "2026-11-23T14:12:00.000Z",
      },
      ReadRecord{
          .id = "a_tool_only",
          .parent_id = "u2",
          .record = ConversationRecord{AssistantTurnRecord{
              .text = "",
              .tool_calls = {ToolCallRecord{
                  .id = "tc2",
                  .name = "bash",
                  .arguments = R"({"command":"echo hi"})",
              }},
              .stop_reason = "tool_calls",
          }},
          .timestamp = "2026-11-23T14:13:00.000Z",
      },
      ReadRecord{
          .id = "b1",
          .parent_id = "a_tool_only",
          .record = ConversationRecord{UserBashRecord{
              .command = "ls -la",
              .output = "total 0",
          }},
          .timestamp = "2026-11-23T14:14:00.000Z",
      },
      ReadRecord{
          .id = "c1",
          .parent_id = "b1",
          .record = ConversationRecord{CompactionBoundaryRecord{
              .summary = "compacted history",
              .tokens_before = 42000,
          }},
          .timestamp = "2026-11-23T14:15:00.000Z",
      },
      ReadRecord{
          .id = "bs1",
          .parent_id = "c1",
          .record = ConversationRecord{BranchSummaryRecord{
              .summary = "explored alternative layout",
              .source_record_id = "a_side",
          }},
          .timestamp = "2026-11-23T14:16:00.000Z",
      },
      ReadRecord{
          .id = "usage1",
          .parent_id = "bs1",
          .record = ConversationRecord{UsageRecord{.kind = "turn"}},
          .timestamp = "2026-11-23T14:17:00.000Z",
      },
  };
  base.labels = {
      ReadLabel{
          .target_id = "a1",
          .label = "checkpoint",
          .timestamp = "2026-11-23T14:20:00.000Z",
      },
      ReadLabel{
          .target_id = "th_labeled",
          .label = "keep-me",
          .timestamp = "2026-11-23T14:21:00.000Z",
      },
  };
  base.active_cursor = "bs1";
  base.lineage = {"u1",          "a1", "m_hidden", "th_labeled", "u2",
                  "a_tool_only", "b1", "c1",       "bs1"};
  return base;
}

}  // namespace

TEST_CASE(
    "TreeOverlay: box-drawing connectors, active-branch priority, and "
    "fold/unfold") {
  ReadModelBase base;
  base.records = {
      ReadRecord{
          .id = "r1",
          .parent_id = "",
          .record = ConversationRecord{UserPromptRecord{.text = "root"}}},
      ReadRecord{
          .id = "b_old",
          .parent_id = "r1",
          .record = ConversationRecord{UserPromptRecord{.text = "inactive"}}},
      ReadRecord{.id = "b_old_child",
                 .parent_id = "b_old",
                 .record = ConversationRecord{AssistantTurnRecord{
                     .text = "inactive child"}}},
      ReadRecord{
          .id = "b_act",
          .parent_id = "r1",
          .record = ConversationRecord{UserPromptRecord{.text = "active"}}},
      ReadRecord{.id = "b_act_child",
                 .parent_id = "b_act",
                 .record = ConversationRecord{AssistantTurnRecord{
                     .text = "active leaf"}}},
  };
  base.labels = {
      ReadLabel{.target_id = "b_act",
                .label = "main-path",
                .timestamp = "2026-11-23T12:00:00.000Z"},
  };
  base.active_cursor = "b_act_child";
  base.lineage = {"r1", "b_act", "b_act_child"};

  OverlayController overlays;
  KeybindingsManager kb;
  TerminalInputParser parser;
  RecordingOverlayHost host;

  overlays.OpenTreeOverlay(BuildTreeNodes(base), base.active_cursor,
                           TreeFilterMode::kDefault);
  REQUIRE(overlays.Kind() == OverlayKind::kTree);
  REQUIRE(overlays.TreeVisibleCount() == 5);
  // Starts on current active leaf.
  CHECK(overlays.TreeSelectedId() == "b_act_child");

  const std::vector<std::string> lines = RenderOverlayPlain(overlays, base);
  const std::string joined = JoinLines(lines);
  CHECK(joined.find("Session tree [default] (5/5)") != std::string::npos);
  CHECK(joined.find("├─ ") != std::string::npos);
  CHECK(joined.find("└─ ") != std::string::npos);
  CHECK(joined.find("│  ") != std::string::npos);
  CHECK(joined.find("• ") != std::string::npos);
  CHECK(joined.find("[main-path]") != std::string::npos);

  // Active branch appears before inactive sibling branch.
  const std::size_t active_pos = joined.find("user: active");
  const std::size_t inactive_pos = joined.find("user: inactive");
  REQUIRE(active_pos != std::string::npos);
  REQUIRE(inactive_pos != std::string::npos);
  CHECK(active_pos < inactive_pos);

  // Fold / Up via Ctrl+Left: leaf moves up to parent `b_act`, then folds
  // `b_act`!
  FeedBytes(overlays, parser, kb, base, host, "\x1b[1;5D");
  CHECK(overlays.TreeSelectedId() == "b_act");
  CHECK_FALSE(overlays.IsTreeNodeFolded("b_act"));

  // Fold `b_act` via Alt+Left: collapses `b_act_child` and shows [+1].
  FeedBytes(overlays, parser, kb, base, host, "\x1b[1;3D");
  CHECK(overlays.IsTreeNodeFolded("b_act"));
  CHECK(overlays.TreeVisibleCount() == 4);
  CHECK(JoinLines(RenderOverlayPlain(overlays, base)).find("[+1]") !=
        std::string::npos);

  // Pressing foldOrUp again on folded `b_act` moves up to parent `r1`.
  FeedBytes(overlays, parser, kb, base, host, "\x1b[1;5D");
  CHECK(overlays.TreeSelectedId() == "r1");

  // Fold `r1` collapses entire subtree (`b_act` + `b_act_child` + `b_old` +
  // `b_old_child` = [+4] matching descendants hidden).
  FeedBytes(overlays, parser, kb, base, host, "\x1b[1;5D");
  CHECK(overlays.IsTreeNodeFolded("r1"));
  CHECK(overlays.TreeVisibleCount() == 1);
  CHECK(JoinLines(RenderOverlayPlain(overlays, base)).find("[+4]") !=
        std::string::npos);

  // Unfold `r1` via Ctrl+Right, then move down to first visible child
  // (`b_act`).
  FeedBytes(overlays, parser, kb, base, host, "\x1b[1;5C");
  CHECK_FALSE(overlays.IsTreeNodeFolded("r1"));
  CHECK(overlays.TreeVisibleCount() == 4);
  CHECK(overlays.TreeSelectedId() == "r1");

  FeedBytes(overlays, parser, kb, base, host, "\x1b[1;3C");
  CHECK(overlays.TreeSelectedId() == "b_act");
  CHECK(overlays.IsTreeNodeFolded("b_act"));

  // Unfold `b_act` via Alt+Right, then move down to `b_act_child`.
  FeedBytes(overlays, parser, kb, base, host, "\x1b[1;3C");
  CHECK_FALSE(overlays.IsTreeNodeFolded("b_act"));
  CHECK(overlays.TreeVisibleCount() == 5);
  FeedBytes(overlays, parser, kb, base, host, "\x1b[1;5C");
  CHECK(overlays.TreeSelectedId() == "b_act_child");
}

TEST_CASE(
    "TreeOverlay: 5 filter modes, hotkeys, cycling, fuzzy search, timestamps, "
    "copy, and label edit") {
  const ReadModelBase base = MakeSampleTreeBase();
  OverlayController overlays;
  KeybindingsManager kb;
  TerminalInputParser parser;
  RecordingOverlayHost host;

  overlays.OpenTreeOverlay(BuildTreeNodes(base), base.active_cursor,
                           TreeFilterMode::kDefault);
  REQUIRE(overlays.Kind() == OverlayKind::kTree);
  CHECK(overlays.ActiveTreeFilterMode() == TreeFilterMode::kDefault);

  // Default hides `m_hidden` (unlabeled metadata), `a_tool_only` (non-leaf),
  // and `usage1` (usage), while showing labeled metadata `th_labeled`,
  // `t1` (toolResult), `b1` (bash), `c1` (compaction), and `bs1` (branch
  // summary). Total 13 records - 3 hidden = 10 visible.
  CHECK(overlays.TreeVisibleCount() == 10);
  const std::string def_text = JoinLines(RenderOverlayPlain(overlays, base));
  CHECK(def_text.find("[checkpoint]") != std::string::npos);
  CHECK(def_text.find("[keep-me]") != std::string::npos);
  CHECK(def_text.find("[read: src/main.cpp:1-10]") != std::string::npos);
  CHECK(def_text.find("[bash]: ls -la") != std::string::npos);
  CHECK(def_text.find("[compaction: 42k tokens]") != std::string::npos);
  CHECK(def_text.find("[branch summary]: explored alternative layout") !=
        std::string::npos);
  CHECK(def_text.find("claude-sonnet-4-5") == std::string::npos);

  // Ctrl+T toggles no_tools (hides `t1` -> 9 visible), second Ctrl+T restores.
  FeedBytes(overlays, parser, kb, base, host, "\x14");
  CHECK(overlays.ActiveTreeFilterMode() == TreeFilterMode::kNoTools);
  CHECK(overlays.TreeVisibleCount() == 9);
  CHECK(JoinLines(RenderOverlayPlain(overlays, base)).find("[no_tools]") !=
        std::string::npos);
  FeedBytes(overlays, parser, kb, base, host, "\x14");
  CHECK(overlays.ActiveTreeFilterMode() == TreeFilterMode::kDefault);
  CHECK(overlays.TreeVisibleCount() == 10);

  // Ctrl+U toggles user-only (`u1`, `u_side`, `u2` -> 3 visible).
  FeedBytes(overlays, parser, kb, base, host, "\x15");
  CHECK(overlays.ActiveTreeFilterMode() == TreeFilterMode::kUserOnly);
  CHECK(overlays.TreeVisibleCount() == 3);
  CHECK(JoinLines(RenderOverlayPlain(overlays, base)).find("[user]") !=
        std::string::npos);

  // Ctrl+L switches to labeled-only (`a1`, `th_labeled` -> 2 visible).
  FeedBytes(overlays, parser, kb, base, host, "\x0c");
  CHECK(overlays.ActiveTreeFilterMode() == TreeFilterMode::kLabeledOnly);
  CHECK(overlays.TreeVisibleCount() == 2);
  CHECK(JoinLines(RenderOverlayPlain(overlays, base)).find("[labeled]") !=
        std::string::npos);

  // Ctrl+A switches to all (all 12 non-usage entries, including `m_hidden` &
  // `a_tool_only`).
  FeedBytes(overlays, parser, kb, base, host, "\x01");
  CHECK(overlays.ActiveTreeFilterMode() == TreeFilterMode::kAll);
  CHECK(overlays.TreeVisibleCount() == 12);
  CHECK(
      JoinLines(RenderOverlayPlain(overlays, base)).find("claude-sonnet-4-5") !=
      std::string::npos);

  // Ctrl+D resets straight to default.
  FeedBytes(overlays, parser, kb, base, host, "\x04");
  CHECK(overlays.ActiveTreeFilterMode() == TreeFilterMode::kDefault);

  // Ctrl+O cycles forward through all 5 modes; Shift+Ctrl+O cycles backward.
  FeedBytes(overlays, parser, kb, base, host, "\x0f");
  CHECK(overlays.ActiveTreeFilterMode() == TreeFilterMode::kNoTools);
  FeedBytes(overlays, parser, kb, base, host, "\x0f");
  CHECK(overlays.ActiveTreeFilterMode() == TreeFilterMode::kUserOnly);
  FeedBytes(overlays, parser, kb, base, host, "\x0f");
  CHECK(overlays.ActiveTreeFilterMode() == TreeFilterMode::kLabeledOnly);
  FeedBytes(overlays, parser, kb, base, host, "\x0f");
  CHECK(overlays.ActiveTreeFilterMode() == TreeFilterMode::kAll);
  FeedBytes(overlays, parser, kb, base, host, "\x0f");
  CHECK(overlays.ActiveTreeFilterMode() == TreeFilterMode::kDefault);

  FeedBytes(overlays, parser, kb, base, host, "\x1b[111;6u");
  CHECK(overlays.ActiveTreeFilterMode() == TreeFilterMode::kAll);
  FeedBytes(overlays, parser, kb, base, host, "\x1b[111;6u");
  CHECK(overlays.ActiveTreeFilterMode() == TreeFilterMode::kLabeledOnly);
  FeedBytes(overlays, parser, kb, base, host, "\x04");
  CHECK(overlays.ActiveTreeFilterMode() == TreeFilterMode::kDefault);

  // Toggle timestamps via Shift+T.
  CHECK_FALSE(overlays.TreeShowTimestamps());
  FeedBytes(overlays, parser, kb, base, host, "T");
  CHECK(overlays.TreeShowTimestamps());
  const std::string with_time = JoinLines(RenderOverlayPlain(overlays, base));
  CHECK(with_time.find("[+label time]") != std::string::npos);
  CHECK(with_time.find("2026-11-23 14:") != std::string::npos);
  FeedBytes(overlays, parser, kb, base, host, "\x1b[116;2u");
  CHECK_FALSE(overlays.TreeShowTimestamps());

  // Switching through labeled-only moved selection to `th_labeled` (nearest
  // visible ancestor of `bs1`). Re-open cleanly on `bs1` before testing copy.
  CHECK(overlays.TreeSelectedId() == "th_labeled");
  overlays.OpenTreeOverlay(BuildTreeNodes(base), base.active_cursor,
                           TreeFilterMode::kDefault);

  // Ctrl+X copies raw text of current selection (`bs1`) while staying open.
  REQUIRE(overlays.TreeSelectedId() == "bs1");
  FeedBytes(overlays, parser, kb, base, host, "\x18");
  CHECK(overlays.Kind() == OverlayKind::kTree);
  REQUIRE(host.copied_texts.size() == 1);
  CHECK(host.copied_texts[0] == "explored alternative layout");

  // Non-contiguous fuzzy search: "chkp" matches `a1` via its `[checkpoint]`
  // label, then Esc clears query while keeping cursor on `a1`.
  FeedBytes(overlays, parser, kb, base, host, "chkp");
  CHECK(overlays.TreeVisibleCount() == 1);
  CHECK(overlays.TreeSelectedId() == "a1");
  FeedBytes(overlays, parser, kb, base, host, "\x1b");
  CHECK(overlays.Filter().empty());
  CHECK(overlays.TreeVisibleCount() == 10);
  CHECK(overlays.TreeSelectedId() == "a1");

  // Fuzzy text search: typing "side" narrows to `u_side` and `a_side` -> 2
  // matches (`bs1`'s summary "explored alternative layout" is not duplicated).
  FeedBytes(overlays, parser, kb, base, host, "side");
  CHECK(overlays.Filter() == "side");
  CHECK(overlays.TreeVisibleCount() == 2);
  const std::string searched = JoinLines(RenderOverlayPlain(overlays, base));
  CHECK(searched.find("search: side_") != std::string::npos);
  CHECK(searched.find("(2/13)") != std::string::npos);

  // Backspace trims query; Esc clears query first without closing and
  // preserves cursor on the matched node (`a_side`).
  FeedBytes(overlays, parser, kb, base, host, "\x7f");
  CHECK(overlays.Filter() == "sid");
  FeedBytes(overlays, parser, kb, base, host, "\x1b");
  CHECK(overlays.Kind() == OverlayKind::kTree);
  CHECK(overlays.Filter().empty());
  CHECK(overlays.TreeVisibleCount() == 10);
  CHECK(overlays.TreeSelectedId() == "a_side");

  // Ctrl+X copies raw text of the preserved selection (`a_side`).
  FeedBytes(overlays, parser, kb, base, host, "\x18");
  CHECK(overlays.Kind() == OverlayKind::kTree);
  REQUIRE(host.copied_texts.size() == 2);
  CHECK(host.copied_texts[1] == "side branch answer");

  // Shift+L opens kTreeLabelInput with existing label prefilled on `a1`,
  // Esc returns to kTree preserving tree state, Enter submits label edit.
  overlays.OpenTreeOverlay(BuildTreeNodes(base), base.active_cursor,
                           TreeFilterMode::kDefault, "a1");
  FeedBytes(overlays, parser, kb, base, host, "L");
  CHECK(overlays.Kind() == OverlayKind::kTreeLabelInput);
  CHECK(overlays.Filter() == "checkpoint");
  FeedBytes(overlays, parser, kb, base, host, "\x1b");
  CHECK(overlays.Kind() == OverlayKind::kTree);
  CHECK(overlays.TreeSelectedId() == "a1");

  FeedBytes(overlays, parser, kb, base, host, "L");
  CHECK(overlays.Kind() == OverlayKind::kTreeLabelInput);
  FeedBytes(overlays, parser, kb, base, host, "-v2\r");
  REQUIRE(host.label_edits.size() == 1);
  CHECK(host.label_edits[0].first == "a1");
  CHECK(host.label_edits[0].second ==
        std::optional<std::string>{"checkpoint-v2"});
}

namespace {

std::vector<std::string> FindUserRecordIds(const ReadModelBase& base) {
  std::vector<std::string> ids;
  for (const ReadRecord& rec : base.records) {
    if (std::holds_alternative<UserPromptRecord>(rec.record)) {
      ids.push_back(rec.id);
    }
  }
  return ids;
}

void MoveTreeSelectionTo(TuiController& ctrl, Key key,
                         std::string_view target_id, int max_steps = 50) {
  int steps = 0;
  while (ctrl.Overlays().TreeSelectedId() != target_id && steps < max_steps) {
    PressKey(ctrl, key);
    ++steps;
  }
  REQUIRE(steps < max_steps);
  REQUIRE(ctrl.Overlays().TreeSelectedId() == target_id);
}

}  // namespace

TEST_CASE(
    "TreeOverlay: TuiController integration for treeFilterMode, Ctrl+X copy, "
    "label edit, and branch summary") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string agent = dir.Path() + "/agent";
  const std::string capture_dir = dir.Path() + "/captures";
  std::filesystem::create_directories(agent);
  std::filesystem::create_directories(capture_dir);

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", agent};
  ScopedEnv env_capture{"PIKE_MOCK_CAPTURE_DIR", capture_dir};

  SUBCASE(
      "tree_filter_mode setting, Ctrl+X copy, Shift+L edit, and skip_prompt") {
    REQUIRE(WriteFile(
        agent + "/config.json",
        R"({"tui":{"tree_filter_mode":"user_only","branch_summary":{"skip_prompt":true}}})"));

    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.tui_mode = "fullscreen";
    opts.use_theme = "dark";
    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(100, 24);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();

    // Build a 2-turn linear conversation (`u1`, `a1`, `u2`, `a2`, plus initial
    // session metadata records).
    TypeText(ctrl, "first prompt");
    PressKey(ctrl, Key::kEnter);
    TypeText(ctrl, "second prompt");
    PressKey(ctrl, Key::kEnter);
    const std::vector<std::string> user_ids = FindUserRecordIds(ctrl.State());
    REQUIRE(user_ids.size() == 2);
    const std::string first_user_id = user_ids[0];
    const std::string second_user_id = user_ids[1];
    const std::string last_id = ctrl.State().active_cursor;

    // Opening /tree honors `treeFilterMode: "user-only"`.
    TypeText(ctrl, "/tree");
    PressKey(ctrl, Key::kEnter);
    REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kTree);
    CHECK(ctrl.Overlays().ActiveTreeFilterMode() == TreeFilterMode::kUserOnly);
    CHECK(ctrl.Overlays().TreeVisibleCount() == 2);
    // Nearest visible ancestor of active leaf `a2` is `u2`.
    CHECK(ctrl.Overlays().TreeSelectedId() == second_user_id);

    // Move up to `u1`, copy via Ctrl+X -> clipboard_writes receives raw text
    // while `/tree` remains open.
    MoveTreeSelectionTo(ctrl, Key::kUp, first_user_id);
    PressKey(ctrl, Key::kCtrlX);
    CHECK(ctrl.Overlays().Kind() == OverlayKind::kTree);
    REQUIRE(host.clipboard_writes.size() == 1);
    CHECK(host.clipboard_writes[0] == "first prompt");
    CHECK(ctrl.StatusMessage().find("copied tree entry") != std::string::npos);

    // Toggle timestamps ON (`Shift+T`) and filter to `all` (`Ctrl+A`), then
    // use `Shift+L` to set a label: returning to `/tree` keeps focus on
    // `first_user_id` AND preserves active timestamps + filter mode!
    TypeText(ctrl, "T");
    PressKey(ctrl, Key::kCtrlA);
    REQUIRE(ctrl.Overlays().TreeShowTimestamps());
    REQUIRE(ctrl.Overlays().ActiveTreeFilterMode() == TreeFilterMode::kAll);

    // Shift+L sets a label and returns to /tree focused on `first_user_id`.
    TypeText(ctrl, "L");
    CHECK(ctrl.Overlays().Kind() == OverlayKind::kTreeLabelInput);
    TypeText(ctrl, "anchor");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.Overlays().Kind() == OverlayKind::kTree);
    CHECK(ctrl.Overlays().TreeSelectedId() == first_user_id);
    CHECK(ctrl.Overlays().TreeShowTimestamps());
    CHECK(ctrl.Overlays().ActiveTreeFilterMode() == TreeFilterMode::kAll);
    REQUIRE(ctrl.State().labels.size() == 1);
    CHECK(ctrl.State().labels[0].label == "anchor");

    // With skipPrompt: true, Enter switches directly with no summary prompt and
    // no BranchSummaryRecord appended.
    const std::size_t records_before = ctrl.State().records.size();
    PressKey(ctrl, Key::kEnter);
    CHECK_FALSE(ctrl.Overlays().IsOpen());
    CHECK(ctrl.State().active_cursor == first_user_id);
    CHECK(ctrl.State().active_cursor != last_id);
    CHECK(ctrl.State().records.size() == records_before);

    ctrl.Stop();
  }

  SUBCASE("branchSummary.reserveTokens bounds abandoned branch digest") {
    // Default 128k context window minus 127960 reserveTokens leaves a 40-token
    // digest budget so earlier abandoned entries are omitted in favor of the
    // most recent entry.
    REQUIRE(WriteFile(
        agent + "/config.json",
        R"({"tui":{"branch_summary":{"skip_prompt":false,"reserve_tokens":127960}}})"));

    const std::string sub_capture = dir.Path() + "/captures-reserve";
    std::filesystem::create_directories(sub_capture);
    ScopedEnv sub_cap_env{"PIKE_MOCK_CAPTURE_DIR", sub_capture};

    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.tui_mode = "fullscreen";
    opts.use_theme = "dark";
    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(100, 24);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();

    TypeText(ctrl, "root anchor");
    PressKey(ctrl, Key::kEnter);
    TypeText(ctrl, "early-dropped-marker " + std::string(400, 'x'));
    PressKey(ctrl, Key::kEnter);
    TypeText(ctrl, "recent-kept-marker");
    PressKey(ctrl, Key::kEnter);

    const std::vector<std::string> user_ids = FindUserRecordIds(ctrl.State());
    REQUIRE(user_ids.size() == 3);
    const std::string root_id = user_ids[0];

    TypeText(ctrl, "/tree");
    PressKey(ctrl, Key::kEnter);
    MoveTreeSelectionTo(ctrl, Key::kUp, root_id);
    PressKey(ctrl, Key::kEnter);
    REQUIRE(ctrl.Overlays().IsTreeSummaryPromptOpen());
    PressKey(ctrl, Key::kDown);  // Summarize branch
    PressKey(ctrl, Key::kEnter);

    const std::string captured = ReadFileText(sub_capture + "/request-3.json");
    REQUIRE(!captured.empty());
    CHECK(captured.find("[Earlier records omitted]") != std::string::npos);
    CHECK(captured.find("recent-kept-marker") != std::string::npos);
    CHECK(captured.find("early-dropped-marker") == std::string::npos);

    ctrl.Stop();
  }

  SUBCASE("branchSummary reports provider failure without switching cursor") {
    REQUIRE(WriteFile(
        agent + "/config.json",
        R"({"tui":{"branch_summary":{"skip_prompt":false,"reserve_tokens":16384}}})"));

    const std::string sse_dir = dir.Path() + "/sse-fail";
    std::filesystem::create_directories(sse_dir);
    const std::string hello_bytes = ReadFileText(HelloFixturePath());
    REQUIRE(!hello_bytes.empty());
    REQUIRE(WriteFile(sse_dir + "/turn-0.sse", hello_bytes));
    REQUIRE(WriteFile(sse_dir + "/turn-1.sse", hello_bytes));
    REQUIRE(WriteFile(sse_dir + "/turn-2.sse", hello_bytes));

    ScopedEnv err_sse_dir{"PIKE_MOCK_SSE_DIR", sse_dir};
    ScopedEnv err_single{"PIKE_MOCK_SSE", std::nullopt};
    ScopedEnv err_code{"PIKE_MOCK_ERROR",
                       std::string{"UpstreamServerError:branch summary down"}};

    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.tui_mode = "fullscreen";
    opts.use_theme = "dark";
    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(100, 24);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();

    TypeText(ctrl, "root question");
    PressKey(ctrl, Key::kEnter);
    TypeText(ctrl, "branch work");
    PressKey(ctrl, Key::kEnter);
    const std::vector<std::string> user_ids = FindUserRecordIds(ctrl.State());
    REQUIRE(user_ids.size() == 2);
    const std::string root_id = user_ids[0];
    const std::string leaf_before = ctrl.State().active_cursor;
    const std::size_t count_before = ctrl.State().records.size();

    TypeText(ctrl, "/tree");
    PressKey(ctrl, Key::kEnter);
    MoveTreeSelectionTo(ctrl, Key::kUp, root_id);
    PressKey(ctrl, Key::kEnter);
    REQUIRE(ctrl.Overlays().IsTreeSummaryPromptOpen());
    PressKey(ctrl, Key::kDown);  // Summarize branch
    PressKey(ctrl, Key::kEnter);

    CHECK(ctrl.State().active_cursor == leaf_before);
    CHECK(ctrl.State().records.size() == count_before);
    CHECK(ctrl.StatusMessage().find("branch summary down") !=
          std::string::npos);

    ctrl.Stop();
  }

  SUBCASE("branchSummary prompt: No summary, Summarize, and custom prompt") {
    REQUIRE(WriteFile(
        agent + "/config.json",
        R"({"tui":{"branch_summary":{"skip_prompt":false,"reserve_tokens":16384}}})"));

    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.tui_mode = "fullscreen";
    opts.use_theme = "dark";
    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(100, 24);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();

    TypeText(ctrl, "root question");
    PressKey(ctrl, Key::kEnter);
    TypeText(ctrl, "abandoned work");
    PressKey(ctrl, Key::kEnter);
    const std::vector<std::string> user_ids = FindUserRecordIds(ctrl.State());
    REQUIRE(user_ids.size() == 2);
    const std::string root_id = user_ids[0];
    const std::string second_user_id = user_ids[1];
    const std::string branch_leaf_id = ctrl.State().active_cursor;

    // 1. Confirming on active leaf closes with status message and no prompt.
    TypeText(ctrl, "/tree");
    PressKey(ctrl, Key::kEnter);
    REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kTree);
    CHECK(ctrl.Overlays().TreeSelectedId() == branch_leaf_id);
    PressKey(ctrl, Key::kEnter);
    CHECK_FALSE(ctrl.Overlays().IsOpen());
    CHECK(ctrl.StatusMessage() == "already at selected point");

    // 2. Selecting non-active ancestor opens inline summary choice; Esc returns
    //    to browse mode without switching.
    TypeText(ctrl, "/tree");
    PressKey(ctrl, Key::kEnter);
    MoveTreeSelectionTo(ctrl, Key::kUp, root_id);
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.Overlays().Kind() == OverlayKind::kTree);
    CHECK(ctrl.Overlays().IsTreeSummaryPromptOpen());
    PressKey(ctrl, Key::kEscape);
    CHECK(ctrl.Overlays().Kind() == OverlayKind::kTree);
    CHECK_FALSE(ctrl.Overlays().IsTreeSummaryPromptOpen());

    // 3. Summarize with custom instructions invokes MockAdapter and commits a
    //    BranchSummaryRecord containing the mocked output and preamble.
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.Overlays().IsTreeSummaryPromptOpen());
    PressKey(ctrl, Key::kDown);  // Summarize branch
    PressKey(ctrl, Key::kDown);  // Summarize with custom instructions...
    PressKey(ctrl, Key::kEnter);
    TypeText(ctrl, "focus on API decisions");
    PressKey(ctrl, Key::kEnter);
    CHECK_FALSE(ctrl.Overlays().IsOpen());
    REQUIRE(!ctrl.State().records.empty());
    const auto* summary_rec =
        std::get_if<BranchSummaryRecord>(&ctrl.State().records.back().record);
    REQUIRE(summary_rec != nullptr);
    CHECK(summary_rec->source_record_id == branch_leaf_id);
    CHECK(summary_rec->summary.find(
              "explored a different conversation branch") != std::string::npos);
    CHECK(summary_rec->summary.find("Hello, world") != std::string::npos);

    // Verify captured request received both the abandoned conversation and
    // custom instructions.
    const std::string captured = ReadFileText(capture_dir + "/request-2.json");
    REQUIRE(!captured.empty());
    CHECK(captured.find("abandoned work") != std::string::npos);
    CHECK(captured.find("focus on API decisions") != std::string::npos);

    // 4. Option 1 ("Summarize branch") without custom instructions also works
    //    when switching from the new branch back to `second_user_id`.
    const std::size_t before_count = ctrl.State().records.size();
    TypeText(ctrl, "/tree");
    PressKey(ctrl, Key::kEnter);
    PressKey(ctrl, Key::kCtrlU);  // user-only
    MoveTreeSelectionTo(ctrl, Key::kDown, second_user_id);
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.Overlays().IsTreeSummaryPromptOpen());
    PressKey(ctrl, Key::kDown);  // Summarize branch
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.State().records.size() == before_count + 1);
    CHECK(std::holds_alternative<BranchSummaryRecord>(
        ctrl.State().records.back().record));

    // 5. Option 0 ("No summary") switches without appending a summary record.
    const std::size_t count_before_no_sum = ctrl.State().records.size();
    TypeText(ctrl, "/tree");
    PressKey(ctrl, Key::kEnter);
    PressKey(ctrl, Key::kCtrlU);
    MoveTreeSelectionTo(ctrl, Key::kUp, root_id);
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.Overlays().IsTreeSummaryPromptOpen());
    PressKey(ctrl, Key::kEnter);  // Option 0: No summary
    CHECK(ctrl.State().active_cursor == root_id);
    CHECK(ctrl.State().records.size() == count_before_no_sum);

    ctrl.Stop();
  }
}

TEST_CASE("TreeOverlay: read tool preview renders line_offset and limit") {
  ReadModelBase base;
  base.records = {
      ReadRecord{
          .id = "u1",
          .parent_id = "",
          .record = ConversationRecord{UserPromptRecord{.text = "inspect"}},
          .timestamp = "2026-11-23T14:05:00.000Z",
      },
      ReadRecord{
          .id = "a1",
          .parent_id = "u1",
          .record = ConversationRecord{AssistantTurnRecord{
              .text = "reading",
              .tool_calls = {ToolCallRecord{
                  .id = "tc1",
                  .name = "read",
                  .arguments =
                      R"({"path":"src/lib.cpp","line_offset":20,"limit":5})",
              }},
          }},
          .timestamp = "2026-11-23T14:06:00.000Z",
      },
      ReadRecord{
          .id = "t1",
          .parent_id = "a1",
          .record = ConversationRecord{ToolExecutionRecord{
              .tool_call_id = "tc1",
              .tool_name = "read",
              .content = "20\xE2\x86\x92"
                         "code\n",
          }},
          .timestamp = "2026-11-23T14:07:00.000Z",
      },
  };
  base.active_cursor = "t1";

  OverlayController overlays;
  overlays.OpenTreeOverlay(BuildTreeNodes(base), base.active_cursor,
                           TreeFilterMode::kDefault);
  const std::string text = JoinLines(RenderOverlayPlain(overlays, base));
  CHECK(text.find("[read: src/lib.cpp:20-24]") != std::string::npos);
}

TEST_CASE(
    "TreeOverlay: read preview formats negative line_offset and "
    "column_offset") {
  ReadModelBase base;
  base.records = {
      ReadRecord{
          .id = "u1",
          .parent_id = "",
          .record = ConversationRecord{UserPromptRecord{.text = "check logs"}},
          .timestamp = "2026-11-29T12:00:00.000Z",
      },
      ReadRecord{
          .id = "a1",
          .parent_id = "u1",
          .record = ConversationRecord{AssistantTurnRecord{
              .text = "reading",
              .tool_calls =
                  {
                      ToolCallRecord{
                          .id = "tc_tail",
                          .name = "read",
                          .arguments =
                              R"({"path":"app.log","line_offset":-50,"limit":20})",
                      },
                      ToolCallRecord{
                          .id = "tc_col",
                          .name = "read",
                          .arguments =
                              R"({"path":"min.js","line_offset":3,"column_offset":2001,"limit":1})",
                      },
                  },
          }},
          .timestamp = "2026-11-29T12:00:01.000Z",
      },
      ReadRecord{
          .id = "t1",
          .parent_id = "a1",
          .record = ConversationRecord{ToolExecutionRecord{
              .tool_call_id = "tc_tail",
              .tool_name = "read",
              .content = "-50\xE2\x86\x92ok",
          }},
          .timestamp = "2026-11-29T12:00:02.000Z",
      },
      ReadRecord{
          .id = "t2",
          .parent_id = "t1",
          .record = ConversationRecord{ToolExecutionRecord{
              .tool_call_id = "tc_col",
              .tool_name = "read",
              .content = "3:2001\xE2\x86\x92ok",
          }},
          .timestamp = "2026-11-29T12:00:03.000Z",
      },
  };
  base.active_cursor = "t2";

  OverlayController overlays;
  overlays.OpenTreeOverlay(BuildTreeNodes(base), base.active_cursor,
                           TreeFilterMode::kDefault);
  const std::string rendered = JoinLines(RenderOverlayPlain(overlays, base));
  CHECK(rendered.find("[read: app.log:-50..-31]") != std::string::npos);
  CHECK(rendered.find("[read: min.js:3:2001]") != std::string::npos);
}
