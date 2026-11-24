#include <doctest/doctest.h>

#include "DifferentialRenderer.hpp"
#include "Keybindings.hpp"
#include "OverlayController.hpp"
#include "TerminalHost.hpp"
#include "TerminalInput.hpp"
#include "SqliteSessionStore.hpp"
#include "Theme.hpp"
#include "TuiController.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/tui/TuiApp.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using pike::frontend::FrontendRuntime;
using pike::session::ReadModelBase;
using pike::session::SessionSummary;
using pike::tui::CompletionItem;
using pike::tui::CompletionRequest;
using pike::tui::DifferentialRenderer;
using pike::tui::InputEvent;
using pike::tui::Key;
using pike::tui::KeybindingsManager;
using pike::tui::TerminalCapabilities;
using pike::tui::Theme;
using pike::tui::TuiMode;
using pike::tui::TuiOptions;
using pike::tui::detail::OverlayController;
using pike::tui::detail::OverlayHost;
using pike::tui::detail::OverlayKind;
using pike::tui::detail::SelectorItem;
using pike::tui::detail::SessionSortMode;
using pike::tui::detail::TerminalHost;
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
    std::string tmpl = "/tmp/pike-session-overlay-XXXXXX";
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

std::string WriteSampleSession(const std::string& dir, const std::string& id,
                               const std::string& cwd,
                               const std::string& user_msg,
                               const std::string& name = {},
                               const std::string& parent_session = {}) {
  auto store = pike::session::SqliteSessionStore::Open(dir, cwd);
  REQUIRE(store.has_value());
  const pike::session::ConversationRecord rec = pike::session::UserPromptRecord{
      .text = user_msg.empty() ? "init" : user_msg};
  REQUIRE(store->CreateSessionWithRecord(id, name, rec, parent_session)
              .has_value());
  return store->LocatorFor(id);
}

class RecordingOverlayHost final : public OverlayHost {
 public:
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
  void OnSwitchBranch(const pike::tui::detail::BranchSwitchRequest&) override {}
  void OnSetEntryLabel(const std::string&,
                       const std::optional<std::string>&) override {}
  void OnCopyTreeNode(const std::string&) override {}
  void OnForkSession(const std::string&) override {}
  void OnSetProjectTrust(const std::string&) override {}
  void OnMcpSubcommand(const std::string&) override {}
  void OnSessionSelected(const std::string& value) override {
    selected_values.push_back(value);
  }
  void OnToggleSessionScope(bool all_dirs) override {
    toggle_scope_calls.push_back(all_dirs);
  }
  void OnRenameSession(const std::string& path, const std::string& new_name,
                       bool all_dirs) override {
    rename_calls.push_back({path, new_name, all_dirs});
  }
  void OnDeleteSession(const std::string& path, bool all_dirs) override {
    delete_calls.push_back({path, all_dirs});
  }
  void OnAcceptCompletion(const CompletionRequest& request,
                          const CompletionItem& item, bool submit) override {
    completion_accepts.push_back({item.insert, submit, request.kind});
  }
  std::vector<std::tuple<std::string, bool, CompletionRequest::Kind>>
      completion_accepts{};
  void OnRefreshCompletion(bool) override {}
  void OnStatusMessage(std::string message) override {
    status_messages.push_back(std::move(message));
  }
  void OnRequestRender() override { ++render_count; }

  struct RenameCall {
    std::string path;
    std::string new_name;
    bool all_dirs;
  };
  struct DeleteCall {
    std::string path;
    bool all_dirs;
  };

  std::vector<std::string> selected_values{};
  std::vector<bool> toggle_scope_calls{};
  std::vector<RenameCall> rename_calls{};
  std::vector<DeleteCall> delete_calls{};
  std::vector<std::string> status_messages{};
  int render_count{0};
};

class FakeTerminalHost final : public TerminalHost {
 public:
  pike::Status CopyToClipboard(std::string_view,
                               const TerminalCapabilities&) override {
    return pike::Ok();
  }
  pike::Result<std::string> EditExternally(std::string_view,
                                           std::string_view) override {
    return std::string{};
  }
  void SetKeepAwake(bool) override {}
  void NotifyTurnComplete() override {}
  void SuspendProcess() override {}
  void RequestExit(int code) override { exit_code = code; }
  std::optional<int> exit_code{};
};

std::string JoinLines(const std::vector<std::string>& lines) {
  std::string out;
  for (const std::string& l : lines) {
    out += l;
    out.push_back('\n');
  }
  return out;
}

void SendText(OverlayController& ov, const KeybindingsManager& kb,
              const ReadModelBase& base, OverlayHost& host,
              std::string_view text) {
  for (const char c : text) {
    ov.HandleKey(InputEvent{.key = Key::kText, .text = std::string(1, c)}, kb,
                 base, host);
  }
}

SessionSummary MakeSummary(std::string id, std::string path, std::string cwd,
                           std::int64_t updated_ms, std::size_t msg_count,
                           std::string name, std::string first_msg,
                           std::string parent_path = {}) {
  SessionSummary s;
  s.session_id = std::move(id);
  s.path = std::move(path);
  s.cwd = std::move(cwd);
  s.parent_session_path = std::move(parent_path);
  s.created_ms = updated_ms - 1000;
  s.updated_ms = updated_ms;
  s.record_count = msg_count;
  s.message_count = msg_count;
  s.name = std::move(name);
  s.first_message = first_msg;
  s.title = !s.name.empty() ? s.name : std::move(first_msg);
  return s;
}

std::string HelloFixturePath() {
  return std::string{PIKE_TEST_FIXTURE_DIR} + "/mock_openai_hello.sse";
}

constexpr const char* kModelJson = R"([
  {"id":"gpt-4o-mini","name":"GPT-4o mini","provider":"openai","context_window":128000,"max_output_tokens":16384,"input_modalities":["text"]}
])";

}  // namespace

TEST_CASE(
    "SessionDirectory: RenamePersistedSession and DeletePersistedSession "
    "update SQLite sessions") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());

  const std::string s1 =
      WriteSampleSession(dir.Path(), "sess-rename-1", dir.Path(),
                         "initial question", /*name=*/{}, /*parent=*/{});

  // Rejects invalid arguments cleanly.
  CHECK(!pike::session::RenamePersistedSession("", "valid").has_value());
  CHECK(!pike::session::RenamePersistedSession(dir.Path() + "/bad.txt", "valid")
             .has_value());
  CHECK(!pike::session::RenamePersistedSession(dir.Path() + "/missing.jsonl",
                                               "valid")
             .has_value());
  CHECK(!pike::session::RenamePersistedSession(s1, "   \n\t  ").has_value());

  REQUIRE(pike::session::RenamePersistedSession(s1, "Sprint\nTwelve  \r")
              .has_value());

  auto listed = pike::session::ListPersistedSessions(dir.Path(), dir.Path());
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  CHECK((*listed)[0].name == "Sprint Twelve");
  CHECK((*listed)[0].title == "Sprint Twelve");

  REQUIRE(pike::session::RenamePersistedSession(s1, "Final Name").has_value());
  listed = pike::session::ListPersistedSessions(dir.Path(), dir.Path());
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  CHECK((*listed)[0].name == "Final Name");
  CHECK((*listed)[0].title == "Final Name");

  REQUIRE(pike::session::DeletePersistedSession(s1).has_value());
  listed = pike::session::ListPersistedSessions(dir.Path(), dir.Path());
  REQUIRE(listed.has_value());
  CHECK(listed->empty());
}

TEST_CASE(
    "SessionOverlay: threaded hierarchy, sort cycling, named filter, path "
    "toggle") {
  OverlayController ov;
  KeybindingsManager kb;
  RecordingOverlayHost host;
  ReadModelBase base;
  const Theme theme = Theme::Dark(false);

  const std::string p_old_root = "/tmp/sessions/root-old.jsonl";
  const std::string p_mid_root = "/tmp/sessions/root-mid.jsonl";
  const std::string p_child1 = "/tmp/sessions/child-1.jsonl";
  const std::string p_child2 = "/tmp/sessions/child-2.jsonl";
  const std::string p_grandchild = "/tmp/sessions/grandchild.jsonl";

  std::vector<SessionSummary> sessions{
      // Old root has the newest grandchild, so its subtree ranks above mid!
      MakeSummary("root-old", p_old_root, "/work/alpha", 1000, 12, "Alpha Root",
                  "start alpha"),
      MakeSummary("root-mid", p_mid_root, "/work/beta", 5000, 30, "",
                  "unnamed beta"),
      MakeSummary("child-1", p_child1, "/work/alpha", 2000, 4, "First Fork",
                  "fork one", p_old_root),
      MakeSummary("child-2", p_child2, "/work/alpha", 3000, 8, "", "fork two",
                  p_old_root),
      MakeSummary("grand", p_grandchild, "/work/alpha", 9000, 2, "Grand Leaf",
                  "leaf prompt", p_child1),
  };

  ov.OpenSessionOverlay(sessions, /*all_dirs=*/false);
  REQUIRE(ov.Kind() == OverlayKind::kSession);
  REQUIRE(ov.SessionSort() == SessionSortMode::kThreaded);

  // Threaded order: [+ new, root-old, child-1, grandchild, child-2, root-mid].
  REQUIRE(ov.SessionRows().size() == 6);
  CHECK(ov.SessionRows()[0].is_new_session);
  CHECK(ov.SessionSummaries()[ov.SessionRows()[1].summary_index].session_id ==
        "root-old");
  CHECK(ov.SessionRows()[1].depth == 0);
  CHECK(ov.SessionSummaries()[ov.SessionRows()[2].summary_index].session_id ==
        "child-1");
  CHECK(ov.SessionRows()[2].depth == 1);
  CHECK(ov.SessionSummaries()[ov.SessionRows()[3].summary_index].session_id ==
        "grand");
  CHECK(ov.SessionRows()[3].depth == 2);
  CHECK(ov.SessionSummaries()[ov.SessionRows()[4].summary_index].session_id ==
        "child-2");
  CHECK(ov.SessionRows()[4].depth == 1);
  CHECK(ov.SessionSummaries()[ov.SessionRows()[5].summary_index].session_id ==
        "root-mid");

  auto spec = ov.BuildModalOverlay(base, theme, 100, 24);
  REQUIRE(spec.has_value());
  std::string rendered = JoinLines(spec->lines);
  CHECK(rendered.find("Threaded") != std::string::npos);
  CHECK(rendered.find("├─ ") != std::string::npos);
  CHECK(rendered.find("└─ ") != std::string::npos);
  CHECK(rendered.find("│  ") != std::string::npos);

  // Move selection onto "grand" (row 3) and cycle sort via Ctrl+S:
  // Threaded -> Recent (updated_ms desc) -> Messages (message_count desc).
  ov.HandleKey(InputEvent{.key = Key::kDown}, kb, base, host);
  ov.HandleKey(InputEvent{.key = Key::kDown}, kb, base, host);
  ov.HandleKey(InputEvent{.key = Key::kDown}, kb, base, host);
  CHECK(ov.SelectorIndex() == 3);

  ov.HandleKey(InputEvent{.key = Key::kCtrlS}, kb, base, host);
  CHECK(ov.SessionSort() == SessionSortMode::kRecent);
  // Selection stayed on "grand" (which is now row 1: [+ new, grand,
  // root-mid...]).
  CHECK(ov.SelectorIndex() == 1);
  CHECK(ov.SessionSummaries()[ov.SessionRows()[2].summary_index].session_id ==
        "root-mid");

  ov.HandleKey(InputEvent{.key = Key::kCtrlS}, kb, base, host);
  CHECK(ov.SessionSort() == SessionSortMode::kMessages);
  // root-mid has 30 messages, root-old has 12, child-2 has 8, child-1 has 4,
  // grand has 2 -> grand moved to row 5 and remained selected!
  CHECK(ov.SelectorIndex() == 5);
  CHECK(ov.SessionSummaries()[ov.SessionRows()[1].summary_index].session_id ==
        "root-mid");
  CHECK(ov.SessionSummaries()[ov.SessionRows()[2].summary_index].session_id ==
        "root-old");

  // Ctrl+N toggles named-only filter (excludes +new and unnamed sessions).
  ov.HandleKey(InputEvent{.key = Key::kCtrlN}, kb, base, host);
  CHECK(ov.SessionNamedOnly());
  REQUIRE(ov.SessionRows().size() == 3);
  for (const auto& row : ov.SessionRows()) {
    CHECK_FALSE(row.is_new_session);
    CHECK_FALSE(ov.SessionSummaries()[row.summary_index].name.empty());
  }
  ov.HandleKey(InputEvent{.key = Key::kCtrlN}, kb, base, host);
  CHECK_FALSE(ov.SessionNamedOnly());

  // Ctrl+P toggles session path visibility in rendered output.
  CHECK_FALSE(ov.SessionShowPath());
  ov.HandleKey(InputEvent{.key = Key::kCtrlP}, kb, base, host);
  CHECK(ov.SessionShowPath());
  spec = ov.BuildModalOverlay(base, theme, 100, 24);
  REQUIRE(spec.has_value());
  rendered = JoinLines(spec->lines);
  CHECK(rendered.find("grandchild.jsonl") != std::string::npos);
  CHECK(rendered.find("path (on)") != std::string::npos);

  // Cycle safety: mutual parent cycle in metadata must never hang or loop.
  std::vector<SessionSummary> cyclic{
      MakeSummary("cyc-a", "/tmp/sessions/ca.jsonl", "/work", 100, 1, "A", "a",
                  "/tmp/sessions/cb.jsonl"),
      MakeSummary("cyc-b", "/tmp/sessions/cb.jsonl", "/work", 200, 2, "B", "b",
                  "/tmp/sessions/ca.jsonl"),
  };
  ov.OpenSessionOverlay(cyclic, /*all_dirs=*/false);
  CHECK(ov.SessionRows().size() == 3);
}

TEST_CASE(
    "SessionOverlay: search (fuzzy, phrase, multi-field, re: regex) and "
    "Ctrl+Backspace vs Ctrl+D") {
  OverlayController ov;
  KeybindingsManager kb;
  RecordingOverlayHost host;
  ReadModelBase base;
  base.session_file = "/tmp/sessions/active.jsonl";
  base.session_id = "active-id";

  std::vector<SessionSummary> sessions{
      MakeSummary("active-id", "/tmp/sessions/active.jsonl", "/repo/active",
                  9000, 5, "Active Session", "hello active"),
      MakeSummary("11112222-uuid", "/tmp/sessions/one.jsonl",
                  "/repo/payment-service", 8000, 10, "Billing Fix",
                  "fix invoice 404 bug"),
      MakeSummary("33334444-uuid", "/tmp/sessions/two.jsonl", "/repo/ml-core",
                  7000, 3, "Tokenizer Cleanup", "unicode normalization"),
  };

  ov.OpenSessionOverlay(sessions, /*all_dirs=*/true, base.session_file,
                        base.session_id);
  // Active session is pre-highlighted on open.
  CHECK(ov.SelectorIndex() == 1);

  // Active session cannot be deleted.
  ov.HandleKey(InputEvent{.key = Key::kCtrlD}, kb, base, host);
  CHECK(ov.PendingDeleteSession().empty());
  REQUIRE(!host.status_messages.empty());
  if (!host.status_messages.empty()) {
    CHECK(host.status_messages.back() == "cannot delete active session");
  }

  // Move to inactive session ("Billing Fix", index 2). Ctrl+Backspace with
  // empty filter enters delete confirmation (non-invasive alias).
  ov.HandleKey(InputEvent{.key = Key::kDown}, kb, base, host);
  CHECK(ov.SelectorIndex() == 2);
  ov.HandleKey(InputEvent{.key = Key::kBackspace, .ctrl = true}, kb, base,
               host);
  CHECK(ov.PendingDeleteSession() == "/tmp/sessions/one.jsonl");

  // Pressing Esc cancels delete confirmation WITHOUT closing /resume!
  ov.HandleKey(InputEvent{.key = Key::kEscape}, kb, base, host);
  CHECK(ov.IsOpen());
  CHECK(ov.PendingDeleteSession().empty());

  // Typing "invoice bug" matches first_message across tokens; Ctrl+Backspace
  // now erases the previous word ("bug") instead of deleting a session!
  SendText(ov, kb, base, host, "invoice bug");
  CHECK(ov.Filter() == "invoice bug");
  REQUIRE(ov.SessionRows().size() == 1);
  CHECK(ov.SessionSummaries()[ov.SessionRows()[0].summary_index].session_id ==
        "11112222-uuid");

  ov.HandleKey(InputEvent{.key = Key::kBackspace, .ctrl = true}, kb, base,
               host);
  CHECK(ov.PendingDeleteSession().empty());
  CHECK(ov.Filter() == "invoice ");

  // Clear filter with Ctrl+U, test search by cwd and session_id and quoted
  // phrase.
  ov.HandleKey(InputEvent{.key = Key::kCtrlU}, kb, base, host);
  CHECK(ov.Filter().empty());

  SendText(ov, kb, base, host, "ml-core");
  REQUIRE(ov.SessionRows().size() == 1);
  CHECK(ov.SessionSummaries()[ov.SessionRows()[0].summary_index].session_id ==
        "33334444-uuid");

  ov.HandleKey(InputEvent{.key = Key::kCtrlU}, kb, base, host);
  SendText(ov, kb, base, host, "33334444");
  REQUIRE(ov.SessionRows().size() == 1);
  CHECK(ov.SessionSummaries()[ov.SessionRows()[0].summary_index].session_id ==
        "33334444-uuid");

  // Fuzzy match (non-contiguous subsequence "tkcln" -> "Tokenizer Cleanup").
  ov.HandleKey(InputEvent{.key = Key::kCtrlU}, kb, base, host);
  SendText(ov, kb, base, host, "tkcln");
  REQUIRE(ov.SessionRows().size() == 1);
  CHECK(ov.SessionSummaries()[ov.SessionRows()[0].summary_index].session_id ==
        "33334444-uuid");

  // Quoted exact phrase.
  ov.HandleKey(InputEvent{.key = Key::kCtrlU}, kb, base, host);
  SendText(ov, kb, base, host, "\"invoice 404\"");
  REQUIRE(ov.SessionRows().size() == 1);
  CHECK(ov.SessionSummaries()[ov.SessionRows()[0].summary_index].session_id ==
        "11112222-uuid");

  // Regex `re:<pattern>` tests (case-insensitive, anchors, classes,
  // alternation) plus malformed regex handling without crashing or throwing.
  ov.HandleKey(InputEvent{.key = Key::kCtrlU}, kb, base, host);
  SendText(ov, kb, base, host, "re:^billing\\s+fix$");
  REQUIRE(ov.SessionRows().size() == 1);
  CHECK(ov.SessionSummaries()[ov.SessionRows()[0].summary_index].session_id ==
        "11112222-uuid");

  ov.HandleKey(InputEvent{.key = Key::kCtrlU}, kb, base, host);
  SendText(ov, kb, base, host, "re:(404|unicode)");
  CHECK(ov.SessionRows().size() == 2);

  ov.HandleKey(InputEvent{.key = Key::kCtrlU}, kb, base, host);
  SendText(ov, kb, base, host, "re:[unclosed");
  CHECK(ov.SessionRows().empty());
  const auto err_spec = ov.BuildModalOverlay(base, Theme::Dark(false), 100, 24);
  REQUIRE(err_spec.has_value());
  CHECK(JoinLines(err_spec->lines).find("Invalid regex") != std::string::npos);

  // Two-step Ctrl+D -> Enter confirms deletion on non-active session.
  ov.HandleKey(InputEvent{.key = Key::kCtrlU}, kb, base, host);
  ov.HandleKey(InputEvent{.key = Key::kDown}, kb, base, host);
  ov.HandleKey(InputEvent{.key = Key::kDown}, kb, base, host);
  ov.HandleKey(InputEvent{.key = Key::kCtrlD}, kb, base, host);
  CHECK(ov.PendingDeleteSession() == "/tmp/sessions/one.jsonl");
  ov.HandleKey(InputEvent{.key = Key::kEnter}, kb, base, host);
  REQUIRE(host.delete_calls.size() == 1);
  CHECK(host.delete_calls[0].path == "/tmp/sessions/one.jsonl");
  CHECK(host.delete_calls[0].all_dirs == true);

  // Inline rename via Ctrl+R: prefilled with name, Esc cancels without closing,
  // Enter submits new name.
  ov.HandleKey(InputEvent{.key = Key::kCtrlR}, kb, base, host);
  CHECK(ov.IsSessionRenaming());
  CHECK(ov.SessionRenameBuffer() == "Billing Fix");
  ov.HandleKey(InputEvent{.key = Key::kEscape}, kb, base, host);
  CHECK_FALSE(ov.IsSessionRenaming());
  CHECK(ov.IsOpen());

  ov.HandleKey(InputEvent{.key = Key::kCtrlR}, kb, base, host);
  CHECK(ov.IsSessionRenaming());
  ov.HandleKey(InputEvent{.key = Key::kCtrlU}, kb, base, host);
  // Empty name stays in rename mode.
  ov.HandleKey(InputEvent{.key = Key::kEnter}, kb, base, host);
  CHECK(ov.IsSessionRenaming());
  SendText(ov, kb, base, host, "Renamed Billing");
  ov.HandleKey(InputEvent{.key = Key::kEnter}, kb, base, host);
  CHECK_FALSE(ov.IsSessionRenaming());
  REQUIRE(host.rename_calls.size() == 1);
  CHECK(host.rename_calls[0].path == "/tmp/sessions/one.jsonl");
  CHECK(host.rename_calls[0].new_name == "Renamed Billing");
  CHECK(host.rename_calls[0].all_dirs == true);
}

TEST_CASE(
    "SessionOverlay: TuiController live/offline rename and SQLite delete") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string sessions_dir = dir.Path() + "/sessions";
  std::error_code ec;
  std::filesystem::create_directories(sessions_dir, ec);

  const std::string active_file = WriteSampleSession(
      sessions_dir, "active-sess", dir.Path(), "active prompt", "Old Active");
  const std::string offline_file =
      WriteSampleSession(sessions_dir, "offline-sess", dir.Path(),
                         "offline prompt", "Old Offline");
  const std::string delete_file = WriteSampleSession(
      sessions_dir, "delete-sess", dir.Path(), "delete prompt", "Delete Me");
  (void)offline_file;
  (void)delete_file;

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::string{kModelJson}};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};
  ScopedEnv env_session_dir{"PIKE_SESSION_DIR", sessions_dir};

  TuiOptions opts;
  opts.runtime.session =
      pike::session::SessionOpenSpec::Open(active_file, sessions_dir);
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";

  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());

  std::string output;
  DifferentialRenderer renderer(
      -1, TuiMode::kFullscreen,
      [&output](std::string_view chunk) { output.append(chunk); });
  renderer.SetSize(100, 24);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.Start();

  for (const char c : std::string_view{"/resume"}) {
    ctrl.HandleInputEvent(
        InputEvent{.key = Key::kText, .text = std::string(1, c)});
  }
  ctrl.HandleInputEvent(InputEvent{.key = Key::kEnter});
  REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kSession);

  const auto find_row_by_id =
      [&](std::string_view id) -> std::optional<std::size_t> {
    const auto& rows = ctrl.Overlays().SessionRows();
    const auto& sums = ctrl.Overlays().SessionSummaries();
    for (std::size_t i = 0; i < rows.size(); ++i) {
      if (!rows[i].is_new_session &&
          sums[rows[i].summary_index].session_id == id) {
        return i;
      }
    }
    return std::nullopt;
  };

  auto move_to_id = [&](std::string_view id) {
    const auto target = find_row_by_id(id);
    REQUIRE(target.has_value());
    while (ctrl.Overlays().SelectorIndex() != *target) {
      ctrl.HandleInputEvent(InputEvent{.key = Key::kDown});
    }
  };

  // 1. Rename currently active session via Ctrl+R.
  move_to_id("active-sess");
  ctrl.HandleInputEvent(InputEvent{.key = Key::kCtrlR});
  CHECK(ctrl.Overlays().IsSessionRenaming());
  ctrl.HandleInputEvent(InputEvent{.key = Key::kCtrlU});
  for (const char c : std::string_view{"Renamed Active"}) {
    ctrl.HandleInputEvent(
        InputEvent{.key = Key::kText, .text = std::string(1, c)});
  }
  ctrl.HandleInputEvent(InputEvent{.key = Key::kEnter});
  CHECK(ctrl.State().session_name == "Renamed Active");
  CHECK(ctrl.StatusMessage() == "session named: Renamed Active");

  // 2. Rename an inactive persisted session via Ctrl+R.
  move_to_id("offline-sess");
  ctrl.HandleInputEvent(InputEvent{.key = Key::kCtrlR});
  ctrl.HandleInputEvent(InputEvent{.key = Key::kCtrlU});
  for (const char c : std::string_view{"Renamed Offline"}) {
    ctrl.HandleInputEvent(
        InputEvent{.key = Key::kText, .text = std::string(1, c)});
  }
  ctrl.HandleInputEvent(InputEvent{.key = Key::kEnter});
  CHECK(ctrl.StatusMessage() == "session named: Renamed Offline");

  // 3. Delete an inactive SQLite session via Ctrl+D -> Ctrl+D.
  move_to_id("delete-sess");
  ctrl.HandleInputEvent(InputEvent{.key = Key::kCtrlD});
  ctrl.HandleInputEvent(InputEvent{.key = Key::kCtrlD});
  CHECK(ctrl.StatusMessage() == "deleted session");
  CHECK_FALSE(find_row_by_id("delete-sess").has_value());

  auto listed = pike::session::ListPersistedSessions(sessions_dir, dir.Path());
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 2);
  ctrl.Stop();
}

TEST_CASE(
    "Completion overlay: Tab accepts without submit, Enter runs the "
    "completed slash command") {
  OverlayController ov;
  KeybindingsManager kb;
  RecordingOverlayHost host;
  ReadModelBase base;

  const auto open_slash_menu = [&ov]() {
    ov.OpenCompletion(
        CompletionRequest{.kind = CompletionRequest::Kind::kSlashCommand,
                          .token = "/set",
                          .replace_begin = 0,
                          .replace_end = 4},
        {CompletionItem{.label = "/settings  open interactive settings",
                        .insert = "/settings"},
         CompletionItem{.label = "/session   show session stats",
                        .insert = "/session"}});
  };

  // Tab accepts the highlighted candidate without requesting a submit
  // (pi parity: editor.ts routes Tab on an open menu to applyCompletion).
  open_slash_menu();
  REQUIRE(ov.Kind() == OverlayKind::kComplete);
  ov.HandleKey(InputEvent{.key = Key::kTab}, kb, base, host);
  REQUIRE(host.completion_accepts.size() == 1);
  CHECK(std::get<0>(host.completion_accepts[0]) == "/settings");
  CHECK(std::get<1>(host.completion_accepts[0]) == false);
  CHECK(std::get<2>(host.completion_accepts[0]) ==
        CompletionRequest::Kind::kSlashCommand);
  CHECK(ov.Kind() != OverlayKind::kComplete);

  // Enter on the command-name menu accepts and requests a submit so the
  // completed command runs immediately (pi parity: editor.ts submitsCommand).
  open_slash_menu();
  ov.HandleKey(InputEvent{.key = Key::kEnter}, kb, base, host);
  REQUIRE(host.completion_accepts.size() == 2);
  CHECK(std::get<0>(host.completion_accepts[1]) == "/settings");
  CHECK(std::get<1>(host.completion_accepts[1]) == true);

  // Up/Down still moves the highlight before accepting.
  open_slash_menu();
  ov.HandleKey(InputEvent{.key = Key::kDown}, kb, base, host);
  ov.HandleKey(InputEvent{.key = Key::kTab}, kb, base, host);
  REQUIRE(host.completion_accepts.size() == 3);
  CHECK(std::get<0>(host.completion_accepts[2]) == "/session");
  CHECK(std::get<1>(host.completion_accepts[2]) == false);

  // Path menus never request a submit on Enter (pi parity: only the
  // command-name menu submits).
  ov.OpenCompletion(
      CompletionRequest{.kind = CompletionRequest::Kind::kFilePath,
                        .token = "note",
                        .replace_begin = 1,
                        .replace_end = 6},
      {CompletionItem{.label = "note.txt", .insert = "note.txt"}});
  ov.HandleKey(InputEvent{.key = Key::kEnter}, kb, base, host);
  REQUIRE(host.completion_accepts.size() == 4);
  CHECK(std::get<0>(host.completion_accepts[3]) == "note.txt");
  CHECK(std::get<1>(host.completion_accepts[3]) == false);
  CHECK(std::get<2>(host.completion_accepts[3]) ==
        CompletionRequest::Kind::kFilePath);
}
