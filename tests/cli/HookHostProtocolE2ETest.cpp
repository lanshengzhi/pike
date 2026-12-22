#include <doctest/doctest.h>

#include "HostClient.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/support/Json.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace pike;
using namespace pike::cli;
using namespace pike::test;

struct HookFrameInfo {
  std::string hook_run_id;
  std::string event;
  bool has_tool_call_id{false};
  std::string tool_call_id;
  std::string name;
  std::string source;
  bool has_status_message{false};
  std::string status_message;
  std::string status;
  bool has_duration{false};
  std::uint64_t duration_ms{0};
  std::vector<std::pair<std::string, std::string>> entries{};
};

std::optional<HookFrameInfo> ExtractHookFrame(std::string_view line,
                                              std::string_view want_kind) {
  const auto doc = pike::json::ParseDoc(line);
  if (!doc.has_value()) return std::nullopt;
  const auto root = doc->Root();
  if (root.GetString("type") != "event" || root.GetString("event") != "patch") {
    return std::nullopt;
  }
  const auto p = root.Find("patch");
  if (!p.IsObject() || p.GetString("kind") != want_kind) return std::nullopt;

  HookFrameInfo info{};
  info.hook_run_id = std::string{p.GetString("hook_run_id").value_or("")};
  info.event = std::string{p.GetString("event").value_or("")};
  info.has_tool_call_id = p.Contains("tool_call_id");
  info.tool_call_id = std::string{p.GetString("tool_call_id").value_or("")};
  info.name = std::string{p.GetString("name").value_or("")};
  info.source = std::string{p.GetString("source").value_or("")};
  info.has_status_message = p.Contains("status_message");
  info.status_message = std::string{p.GetString("status_message").value_or("")};
  info.status = std::string{p.GetString("status").value_or("")};
  info.has_duration = p.Contains("duration_ms");
  info.duration_ms = p.GetUint64("duration_ms").value_or(0);

  const auto entries = p.Find("entries");
  REQUIRE(entries.IsArray());
  for (auto it = entries.ArrayIter(); it.Next();) {
    const auto e = it.Value();
    REQUIRE(e.IsObject());
    info.entries.emplace_back(std::string{e.GetString("kind").value_or("")},
                              std::string{e.GetString("text").value_or("")});
  }
  return info;
}

bool HasEntry(const HookFrameInfo& info, std::string_view kind,
              std::string_view text) {
  return std::ranges::any_of(info.entries, [&](const auto& e) {
    return e.first == kind && e.second == text;
  });
}

void CheckCommonFields(const HookFrameInfo& info, std::string_view want_event) {
  CHECK_FALSE(info.hook_run_id.empty());
  CHECK(info.event == want_event);
  CHECK_FALSE(info.name.empty());
  CHECK((info.source == "user" || info.source == "project"));
  CHECK(info.has_duration);
}

void WriteScriptFile(const std::string& dir, std::string_view name,
                     std::string_view body) {
  const std::string path = dir + "/" + std::string{name};
  WriteFile(path, "#!/bin/sh\n" + std::string{body} + "\n");
  REQUIRE(::chmod(path.c_str(), 0755) == 0);
}

}  // namespace

TEST_CASE(
    "Hooks Host Protocol: HookStarted and HookCompleted stream full fidelity") {
  IsolatedCliEnv cli;
  const std::string ws = cli.Root();
  WriteFile(ws + "/note.txt", "hello hooks workspace\n");
  WriteScriptFile(
      ws, "ups.sh",
      "printf 'ups\\n' >> \"" + ws +
          "/hits.log\"\n"
          "printf '%s\\n' '{\"decision\":\"pass\",\"system_message\":\"ups "
          "system note\",\"additional_context\":\"ups extra ctx\"}'");
  WriteScriptFile(
      ws, "allow-read.sh",
      "printf '%s\\n' '{\"decision\":\"pass\",\"system_message\":\"read "
      "checked\"}'");
  WriteScriptFile(ws, "block-read.sh", "printf 'check feedback' >&2\nexit 2\n");

  WriteFileWithParents(
      cli.ConfigDir() + "/hooks.json",
      R"({"hooks":{"user_prompt_submit":[{"name":"user-ups","command":[")" +
          ws +
          R"(/ups.sh"],"status_message":"submitting prompt","timeout_ms":5000}]}})");
  WriteFileWithParents(
      ws + "/.pike/hooks.json",
      R"({"hooks":{"pre_tool_use":[
          {"name":"proj-read-allow","command":[")" +
          ws +
          R"(/allow-read.sh"],"matcher":"read","status_message":"guarding read"},
          {"name":"proj-read-block","command":[")" +
          ws + R"(/block-read.sh"],"matcher":"read"}]}})");
  REQUIRE(pike::config::ProjectTrustStore{cli.ConfigDir()}
              .Set(ws, pike::config::TrustDecision::kTrusted)
              .has_value());

  const std::string sse_dir = ws + "/mock-sse";
  CreateDirectories(sse_dir);
  pike::test::sse::WriteTurns(
      sse_dir, std::vector<std::string>{
                   pike::test::sse::ToolCallTurn(
                       {{"call_read_1", "read", R"({"path":"note.txt"})"}}),
                   pike::test::sse::ChatTurn("finished turn after tools")});

  EventLoop loop;
  HostTestClient client{loop};
  REQUIRE(client.SpawnStdio(
      {"--mode", "host", "--no-session", "--no-mcp", "--provider", "mock",
       "--model", "mock/mock-a"},
      cli.Env({"PATH=/usr/bin:/bin", "PIKE_MOCK_SSE_DIR=" + sse_dir}), ws));

  client.SendRequest("init", "initialize", [](json::Writer& w) {
    w.Field("protocol_version", kHostProtocolVersion);
  });
  REQUIRE(ParseJson(client.WaitResponse("init")).GetBool("success") == true);
  (void)client.WaitEvent("snapshot");

  client.SendRequest("p1", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", "read note.txt");
  });
  std::vector<std::string> frames;
  const auto p1_resp = ParseJson(client.WaitResponse("p1", &frames));
  REQUIRE(p1_resp.GetBool("success") == true);
  (void)client.WaitPatch("run_finished", &frames);
  client.Close();

  std::map<std::string, HookFrameInfo> started_by_name, completed_by_name;
  for (const auto& line : frames) {
    if (const auto s = ExtractHookFrame(line, "hook_started")) {
      started_by_name[s->name] = *s;
    }
    if (const auto c = ExtractHookFrame(line, "hook_completed")) {
      completed_by_name[c->name] = *c;
    }
  }

  CAPTURE(client.Stderr());
  REQUIRE(started_by_name.size() == 3U);
  REQUIRE(completed_by_name.size() == 3U);

  // 1. user_prompt_submit: no tool_call_id, status_message present, entries.
  {
    const auto& s = started_by_name.at("user-ups");
    const auto& c = completed_by_name.at("user-ups");
    CheckCommonFields(s, "user_prompt_submit");
    CheckCommonFields(c, "user_prompt_submit");
    CHECK(s.source == "user");
    CHECK(c.source == "user");
    CHECK(s.hook_run_id == c.hook_run_id);
    CHECK_FALSE(s.has_tool_call_id);
    CHECK_FALSE(c.has_tool_call_id);
    REQUIRE(s.has_status_message);
    CHECK(s.status_message == "submitting prompt");
    REQUIRE(c.has_status_message);
    CHECK(c.status_message == "submitting prompt");
    CHECK(s.status == "running");
    CHECK(c.status == "completed");
    CHECK(HasEntry(c, "system_message", "ups system note"));
    CHECK(HasEntry(c, "context", "ups extra ctx"));
  }

  // 2. pre_tool_use allow: tool_call_id matches scripted call, project source.
  {
    const auto& s = started_by_name.at("proj-read-allow");
    const auto& c = completed_by_name.at("proj-read-allow");
    CheckCommonFields(s, "pre_tool_use");
    CheckCommonFields(c, "pre_tool_use");
    CHECK(s.source == "project");
    CHECK(c.source == "project");
    CHECK(s.hook_run_id == c.hook_run_id);
    REQUIRE(s.has_tool_call_id);
    CHECK(s.tool_call_id == "call_read_1");
    REQUIRE(c.has_tool_call_id);
    CHECK(c.tool_call_id == "call_read_1");
    CHECK(s.has_status_message);
    CHECK(s.status_message == "guarding read");
    CHECK(c.status_message == "guarding read");
    CHECK(s.status == "running");
    CHECK(c.status == "completed");
    CHECK(HasEntry(c, "system_message", "read checked"));
  }

  // 3. pre_tool_use exit-2 feedback: status blocked, feedback entry, optional
  // status_message omitted when empty.
  {
    const auto& s = started_by_name.at("proj-read-block");
    const auto& c = completed_by_name.at("proj-read-block");
    CheckCommonFields(s, "pre_tool_use");
    CheckCommonFields(c, "pre_tool_use");
    CHECK(s.hook_run_id == c.hook_run_id);
    CHECK(s.hook_run_id != started_by_name.at("proj-read-allow").hook_run_id);
    REQUIRE(s.has_tool_call_id);
    CHECK(s.tool_call_id == "call_read_1");
    REQUIRE(c.has_tool_call_id);
    CHECK(c.tool_call_id == "call_read_1");
    CHECK_FALSE(s.has_status_message);
    CHECK_FALSE(c.has_status_message);
    CHECK(s.status == "running");
    CHECK(c.status == "blocked");
    CHECK(HasEntry(c, "feedback", "check feedback"));
  }

  CHECK(ReadFileOrEmpty(ws + "/hits.log") == "ups\n");

  // Also verify `--mode json` NDJSON patch lines carry the same hook frames.
  const std::string json_sse_dir = ws + "/mock-sse-json";
  CreateDirectories(json_sse_dir);
  pike::test::sse::WriteTurns(
      json_sse_dir,
      std::vector<std::string>{pike::test::sse::ChatTurn("json ok")});
  const auto jr = RunPike(
      {"--mode", "json", "--no-session", "--no-mcp", "--provider", "mock",
       "--model", "mock/mock-a", "--hooks", cli.ConfigDir() + "/hooks.json",
       "hi"},
      cli.Env({"PATH=/usr/bin:/bin", "PIKE_MOCK_SSE_DIR=" + json_sse_dir}), ws);
  CAPTURE(jr.stderr_text);
  REQUIRE(jr.exit_code == 0);

  std::size_t nd_started = 0, nd_completed = 0;
  std::size_t pos = 0;
  while (pos < jr.stdout_text.size()) {
    const std::size_t nl = jr.stdout_text.find('\n', pos);
    const std::string line = jr.stdout_text.substr(
        pos, nl == std::string::npos ? std::string::npos : nl - pos);
    pos = (nl == std::string::npos) ? jr.stdout_text.size() : nl + 1;
    if (line.empty()) continue;
    AssertJsonLineSnakeCase(line);
    if (ExtractHookFrame(line, "hook_started")) ++nd_started;
    if (const auto c = ExtractHookFrame(line, "hook_completed")) {
      ++nd_completed;
      CHECK(c->name == "user-ups");
      CHECK(c->source == "explicit");
      CHECK(HasEntry(*c, "context", "ups extra ctx"));
    }
  }
  CHECK(nd_started == 1U);
  CHECK(nd_completed == 1U);
}
