#pragma once

#include "JsonTestHelpers.hpp"
#include "LoopbackHttpServer.hpp"
#include "TestPaths.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/session/SessionMcpAttachment.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <coroutine>
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::test {

// ---- 1. Synchronous Task Runners, EventLoop Pumps & OS Helpers ----

template <typename T>
T RunTaskSync(EventLoop& loop, Task<T> task,
              std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
  if constexpr (std::is_void_v<T>) {
    bool done = false;
    AsyncOp op = StartTask(loop, std::move(task), [&done]() { done = true; });
    if (!done && op.op != 0) {
      const Status pumped = loop.RunUntil(op.op, EventLoop::Now() + timeout);
      if (!pumped.has_value()) op.Cancel();
      REQUIRE(pumped.has_value());
    }
    REQUIRE(done);
  } else {
    std::optional<T> out;
    AsyncOp op = StartTask(loop, std::move(task),
                           [&out](T value) { out.emplace(std::move(value)); });
    if (!out.has_value() && op.op != 0) {
      const Status pumped = loop.RunUntil(op.op, EventLoop::Now() + timeout);
      if (!pumped.has_value()) op.Cancel();
      REQUIRE(pumped.has_value());
    }
    REQUIRE(out.has_value());
    return std::move(*out);
  }
}

// Eager standalone coroutine driver requiring neither EventLoop nor HttpClient.
template <typename T = Status>
struct ManualTaskRunner {
  struct promise_type {  // NOLINT(readability-identifier-naming)
    std::optional<T> outcome{};
    ManualTaskRunner get_return_object() noexcept {
      return ManualTaskRunner{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    [[nodiscard]] std::suspend_never initial_suspend() const noexcept {
      return {};
    }
    [[nodiscard]] std::suspend_always final_suspend() const noexcept {
      return {};
    }
    void return_value(T value) { outcome.emplace(std::move(value)); }
    void unhandled_exception() noexcept { __builtin_trap(); }
  };

  std::coroutine_handle<promise_type> handle{};
  ManualTaskRunner() noexcept = default;
  explicit ManualTaskRunner(std::coroutine_handle<promise_type> h) noexcept
      : handle(h) {}
  ~ManualTaskRunner() {
    if (handle) handle.destroy();
  }
  ManualTaskRunner(const ManualTaskRunner&) = delete;
  ManualTaskRunner& operator=(const ManualTaskRunner&) = delete;
  ManualTaskRunner(ManualTaskRunner&& other) noexcept
      : handle(std::exchange(other.handle, {})) {}
  ManualTaskRunner& operator=(ManualTaskRunner&& other) noexcept {
    if (this != &other) {
      if (handle) handle.destroy();
      handle = std::exchange(other.handle, {});
    }
    return *this;
  }

  [[nodiscard]] bool Done() const noexcept { return handle && handle.done(); }
  [[nodiscard]] T TakeOutcome() {
    REQUIRE(Done());
    REQUIRE(handle.promise().outcome.has_value());
    return std::move(*handle.promise().outcome);
  }
};

template <typename T = Status>
inline ManualTaskRunner<T> DriveTask(Task<T> task) {
  co_return co_await std::move(task);
}

inline Status PumpLoopFor(
    EventLoop& loop, std::chrono::milliseconds delay,
    std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
  const OpId marker = loop.CreateOp();
  (void)loop.ScheduleTimerAfter(delay,
                                [&loop, marker]() { loop.Complete(marker); });
  return loop.RunUntil(marker, EventLoop::Now() + timeout);
}

inline Result<HttpResponse> RunBufferedHttpSync(
    EventLoop& loop, HttpClient& client, HttpRequest req,
    std::size_t max_bytes = 0,
    std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
  std::optional<Result<HttpResponse>> out;
  auto op = client.StartBuffered(std::move(req), max_bytes,
                                 [&](auto r) { out = std::move(r); });
  if (!op.has_value()) return std::unexpected(op.error());
  if (auto st = loop.RunUntil(*op, EventLoop::Now() + timeout);
      !st.has_value()) {
    (void)client.Cancel(*op);
    return std::unexpected(st.error());
  }
  REQUIRE(out.has_value());
  return std::move(*out);
}

inline void CreateDirectories(const std::filesystem::path& path) {
  std::error_code ec;
  std::filesystem::create_directories(path, ec);
  REQUIRE_FALSE(ec);
}

inline std::string CanonicalPath(const std::filesystem::path& path) {
  std::error_code ec;
  auto resolved = std::filesystem::canonical(path, ec);
  REQUIRE_FALSE(ec);
  return resolved.string();
}

inline std::optional<pid_t> ReadPidFile(const std::string& path) {
  auto content = pike::ReadFileToString(path);
  if (!content.has_value()) return std::nullopt;
  std::string_view sv{*content};
  while (!sv.empty() &&
         (sv.back() == '\n' || sv.back() == '\r' || sv.back() == ' ')) {
    sv.remove_suffix(1);
  }
  pid_t pid = 0;
  const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), pid);
  if (ec != std::errc{} || ptr != sv.data() + sv.size() || pid <= 1) {
    return std::nullopt;
  }
  return pid;
}

inline bool IsPidAlive(pid_t pid) noexcept {
  return pid > 1 && (::kill(pid, 0) == 0 || errno == EPERM);
}

inline bool WaitForPidDead(
    EventLoop& loop, pid_t pid,
    std::chrono::milliseconds timeout = std::chrono::seconds{4}) {
  return PumpUntil(loop, [pid]() { return !IsPidAlive(pid); }, timeout);
}

// ---- 2. Four-Protocol SSE Stream Builder & StreamEventCollector ----

namespace sse {

inline std::string Frame(std::string_view data) {
  return "data: " + std::string{data} + "\n\n";
}

inline std::string Frame(std::string_view event_name, std::string_view data) {
  return "event: " + std::string{event_name} + "\ndata: " + std::string{data} +
         "\n\n";
}

inline testing::HttpResponseScript SseResponse(
    std::vector<std::string> chunks, std::vector<int> chunk_delays_ms = {},
    std::vector<std::pair<std::string, std::string>> extra_headers = {}) {
  testing::HttpResponseScript script;
  script.headers.emplace_back("Content-Type", "text/event-stream");
  for (auto& hdr : extra_headers) script.headers.push_back(std::move(hdr));
  script.chunks = std::move(chunks);
  script.chunk_delays_ms = std::move(chunk_delays_ms);
  return script;
}

inline testing::HttpResponseScript JsonResponse(
    std::string body, int status = 200,
    std::vector<std::pair<std::string, std::string>> extra_headers = {},
    std::string status_text = "OK") {
  testing::HttpResponseScript script;
  script.status = status;
  script.status_text = std::move(status_text);
  script.headers.emplace_back("Content-Type", "application/json");
  for (auto& hdr : extra_headers) script.headers.push_back(std::move(hdr));
  if (!body.empty()) script.chunks.push_back(std::move(body));
  return script;
}

// Fluent chunked SSE builder supporting all four provider wire protocols.
class StreamBuilder {
 public:
  StreamBuilder& Raw(std::string frame) {
    chunks_.push_back(std::move(frame));
    return *this;
  }
  StreamBuilder& Data(std::string_view data) { return Raw(Frame(data)); }
  StreamBuilder& Event(std::string_view name, std::string_view data) {
    return Raw(Frame(name, data));
  }

  // Anthropic Messages
  StreamBuilder& AnthropicMessageStart(std::int64_t input_tokens,
                                       std::int64_t cache_read_tokens = 0) {
    std::string u = R"({"input_tokens":)" + std::to_string(input_tokens);
    if (cache_read_tokens > 0) {
      u += R"(,"cache_read_input_tokens":)" + std::to_string(cache_read_tokens);
    }
    return Event("message_start",
                 R"({"type":"message_start","message":{"usage":)" + u + "}}}");
  }

  StreamBuilder& AnthropicThinking(int index, std::string_view thinking,
                                   std::string_view signature = {}) {
    AnthropicBlockStart(index, R"({"type":"thinking","thinking":""})");
    if (!thinking.empty()) {
      AnthropicBlockDelta(
          index, R"({"type":"thinking_delta","thinking":)" + Q(thinking) + "}");
    }
    if (!signature.empty()) {
      AnthropicBlockDelta(index, R"({"type":"signature_delta","signature":)" +
                                     Q(signature) + "}");
    }
    return *this;
  }

  StreamBuilder& AnthropicText(int index, std::string_view text,
                               bool include_block_start = true) {
    if (include_block_start) {
      AnthropicBlockStart(index, R"({"type":"text","text":""})");
    }
    return AnthropicBlockDelta(
        index, R"({"type":"text_delta","text":)" + Q(text) + "}");
  }

  StreamBuilder& AnthropicToolUse(
      int index, std::string_view id, std::string_view name,
      std::span<const std::string_view> partial_json_chunks,
      bool emit_stop = true) {
    AnthropicBlockStart(index, R"({"type":"tool_use","id":)" + Q(id) +
                                   R"(,"name":)" + Q(name) + "}");
    for (std::string_view part : partial_json_chunks) {
      AnthropicBlockDelta(
          index,
          R"({"type":"input_json_delta","partial_json":)" + Q(part) + "}");
    }
    if (emit_stop) {
      Event("content_block_stop", R"({"type":"content_block_stop","index":)" +
                                      std::to_string(index) + "}");
    }
    return *this;
  }

  StreamBuilder& AnthropicMessageDelta(std::string_view stop_reason,
                                       std::int64_t output_tokens) {
    return Event("message_delta",
                 R"({"type":"message_delta","delta":{"stop_reason":)" +
                     Q(stop_reason) + R"(},"usage":{"output_tokens":)" +
                     std::to_string(output_tokens) + "}}");
  }

  StreamBuilder& AnthropicMessageStop() {
    return Event("message_stop", R"({"type":"message_stop"})");
  }

  StreamBuilder& AnthropicError(std::string_view error_type,
                                std::string_view message) {
    return Event("error", R"({"type":"error","error":{"type":)" +
                              Q(error_type) + R"(,"message":)" + Q(message) +
                              "}}");
  }

  // OpenAI Responses
  StreamBuilder& ResponsesReasoningDelta(std::string_view delta) {
    return Data(R"({"type":"response.reasoning_summary_text.delta","delta":)" +
                Q(delta) + "}");
  }

  StreamBuilder& ResponsesReasoningDone(int output_index,
                                        std::string_view encrypted_content) {
    return ResponsesItem("response.output_item.done", output_index,
                         R"({"type":"reasoning","encrypted_content":)" +
                             Q(encrypted_content) + "}");
  }

  StreamBuilder& ResponsesTextDelta(std::string_view delta) {
    return Data(R"({"type":"response.output_text.delta","delta":)" + Q(delta) +
                "}");
  }

  StreamBuilder& ResponsesFunctionCallAdded(int output_index,
                                            std::string_view call_id,
                                            std::string_view name) {
    return ResponsesItem("response.output_item.added", output_index,
                         R"({"type":"function_call","call_id":)" + Q(call_id) +
                             R"(,"name":)" + Q(name) + "}");
  }

  StreamBuilder& ResponsesFunctionCallArgsDelta(int output_index,
                                                std::string_view delta) {
    return Data(
        R"({"type":"response.function_call_arguments.delta","output_index":)" +
        std::to_string(output_index) + R"(,"delta":)" + Q(delta) + "}");
  }

  StreamBuilder& ResponsesFunctionCallDone(int output_index,
                                           std::string_view call_id,
                                           std::string_view name) {
    return ResponsesItem("response.output_item.done", output_index,
                         R"({"type":"function_call","call_id":)" + Q(call_id) +
                             R"(,"name":)" + Q(name) + "}");
  }

  StreamBuilder& ResponsesCompleted(std::string_view response_raw_json = "{}") {
    return Data(R"({"type":"response.completed","response":)" +
                std::string{response_raw_json} + "}");
  }

  StreamBuilder& ResponsesFailed(std::string_view code,
                                 std::string_view message) {
    return Data(R"({"type":"response.failed","response":{"error":{"code":)" +
                Q(code) + R"(,"message":)" + Q(message) + "}}}");
  }

  // OpenAI Chat Completions
  StreamBuilder& ChatDelta(std::string_view content = {},
                           std::string_view reasoning = {},
                           std::string_view finish_reason = {},
                           std::string_view usage_raw_json = {}) {
    std::string d;
    AppendOptField(d, "reasoning_content", reasoning);
    AppendOptField(d, "content", content);
    std::string out = R"({"choices":[{"index":0,"delta":{)" + d + "}";
    if (!finish_reason.empty()) {
      out += R"(,"finish_reason":)" + Q(finish_reason);
    }
    out += "}]";
    if (!usage_raw_json.empty()) {
      out += R"(,"usage":)" + std::string{usage_raw_json};
    }
    return Data(out + "}");
  }

  StreamBuilder& ChatToolCallDelta(int index, std::string_view id,
                                   std::string_view name,
                                   std::string_view args_fragment,
                                   std::string_view content = {},
                                   std::string_view reasoning = {}) {
    std::string fn;
    AppendOptField(fn, "name", name);
    AppendOptField(fn, "arguments", args_fragment, /*always=*/true);
    std::string tc = R"({"index":)" + std::to_string(index);
    if (!id.empty()) tc += R"(,"id":)" + Q(id) + R"(,"type":"function")";
    tc += R"(,"function":{)" + fn + "}}";
    std::string d;
    AppendOptField(d, "reasoning_content", reasoning);
    AppendOptField(d, "content", content);
    if (!d.empty()) d += ',';
    d += R"("tool_calls":[)" + tc + "]";
    return Data(R"({"choices":[{"index":0,"delta":{)" + d +
                R"(},"finish_reason":null}]})");
  }

  StreamBuilder& ChatDone() { return Data("[DONE]"); }

  // Gemini Generate Content
  StreamBuilder& GeminiCandidate(std::string_view parts_raw_json,
                                 std::string_view finish_reason = {},
                                 std::string_view usage_raw_json = {}) {
    std::string cand;
    if (!parts_raw_json.empty()) {
      cand += R"("content":{"parts":)" + std::string{parts_raw_json} + "}";
    }
    if (!finish_reason.empty()) {
      if (!cand.empty()) cand += ',';
      cand += R"("finishReason":)" + Q(finish_reason);
    }
    std::string out = R"({"candidates":[{)" + cand + "}]";
    if (!usage_raw_json.empty()) {
      out += R"(,"usageMetadata":)" + std::string{usage_raw_json};
    }
    return Data(out + "}");
  }

  StreamBuilder& GeminiStop() { return GeminiCandidate({}, "STOP"); }

  [[nodiscard]] const std::vector<std::string>& Chunks() const noexcept {
    return chunks_;
  }

  [[nodiscard]] std::string Build() const {
    std::string out;
    for (const auto& c : chunks_) out += c;
    return out;
  }

  [[nodiscard]] testing::HttpResponseScript Response(
      std::vector<int> chunk_delays_ms = {},
      std::vector<std::pair<std::string, std::string>> extra_headers = {})
      const {
    return SseResponse(chunks_, std::move(chunk_delays_ms),
                       std::move(extra_headers));
  }

 private:
  static std::string Q(std::string_view s) { return json::QuoteString(s); }

  static void AppendOptField(std::string& dst, std::string_view key,
                             std::string_view val, bool always = false) {
    if (!always && val.empty()) return;
    if (!dst.empty()) dst += ',';
    dst += Q(key) + ':' + Q(val);
  }

  StreamBuilder& AnthropicBlockStart(int index, std::string_view block_json) {
    return Event("content_block_start",
                 R"({"type":"content_block_start","index":)" +
                     std::to_string(index) + R"(,"content_block":)" +
                     std::string{block_json} + "}");
  }

  StreamBuilder& AnthropicBlockDelta(int index, std::string_view delta_json) {
    return Event("content_block_delta",
                 R"({"type":"content_block_delta","index":)" +
                     std::to_string(index) + R"(,"delta":)" +
                     std::string{delta_json} + "}");
  }

  StreamBuilder& ResponsesItem(std::string_view type, int output_index,
                               std::string_view item_json) {
    return Data(R"({"type":)" + Q(type) + R"(,"output_index":)" +
                std::to_string(output_index) + R"(,"item":)" +
                std::string{item_json} + "}");
  }

  std::vector<std::string> chunks_{};
};

inline std::string MinimalStopFrame(ai::ProviderProtocol protocol) {
  switch (protocol) {
    case ai::ProviderProtocol::kAnthropicMessages:
      return StreamBuilder{}.AnthropicMessageStop().Build();
    case ai::ProviderProtocol::kOpenAiResponses:
      return StreamBuilder{}.ResponsesCompleted().Build();
    case ai::ProviderProtocol::kGeminiGenerateContent:
      return StreamBuilder{}.GeminiStop().Build();
    case ai::ProviderProtocol::kOpenAiChatCompletions:
      return StreamBuilder{}.ChatDone().Build();
  }
  return {};
}

inline testing::HttpResponseScript OpenAiChatReply(
    std::string_view text, std::vector<int> delays_ms = {}) {
  return StreamBuilder{}
      .ChatDelta(text)
      .ChatDelta({}, {}, "stop")
      .ChatDone()
      .Response(std::move(delays_ms));
}

}  // namespace sse

struct StreamEventCollector {
  std::string text{};
  std::string reasoning{};
  std::string thinking_signature{};
  std::string text_signature{};
  std::vector<ai::ToolCall> calls{};
  std::size_t tool_call_arg_deltas{0};
  std::optional<ai::TokenUsage> usage{};
  std::optional<ai::FinishReason> finish{};
  std::vector<ai::StreamEvent> raw{};

  ai::ModelRuntime::EventCallback Callback() {
    return [this](const ai::StreamEvent& ev) {
      raw.push_back(ev);
      std::visit(
          Overloaded{
              [this](const ai::TextDelta& d) { text += d.text; },
              [this](const ai::ReasoningDelta& d) { reasoning += d.text; },
              [this](const ai::ThinkingSignature& s) {
                thinking_signature += s.signature;
              },
              [this](const ai::TextSignature& s) {
                text_signature += s.signature;
              },
              [this](const ai::ToolCallDelta& td) {
                if (!td.arguments_fragment.empty()) ++tool_call_arg_deltas;
              },
              [this](const ai::ToolCall& tc) { calls.push_back(tc); },
              [this](const ai::TokenUsage& u) { usage = u; },
              [this](const ai::StreamFinished& f) { finish = f.reason; },
              [](const auto&) {},
          },
          ev);
    };
  }
};

// ---- 3. Isolated Provider & Config Environment Fixtures ----

struct IsolatedProviderEnv {
  ScopedEnv anthropic_key{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnv openai_key{"OPENAI_API_KEY", std::nullopt};
  ScopedEnv gemini_key{"GEMINI_API_KEY", std::nullopt};
  ScopedEnv google_key{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnv openrouter_key{"OPENROUTER_API_KEY", std::nullopt};
  ScopedEnv provider{"PIKE_PROVIDER", std::nullopt};
  ScopedEnv offline{"PIKE_OFFLINE", std::nullopt};
};

struct IsolatedConfigEnv {
  TempDir root{};
  IsolatedProviderEnv provider_env{};
  ScopedEnv home_env{"HOME", root.Path() + "/home"};

  [[nodiscard]] const std::string& Root() const noexcept { return root.Path(); }
  [[nodiscard]] std::string HomeDir() const { return root.Path() + "/home"; }
  [[nodiscard]] std::string ConfigDir() const {
    return root.Path() + "/config";
  }
  [[nodiscard]] std::string DataDir() const { return root.Path() + "/data"; }
  [[nodiscard]] std::string StateDir() const { return root.Path() + "/state"; }

  [[nodiscard]] ai::OpenOptions MakeOpenOptions(bool offline = false) const {
    return ai::OpenOptions{
        .cwd = root.Path(),
        .config_dir = ConfigDir(),
        .data_dir = DataDir(),
        .state_dir = StateDir(),
        .offline = offline,
    };
  }

  void WriteUserConfig(std::string_view json) const {
    WriteFileWithParents(ConfigDir() + "/config.json", json);
  }

  void WriteProjectConfig(std::string_view json,
                          std::string_view project_dir = {}) const {
    const std::string base =
        project_dir.empty() ? root.Path() : std::string{project_dir};
    WriteFileWithParents(base + "/.pike/config.json", json);
  }

  void TrustProject(
      config::TrustDecision decision = config::TrustDecision::kTrusted,
      std::string_view project_dir = {}) const {
    const std::string target =
        project_dir.empty() ? root.Path() : std::string{project_dir};
    REQUIRE(config::ProjectTrustStore{ConfigDir()}
                .Set(target, decision)
                .has_value());
  }
};

// ---- 4. Session Harness, Mock Builders & SessionChannel Helpers ----

class TempSessionDir {
 public:
  [[nodiscard]] const std::string& dir() const { return root_.Path(); }
  [[nodiscard]] std::string path() const { return dir() + "/sessions"; }

 private:
  TempDir root_{"/tmp/pike-session-test-XXXXXX"};
};

inline std::unique_ptr<session::SessionCoordinator> OpenInMemorySession(
    EventLoop& loop, ai::ModelRuntime& models, tools::ToolPipeline& pipeline,
    std::string session_id = {},
    session::SessionCoordinator::Config config = {}) {
  auto spec = session::SessionOpenSpec::InMemory(std::move(session_id));
  spec.cwd = pipeline.WorkspaceRoot();
  auto opened = session::SessionCoordinator::Open(
      loop, models, pipeline, std::move(config), std::move(spec));
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

inline std::unique_ptr<session::SessionCoordinator> OpenDurableSession(
    EventLoop& loop, ai::ModelRuntime& models, tools::ToolPipeline& pipeline,
    session::SessionOpenSpec spec,
    session::SessionCoordinator::Config config = {}) {
  if (spec.cwd.empty()) spec.cwd = pipeline.WorkspaceRoot();
  auto opened = session::SessionCoordinator::Open(
      loop, models, pipeline, std::move(config), std::move(spec));
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

inline ai::MockTurn TextTurn(std::string text) {
  return {.events = {ai::TextDelta{.text = std::move(text)},
                     ai::StreamFinished{.reason = ai::FinishReason::kStop}}};
}

inline ai::MockTurn UsageTurn(std::string text, ai::TokenUsage usage) {
  return {.events = {ai::TextDelta{.text = std::move(text)}, usage,
                     ai::StreamFinished{.reason = ai::FinishReason::kStop}}};
}

inline ai::MockTurn ErrorTurn(Error err,
                              std::vector<ai::StreamEvent> events = {}) {
  return {.events = std::move(events), .terminal_error = std::move(err)};
}

inline ai::MockTurn ErrorTurn(ErrorCode code, std::string message,
                              std::vector<ai::StreamEvent> events = {}) {
  return ErrorTurn(MakeError(code, std::move(message)), std::move(events));
}

inline ai::MockTurn ToolTurn(std::vector<ai::StreamEvent> events) {
  events.emplace_back(
      ai::StreamFinished{.reason = ai::FinishReason::kToolCalls});
  return {.events = std::move(events)};
}

inline ai::ToolCall MakeToolCall(std::string id, std::string name,
                                 std::string args, std::size_t index = 0) {
  return {.index = index,
          .id = std::move(id),
          .name = std::move(name),
          .arguments = std::move(args)};
}

inline ai::ToolCall BashCall(std::string id, std::string command,
                             bool background = false) {
  json::Writer w;
  w.BeginObject();
  w.Field("command", command);
  if (background) w.Field("background", true);
  w.EndObject();
  return MakeToolCall(std::move(id), "bash", w.Finish());
}

inline ai::ToolCall BgBashCall(std::string id, std::string command) {
  return BashCall(std::move(id), std::move(command), /*background=*/true);
}

inline ai::ToolCall CodemodeCall(
    std::string id, std::string_view code,
    std::optional<std::uint64_t> timeout_ms = std::nullopt) {
  json::Writer w;
  w.BeginObject();
  w.Field("code", code);
  w.OptField("timeout_ms", timeout_ms);
  w.EndObject();
  return MakeToolCall(std::move(id), "codemode", w.Finish());
}

struct SessionTestFixture {
  EventLoop loop{};
  TempDir workspace{};
  tools::ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  struct Run {
    Run(EventLoop& loop, tools::ToolPipeline& pipeline, ai::MockScript script,
        std::string id, session::SessionCoordinator::Config config = {})
        : models(ai::ModelRuntime::CreateMock(std::move(script))),
          owned_coordinator(OpenInMemorySession(
              loop, models, pipeline, std::move(id), std::move(config))),
          coordinator(*owned_coordinator) {}

    ai::ModelRuntime models;
    std::unique_ptr<session::SessionCoordinator> owned_coordinator;
    session::SessionCoordinator& coordinator;
  };
};

class ManualStreamRuntime {
 public:
  explicit ManualStreamRuntime(OpId first_op = 1,
                               std::string cancel_message = "stream cancelled",
                               ErrorCode cancel_code = ErrorCode::kCancelled)
      : state_(std::make_shared<State>(first_op, std::move(cancel_message),
                                       cancel_code)),
        runtime_(MakeRuntime(state_)) {}

  struct PendingStream {
    OpId op;
    ai::MockStreamControl control;
  };

  [[nodiscard]] ai::ModelRuntime& Runtime() noexcept { return runtime_; }

  void EmitEvent(OpId op, const ai::StreamEvent& event) {
    const auto it = std::ranges::find(state_->streams, op, &PendingStream::op);
    REQUIRE(it != state_->streams.end());
    if (it != state_->streams.end() && it->control.emit) {
      it->control.emit(event);
    }
  }

  void CompleteStream(OpId op, std::string reply) {
    const auto it = std::ranges::find(state_->streams, op, &PendingStream::op);
    REQUIRE(it != state_->streams.end());
    auto pending = std::move(*it);
    state_->streams.erase(it);
    if (pending.control.emit) {
      for (const auto& event : TextTurn(std::move(reply)).events) {
        pending.control.emit(event);
      }
    }
    if (pending.control.finish) pending.control.finish(Ok());
  }

  [[nodiscard]] const std::vector<PendingStream>& Streams() const noexcept {
    return state_->streams;
  }
  [[nodiscard]] const std::vector<OpId>& CancelledOps() const noexcept {
    return state_->cancelled_ops;
  }
  [[nodiscard]] int StartedCount() const noexcept {
    return state_->started_count;
  }

 private:
  struct State {
    OpId next_op{1};
    std::string cancel_message{};
    ErrorCode cancel_code{ErrorCode::kCancelled};
    std::vector<PendingStream> streams{};
    std::vector<OpId> cancelled_ops{};
    int started_count{0};
    State(OpId op, std::string msg, ErrorCode code)
        : next_op(op), cancel_message(std::move(msg)), cancel_code(code) {}
  };

  static ai::ModelRuntime MakeRuntime(std::shared_ptr<State> st) {
    ai::MockScript script;
    script.hook = [st = std::move(st)](
                      const ai::InferenceRequest&,
                      ai::MockStreamControl ctrl) -> ai::MockCancelCallback {
      const OpId op = st->next_op++;
      st->streams.push_back(PendingStream{.op = op, .control = ctrl});
      ++st->started_count;
      return [st, op, finish = ctrl.finish]() {
        const auto it = std::ranges::find(st->streams, op, &PendingStream::op);
        if (it == st->streams.end()) return;
        st->streams.erase(it);
        st->cancelled_ops.push_back(op);
        if (finish) finish(Fail(st->cancel_code, st->cancel_message));
      };
    };
    return ai::ModelRuntime::CreateMock(std::move(script));
  }

  std::shared_ptr<State> state_;
  ai::ModelRuntime runtime_;
};

struct CapturedStream {
  session::ReadModelBase initial{};
  std::vector<session::ReadModelPatch> patches{};
  bool saw_base{false};
};

class StreamRecorder {
 public:
  StreamRecorder() = default;

  template <typename SessionLike>
  explicit StreamRecorder(
      SessionLike& session,
      std::function<void(const session::ReadModelEvent&)> on_event = {})
      : state_(std::make_shared<CapturedStream>()) {
    auto state = state_;
    sub_ =
        session.Subscribe([state = std::move(state), cb = std::move(on_event)](
                              const session::ReadModelEvent& ev) {
          if (const auto* base = std::get_if<session::ReadModelBase>(&ev)) {
            state->initial = *base;
            state->saw_base = true;
          } else {
            state->patches.push_back(std::get<session::ReadModelPatch>(ev));
          }
          if (cb) cb(ev);
        });
  }

  [[nodiscard]] const CapturedStream& Captured() const { return *state_; }
  void Reset() noexcept { sub_.Reset(); }

 private:
  std::shared_ptr<CapturedStream> state_{};
  session::ReadModelSubscription sub_{};
};

template <typename Patch>
std::size_t CountPatches(const std::vector<session::ReadModelPatch>& patches) {
  return static_cast<std::size_t>(
      std::ranges::count_if(patches, [](const auto& patch) {
        return std::holds_alternative<Patch>(patch.payload);
      }));
}

template <typename PayloadT, typename SessionLike, typename Fn>
StreamRecorder OnFirstPatch(SessionLike& session, Fn&& fn) {
  auto fired = std::make_shared<bool>(false);
  return StreamRecorder{
      session, [fired, fn = std::forward<Fn>(fn)](
                   const session::ReadModelEvent& ev) mutable {
        const auto* patch = std::get_if<session::ReadModelPatch>(&ev);
        if (patch != nullptr && !*fired &&
            std::holds_alternative<PayloadT>(patch->payload)) {
          *fired = true;
          fn();
        }
      }};
}

inline std::vector<session::ReadModelPatch> VerifyPatchesMatchSnapshot(
    const StreamRecorder& sub, const session::ReadModelBase& snap) {
  const auto& cap = sub.Captured();
  const auto applied = session::ApplyReadModelPatches(cap.initial, cap.patches);
  REQUIRE(applied.has_value());
  CHECK(*applied == snap);
  return cap.patches;
}

template <typename Record, typename Predicate>
const session::ReadRecord* FindRecord(const session::ReadModelBase& snapshot,
                                      Predicate matches) {
  const auto entry =
      std::ranges::find_if(snapshot.records, [&](const auto& item) {
        const auto* record = std::get_if<Record>(&item.record);
        return record != nullptr && matches(*record);
      });
  return entry == snapshot.records.end() ? nullptr : &*entry;
}

inline const session::ToolExecutionRecord* FindToolRecord(
    const session::ReadModelBase& snapshot, std::string_view tool_call_id) {
  const auto* entry = FindRecord<session::ToolExecutionRecord>(
      snapshot, [tool_call_id](const session::ToolExecutionRecord& rec) {
        return rec.tool_call_id == tool_call_id;
      });
  return entry != nullptr
             ? &std::get<session::ToolExecutionRecord>(entry->record)
             : nullptr;
}

inline std::string LastAssistantText(const session::ReadModelBase& snapshot) {
  for (std::size_t i = snapshot.records.size(); i > 0; --i) {
    if (const auto* assistant = std::get_if<session::AssistantTurnRecord>(
            &snapshot.records[i - 1].record)) {
      return assistant->text;
    }
  }
  return {};
}

inline std::vector<session::CompactionBoundaryRecord> Boundaries(
    const session::ReadModelBase& snapshot) {
  std::vector<session::CompactionBoundaryRecord> boundaries;
  for (const auto& record : snapshot.records) {
    if (const auto* boundary =
            std::get_if<session::CompactionBoundaryRecord>(&record.record)) {
      boundaries.push_back(*boundary);
    }
  }
  return boundaries;
}

template <typename PatchT, typename SessionLike>
Status SubmitAndWaitPatch(
    EventLoop& loop, SessionLike& session,
    const session::SessionCommand& command,
    std::chrono::milliseconds timeout = std::chrono::seconds{10}) {
  const OpId done_op = loop.CreateOp();
  bool matched = false;
  [[maybe_unused]] auto sub = session.Subscribe(
      [&loop, done_op, &matched](const session::ReadModelEvent& ev) {
        const auto* patch = std::get_if<session::ReadModelPatch>(&ev);
        if (patch != nullptr &&
            std::holds_alternative<PatchT>(patch->payload)) {
          matched = true;
          loop.Complete(done_op);
        }
      });
  PIKE_TRY(session.Submit(command));
  if (!matched) PIKE_TRY(loop.RunUntil(done_op, EventLoop::Now() + timeout));
  return Ok();
}

template <typename SessionLike>
Result<void> SubmitPromptAndWait(
    EventLoop& loop, SessionLike& session, const session::SubmitPrompt& prompt,
    std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  const OpId done_op = loop.CreateOp();
  std::optional<session::RunFinished> finished{};
  [[maybe_unused]] auto sub = session.Subscribe(
      [&loop, done_op, &finished](const session::ReadModelEvent& ev) {
        const auto* patch = std::get_if<session::ReadModelPatch>(&ev);
        if (patch == nullptr) return;
        if (const auto* rf =
                std::get_if<session::RunFinished>(&patch->payload)) {
          finished = *rf;
          loop.Complete(done_op);
        }
      });
  const Status admitted = session.Submit(session::SessionCommand{prompt});
  if (!admitted.has_value()) {
    loop.Complete(done_op);
    return std::unexpected(admitted.error());
  }
  if (!finished.has_value()) {
    PIKE_TRY(loop.RunUntil(done_op, EventLoop::Now() + timeout));
  }
  if (!finished.has_value()) {
    return Fail(ErrorCode::kInternal, "PromptRun ended without RunFinished");
  }
  if (finished->outcome == session::RunOutcome::kCompleted) return Ok();
  if (const auto err = session.LastRunError(); err.has_value()) {
    return std::unexpected(*err);
  }
  const ErrorCode code =
      ErrorCodeFromName(finished->error_code) != ErrorCode::kUnknown
          ? ErrorCodeFromName(finished->error_code)
          : (finished->outcome == session::RunOutcome::kAborted
                 ? ErrorCode::kCancelled
                 : ErrorCode::kInternal);
  return Fail(code, finished->error_message);
}

template <typename SessionLike>
Result<void> SubmitUserBashAndWait(
    EventLoop& loop, SessionLike& session, const session::RunUserBash& cmd,
    std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  const OpId done_op = loop.CreateOp();
  bool committed = false;
  [[maybe_unused]] auto sub = session.Subscribe(
      [&loop, done_op, &committed](const session::ReadModelEvent& ev) {
        const auto* patch = std::get_if<session::ReadModelPatch>(&ev);
        if (patch == nullptr) return;
        if (const auto* appended =
                std::get_if<session::RecordAppended>(&patch->payload)) {
          if (std::holds_alternative<session::UserBashRecord>(
                  appended->record)) {
            committed = true;
            loop.Complete(done_op);
          }
        }
      });
  const Status admitted = session.Submit(session::SessionCommand{cmd});
  if (!admitted.has_value()) {
    loop.Complete(done_op);
    return std::unexpected(admitted.error());
  }
  if (!committed) PIKE_TRY(loop.RunUntil(done_op, EventLoop::Now() + timeout));
  return Ok();
}

template <typename T>
T PumpChannelTask(frontend::SessionChannel& channel, Task<T> task,
                  std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
  return RunTaskSync(channel.Loop(), std::move(task), timeout);
}

template <typename PatchT>
Status SubmitChannelAndWaitPatch(
    frontend::SessionChannel& channel, const session::SessionCommand& command,
    std::chrono::milliseconds timeout = std::chrono::seconds{10}) {
  return SubmitAndWaitPatch<PatchT>(channel.Loop(), channel, command, timeout);
}

inline Result<void> SubmitChannelPromptAndWait(
    frontend::SessionChannel& channel, const session::SubmitPrompt& prompt,
    std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  return SubmitPromptAndWait(channel.Loop(), channel, prompt, timeout);
}

// Self-contained single-session harness owning EventLoop, TempDir,
// ToolPipeline, ModelRuntime::CreateMock, and SessionCoordinator in strict RAII
// order.
struct SessionHarness {
  EventLoop loop{};
  TempDir workspace{};
  tools::ToolPipeline pipeline;
  ai::ModelRuntime models;
  std::unique_ptr<session::SessionCoordinator> owned_coordinator;
  session::SessionCoordinator& coordinator;

  static tools::ToolPipeline::Config ResolvePipeConfig(
      const std::string& ws_root, tools::ToolPipeline::Config cfg = {}) {
    if (cfg.workspace_root.empty()) cfg.workspace_root = ws_root;
    if (cfg.artifacts_dir.empty()) cfg.artifacts_dir = ws_root + "/artifacts";
    return cfg;
  }

  SessionHarness(
      ai::MockScript script, std::string session_id = "test-session",
      session::SessionCoordinator::Config sess_cfg = {.model = "mock-model"},
      tools::ToolPipeline::Config pipe_cfg = {})
      : pipeline(loop,
                 ResolvePipeConfig(workspace.Path(), std::move(pipe_cfg))),
        models(ai::ModelRuntime::CreateMock(std::move(script))),
        owned_coordinator(OpenInMemorySession(loop, models, pipeline,
                                              std::move(session_id),
                                              std::move(sess_cfg))),
        coordinator(*owned_coordinator) {}

  Result<void> Prompt(std::string text,
                      std::chrono::milliseconds timeout = std::chrono::seconds{
                          30}) {
    return SubmitPromptAndWait(loop, coordinator,
                               session::SubmitPrompt{.prompt = std::move(text)},
                               timeout);
  }
  Result<void> Prompt(const session::SubmitPrompt& prompt,
                      std::chrono::milliseconds timeout = std::chrono::seconds{
                          30}) {
    return SubmitPromptAndWait(loop, coordinator, prompt, timeout);
  }
  Result<void> Submit(const session::SessionCommand& cmd) {
    return coordinator.Submit(cmd);
  }
  [[nodiscard]] const session::ReadModelBase& Snapshot() const noexcept {
    return coordinator.Snapshot();
  }
  [[nodiscard]] std::span<const ai::InferenceRequest> RecordedRequests()
      const noexcept {
    return models.Inference().RecordedRequests();
  }
  [[nodiscard]] const session::ToolExecutionRecord* FindTool(
      std::string_view call_id) const {
    return FindToolRecord(coordinator.Snapshot(), call_id);
  }
};

inline tools::McpServerDefinition MakeFakeStdioMcpServer(
    std::string name, std::string mode,
    tools::ToolExposure exposure = tools::ToolExposure::kDirect,
    std::vector<std::string> extra_args = {}) {
  tools::McpServerDefinition def;
  def.transport = tools::McpTransport::kStdio;
  def.scope = tools::McpConfigScope::kExplicit;
  def.source_path = "test";
  def.exposure = exposure;
  def.stdio.name = std::move(name);
  def.stdio.argv.push_back(FakeMcpServerBin());
  def.stdio.argv.push_back(std::move(mode));
  for (auto& arg : extra_args) def.stdio.argv.push_back(std::move(arg));
  return def;
}

inline std::string MakeFakeProjectMcpJson(
    std::string_view server_name, std::string_view mode,
    std::string_view exposure = "direct") {
  return std::string{R"({"mcp_servers":{")"} + std::string{server_name} +
         R"(":{"command":)" + json::QuoteString(FakeMcpServerBin()) +
         R"(,"args":[")" + std::string{mode} + R"("],"exposure":")" +
         std::string{exposure} + R"("}}})";
}

inline Status WaitForMcpStartup(
    EventLoop& loop, session::SessionMcpAttachment& mcp,
    std::chrono::milliseconds timeout = std::chrono::seconds{10}) {
  std::optional<Status> status;
  AsyncOp watch =
      mcp.WatchStartup([&status](Status st) { status = std::move(st); });
  if (!status.has_value() && watch.op != 0) {
    PIKE_TRY(loop.RunUntil(watch.op, EventLoop::Now() + timeout));
  }
  REQUIRE(status.has_value());
  return *status;
}

}  // namespace pike::test
