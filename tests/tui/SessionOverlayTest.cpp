#include "JsonlSessionStore.hpp"
#include "TuiTestHarness.hpp"

#include <doctest/doctest.h>

#include "Keybindings.hpp"
#include "OverlayController.hpp"
#include "Theme.hpp"
#include "pike/session/SessionDirectory.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using pike::session::ReadModelBase;
using pike::session::SessionSummary;
using pike::test::JoinLines;
using pike::test::MockProviderEnvironment;
using pike::test::OverlayDriver;
using pike::test::PressKey;
using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::test::TuiTestSession;
using pike::test::TypeText;
using pike::tui::CompletionItem;
using pike::tui::CompletionRequest;
using pike::tui::InputEvent;
using pike::tui::Key;
using pike::tui::KeybindingsManager;
using pike::tui::Theme;
using pike::tui::TuiOptions;
using pike::tui::detail::OverlayController;
using pike::tui::detail::OverlayKind;
using pike::tui::detail::SessionSortMode;

std::string WriteSampleSession(const std::string& dir, const std::string& id,
                               const std::string& cwd, const std::string& msg,
                               const std::string& name = {}) {
  auto store = pike::session::JsonlSessionStore::Open(dir, cwd);
  REQUIRE(store.has_value());
  REQUIRE(store
              ->CreateSessionWithRecord(
                  id, name, pike::session::UserPromptRecord{.text = msg})
              .has_value());
  const auto path = store->FindFileForSessionId(id);
  REQUIRE(path.has_value());
  return *path;
}

class RecordingHost final : public pike::test::RecordingOverlayHost {
 public:
  void OnRenameSession(const std::string& p, const std::string& n,
                       bool all) override {
    renames.emplace_back(p, n, all);
  }
  void OnDeleteSession(const std::string& p, bool all) override {
    deletes.emplace_back(p, all);
  }
  void OnAcceptCompletion(const CompletionRequest& r, const CompletionItem& i,
                          bool submit) override {
    completions.emplace_back(i.insert, submit, r.kind);
  }
  std::vector<std::tuple<std::string, std::string, bool>> renames{};
  std::vector<std::pair<std::string, bool>> deletes{};
  std::vector<std::tuple<std::string, bool, CompletionRequest::Kind>>
      completions{};
};

SessionSummary MakeSummary(std::string id, std::string path, std::string cwd,
                           std::int64_t updated_ms, std::size_t msgs,
                           std::string name, std::string first_msg,
                           std::string parent = {}) {
  SessionSummary s;
  s.session_id = std::move(id);
  s.path = std::move(path);
  s.cwd = std::move(cwd);
  s.parent_session_path = std::move(parent);
  s.created_ms = updated_ms - 1000;
  s.updated_ms = updated_ms;
  s.record_count = msgs;
  s.message_count = msgs;
  s.name = std::move(name);
  s.first_message = first_msg;
  s.title = !s.name.empty() ? s.name : std::move(first_msg);
  return s;
}

}  // namespace

TEST_CASE(
    "SessionOverlay: threaded sort, filters, search modes, rename/delete, and "
    "completion") {
  SUBCASE(
      "SessionDirectory rename and delete validate inputs and update JSONL") {
    TempDir dir;
    const std::string s1 =
        WriteSampleSession(dir.Path(), "s-1", dir.Path(), "init");
    CHECK_FALSE(pike::session::RenamePersistedSession("", "x").has_value());
    CHECK_FALSE(
        pike::session::RenamePersistedSession(s1, " \n\t ").has_value());
    REQUIRE(pike::session::RenamePersistedSession(s1, "Sprint\nTwelve \r")
                .has_value());
    auto listed = pike::session::ListPersistedSessions(dir.Path(), dir.Path());
    REQUIRE(listed.has_value());
    REQUIRE(listed->size() == 1);
    CHECK((*listed)[0].name == "Sprint Twelve");
    REQUIRE(pike::session::DeletePersistedSession(s1).has_value());
    CHECK(
        pike::session::ListPersistedSessions(dir.Path(), dir.Path())->empty());
  }

  SUBCASE(
      "threaded hierarchy, sort cycling, named filter, path toggle, and cycle "
      "safety") {
    OverlayController ov;
    KeybindingsManager kb;
    RecordingHost host;
    ReadModelBase base;
    const std::vector<SessionSummary> sessions{
        MakeSummary("root-old", "/s/ro.jsonl", "/a", 1000, 12, "Alpha", "a"),
        MakeSummary("root-mid", "/s/rm.jsonl", "/b", 5000, 30, "", "b"),
        MakeSummary("child-1", "/s/c1.jsonl", "/a", 2000, 4, "Fork1", "f1",
                    "/s/ro.jsonl"),
        MakeSummary("grand", "/s/gr.jsonl", "/a", 9000, 2, "Leaf", "l",
                    "/s/c1.jsonl"),
    };
    ov.OpenSessionOverlay(sessions, false);
    REQUIRE(ov.SessionRows().size() == 5);
    CHECK(ov.SessionSummaries()[ov.SessionRows()[1].summary_index].session_id ==
          "root-old");
    CHECK(ov.SessionRows()[3].depth == 2);
    CHECK(JoinLines(
              ov.BuildModalOverlay(base, Theme::Dark(false), 100, 24)->lines,
              true)
              .find("└─ ") != std::string::npos);

    // Select "grand" (row 3), cycle Threaded -> Recent -> Messages; selection
    // follows it.
    for (int i = 0; i < 3; ++i)
      ov.HandleKey({.key = Key::kDown}, kb, base, host);
    ov.HandleKey({.key = Key::kCtrlS}, kb, base, host);
    CHECK(ov.SessionSort() == SessionSortMode::kRecent);
    CHECK(ov.SelectorIndex() == 1);
    ov.HandleKey({.key = Key::kCtrlS}, kb, base, host);
    CHECK(ov.SessionSort() == SessionSortMode::kMessages);
    CHECK(ov.SelectorIndex() == 4);

    // Named-only & path visibility toggles.
    ov.HandleKey({.key = Key::kCtrlN}, kb, base, host);
    CHECK(ov.SessionRows().size() == 3);
    ov.HandleKey({.key = Key::kCtrlP}, kb, base, host);
    CHECK(JoinLines(
              ov.BuildModalOverlay(base, Theme::Dark(false), 100, 24)->lines,
              true)
              .find("gr.jsonl") != std::string::npos);

    // Mutual parent cycles never hang.
    ov.OpenSessionOverlay(
        {MakeSummary("a", "/s/a.jsonl", "/w", 10, 1, "A", "a", "/s/b.jsonl"),
         MakeSummary("b", "/s/b.jsonl", "/w", 20, 2, "B", "b", "/s/a.jsonl")},
        false);
    CHECK(ov.SessionRows().size() == 3);
  }

  SUBCASE(
      "search (multi-token, fuzzy, phrase, regex), delete guard, and inline "
      "rename") {
    OverlayController ov;
    KeybindingsManager kb;
    RecordingHost host;
    ReadModelBase base;
    base.session_locator = "/s/active.jsonl";
    base.session_id = "active-id";
    OverlayDriver driver{ov, kb, base, host};

    ov.OpenSessionOverlay(
        {MakeSummary("active-id", "/s/active.jsonl", "/repo/a", 9000, 5,
                     "Active", "hi"),
         MakeSummary("11112222", "/s/one.jsonl", "/repo/pay", 8000, 10,
                     "Billing Fix", "fix invoice 404 bug"),
         MakeSummary("33334444", "/s/two.jsonl", "/repo/ml", 7000, 3,
                     "Tokenizer Cleanup", "unicode")},
        true, base.session_locator, base.session_id);
    CHECK(ov.SelectorIndex() == 1);

    // Active session cannot be deleted.
    ov.HandleKey({.key = Key::kCtrlD}, kb, base, host);
    CHECK(ov.PendingDeleteSession().empty());

    // Search queries: multi-token, fuzzy, quoted phrase, regex, malformed
    // regex.
    const std::vector<std::pair<const char*, std::size_t>> queries{
        {"invoice bug", 1},      {"tkcln", 1},
        {"\"invoice 404\"", 1},  {"re:^billing\\s+fix$", 1},
        {"re:(404|unicode)", 2}, {"re:[unclosed", 0},
    };
    for (const auto& [q, expected] : queries) {
      ov.HandleKey({.key = Key::kCtrlU}, kb, base, host);
      driver.Type(q);
      CHECK(ov.SessionRows().size() == expected);
    }

    // Confirm delete & inline rename on inactive row.
    ov.HandleKey({.key = Key::kCtrlU}, kb, base, host);
    ov.HandleKey({.key = Key::kDown}, kb, base, host);
    ov.HandleKey({.key = Key::kDown}, kb, base, host);
    ov.HandleKey({.key = Key::kCtrlD}, kb, base, host);
    ov.HandleKey({.key = Key::kEnter}, kb, base, host);
    REQUIRE(host.deletes.size() == 1);
    CHECK(host.deletes[0].first == "/s/one.jsonl");

    ov.HandleKey({.key = Key::kCtrlR}, kb, base, host);
    ov.HandleKey({.key = Key::kCtrlU}, kb, base, host);
    driver.Type("Renamed");
    ov.HandleKey({.key = Key::kEnter}, kb, base, host);
    REQUIRE(host.renames.size() == 1);
    CHECK(std::get<1>(host.renames[0]) == "Renamed");
  }

  SUBCASE(
      "TuiController live/offline rename, JSONL delete, and completion Tab vs "
      "Enter") {
    TempDir dir;
    const std::string sdir = dir.Path() + "/sessions";
    std::error_code ec;
    std::filesystem::create_directories(sdir, ec);
    const std::string active =
        WriteSampleSession(sdir, "act", dir.Path(), "p1", "Old Act");
    (void)WriteSampleSession(sdir, "off", dir.Path(), "p2", "Old Off");
    (void)WriteSampleSession(sdir, "del", dir.Path(), "p3", "Del Me");

    MockProviderEnvironment env{
        dir.Path(),
        dir.Path() + "/agent",
        {.models =
             R"([{"id":"gpt-4o-mini","name":"GPT-4o mini","provider":"openai","context_window":128000}])"}};
    ScopedEnv env_sdir{"PIKE_SESSION_DIR", sdir};
    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::Open(active, sdir);
    opts.tui_mode = "fullscreen";
    opts.use_theme = "dark";
    TuiTestSession session{opts};
    auto& ctrl = session.controller;
    ctrl.SetTrashCommandForTest("");
    ctrl.Start();

    TypeText(ctrl, "/resume");
    PressKey(ctrl, Key::kEnter);
    REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kSession);
    auto move_to = [&](std::string_view id) {
      const auto& rows = ctrl.Overlays().SessionRows();
      const auto& sums = ctrl.Overlays().SessionSummaries();
      for (std::size_t i = 0; i < rows.size(); ++i) {
        if (!rows[i].is_new_session &&
            sums[rows[i].summary_index].session_id == id) {
          while (ctrl.Overlays().SelectorIndex() != i)
            PressKey(ctrl, Key::kDown);
          return;
        }
      }
      FAIL("row not found");
    };
    move_to("act");
    PressKey(ctrl, Key::kCtrlR);
    PressKey(ctrl, Key::kCtrlU);
    TypeText(ctrl, "New Act");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.State().session_name == "New Act");

    move_to("del");
    PressKey(ctrl, Key::kCtrlD);
    PressKey(ctrl, Key::kCtrlD);
    CHECK(pike::session::ListPersistedSessions(sdir, dir.Path())->size() == 2);
    ctrl.Stop();

    // Completion overlay: Tab accepts without submit; Enter submits slash, not
    // path.
    OverlayController ov;
    KeybindingsManager kb;
    RecordingHost host;
    ReadModelBase base;
    auto open_slash = [&]() {
      ov.OpenCompletion({.kind = CompletionRequest::Kind::kSlashCommand,
                         .token = "/s",
                         .replace_end = 2},
                        {{.label = "/settings", .insert = "/settings"}});
    };
    open_slash();
    ov.HandleKey({.key = Key::kTab}, kb, base, host);
    open_slash();
    ov.HandleKey({.key = Key::kEnter}, kb, base, host);
    ov.OpenCompletion({.kind = CompletionRequest::Kind::kFilePath,
                       .token = "a",
                       .replace_end = 1},
                      {{.label = "a.txt", .insert = "a.txt"}});
    ov.HandleKey({.key = Key::kEnter}, kb, base, host);
    REQUIRE(host.completions.size() == 3);
    CHECK_FALSE(std::get<1>(host.completions[0]));
    CHECK(std::get<1>(host.completions[1]));
    CHECK_FALSE(std::get<1>(host.completions[2]));
  }
}
