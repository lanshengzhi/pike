#include <doctest/doctest.h>

#include "JsonProjection.hpp"
#include "JsonRpcWire.hpp"
#include "RpcSessionDriver.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/RunOutcome.hpp"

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
                                                const std::string& config_dir) {
  FrontendRuntime::Options opts;
  opts.session = pike::session::SessionOpenSpec::InMemory();
  opts.session.cwd = workspace;
  opts.resources.cwd = workspace;
  opts.resources.config_dir = config_dir;
  opts.tools.no_mcp = true;
  return opts;
}

}  // namespace

TEST_CASE(
    "JsonProjection: CountBranchMessages matches BuildBranchMessagesWire "
    "across mixed records") {
  pike::session::ReadModelBase base;
  base.session_id = "s-count";
  base.active_cursor = "r5";
  base.lineage = {"r1", "r2", "r3", "r4", "r5"};
  base.records.push_back(pike::session::ReadRecord{
      .id = "r1",
      .parent_id = "",
      .record =
          pike::session::SessionGenesisRecord{
              .frozen_system_prompt = "sys",
          },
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

  const auto built = pike::cli::BuildBranchMessagesWire(base);
  CHECK(built.size() == 2);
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

TEST_CASE(
    "JsonProjection wire contract: session header, event frames, nullable "
    "fields, and dynamic JSON compaction") {
  pike::session::ReadModelBase base;
  base.session_id = "sess-wire-1";
  base.session_timestamp = "2026-11-23T00:00:00.000Z";
  base.cwd = "/tmp/ws";
  base.provider = "anthropic";
  base.model = "claude-sonnet-4-5";

  // 1. Session header without and with parentSession.
  {
    const std::string raw = pike::cli::SerializeSessionHeaderJson(base);
    pike::cli::wire::SessionHeaderWire decoded{};
    REQUIRE_FALSE(glz::read_json(decoded, raw));
    CHECK(decoded.type == "session");
    CHECK(decoded.version == 3);
    CHECK(decoded.id == "sess-wire-1");
    CHECK(decoded.timestamp == "2026-11-23T00:00:00.000Z");
    CHECK(decoded.cwd == "/tmp/ws");
    CHECK_FALSE(decoded.parentSession.has_value());

    const auto doc = ParseJson(raw);
    REQUIRE(doc.has_value());
    CHECK(Field(&*doc, "parentSession") == nullptr);
  }
  {
    base.parent_session = "/tmp/parent.jsonl";
    const std::string raw = pike::cli::SerializeSessionHeaderJson(base);
    pike::cli::wire::SessionHeaderWire decoded{};
    REQUIRE_FALSE(glz::read_json(decoded, raw));
    CHECK(decoded.parentSession == "/tmp/parent.jsonl");
  }

  // 2. JsonEventProjector emits pi v1.6.0-shaped single-line JSONL frames.
  pike::cli::JsonEventProjector projector;
  CHECK(projector.OnEvent(pike::session::ReadModelEvent{base}).empty());

  auto emit_patch = [&](pike::session::ReadModelPatchPayload payload) {
    return projector.OnEvent(
        pike::session::ReadModelEvent{pike::session::ReadModelPatch{
            .revision = 1,
            .payload = std::move(payload),
        }});
  };

  // Agent start -> thinking/text deltas -> tool calls -> tool execution ->
  // retry -> compaction -> session info -> run finished.
  const auto ev_start = emit_patch(pike::session::PromptAdmitted{});
  REQUIRE(ev_start.size() == 1);
  {
    pike::cli::wire::AgentStartEventWire decoded{};
    REQUIRE_FALSE(glz::read_json(decoded, ev_start[0]));
    CHECK(decoded.type == "agent_start");
  }

  const auto ev_think =
      emit_patch(pike::session::AssistantReasoningDelta{.text = "step 1"});
  REQUIRE(ev_think.size() == 4);  // turn_start, message_start, thinking_start,
                                  // thinking_delta
  {
    const auto delta_doc = ParseJson(ev_think[3]);
    REQUIRE(delta_doc.has_value());
    CHECK(StrField(&*delta_doc, "type") == "message_update");
    CHECK(Field(&*delta_doc, "message") == nullptr);
    CHECK(Field(&*delta_doc, "usage") != nullptr);
    const glz::generic* ame = Field(&*delta_doc, "assistantMessageEvent");
    REQUIRE(ame != nullptr);
    CHECK(Field(ame, "partial") == nullptr);
    CHECK(StrField(ame, "type") == "thinking_delta");
    CHECK(NumField(ame, "contentIndex") == 0.0);
    CHECK(StrField(ame, "delta") == "step 1");
  }

  const auto ev_text =
      emit_patch(pike::session::AssistantTextDelta{.text = "hello"});
  REQUIRE(ev_text.size() == 3);  // thinking_end, text_start, text_delta
  {
    const auto end_doc = ParseJson(ev_text[0]);
    REQUIRE(end_doc.has_value());
    const glz::generic* ame = Field(&*end_doc, "assistantMessageEvent");
    CHECK(StrField(ame, "type") == "thinking_end");
    CHECK(StrField(ame, "content") == "step 1");
  }

  pike::ai::TokenUsage usage;
  usage.input = 100;
  usage.output = 40;
  usage.cache_read = 20;
  usage.cache_write = 10;
  usage.cache_write_1h = 5;
  usage.reasoning = 12;
  usage.total_tokens = 170;
  usage.cost = pike::ai::TokenCost{
      .input = 0.01,
      .output = 0.02,
      .cache_read = 0.001,
      .cache_write = 0.002,
      .total = 0.033,
      .total_from_provider = true,
  };

  pike::session::AssistantTurnRecord assistant_rec;
  assistant_rec.reasoning = "step 1";
  assistant_rec.reasoning_signature = "sig-r";
  assistant_rec.text = "hello";
  assistant_rec.text_signature = "sig-t";
  assistant_rec.tool_calls.push_back(pike::session::ToolCallRecord{
      .id = "tc-1",
      .name = "bash",
      // Pretty-printed JSON must be compacted to single-line for JSONL framing.
      .arguments = "{\n  \"command\": \"echo hi\"\n}",
      .thought_signature = "sig-tc",
  });
  assistant_rec.usage = usage;
  assistant_rec.stop_reason = "toolUse";
  assistant_rec.timestamp_ms = 1700000001000;

  const auto ev_asst = emit_patch(pike::session::RecordAppended{
      .record_id = "r-asst",
      .parent_id = "",
      .record = assistant_rec,
  });
  REQUIRE(ev_asst.size() == 4);  // text_end, toolcall_start, toolcall_end,
                                 // message_end
  for (const std::string& line : ev_asst) {
    CHECK(line.find('\n') == std::string::npos);
  }
  {
    const auto msg_end_doc = ParseJson(ev_asst[3]);
    REQUIRE(msg_end_doc.has_value());
    CHECK(StrField(&*msg_end_doc, "type") == "message_end");
    const glz::generic* msg = Field(&*msg_end_doc, "message");
    CHECK(StrField(msg, "role") == "assistant");
    CHECK(StrField(msg, "stopReason") == "toolUse");
    const glz::generic* u = Field(msg, "usage");
    CHECK(NumField(u, "totalTokens") == 170.0);
    CHECK(NumField(u, "cacheWrite1h") == 5.0);
    CHECK(NumField(u, "reasoning") == 12.0);
    CHECK(BoolField(Field(u, "cost"), "totalFromProvider") == true);
  }

  // Tool execution start / update / end with dynamic details JSON.
  const auto ev_ts = emit_patch(pike::session::ToolStarted{
      .tool =
          pike::session::ActiveToolExecution{
              .tool_call_id = "tc-1",
              .tool_name = "bash",
              .arguments_json = "{\n  \"command\": \"echo hi\"\n}",
          },
  });
  REQUIRE(ev_ts.size() == 1);
  CHECK(ev_ts[0].find('\n') == std::string::npos);
  {
    pike::cli::wire::ToolExecutionStartEventWire decoded{};
    REQUIRE_FALSE(glz::read_json(decoded, ev_ts[0]));
    CHECK(decoded.type == "tool_execution_start");
    CHECK(decoded.toolCallId == "tc-1");
    CHECK(decoded.toolName == "bash");
    CHECK(decoded.args.str == R"({"command":"echo hi"})");
  }

  const auto ev_tu = emit_patch(pike::session::ToolOutputDelta{
      .tool_call_id = "tc-1",
      .text = "hi\n",
  });
  REQUIRE(ev_tu.size() == 1);
  {
    const auto tu_doc = ParseJson(ev_tu[0]);
    REQUIRE(tu_doc.has_value());
    CHECK(StrField(&*tu_doc, "type") == "tool_execution_update");
    CHECK(StrField(&*tu_doc, "toolName") == "bash");
  }

  const auto ev_te = emit_patch(pike::session::ToolCompleted{
      .tool_call_id = "tc-1",
      .record =
          pike::session::ToolExecutionRecord{
              .tool_call_id = "tc-1",
              .tool_name = "bash",
              .success = true,
              .content = "hi\n",
              .details_json = "{\n  \"exitCode\": 0\n}",
              .timestamp_ms = 1700000002000,
          },
  });
  // tool_execution_end, message_start, message_end, turn_end
  REQUIRE(ev_te.size() == 4);
  for (const std::string& line : ev_te) {
    CHECK(line.find('\n') == std::string::npos);
  }
  {
    const auto te_doc = ParseJson(ev_te[0]);
    REQUIRE(te_doc.has_value());
    CHECK(StrField(&*te_doc, "type") == "tool_execution_end");
    CHECK(BoolField(&*te_doc, "isError") == false);
    const glz::generic* details = Field(Field(&*te_doc, "result"), "details");
    CHECK(NumField(details, "exitCode") == 0.0);
  }

  // Session info cleared emits explicit `"name":null`.
  const auto ev_info_null = emit_patch(pike::session::RecordAppended{
      .record_id = "r-info",
      .parent_id = "r-asst",
      .record = pike::session::SessionInfoRecord{.name = std::nullopt},
  });
  REQUIRE(ev_info_null.size() == 1);
  {
    const auto doc = ParseJson(ev_info_null[0]);
    REQUIRE(doc.has_value());
    CHECK(StrField(&*doc, "type") == "session_info_changed");
    const glz::generic* name = Field(&*doc, "name");
    REQUIRE(name != nullptr);
    CHECK(name->is_null());
  }

  // Compaction failure emits explicit `"result":null` + errorMessage.
  const auto ev_cmp_fail = emit_patch(pike::session::CompactionFinished{
      .reason = "manual",
      .success = false,
      .aborted = false,
      .will_retry = false,
      .error_message = "nothing to compact",
  });
  REQUIRE(ev_cmp_fail.size() == 1);
  {
    const auto doc = ParseJson(ev_cmp_fail[0]);
    REQUIRE(doc.has_value());
    CHECK(StrField(&*doc, "type") == "compaction_end");
    const glz::generic* res = Field(&*doc, "result");
    REQUIRE(res != nullptr);
    CHECK(res->is_null());
    CHECK(StrField(&*doc, "errorMessage") == "nothing to compact");
  }

  // Cancelled user bash emits explicit `"exitCode":null`.
  {
    const auto wire_bash =
        pike::cli::BuildBashResultWire(pike::session::UserBashRecord{
            .command = "sleep 10",
            .output = "",
            .exit_code = -1,
            .cancelled = true,
            .truncated = false,
        });
    const std::string raw = pike::cli::wire::WriteWireJson(wire_bash);
    const auto doc = ParseJson(raw);
    REQUIRE(doc.has_value());
    const glz::generic* ec_field = Field(&*doc, "exitCode");
    REQUIRE(ec_field != nullptr);
    CHECK(ec_field->is_null());
    CHECK(BoolField(&*doc, "cancelled") == true);
    CHECK(Field(&*doc, "fullOutputPath") == nullptr);
  }

  // Post-compaction SessionStats emits `"tokens":null` and `"percent":null`
  // inside `contextUsage` when context_window > 0 and no fresh usage exists.
  {
    pike::ai::ModelInfo mi;
    mi.id = "claude-sonnet-4-5";
    mi.context_window = 200000;
    const auto stats = pike::cli::BuildSessionStatsWire(base, mi);
    const std::string raw = pike::cli::wire::WriteWireJson(stats);
    const auto doc = ParseJson(raw);
    REQUIRE(doc.has_value());
    const glz::generic* ctx = Field(&*doc, "contextUsage");
    REQUIRE(ctx != nullptr);
    CHECK(NumField(ctx, "contextWindow") == 200000.0);
    const glz::generic* tok = Field(ctx, "tokens");
    const glz::generic* pct = Field(ctx, "percent");
    REQUIRE(tok != nullptr);
    REQUIRE(pct != nullptr);
    CHECK(tok->is_null());
    CHECK(pct->is_null());
  }

  // Retry scheduled + aborted RunFinished emits auto_retry_end, agent_end,
  // agent_settled(aborted=true).
  const auto ev_retry = emit_patch(pike::session::RecoveryRetryScheduled{
      .attempt = 1,
      .budget = 3,
      .delay_ms = 1000,
      .error_code = "RateLimited",
  });
  REQUIRE(ev_retry.size() == 1);
  {
    pike::cli::wire::AutoRetryStartEventWire decoded{};
    REQUIRE_FALSE(glz::read_json(decoded, ev_retry[0]));
    CHECK(decoded.attempt == 1);
    CHECK(decoded.maxAttempts == 3);
    CHECK(decoded.delayMs == 1000);
    CHECK(decoded.errorMessage == "RateLimited");
  }

  const auto ev_fin = emit_patch(pike::session::RunFinished{
      .outcome = pike::session::RunOutcome::kAborted,
      .error_message = "aborted by user",
  });
  REQUIRE(ev_fin.size() == 3);  // auto_retry_end, agent_end, agent_settled
  {
    pike::cli::wire::AutoRetryEndEventWire re{};
    REQUIRE_FALSE(glz::read_json(re, ev_fin[0]));
    CHECK(re.success == false);
    CHECK(re.attempt == 1);
    CHECK(re.finalError == "aborted by user");

    pike::cli::wire::AgentSettledEventWire settled{};
    REQUIRE_FALSE(glz::read_json(settled, ev_fin[2]));
    CHECK(settled.aborted == true);
  }
}

TEST_CASE(
    "RpcSessionDriver wire contract: malformed payloads and round-trip "
    "response shapes") {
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

  // Malformed field types and missing required fields must all produce clean
  // structured RpcErrorResponseWire responses.
  driver.HandleLine(R"({"id":123,"type":"get_state"})");
  driver.HandleLine(R"({"id":"bad-type","type":99})");
  driver.HandleLine(R"({"id":"e1","type":"prompt","message":42})");
  driver.HandleLine(R"({"id":"e2","type":"prompt"})");
  driver.HandleLine(
      R"({"id":"e3","type":"prompt","message":"hi","images":"not-array"})");
  driver.HandleLine(
      R"({"id":"e4","type":"prompt","message":"hi","images":[{"type":"text","data":"AAAA","mimeType":"image/png"}]})");
  driver.HandleLine(
      R"({"id":"e5","type":"prompt","message":"hi","images":[{"type":"image","data":"","mimeType":"image/png"}]})");
  driver.HandleLine(
      R"({"id":"e6","type":"set_auto_compaction","enabled":"yes"})");
  driver.HandleLine(R"({"id":"e7","type":"set_auto_compaction"})");
  driver.HandleLine(R"({"id":"e8","type":"set_auto_retry","enabled":1})");
  driver.HandleLine(
      R"({"id":"e9","type":"set_steering_mode","mode":"invalid"})");
  driver.HandleLine(R"({"id":"e10","type":"set_follow_up_mode","mode":false})");
  driver.HandleLine(R"({"id":"e11","type":"set_model"})");
  driver.HandleLine(R"({"id":"e12","type":"switch_session"})");
  driver.HandleLine(R"({"id":"e13","type":"fork"})");
  driver.HandleLine(R"({"id":"e14","type":"bash","command":""})");
  driver.HandleLine(
      R"({"id":"e15","type":"bash","command":"echo hi","excludeFromContext":"no"})");
  driver.HandleLine(
      R"({"id":"e16","type":"get_available_models","refresh":"yes"})");

  REQUIRE(lines.size() == 18);
  for (const std::string& line : lines) {
    pike::cli::wire::RpcErrorResponseWire err{};
    REQUIRE_FALSE(glz::read_json(err, line));
    CHECK(err.type == "response");
    CHECK(err.success == false);
    CHECK_FALSE(err.error.empty());
  }

  // Verify specific error command/id correlations.
  {
    pike::cli::wire::RpcErrorResponseWire err0{};
    REQUIRE_FALSE(glz::read_json(err0, lines[0]));
    CHECK(err0.command == "parse");
    CHECK_FALSE(err0.id.has_value());

    pike::cli::wire::RpcErrorResponseWire err3{};
    REQUIRE_FALSE(glz::read_json(err3, lines[3]));
    CHECK(err3.id == "e2");
    CHECK(err3.command == "prompt");

    pike::cli::wire::RpcErrorResponseWire err5{};
    REQUIRE_FALSE(glz::read_json(err5, lines[5]));
    CHECK(err5.id == "e4");
    CHECK(err5.command == "prompt");
    CHECK(err5.error.find("image") != std::string::npos);

    pike::cli::wire::RpcErrorResponseWire err7{};
    REQUIRE_FALSE(glz::read_json(err7, lines[7]));
    CHECK(err7.id == "e6");
    CHECK(err7.command == "set_auto_compaction");
  }

  // Valid round-trip deserialization of RpcSuccessResponseWire envelopes.
  lines.clear();
  driver.HandleLine(R"({"id":"ok_state","type":"get_state"})");
  driver.HandleLine(R"({"id":"ok_last","type":"get_last_assistant_text"})");
  driver.HandleLine(
      R"({"id":"ok_levels","type":"get_available_thinking_levels"})");
  driver.HandleLine(
      R"({"id":"ok_void","type":"set_auto_retry","enabled":true})");

  REQUIRE(lines.size() == 4);
  {
    pike::cli::wire::RpcSuccessResponseWire<
        pike::cli::wire::RpcSessionStateWire>
        resp{};
    REQUIRE_FALSE(glz::read_json(resp, lines[0]));
    CHECK(resp.id == "ok_state");
    CHECK(resp.type == "response");
    CHECK(resp.command == "get_state");
    CHECK(resp.success == true);
    CHECK(resp.data.isStreaming == false);
    CHECK(resp.data.messageCount == 0);
  }
  {
    pike::cli::wire::RpcSuccessResponseWire<
        pike::cli::wire::RpcLastAssistantTextDataWire>
        resp{};
    REQUIRE_FALSE(glz::read_json(resp, lines[1]));
    CHECK(resp.id == "ok_last");
    CHECK(std::holds_alternative<std::nullptr_t>(resp.data.text));
  }
  {
    pike::cli::wire::RpcSuccessResponseWire<
        pike::cli::wire::RpcThinkingLevelsDataWire>
        resp{};
    REQUIRE_FALSE(glz::read_json(resp, lines[2]));
    CHECK(resp.id == "ok_levels");
    CHECK_FALSE(resp.data.levels.empty());
  }
  {
    pike::cli::wire::RpcVoidSuccessResponseWire resp{};
    REQUIRE_FALSE(glz::read_json(resp, lines[3]));
    CHECK(resp.id == "ok_void");
    CHECK(resp.command == "set_auto_retry");
    CHECK(resp.success == true);
    const auto doc = ParseJson(lines[3]);
    REQUIRE(doc.has_value());
    CHECK(Field(&*doc, "data") == nullptr);
  }
}

TEST_CASE(
    "JsonProjection: BuildEntriesWire, BuildTreeWire, UserBashOutputDelta, "
    "and CompactionResultWire") {
  pike::session::ReadModelBase empty;
  {
    const auto entries = pike::cli::BuildEntriesWire(empty);
    REQUIRE(entries.has_value());
    CHECK(entries->entries.empty());
    CHECK(std::holds_alternative<std::nullptr_t>(entries->leafId));

    const auto bad = pike::cli::BuildEntriesWire(empty, "missing");
    CHECK(!bad.has_value());
    CHECK(bad.error().message.find("Entry not found: missing") !=
          std::string::npos);

    const auto tree = pike::cli::BuildTreeWire(empty);
    CHECK(tree.tree.empty());
    CHECK(std::holds_alternative<std::nullptr_t>(tree.leafId));
  }

  pike::session::ReadModelBase base;
  base.active_cursor = "r2";
  base.thinking_level = "high";
  base.records = {
      pike::session::ReadRecord{
          .id = "r1",
          .parent_id = "",
          .record = pike::session::UserPromptRecord{.text = "root",
                                                    .timestamp_ms = 1000},
          .timestamp = "2026-03-01T10:00:01.000Z",
      },
      pike::session::ReadRecord{
          .id = "r2",
          .parent_id = "r1",
          .record = pike::session::AssistantTurnRecord{.text = "branch B",
                                                       .thinking_level = "high",
                                                       .stop_reason = "stop",
                                                       .timestamp_ms = 3000},
          .timestamp = "2026-03-01T10:00:03.000Z",
      },
      pike::session::ReadRecord{
          .id = "r3",
          .parent_id = "r1",
          .record = pike::session::AssistantTurnRecord{.text = "branch A",
                                                       .stop_reason = "stop",
                                                       .timestamp_ms = 2000},
          .timestamp = "2026-03-01T10:00:02.000Z",
      },
      pike::session::ReadRecord{
          .id = "orphan",
          .parent_id = "missing_parent",
          .record = pike::session::UserPromptRecord{.text = "orphan prompt",
                                                    .timestamp_ms = 4000},
          .timestamp = "2026-03-01T10:00:04.000Z",
      },
      pike::session::ReadRecord{
          .id = "cyc1",
          .parent_id = "cyc2",
          .record = pike::session::UserPromptRecord{.text = "c1",
                                                    .timestamp_ms = 5000},
          .timestamp = "2026-03-01T10:00:05.000Z",
      },
      pike::session::ReadRecord{
          .id = "cyc2",
          .parent_id = "cyc1",
          .record = pike::session::UserPromptRecord{.text = "c2",
                                                    .timestamp_ms = 6000},
          .timestamp = "2026-03-01T10:00:06.000Z",
      },
  };
  base.labels = {
      pike::session::ReadLabel{
          .target_id = "r2",
          .label = "checkpoint",
          .timestamp = "2026-03-01T10:00:07.000Z",
      },
  };

  {
    const auto all = pike::cli::BuildEntriesWire(base);
    REQUIRE(all.has_value());
    REQUIRE(all->entries.size() == 6);
    CHECK(std::get<std::string>(all->leafId) == "r2");

    const auto after_r2 = pike::cli::BuildEntriesWire(base, "r2");
    REQUIRE(after_r2.has_value());
    REQUIRE(after_r2->entries.size() == 4);

    const auto at_tail = pike::cli::BuildEntriesWire(base, "cyc2");
    REQUIRE(at_tail.has_value());
    CHECK(at_tail->entries.empty());
  }

  {
    const auto tree = pike::cli::BuildTreeWire(base);
    CHECK(std::get<std::string>(tree.leafId) == "r2");
    const std::string encoded = pike::cli::wire::WriteWireJson(tree);
    const auto doc = ParseJson(encoded);
    REQUIRE(doc.has_value());
    const auto* roots = Field(&*doc, "tree");
    REQUIRE(roots != nullptr);
    REQUIRE(roots->is_array());
    // Roots: r1, orphan, and cycle fallback (cyc1).
    REQUIRE(roots->get_array().size() == 3);
    const auto& r1_node = roots->get_array()[0];
    CHECK(r1_node["entry"]["id"].get_string() == "r1");
    REQUIRE(r1_node["children"].get_array().size() == 2);
    // r3 (timestamp ...02Z) precedes r2 (timestamp ...03Z).
    CHECK(r1_node["children"].get_array()[0]["entry"]["id"].get_string() ==
          "r3");
    CHECK(!r1_node["children"].get_array()[0].get_object().contains("label"));
    const auto& r3_payload =
        r1_node["children"].get_array()[0]["entry"]["payload"].get_object();
    CHECK((!r3_payload.contains("thinking_level") ||
           r3_payload.at("thinking_level").get_string().empty()));
    const auto& r2_node = r1_node["children"].get_array()[1];
    CHECK(r2_node["entry"]["id"].get_string() == "r2");
    CHECK(r2_node["label"].get_string() == "checkpoint");
    CHECK(r2_node["labelTimestamp"].get_string() == "2026-03-01T10:00:07.000Z");
    CHECK(r2_node["entry"]["payload"]["thinking_level"].get_string() == "high");
    CHECK(roots->get_array()[1]["entry"]["id"].get_string() == "orphan");
  }

  {
    pike::cli::JsonEventProjector projector;
    const auto init_events = projector.OnEvent(base);
    CHECK(init_events.empty());

    const auto chunk_with_id = projector.OnEvent(pike::session::ReadModelPatch{
        .revision = 1,
        .payload =
            pike::session::UserBashOutputDelta{
                .request_id = "req-1",
                .stream = pike::session::ReadToolStream::kStdout,
                .text = "line1\n",
            },
    });
    REQUIRE(chunk_with_id.size() == 1);
    const auto d1 = ParseJson(chunk_with_id[0]);
    REQUIRE(d1.has_value());
    CHECK(StrField(&*d1, "type") == "bash_execution_update");
    CHECK(StrField(&*d1, "id") == "req-1");
    CHECK(StrField(&*d1, "delta") == "line1\n");

    const auto chunk_no_id = projector.OnEvent(pike::session::ReadModelPatch{
        .revision = 2,
        .payload =
            pike::session::UserBashOutputDelta{
                .request_id = std::nullopt,
                .stream = pike::session::ReadToolStream::kStderr,
                .text = "warn\n",
            },
    });
    REQUIRE(chunk_no_id.size() == 1);
    const auto d2 = ParseJson(chunk_no_id[0]);
    REQUIRE(d2.has_value());
    CHECK(StrField(&*d2, "type") == "bash_execution_update");
    CHECK(Field(&*d2, "id") == nullptr);
    CHECK(StrField(&*d2, "delta") == "warn\n");
  }

  {
    pike::session::CompactionFinished finished;
    finished.summary = "sum";
    finished.first_kept_record_id = "r2";
    finished.tokens_before = 1000;
    finished.estimated_tokens_after = 250;
    const auto wire_default = pike::cli::BuildCompactionResultWire(finished);
    const auto j1 = ParseJson(pike::cli::wire::WriteWireJson(wire_default));
    REQUIRE(j1.has_value());
    CHECK((*j1)["estimatedTokensAfter"].get_number() == 250);
    CHECK((*j1)["details"].is_object());
    CHECK((*j1)["details"].get_object().empty());

    finished.details_json = R"({"modifiedFiles":["a.cpp"]})";
    const auto wire_custom = pike::cli::BuildCompactionResultWire(finished);
    const auto j2 = ParseJson(pike::cli::wire::WriteWireJson(wire_custom));
    REQUIRE(j2.has_value());
    CHECK((*j2)["details"]["modifiedFiles"].get_array()[0].get_string() ==
          "a.cpp");
  }
}

TEST_CASE(
    "RpcSessionDriver: get_entries, get_tree, and AssistantMessage "
    "thinkingLevel") {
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
  ScopedEnv env_models{
      "PIKE_MOCK_MODELS",
      R"([{"id":"claude-sonnet-4-5","provider":"anthropic","reasoning":true}])"};

  auto rt = FrontendRuntime::Open(MakeTestRuntimeOptions(workspace, agent_dir));
  REQUIRE(rt.has_value());

  std::vector<std::string> lines;
  RpcSessionDriver driver{
      **rt, [&](std::string_view line) { lines.emplace_back(line); }};

  const pike::OpId settle_op = (*rt)->Loop().CreateOp();
  bool settled = false;
  const auto sub = (*rt)->Session().Subscribe(
      0, [&](const pike::session::ReadModelEvent& ev) {
        if (const auto* p = std::get_if<pike::session::ReadModelPatch>(&ev)) {
          if (std::holds_alternative<pike::session::RunFinished>(p->payload)) {
            settled = true;
            (*rt)->Loop().Complete(settle_op);
          }
        }
      });
  (void)sub;

  driver.HandleLine(
      R"({"id":"thk","type":"set_thinking_level","level":"high"})");
  driver.HandleLine(R"({"id":"p1","type":"prompt","message":"hi"})");
  if (!settled) {
    REQUIRE((*rt)
                ->Loop()
                .RunUntil(settle_op,
                          pike::EventLoop::Now() + std::chrono::seconds{2})
                .has_value());
  }

  lines.clear();
  driver.HandleLine(R"({"id":"ge_all","type":"get_entries"})");
  driver.HandleLine(R"({"id":"ge_bad","type":"get_entries","since":"none"})");
  driver.HandleLine(R"({"id":"gt","type":"get_tree"})");
  driver.HandleLine(R"({"id":"gm","type":"get_messages"})");
  REQUIRE(lines.size() == 4);

  const auto ge_all = ParseJson(lines[0]);
  REQUIRE(ge_all.has_value());
  CHECK((*ge_all)["success"].get_boolean() == true);
  const auto& entries_arr = (*ge_all)["data"]["entries"].get_array();
  REQUIRE(entries_arr.size() >= 2);
  const std::string first_id = entries_arr[0]["id"].get_string();
  const std::string leaf_id = (*ge_all)["data"]["leafId"].get_string();
  CHECK(!leaf_id.empty());

  const auto ge_bad = ParseJson(lines[1]);
  REQUIRE(ge_bad.has_value());
  CHECK((*ge_bad)["success"].get_boolean() == false);

  const auto gt = ParseJson(lines[2]);
  REQUIRE(gt.has_value());
  CHECK((*gt)["success"].get_boolean() == true);
  CHECK((*gt)["data"]["leafId"].get_string() == leaf_id);
  REQUIRE(!(*gt)["data"]["tree"].get_array().empty());

  const auto gm = ParseJson(lines[3]);
  REQUIRE(gm.has_value());
  const auto& msgs = (*gm)["data"]["messages"].get_array();
  REQUIRE(msgs.size() == 2);
  CHECK(msgs[1]["role"].get_string() == "assistant");
  CHECK(msgs[1]["thinkingLevel"].get_string() == "high");

  lines.clear();
  driver.HandleLine(R"({"id":"ge_since","type":"get_entries","since":")" +
                    first_id + R"("})");
  REQUIRE(lines.size() == 1);
  const auto ge_since = ParseJson(lines[0]);
  REQUIRE(ge_since.has_value());
  CHECK((*ge_since)["success"].get_boolean() == true);
  CHECK((*ge_since)["data"]["entries"].get_array().size() ==
        entries_arr.size() - 1);
}
