#include <doctest/doctest.h>

#include "JsonProjection.hpp"
#include "RpcSessionDriver.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"

#include <glaze/glaze.hpp>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using pike::cli::RpcSessionDriver;
using pike::frontend::FrontendRuntime;

class ScopedEnv {
 public:
  ScopedEnv(const char* name, const char* value) : name_(name) {
    if (const char* cur = std::getenv(name)) {
      had_old_ = true;
      old_ = cur;
    }
    if (value != nullptr) {
      ::setenv(name_.c_str(), value, 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }
  ~ScopedEnv() {
    if (had_old_) {
      ::setenv(name_.c_str(), old_.c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }
  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;

 private:
  std::string name_{};
  bool had_old_{false};
  std::string old_{};
};

class TempDir {
 public:
  TempDir() {
    std::string tmpl = "/tmp/pike-rpc-driver-test-XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    if (::mkdtemp(buf.data()) != nullptr) {
      path_ = buf.data();
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  [[nodiscard]] const std::string& Path() const { return path_; }

 private:
  std::string path_{};
};

void WriteTextFile(const std::string& path, std::string_view content) {
  std::error_code ec;
  std::filesystem::create_directories(std::filesystem::path(path).parent_path(),
                                      ec);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  REQUIRE(out.good());
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  REQUIRE(out.good());
}

std::optional<glz::generic> ParseJson(std::string_view line) {
  glz::generic doc{};
  if (glz::read_json(doc, line)) {
    return std::nullopt;
  }
  return doc;
}

std::vector<glz::generic> ParseAll(const std::vector<std::string>& lines) {
  std::vector<glz::generic> out;
  out.reserve(lines.size());
  for (const std::string& line : lines) {
    auto parsed = ParseJson(line);
    REQUIRE(parsed.has_value());
    if (parsed.has_value()) {
      out.push_back(std::move(*parsed));
    }
  }
  return out;
}

// Exception-free JSON field accessors safe under -fno-exceptions.
const glz::generic* Field(const glz::generic* doc, std::string_view key) {
  if (doc == nullptr || !doc->is_object()) {
    return nullptr;
  }
  const auto& obj = doc->get_object();
  const auto it = obj.find(std::string{key});
  return it != obj.end() ? &it->second : nullptr;
}

std::optional<std::string> StrField(const glz::generic* doc,
                                    std::string_view key) {
  const glz::generic* v = Field(doc, key);
  if (v == nullptr || !v->is_string()) {
    return std::nullopt;
  }
  return v->get<std::string>();
}

std::optional<bool> BoolField(const glz::generic* doc, std::string_view key) {
  const glz::generic* v = Field(doc, key);
  if (v == nullptr || !v->is_boolean()) {
    return std::nullopt;
  }
  return v->get<bool>();
}

std::optional<double> NumField(const glz::generic* doc, std::string_view key) {
  const glz::generic* v = Field(doc, key);
  if (v == nullptr || !v->is_number()) {
    return std::nullopt;
  }
  return v->get<double>();
}

const glz::generic::array_t* ArrField(const glz::generic* doc,
                                      std::string_view key) {
  const glz::generic* v = Field(doc, key);
  if (v == nullptr || !v->is_array()) {
    return nullptr;
  }
  return &v->get_array();
}

const glz::generic* FindResponse(const std::vector<glz::generic>& docs,
                                 std::string_view id) {
  for (const glz::generic& doc : docs) {
    if (StrField(&doc, "type") == "response" && StrField(&doc, "id") == id) {
      return &doc;
    }
  }
  return nullptr;
}

bool RespSucceeded(const std::vector<glz::generic>& docs, std::string_view id) {
  const glz::generic* resp = FindResponse(docs, id);
  return BoolField(resp, "success").value_or(false);
}

bool RespFailed(const std::vector<glz::generic>& docs, std::string_view id) {
  const glz::generic* resp = FindResponse(docs, id);
  const std::optional<bool> ok = BoolField(resp, "success");
  return ok.has_value() && !*ok;
}

void PumpUntil(pike::EventLoop& loop, const std::function<bool()>& pred,
               std::chrono::milliseconds limit = std::chrono::seconds{5}) {
  const auto deadline = pike::EventLoop::Now() + limit;
  while (!pred() && pike::EventLoop::Now() < deadline) {
    const pike::OpId tick =
        loop.ScheduleTimerAfter(std::chrono::milliseconds{10}, []() {});
    (void)loop.RunUntil(tick, deadline);
  }
}

FrontendRuntime::Options MakeTestRuntimeOptions(const std::string& workspace,
                                                const std::string& agent_dir) {
  FrontendRuntime::Options opts;
  opts.session = pike::session::SessionOpenSpec::InMemory();
  opts.session.cwd = workspace;
  opts.resources.cwd = workspace;
  opts.resources.agent_dir = agent_dir;
  opts.tools.no_mcp = true;
  return opts;
}

}  // namespace

TEST_CASE(
    "JsonProjection: CountBranchMessages matches BuildBranchMessagesJson "
    "across mixed records") {
  pike::session::ReadModelBase base;
  base.session_id = "s-count";
  base.active_cursor = "r5";
  base.lineage = {"r1", "r2", "r3", "r4", "r5"};
  base.records.push_back(pike::session::ReadRecord{
      .id = "r1",
      .parent_id = "",
      .record = pike::session::SystemMessageRecord{.content = "sys"},
  });
  base.records.push_back(pike::session::ReadRecord{
      .id = "r2",
      .parent_id = "r1",
      .record = pike::session::UserPromptRecord{.text = "hello"},
  });
  base.records.push_back(pike::session::ReadRecord{
      .id = "r3",
      .parent_id = "r2",
      .record = pike::session::ModelChangeRecord{.provider = "mock",
                                                 .model_id = "m1"},
  });
  base.records.push_back(pike::session::ReadRecord{
      .id = "r4",
      .parent_id = "r3",
      .record = pike::session::AssistantTurnRecord{.text = "world"},
  });
  base.records.push_back(pike::session::ReadRecord{
      .id = "r5",
      .parent_id = "r4",
      .record = pike::session::SessionInfoRecord{.name = "named"},
  });
  // Off-branch sibling should not be counted.
  base.records.push_back(pike::session::ReadRecord{
      .id = "r_alt",
      .parent_id = "r2",
      .record = pike::session::AssistantTurnRecord{.text = "sibling"},
  });

  const glz::generic built = pike::cli::BuildBranchMessagesJson(base);
  REQUIRE(built.is_array());
  if (!built.is_array()) {
    return;
  }
  CHECK(built.get_array().size() == 2);
  CHECK(pike::cli::CountBranchMessages(base) == 2);
}

TEST_CASE(
    "RpcSessionDriver: parse validation, unknown commands, and "
    "extension_ui_response") {
  TempDir tmp;
  const std::string workspace = tmp.Path() + "/ws";
  const std::string agent_dir = tmp.Path() + "/agent";
  std::error_code ec;
  std::filesystem::create_directories(workspace, ec);
  std::filesystem::create_directories(agent_dir, ec);

  const std::string fixture =
      std::string{PIKE_TEST_FIXTURE_DIR} + "/mock_openai_hello.sse";
  ScopedEnv env_provider{"PIKE_PROVIDER", "mock"};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", fixture.c_str()};
  ScopedEnv env_sse_dir{"PIKE_MOCK_SSE_DIR", nullptr};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", nullptr};

  auto rt = FrontendRuntime::Open(MakeTestRuntimeOptions(workspace, agent_dir));
  REQUIRE(rt.has_value());
  if (!rt.has_value()) {
    return;
  }

  std::vector<std::string> lines;
  RpcSessionDriver driver{
      **rt, [&](std::string_view line) { lines.emplace_back(line); }};

  driver.HandleLine("not valid json");
  driver.HandleLine("[1, 2, 3]");
  driver.HandleLine(R"({"id":"no-type"})");
  driver.HandleLine(R"({"type":"extension_ui_response","id":"ext-1"})");
  driver.HandleLine(R"({"id":"u1","type":"does_not_exist"})");

  const auto docs = ParseAll(lines);
  REQUIRE(docs.size() == 4);  // extension_ui_response produces zero output.
  if (docs.size() != 4) {
    return;
  }

  CHECK(StrField(&docs[0], "command") == "parse");
  CHECK(BoolField(&docs[0], "success") == false);

  CHECK(StrField(&docs[1], "command") == "parse");
  CHECK(BoolField(&docs[1], "success") == false);

  CHECK(StrField(&docs[2], "id") == "no-type");
  CHECK(StrField(&docs[2], "command") == "parse");
  CHECK(BoolField(&docs[2], "success") == false);

  CHECK(StrField(&docs[3], "id") == "u1");
  CHECK(StrField(&docs[3], "command") == "does_not_exist");
  CHECK(BoolField(&docs[3], "success") == false);
}

TEST_CASE(
    "RpcSessionDriver: queries, model/thinking cycling, settings, prompt "
    "ordering, and session lifecycle") {
  TempDir tmp;
  const std::string workspace = tmp.Path() + "/ws";
  const std::string agent_dir = tmp.Path() + "/agent";
  std::error_code ec;
  std::filesystem::create_directories(workspace, ec);
  std::filesystem::create_directories(agent_dir, ec);
  WriteTextFile(agent_dir + "/prompts/review.md",
                "---\ndescription: Review code\n---\nReview the diff.\n");

  const std::string fixture =
      std::string{PIKE_TEST_FIXTURE_DIR} + "/mock_openai_hello.sse";
  const char* mock_models =
      R"([{"id":"alpha","name":"Alpha","provider":"mock","reasoning_levels":["low","high"],"context_window":128000,"max_output_tokens":8192},{"id":"beta","name":"Beta","provider":"mock","reasoning_levels":["medium"],"context_window":64000,"max_output_tokens":4096}])";
  ScopedEnv env_provider{"PIKE_PROVIDER", "mock"};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", fixture.c_str()};
  ScopedEnv env_sse_dir{"PIKE_MOCK_SSE_DIR", nullptr};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", mock_models};

  auto rt = FrontendRuntime::Open(MakeTestRuntimeOptions(workspace, agent_dir));
  REQUIRE(rt.has_value());
  if (!rt.has_value()) {
    return;
  }

  std::vector<std::string> lines;
  RpcSessionDriver driver{
      **rt, [&](std::string_view line) { lines.emplace_back(line); }};

  // Initial queries and settings.
  driver.HandleLine(R"({"id":"q1","type":"get_state"})");
  driver.HandleLine(R"({"id":"q2","type":"get_available_models"})");
  driver.HandleLine(R"({"id":"q3","type":"get_available_thinking_levels"})");
  driver.HandleLine(R"({"id":"q4","type":"get_commands"})");
  driver.HandleLine(R"({"id":"q5","type":"get_last_assistant_text"})");
  driver.HandleLine(
      R"({"id":"s1","type":"set_model","provider":"mock","modelId":"beta"})");
  driver.HandleLine(R"({"id":"s2","type":"set_model","modelId":"missing"})");
  driver.HandleLine(R"({"id":"s3","type":"cycle_model"})");
  driver.HandleLine(
      R"({"id":"s4","type":"set_thinking_level","level":"high"})");
  driver.HandleLine(R"({"id":"s5","type":"set_thinking_level","level":"bad"})");
  driver.HandleLine(R"({"id":"s6","type":"cycle_thinking_level"})");
  driver.HandleLine(
      R"({"id":"s7","type":"set_auto_compaction","enabled":false})");
  driver.HandleLine(R"({"id":"s8","type":"set_steering_mode","mode":"all"})");
  driver.HandleLine(
      R"({"id":"s9","type":"set_follow_up_mode","mode":"one-at-a-time"})");
  driver.HandleLine(R"({"id":"s10","type":"set_auto_retry","enabled":false})");
  driver.HandleLine(R"({"id":"q6","type":"get_state"})");

  auto docs = ParseAll(lines);

  const glz::generic* q1_data = Field(FindResponse(docs, "q1"), "data");
  CHECK(RespSucceeded(docs, "q1"));
  CHECK(StrField(Field(q1_data, "model"), "id") == "alpha");
  CHECK(NumField(q1_data, "messageCount") == 0.0);

  const auto* q2_models =
      ArrField(Field(FindResponse(docs, "q2"), "data"), "models");
  REQUIRE(q2_models != nullptr);
  if (q2_models != nullptr) {
    CHECK(q2_models->size() == 2);
  }

  const auto* q3_levels =
      ArrField(Field(FindResponse(docs, "q3"), "data"), "levels");
  REQUIRE(q3_levels != nullptr);
  if (q3_levels != nullptr) {
    CHECK(q3_levels->size() == 3);  // off, low, high
  }

  const auto* q4_cmds =
      ArrField(Field(FindResponse(docs, "q4"), "data"), "commands");
  REQUIRE(q4_cmds != nullptr);
  if (q4_cmds != nullptr) {
    CHECK(q4_cmds->size() >= 1);
  }

  const glz::generic* q5_text =
      Field(Field(FindResponse(docs, "q5"), "data"), "text");
  CHECK(q5_text != nullptr);
  if (q5_text != nullptr) {
    CHECK(q5_text->is_null());
  }

  CHECK(RespSucceeded(docs, "s1"));
  CHECK(StrField(Field(FindResponse(docs, "s1"), "data"), "id") == "beta");
  CHECK(RespFailed(docs, "s2"));
  CHECK(RespSucceeded(docs, "s3"));
  CHECK(StrField(Field(Field(FindResponse(docs, "s3"), "data"), "model"),
                 "id") == "alpha");
  CHECK(RespSucceeded(docs, "s4"));
  CHECK(RespFailed(docs, "s5"));
  CHECK(RespSucceeded(docs, "s6"));
  CHECK(RespSucceeded(docs, "s7"));
  CHECK(RespSucceeded(docs, "s8"));
  CHECK(RespSucceeded(docs, "s9"));
  CHECK(RespSucceeded(docs, "s10"));

  // Verify settings mutations are reflected in get_state.
  const glz::generic* q6_data = Field(FindResponse(docs, "q6"), "data");
  CHECK(BoolField(q6_data, "autoCompactionEnabled") == false);
  CHECK(StrField(q6_data, "steeringMode") == "all");
  CHECK(StrField(q6_data, "followUpMode") == "one-at-a-time");

  // Prompt admission acknowledgement must precede `agent_start`.
  lines.clear();
  driver.HandleLine(R"({"id":"p1","type":"prompt","message":"say hello"})");
  PumpUntil((*rt)->Loop(), [&]() {
    return (*rt)->Session().Snapshot().status ==
           pike::session::SessionStatus::kIdle;
  });

  docs = ParseAll(lines);
  int prompt_resp_idx = -1;
  int agent_start_idx = -1;
  int agent_end_idx = -1;
  for (std::size_t i = 0; i < docs.size(); ++i) {
    const std::optional<std::string> t = StrField(&docs[i], "type");
    if (t == "response" && StrField(&docs[i], "id") == "p1") {
      prompt_resp_idx = static_cast<int>(i);
    } else if (t == "agent_start" && agent_start_idx < 0) {
      agent_start_idx = static_cast<int>(i);
    } else if (t == "agent_end") {
      agent_end_idx = static_cast<int>(i);
    }
  }
  REQUIRE(prompt_resp_idx >= 0);
  REQUIRE(agent_start_idx >= 0);
  REQUIRE(agent_end_idx >= 0);
  CHECK(prompt_resp_idx < agent_start_idx);
  CHECK(agent_start_idx < agent_end_idx);

  // Post-turn queries & session commands.
  lines.clear();
  driver.HandleLine(R"({"id":"m1","type":"get_messages"})");
  driver.HandleLine(R"({"id":"m2","type":"get_last_assistant_text"})");
  driver.HandleLine(R"({"id":"m3","type":"get_session_stats"})");
  driver.HandleLine(R"({"id":"m4","type":"get_fork_messages"})");
  driver.HandleLine(R"({"id":"n0","type":"set_session_name","name":"   "})");
  driver.HandleLine(
      R"({"id":"n1","type":"set_session_name","name":"RPC Test"})");
  driver.HandleLine(R"({"id":"m5","type":"get_state"})");
  const std::string export_path = tmp.Path() + "/exported.html";
  driver.HandleLine(R"({"id":"e1","type":"export_html","outputPath":")" +
                    export_path + R"("})");

  docs = ParseAll(lines);
  const auto* m1_msgs =
      ArrField(Field(FindResponse(docs, "m1"), "data"), "messages");
  REQUIRE(m1_msgs != nullptr);
  if (m1_msgs != nullptr) {
    CHECK(m1_msgs->size() == 2);
  }

  const auto m2_text =
      StrField(Field(FindResponse(docs, "m2"), "data"), "text");
  REQUIRE(m2_text.has_value());
  if (m2_text.has_value()) {
    CHECK_FALSE(m2_text->empty());
  }

  CHECK(NumField(Field(FindResponse(docs, "m3"), "data"), "userMessages") ==
        1.0);

  const auto* fork_msgs =
      ArrField(Field(FindResponse(docs, "m4"), "data"), "messages");
  REQUIRE(fork_msgs != nullptr);
  REQUIRE((fork_msgs != nullptr && fork_msgs->size() == 1));
  if (fork_msgs == nullptr || fork_msgs->empty()) {
    return;
  }
  const auto fork_entry_id = StrField(&(*fork_msgs)[0], "entryId");
  REQUIRE(fork_entry_id.has_value());
  if (!fork_entry_id.has_value()) {
    return;
  }

  CHECK(RespFailed(docs, "n0"));
  CHECK(RespSucceeded(docs, "n1"));

  const glz::generic* m5_data = Field(FindResponse(docs, "m5"), "data");
  CHECK(NumField(m5_data, "messageCount") == 2.0);
  CHECK(StrField(m5_data, "sessionName") == "RPC Test");

  CHECK(RespSucceeded(docs, "e1"));
  CHECK(std::filesystem::exists(export_path, ec));

  // Fork back to the user message, clone, and start a new session.
  lines.clear();
  driver.HandleLine(R"({"id":"f1","type":"fork","entryId":")" + *fork_entry_id +
                    R"("})");
  driver.HandleLine(R"({"id":"c1","type":"clone"})");
  driver.HandleLine(R"({"id":"ns1","type":"new_session"})");
  docs = ParseAll(lines);
  CHECK(RespSucceeded(docs, "f1"));
  CHECK(StrField(Field(FindResponse(docs, "f1"), "data"), "text") ==
        "say hello");
  CHECK(RespSucceeded(docs, "c1"));
  CHECK(RespSucceeded(docs, "ns1"));
}

TEST_CASE(
    "RpcSessionDriver: async bash execution, streamingBehavior queueing, "
    "steer/follow_up, clear_queue, and abort") {
  TempDir tmp;
  const std::string workspace = tmp.Path() + "/ws";
  const std::string agent_dir = tmp.Path() + "/agent";
  const std::string sse_dir = tmp.Path() + "/sse";
  std::error_code ec;
  std::filesystem::create_directories(workspace, ec);
  std::filesystem::create_directories(agent_dir, ec);
  std::filesystem::create_directories(sse_dir, ec);

  // Turn 0 launches a sleeping bash tool call so the session stays kRunning
  // while we exercise streamingBehavior / steer / follow_up / clear_queue /
  // abort in-process.
  WriteTextFile(
      sse_dir + "/turn-0.sse",
      "data: {\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{"
      "\"role\":\"assistant\",\"tool_calls\":[{\"index\":0,\"id\":\"tc_1\","
      "\"type\":\"function\",\"function\":{\"name\":\"bash\","
      "\"arguments\":\"{\\\"command\\\":\\\"sleep 5\\\"}\"}}]},"
      "\"finish_reason\":null}]}\n\n"
      "data: {\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{},"
      "\"finish_reason\":\"tool_calls\"}]}\n\n"
      "data: [DONE]\n\n");

  ScopedEnv env_provider{"PIKE_PROVIDER", "mock"};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", nullptr};
  ScopedEnv env_sse_dir{"PIKE_MOCK_SSE_DIR", sse_dir.c_str()};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", nullptr};

  auto rt = FrontendRuntime::Open(MakeTestRuntimeOptions(workspace, agent_dir));
  REQUIRE(rt.has_value());
  if (!rt.has_value()) {
    return;
  }

  std::vector<std::string> lines;
  RpcSessionDriver driver{
      **rt, [&](std::string_view line) { lines.emplace_back(line); }};

  // 1. User bash command produces BashResult JSON response.
  driver.HandleLine(R"({"id":"b1","type":"bash","command":"echo rpc-ok"})");
  PumpUntil((*rt)->Loop(), [&]() {
    auto cur = ParseAll(lines);
    return FindResponse(cur, "b1") != nullptr;
  });
  auto docs = ParseAll(lines);
  CHECK(RespSucceeded(docs, "b1"));
  const glz::generic* b1_data = Field(FindResponse(docs, "b1"), "data");
  const auto b1_out = StrField(b1_data, "output");
  REQUIRE(b1_out.has_value());
  if (b1_out.has_value()) {
    CHECK(b1_out->find("rpc-ok") != std::string::npos);
  }
  CHECK(NumField(b1_data, "exitCode") == 0.0);
  CHECK(BoolField(b1_data, "cancelled") == false);

  // 2. Start a prompt that enters a sleeping bash tool call, then test
  // streamingBehavior errors/modes, standalone steer & follow_up, clear_queue,
  // and abort.
  lines.clear();
  driver.HandleLine(R"({"id":"p1","type":"prompt","message":"run sleep"})");
  PumpUntil((*rt)->Loop(), [&]() {
    return (*rt)->Session().Snapshot().status ==
           pike::session::SessionStatus::kRunning;
  });
  REQUIRE((*rt)->Session().Snapshot().status ==
          pike::session::SessionStatus::kRunning);

  driver.HandleLine(R"({"id":"p_err","type":"prompt","message":"no mode"})");
  driver.HandleLine(
      R"({"id":"p_bad","type":"prompt","message":"bad","streamingBehavior":"bogus"})");
  driver.HandleLine(
      R"({"id":"p_steer","type":"prompt","message":"steer-1","streamingBehavior":"steer"})");
  driver.HandleLine(
      R"({"id":"p_fu","type":"prompt","message":"follow-0","streamingBehavior":"followUp"})");
  driver.HandleLine(R"({"id":"st1","type":"steer","message":"steer-2"})");
  driver.HandleLine(R"({"id":"fu1","type":"follow_up","message":"follow-1"})");
  driver.HandleLine(R"({"id":"cq1","type":"clear_queue"})");
  driver.HandleLine(R"({"id":"ab1","type":"abort"})");

  PumpUntil((*rt)->Loop(), [&]() {
    return (*rt)->Session().Snapshot().status ==
           pike::session::SessionStatus::kIdle;
  });

  docs = ParseAll(lines);
  CHECK(RespFailed(docs, "p_err"));
  CHECK(RespFailed(docs, "p_bad"));
  CHECK(RespSucceeded(docs, "p_steer"));
  CHECK(RespSucceeded(docs, "p_fu"));
  CHECK(RespSucceeded(docs, "st1"));
  CHECK(RespSucceeded(docs, "fu1"));
  CHECK(RespSucceeded(docs, "cq1"));

  const glz::generic* cq1_data = Field(FindResponse(docs, "cq1"), "data");
  const auto* steering = ArrField(cq1_data, "steering");
  const auto* follow_up = ArrField(cq1_data, "followUp");
  REQUIRE((steering != nullptr && steering->size() == 2));
  if (steering != nullptr && steering->size() == 2) {
    CHECK((*steering)[0].is_string());
    CHECK((*steering)[1].is_string());
    if ((*steering)[0].is_string() && (*steering)[1].is_string()) {
      CHECK((*steering)[0].get<std::string>() == "steer-1");
      CHECK((*steering)[1].get<std::string>() == "steer-2");
    }
  }
  REQUIRE((follow_up != nullptr && follow_up->size() == 2));
  if (follow_up != nullptr && follow_up->size() == 2) {
    CHECK((*follow_up)[0].is_string());
    CHECK((*follow_up)[1].is_string());
    if ((*follow_up)[0].is_string() && (*follow_up)[1].is_string()) {
      CHECK((*follow_up)[0].get<std::string>() == "follow-0");
      CHECK((*follow_up)[1].get<std::string>() == "follow-1");
    }
  }

  CHECK(RespSucceeded(docs, "ab1"));

  // 3. refresh_models and get_available_models with refresh:true return models
  // deterministically in mock/offline mode.
  lines.clear();
  driver.HandleLine(R"({"id":"rm1","type":"refresh_models"})");
  driver.HandleLine(
      R"({"id":"rm2","type":"get_available_models","refresh":true})");
  docs = ParseAll(lines);
  CHECK(RespSucceeded(docs, "rm1"));
  CHECK(RespSucceeded(docs, "rm2"));
  const auto* rm1_models =
      ArrField(Field(FindResponse(docs, "rm1"), "data"), "models");
  REQUIRE(rm1_models != nullptr);
  CHECK_FALSE(rm1_models->empty());
}
