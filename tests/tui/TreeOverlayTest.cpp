#include "TuiTestHarness.hpp"

#include <doctest/doctest.h>

#include "Keybindings.hpp"
#include "OverlayController.hpp"
#include "TerminalInput.hpp"
#include "TextLayout.hpp"
#include "Theme.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using pike::session::AssistantTurnRecord;
using pike::session::BranchSummaryRecord;
using pike::session::CompactionBoundaryRecord;
using pike::session::ModelChangeRecord;
using pike::session::ReadModelBase;
using pike::session::ReadRecord;
using pike::session::ToolCallRecord;
using pike::session::ToolExecutionRecord;
using pike::session::UserBashRecord;
using pike::session::UserPromptRecord;
using pike::test::HelloFixturePath;
using pike::test::JoinLines;
using pike::test::MockProviderEnvironment;
using pike::test::OverlayDriver;
using pike::test::PressKey;
using pike::test::ReadFileOrEmpty;
using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::test::TryWriteFile;
using pike::test::TuiTestSession;
using pike::test::TypeText;
using pike::tui::Key;
using pike::tui::KeybindingsManager;
using pike::tui::StripAnsi;
using pike::tui::TerminalInputParser;
using pike::tui::Theme;
using pike::tui::TuiOptions;
using pike::tui::detail::BuildTreeNodes;
using pike::tui::detail::OverlayController;
using pike::tui::detail::OverlayKind;
using pike::tui::detail::TreeFilterMode;

class RecordingTreeHost final : public pike::test::RecordingOverlayHost {
 public:
  std::vector<std::string> copied{};
  std::vector<std::pair<std::string, std::optional<std::string>>> labels{};
  void OnSetEntryLabel(const std::string& id,
                       const std::optional<std::string>& lbl) override {
    labels.emplace_back(id, lbl);
  }
  void OnCopyTreeNode(const std::string& text) override {
    copied.push_back(text);
  }
};

std::string RenderPlain(OverlayController& ov, const ReadModelBase& base) {
  const auto spec = ov.BuildModalOverlay(base, Theme::Dark(true), 96, 24);
  REQUIRE(spec.has_value());
  return StripAnsi(JoinLines(spec->lines, true));
}

void MoveTreeTo(pike::tui::detail::TuiController& ctrl, Key key,
                std::string_view target_id) {
  for (int i = 0; i < 50 && ctrl.Overlays().TreeSelectedId() != target_id;
       ++i) {
    PressKey(ctrl, key);
  }
  REQUIRE(ctrl.Overlays().TreeSelectedId() == target_id);
}

std::vector<std::string> UserIds(const ReadModelBase& base) {
  std::vector<std::string> ids;
  for (const auto& r : base.records) {
    if (std::holds_alternative<UserPromptRecord>(r.record)) ids.push_back(r.id);
  }
  return ids;
}

}  // namespace

TEST_CASE(
    "TreeOverlay: connectors, fold/unfold, 5 filters, search, copy, label, and "
    "read previews") {
  SUBCASE(
      "box-drawing, active-branch priority, fold/unfold, and read previews") {
    ReadModelBase base;
    base.records = {
        {.id = "r1",
         .record = UserPromptRecord{.text = "root"},
         .timestamp = "2026-11-23T14:05:00.000Z"},
        {.id = "b_old",
         .parent_id = "r1",
         .record = UserPromptRecord{.text = "inactive"}},
        {.id = "b_act",
         .parent_id = "r1",
         .record = UserPromptRecord{.text = "active"}},
        {.id = "a1",
         .parent_id = "b_act",
         .record =
             AssistantTurnRecord{
                 .text = "reading",
                 .tool_calls =
                     {{.id = "tc1",
                       .name = "read",
                       .arguments =
                           R"({"path":"src/lib.cpp","offset":20,"limit":5})"},
                      {.id = "tc2",
                       .name = "read",
                       .arguments =
                           R"({"path":"app.log","offset":-50,"limit":20})"}}}},
        {.id = "t1",
         .parent_id = "a1",
         .record =
             ToolExecutionRecord{
                 .tool_call_id = "tc1", .tool_name = "read", .content = "ok"}},
        {.id = "t2",
         .parent_id = "t1",
         .record =
             ToolExecutionRecord{
                 .tool_call_id = "tc2", .tool_name = "read", .content = "ok"}},
    };
    base.labels = {{.target_id = "b_act", .label = "main-path"}};
    base.active_cursor = "t2";
    base.lineage = {"r1", "b_act", "a1", "t1", "t2"};

    OverlayController ov;
    KeybindingsManager kb;
    TerminalInputParser parser;
    RecordingTreeHost host;
    OverlayDriver driver{ov, kb, base, host};
    ov.OpenTreeOverlay(BuildTreeNodes(base), base.active_cursor,
                       TreeFilterMode::kDefault);

    const std::string plain = RenderPlain(ov, base);
    CHECK(plain.find("├─ ") != std::string::npos);
    CHECK(plain.find("└─ ") != std::string::npos);
    CHECK(plain.find("[main-path]") != std::string::npos);
    CHECK(plain.find("[read: src/lib.cpp:20-24]") != std::string::npos);
    CHECK(plain.find("[read: app.log:-50..-31]") != std::string::npos);
    CHECK(plain.find("user: active") < plain.find("user: inactive"));

    // Fold & unfold via Ctrl+Left / Ctrl+Right.
    driver.Feed(parser, "\x1b[1;5D");  // t2 -> t1
    driver.Feed(parser, "\x1b[1;5D");  // fold t1
    CHECK(ov.IsTreeNodeFolded("t1"));
    CHECK(RenderPlain(ov, base).find("[+1]") != std::string::npos);
    driver.Feed(parser, "\x1b[1;5C");  // unfold t1
    CHECK_FALSE(ov.IsTreeNodeFolded("t1"));
  }

  SUBCASE(
      "5 filter modes, cycling, timestamps, fuzzy search, copy, and label "
      "edit") {
    ReadModelBase base;
    base.records = {
        {.id = "u1",
         .record = UserPromptRecord{.text = "alpha root"},
         .timestamp = "2026-11-23T14:05:00.000Z"},
        {.id = "a1",
         .parent_id = "u1",
         .record = AssistantTurnRecord{.text = "first reply"}},
        {.id = "t1",
         .parent_id = "a1",
         .record =
             ToolExecutionRecord{
                 .tool_call_id = "c1", .tool_name = "bash", .content = "ok"}},
        {.id = "m1",
         .parent_id = "t1",
         .record = ModelChangeRecord{.model_id = "claude-sonnet"}},
        {.id = "b1",
         .parent_id = "m1",
         .record = UserBashRecord{.command = "ls"}},
        {.id = "c1",
         .parent_id = "b1",
         .record = CompactionBoundaryRecord{.summary = "sum",
                                            .tokens_before = 42000}},
        {.id = "bs1",
         .parent_id = "c1",
         .record = BranchSummaryRecord{.summary = "explored layout"}},
    };
    base.labels = {{.target_id = "a1", .label = "checkpoint"}};
    base.active_cursor = "bs1";

    OverlayController ov;
    KeybindingsManager kb;
    TerminalInputParser parser;
    RecordingTreeHost host;
    OverlayDriver driver{ov, kb, base, host};
    ov.OpenTreeOverlay(BuildTreeNodes(base), base.active_cursor,
                       TreeFilterMode::kDefault);

    // Default hides unlabeled metadata (m1) -> 6 visible; Ctrl+T hides t1 -> 5;
    // Ctrl+U -> 1; Ctrl+L -> 1; Ctrl+A -> 7.
    CHECK(ov.TreeVisibleCount() == 6);
    driver.Feed(parser, "\x14");
    CHECK(ov.ActiveTreeFilterMode() == TreeFilterMode::kNoTools);
    CHECK(ov.TreeVisibleCount() == 5);
    driver.Feed(parser, "\x15");
    CHECK(ov.ActiveTreeFilterMode() == TreeFilterMode::kUserOnly);
    CHECK(ov.TreeVisibleCount() == 1);
    driver.Feed(parser, "\x0c");
    CHECK(ov.ActiveTreeFilterMode() == TreeFilterMode::kLabeledOnly);
    CHECK(ov.TreeVisibleCount() == 1);
    driver.Feed(parser, "\x01");
    CHECK(ov.ActiveTreeFilterMode() == TreeFilterMode::kAll);
    CHECK(ov.TreeVisibleCount() == 7);
    driver.Feed(parser, "\x04");
    CHECK(ov.ActiveTreeFilterMode() == TreeFilterMode::kDefault);

    // Cycle forward (Ctrl+O) and toggle timestamps (Shift+T).
    driver.Feed(parser, "\x0f");
    CHECK(ov.ActiveTreeFilterMode() == TreeFilterMode::kNoTools);
    driver.Feed(parser, "\x04");
    driver.Feed(parser, "T");
    CHECK(ov.TreeShowTimestamps());
    CHECK(RenderPlain(ov, base).find("2026-11-23 14:") != std::string::npos);

    // Fuzzy search, Esc clears query keeping selection, Ctrl+X copies, Shift+L
    // edits label.
    driver.Feed(parser, "chkp");
    CHECK(ov.TreeSelectedId() == "a1");
    driver.Feed(parser, "\x1b");
    CHECK(ov.Filter().empty());
    CHECK(ov.TreeSelectedId() == "a1");
    driver.Feed(parser, "\x18");
    REQUIRE(host.copied.size() == 1);
    CHECK(host.copied[0] == "first reply");

    driver.Feed(parser, "L");
    CHECK(ov.Kind() == OverlayKind::kTreeLabelInput);
    driver.Feed(parser, "-v2\r");
    REQUIRE(host.labels.size() == 1);
    CHECK(host.labels[0].second == std::optional<std::string>{"checkpoint-v2"});
  }
}

TEST_CASE(
    "TreeOverlay TuiController: tree_filter_mode, label, skip_prompt, and "
    "branch summary") {
  TempDir dir;
  const std::string agent = dir.Path() + "/agent";
  const std::string cap = dir.Path() + "/captures";
  std::filesystem::create_directories(agent);
  std::filesystem::create_directories(cap);
  MockProviderEnvironment env{dir.Path(), agent};
  ScopedEnv env_cap{"PIKE_MOCK_CAPTURE_DIR", cap};

  auto open_ctrl = [&]() {
    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.tui_mode = "fullscreen";
    opts.use_theme = "dark";
    return TuiTestSession{opts};
  };

  SUBCASE(
      "tree_filter_mode, Ctrl+X copy, Shift+L label, and skip_prompt switch") {
    REQUIRE(TryWriteFile(
        agent + "/config.json",
        R"({"tui":{"tree_filter_mode":"user_only","branch_summary":{"skip_prompt":true}}})"));
    auto s = open_ctrl();
    auto& ctrl = s.controller;
    ctrl.Start();
    TypeText(ctrl, "first prompt");
    PressKey(ctrl, Key::kEnter);
    TypeText(ctrl, "second prompt");
    PressKey(ctrl, Key::kEnter);
    const auto uids = UserIds(ctrl.State());
    REQUIRE(uids.size() == 2);

    TypeText(ctrl, "/tree");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.Overlays().ActiveTreeFilterMode() == TreeFilterMode::kUserOnly);
    MoveTreeTo(ctrl, Key::kUp, uids[0]);
    PressKey(ctrl, Key::kCtrlX);
    REQUIRE(s.host.clipboard_writes.size() == 1);
    CHECK(s.host.clipboard_writes[0] == "first prompt");

    TypeText(ctrl, "L");
    TypeText(ctrl, "anchor");
    PressKey(ctrl, Key::kEnter);
    REQUIRE(ctrl.State().labels.size() == 1);
    CHECK(ctrl.State().labels[0].label == "anchor");

    const std::size_t before = ctrl.State().records.size();
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.State().active_cursor == uids[0]);
    CHECK(ctrl.State().records.size() == before);
    ctrl.Stop();
  }

  SUBCASE(
      "branchSummary: custom instructions, reserve_tokens, No summary, and "
      "provider error") {
    REQUIRE(TryWriteFile(
        agent + "/config.json",
        R"({"tui":{"branch_summary":{"skip_prompt":false,"reserve_tokens":127960}}})"));
    auto s = open_ctrl();
    auto& ctrl = s.controller;
    ctrl.Start();
    TypeText(ctrl, "root");
    PressKey(ctrl, Key::kEnter);
    TypeText(ctrl, "early-dropped " + std::string(400, 'x'));
    PressKey(ctrl, Key::kEnter);
    TypeText(ctrl, "recent-kept");
    PressKey(ctrl, Key::kEnter);
    const auto uids = UserIds(ctrl.State());
    REQUIRE(uids.size() == 3);

    // Summarize with custom instructions + reserve_tokens omits early entry.
    TypeText(ctrl, "/tree");
    PressKey(ctrl, Key::kEnter);
    MoveTreeTo(ctrl, Key::kUp, uids[0]);
    PressKey(ctrl, Key::kEnter);
    REQUIRE(ctrl.Overlays().IsTreeSummaryPromptOpen());
    PressKey(ctrl, Key::kDown);
    PressKey(ctrl, Key::kDown);
    PressKey(ctrl, Key::kEnter);
    TypeText(ctrl, "focus API");
    PressKey(ctrl, Key::kEnter);
    CHECK(std::holds_alternative<BranchSummaryRecord>(
        ctrl.State().records.back().record));
    const std::string req = ReadFileOrEmpty(cap + "/request-3.json");
    CHECK(req.find("[Earlier records omitted]") != std::string::npos);
    CHECK(req.find("recent-kept") != std::string::npos);
    CHECK(req.find("early-dropped") == std::string::npos);
    CHECK(req.find("focus API") != std::string::npos);

    // No summary switches without appending BranchSummaryRecord.
    const std::size_t count = ctrl.State().records.size();
    TypeText(ctrl, "/tree");
    PressKey(ctrl, Key::kEnter);
    PressKey(ctrl, Key::kCtrlU);
    MoveTreeTo(ctrl, Key::kDown, uids[1]);
    PressKey(ctrl, Key::kEnter);
    PressKey(ctrl, Key::kEnter);  // Option 0: No summary
    CHECK(ctrl.State().active_cursor == uids[1]);
    CHECK(ctrl.State().records.size() == count);
    ctrl.Stop();

    // Provider error during branch summary preserves cursor.
    const std::string sse_dir = dir.Path() + "/sse-fail";
    std::filesystem::create_directories(sse_dir);
    const std::string hello = ReadFileOrEmpty(HelloFixturePath());
    for (int i = 0; i < 3; ++i) {
      REQUIRE(
          TryWriteFile(sse_dir + "/turn-" + std::to_string(i) + ".sse", hello));
    }
    ScopedEnv e1{"PIKE_MOCK_SSE_DIR", sse_dir};
    ScopedEnv e2{"PIKE_MOCK_SSE", std::nullopt};
    ScopedEnv e3{"PIKE_MOCK_ERROR",
                 std::string{"UpstreamServerError:summary down"}};
    auto s2 = open_ctrl();
    auto& c2 = s2.controller;
    c2.Start();
    TypeText(c2, "r1");
    PressKey(c2, Key::kEnter);
    TypeText(c2, "r2");
    PressKey(c2, Key::kEnter);
    const std::string leaf = c2.State().active_cursor;
    TypeText(c2, "/tree");
    PressKey(c2, Key::kEnter);
    MoveTreeTo(c2, Key::kUp, UserIds(c2.State())[0]);
    PressKey(c2, Key::kEnter);
    PressKey(c2, Key::kDown);
    PressKey(c2, Key::kEnter);
    CHECK(c2.State().active_cursor == leaf);
    CHECK(c2.StatusMessage().find("summary down") != std::string::npos);
    c2.Stop();
  }
}
