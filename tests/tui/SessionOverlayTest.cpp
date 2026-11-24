#include <doctest/doctest.h>

#include "DifferentialRenderer.hpp"
#include "Keybindings.hpp"
#include "OverlayController.hpp"
#include "TerminalHost.hpp"
#include "TerminalInput.hpp"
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

bool WriteFile(const std::string& path, std::string_view content,
               bool executable = false) {
  std::error_code ec;
  std::filesystem::create_directories(std::filesystem::path{path}.parent_path(),
                                      ec);
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (f == nullptr) {
    return false;
  }
  const std::size_t n = std::fwrite(content.data(), 1, content.size(), f);
  std::fclose(f);
  if (n != content.size()) {
    return false;
  }
  if (executable) {
    return ::chmod(path.c_str(), 0755) == 0;
  }
  return true;
}

std::string ReadFile(const std::string& path) {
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

std::string WriteSampleSession(const std::string& dir, const std::string& id,
                               const std::string& cwd,
                               const std::string& user_msg,
                               const std::string& name = {},
                               const std::string& parent_session = {},
                               bool trailing_newline = true) {
  const std::string path = dir + "/2026-11-23T00-00-00-000Z_" + id + ".jsonl";
  std::string content = R"({"type":"session","version":3,"id":")" + id +
                        R"(","timestamp":"2026-11-23T00:00:00.000Z","cwd":")" +
                        cwd + R"(")";
  if (!parent_session.empty()) {
    content += R"(,"parentSession":")" + parent_session + R"(")";
  }
  content += "}\n";
  std::string parent = "null";
  if (!user_msg.empty()) {
    content +=
        R"({"type":"message","id":"m1","parentId":null,"timestamp":"2026-11-23T00:00:01.000Z","message":{"role":"user","content":")" +
        user_msg + R"(","timestamp":1763856001000}})" + "\n";
    parent = R"("m1")";
  }
  if (!name.empty()) {
    content += R"({"type":"session_info","id":"i1","parentId":)" + parent +
               R"(,"timestamp":"2026-11-23T00:00:02.000Z","name":")" + name +
               R"("})";
    if (trailing_newline) {
      content.push_back('\n');
    }
  } else if (!trailing_newline && !content.empty() && content.back() == '\n') {
    content.pop_back();
  }
  REQUIRE(WriteFile(path, content));
  return path;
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
    "SessionDirectory: RenamePersistedSession appends valid JSONL v3 "
    "session_info") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());

  const std::string s1 =
      WriteSampleSession(dir.Path(), "sess-rename-1", dir.Path(),
                         "initial question", /*name=*/{}, /*parent=*/{},
                         /*trailing_newline=*/false);

  // Rejects invalid arguments cleanly.
  CHECK(!pike::session::RenamePersistedSession("", "valid").has_value());
  CHECK(!pike::session::RenamePersistedSession(dir.Path() + "/bad.txt", "valid")
             .has_value());
  CHECK(!pike::session::RenamePersistedSession(dir.Path() + "/missing.jsonl",
                                               "valid")
             .has_value());
  CHECK(!pike::session::RenamePersistedSession(s1, "   \n\t  ").has_value());

  // Appends valid `session_info` chained onto m1 even when file lacked '\n'.
  REQUIRE(pike::session::RenamePersistedSession(s1, "Sprint\nTwelve  \r")
              .has_value());
  const std::string raw = ReadFile(s1);
  CHECK(raw.find(R"("type":"session_info")") != std::string::npos);
  CHECK(raw.find(R"("parentId":"m1")") != std::string::npos);
  CHECK(raw.find(R"("name":"Sprint Twelve")") != std::string::npos);

  // ListPersistedSessions sees updated name & title, and subsequent rename
  // wins.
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
    "SessionOverlay: TuiController live/offline rename and async ProcDriver "
    "trash fallback") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string sessions_dir = dir.Path() + "/sessions";
  const std::string trash_bin_dir = dir.Path() + "/trash-bin";
  const std::string bin_dir = dir.Path() + "/bin";
  std::error_code ec;
  std::filesystem::create_directories(sessions_dir, ec);
  std::filesystem::create_directories(trash_bin_dir, ec);
  std::filesystem::create_directories(bin_dir, ec);

  const std::string active_file = WriteSampleSession(
      sessions_dir, "active-sess", dir.Path(), "active prompt", "Old Active");
  const std::string spawn_fail_file =
      WriteSampleSession(sessions_dir, "fail-spawn-sess", dir.Path(),
                         "spawn fail prompt", "Spawn Fail");
  const std::string nonzero_file =
      WriteSampleSession(sessions_dir, "nonzero-sess", dir.Path(),
                         "nonzero prompt", "Nonzero Exit");
  const std::string trash_ok_file =
      WriteSampleSession(sessions_dir, "trash-ok-sess", dir.Path(),
                         "trash ok prompt", "Trash Success");

  const std::string fake_trash_ok = bin_dir + "/fake-trash-ok";
  REQUIRE(WriteFile(fake_trash_ok,
                    "#!/usr/bin/env bash\n"
                    "set -e\n"
                    "mv \"$1\" \"" +
                        trash_bin_dir + "/\"\n",
                    /*executable=*/true));

  const std::string fake_trash_fail = bin_dir + "/fake-trash-fail";
  REQUIRE(WriteFile(fake_trash_fail,
                    "#!/usr/bin/env bash\n"
                    "exit 1\n",
                    /*executable=*/true));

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

  // Open /resume.
  for (const char c : std::string_view{"/resume"}) {
    ctrl.HandleInputEvent(
        InputEvent{.key = Key::kText, .text = std::string(1, c)});
  }
  ctrl.HandleInputEvent(InputEvent{.key = Key::kEnter});
  REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kSession);

  // 1. Rename currently active session via Ctrl+R: updates live ReadModel &
  //    persisted JSONL file.
  REQUIRE(ctrl.Overlays().SelectorIndex() >= 1);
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
  CHECK(ReadFile(active_file).find(R"("name":"Renamed Active")") !=
        std::string::npos);

  // 2. Rename an inactive persisted session via Ctrl+R.
  move_to_id("trash-ok-sess");
  ctrl.HandleInputEvent(InputEvent{.key = Key::kCtrlR});
  ctrl.HandleInputEvent(InputEvent{.key = Key::kCtrlU});
  for (const char c : std::string_view{"Renamed Offline"}) {
    ctrl.HandleInputEvent(
        InputEvent{.key = Key::kText, .text = std::string(1, c)});
  }
  ctrl.HandleInputEvent(InputEvent{.key = Key::kEnter});
  CHECK(ctrl.StatusMessage() == "session named: Renamed Offline");
  CHECK(ReadFile(trash_ok_file).find(R"("name":"Renamed Offline")") !=
        std::string::npos);

  auto pump_until = [&](auto&& predicate) {
    const auto deadline =
        pike::EventLoop::Now() + std::chrono::milliseconds{3000};
    while (!predicate() && pike::EventLoop::Now() < deadline) {
      const pike::OpId step = (*runtime)->Loop().CreateOp();
      (void)(*runtime)->Loop().ScheduleTimerAfter(
          std::chrono::milliseconds{20},
          [&]() { (*runtime)->Loop().Complete(step); });
      (void)(*runtime)->Loop().RunUntil(step, deadline);
    }
  };

  // 3a. Nonexistent trash binary -> async kSpawnFailed -> fallback unlink.
  ctrl.SetTrashCommandForTest("/nonexistent/pike-missing-trash-bin");
  move_to_id("fail-spawn-sess");
  ctrl.HandleInputEvent(InputEvent{.key = Key::kCtrlD});
  ctrl.HandleInputEvent(InputEvent{.key = Key::kCtrlD});
  pump_until([&]() {
    std::error_code check_ec;
    return !std::filesystem::exists(spawn_fail_file, check_ec);
  });
  CHECK_FALSE(std::filesystem::exists(spawn_fail_file, ec));
  CHECK(ctrl.StatusMessage() == "deleted session");

  // 3b. Failing trash command (exit 1) -> async fallback unlink.
  ctrl.SetTrashCommandForTest(fake_trash_fail);
  move_to_id("nonzero-sess");
  ctrl.HandleInputEvent(InputEvent{.key = Key::kCtrlD});
  ctrl.HandleInputEvent(InputEvent{.key = Key::kCtrlD});
  pump_until([&]() {
    std::error_code check_ec;
    return !std::filesystem::exists(nonzero_file, check_ec);
  });
  CHECK_FALSE(std::filesystem::exists(nonzero_file, ec));
  CHECK(ctrl.StatusMessage() == "deleted session");

  // 3c. Working trash command (exit 0) -> moves file to trash bin.
  ctrl.SetTrashCommandForTest(fake_trash_ok);
  move_to_id("trash-ok-sess");
  ctrl.HandleInputEvent(InputEvent{.key = Key::kCtrlD});
  ctrl.HandleInputEvent(InputEvent{.key = Key::kCtrlD});
  const std::string trashed_dest =
      trash_bin_dir + "/" +
      std::filesystem::path{trash_ok_file}.filename().string();
  pump_until([&]() {
    std::error_code check_ec;
    return std::filesystem::exists(trashed_dest, check_ec) &&
           !std::filesystem::exists(trash_ok_file, check_ec);
  });
  CHECK_FALSE(std::filesystem::exists(trash_ok_file, ec));
  CHECK(std::filesystem::exists(trashed_dest, ec));
  CHECK(ctrl.StatusMessage() == "deleted session (moved to trash)");

  // 4. Slow trash command cancelled cleanly on Stop().
  const std::string slow_trash = bin_dir + "/fake-trash-slow";
  REQUIRE(WriteFile(slow_trash,
                    "#!/usr/bin/env bash\n"
                    "sleep 10\n",
                    /*executable=*/true));
  const std::string slow_file =
      WriteSampleSession(sessions_dir, "slow-sess", dir.Path(), "slow", "Slow");
  ctrl.HandleInputEvent(InputEvent{.key = Key::kEscape});
  for (const char c : std::string_view{"/resume"}) {
    ctrl.HandleInputEvent(
        InputEvent{.key = Key::kText, .text = std::string(1, c)});
  }
  ctrl.HandleInputEvent(InputEvent{.key = Key::kEnter});
  ctrl.SetTrashCommandForTest(slow_trash);
  ctrl.SetTrashTimeoutForTest(std::chrono::milliseconds{5000});
  move_to_id("slow-sess");
  ctrl.HandleInputEvent(InputEvent{.key = Key::kCtrlD});
  ctrl.HandleInputEvent(InputEvent{.key = Key::kCtrlD});

  ctrl.Stop();
  {
    const pike::OpId step = (*runtime)->Loop().CreateOp();
    const auto stop_deadline =
        pike::EventLoop::Now() + std::chrono::milliseconds{50};
    (void)(*runtime)->Loop().ScheduleTimerAfter(
        std::chrono::milliseconds{50},
        [&]() { (*runtime)->Loop().Complete(step); });
    (void)(*runtime)->Loop().RunUntil(step, stop_deadline);
  }
  CHECK(std::filesystem::exists(slow_file, ec));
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
