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
#include "pike/tools/McpHost.hpp"
#include "pike/tools/ToolPipeline.hpp"
#include "pike/tui/TuiSession.hpp"

#include <algorithm>
#include <cctype>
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

struct ScriptedToolCall {
  std::string id{};
  std::string name{};
  std::string arguments{};
};

inline std::string ChatTurn(std::string_view text,
                            std::span<const ScriptedToolCall> calls = {},
                            std::string_view finish_reason = "stop") {
  StreamBuilder b;
  if (!text.empty()) b.ChatDelta(text);
  for (std::size_t i = 0; i < calls.size(); ++i) {
    b.ChatToolCallDelta(static_cast<int>(i), calls[i].id, calls[i].name,
                        calls[i].arguments);
  }
  return b.ChatDelta({}, {}, finish_reason).ChatDone().Build();
}

inline std::string ToolCallTurn(std::initializer_list<ScriptedToolCall> calls,
                                std::string_view text = {}) {
  return ChatTurn(text, std::span<const ScriptedToolCall>{calls}, "tool_calls");
}

inline std::string BashTurn(std::string id, std::string args_json) {
  return ToolCallTurn({{.id = std::move(id),
                        .name = "bash",
                        .arguments = std::move(args_json)}});
}

inline std::string CodemodeTurn(std::string id, std::string_view code,
                                std::optional<std::uint64_t> timeout_ms = {}) {
  json::Writer w;
  w.BeginObject();
  w.Field("code", code);
  w.OptField("timeout_ms", timeout_ms);
  w.EndObject();
  return ToolCallTurn(
      {{.id = std::move(id), .name = "codemode", .arguments = w.Finish()}});
}

inline void WriteTurns(const std::string& dir,
                       std::span<const std::string> turns) {
  for (std::size_t i = 0; i < turns.size(); ++i) {
    WriteFile(dir + "/turn-" + std::to_string(i) + ".sse", turns[i]);
  }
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

// ---- 5. Assertion, String, JSON & HTTP Helpers ----

inline std::size_t CountSubstr(std::string_view hay, std::string_view needle) {
  if (needle.empty()) return 0;
  std::size_t n = 0;
  for (std::size_t pos = 0;
       (pos = hay.find(needle, pos)) != std::string_view::npos;
       pos += needle.size()) {
    ++n;
  }
  return n;
}

inline bool ContainsName(std::span<const std::string> names,
                         std::string_view target) {
  return std::ranges::find(names, target) != names.end();
}

inline void CheckContainsAll(std::string_view hay,
                             std::initializer_list<std::string_view> needles) {
  for (std::string_view needle : needles) {
    CAPTURE(needle);
    CHECK(hay.find(needle) != std::string_view::npos);
  }
}

inline void CheckContainsNone(std::string_view hay,
                              std::initializer_list<std::string_view> needles) {
  for (std::string_view needle : needles) {
    CAPTURE(needle);
    CHECK(hay.find(needle) == std::string_view::npos);
  }
}

inline void CheckBoolFields(
    const json::Value& obj,
    std::initializer_list<std::pair<std::string_view, bool>> expected) {
  for (const auto& [key, val] : expected) {
    CAPTURE(key);
    CHECK(obj.GetBool(key) == val);
  }
}

inline void CheckAllTrue(const json::Value& obj,
                         std::initializer_list<std::string_view> keys) {
  for (std::string_view key : keys) {
    CAPTURE(key);
    CHECK(obj.GetBool(key) == true);
  }
}

inline std::string ExtractHeaderValue(std::string_view raw_req,
                                      std::string_view header_name) {
  std::string lower{raw_req};
  std::ranges::transform(lower, lower.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  std::string needle{header_name};
  std::ranges::transform(needle, needle.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  needle.push_back(':');
  const auto pos = lower.find(needle);
  if (pos == std::string::npos) return {};
  auto start = pos + needle.size();
  while (start < raw_req.size() && raw_req[start] == ' ') ++start;
  const auto end = raw_req.find("\r\n", start);
  return std::string{raw_req.substr(start, end == std::string_view::npos
                                               ? std::string_view::npos
                                               : end - start)};
}

inline std::optional<json::Value> ReadJsonFile(const std::string& path) {
  const std::string text = ReadFileOrEmpty(path);
  if (text.empty()) return std::nullopt;
  auto doc = json::Parse(text);
  return doc.has_value() ? std::optional<json::Value>{std::move(*doc)}
                         : std::nullopt;
}

inline std::vector<json::Value> ParseJsonLines(std::string_view text) {
  std::vector<json::Value> docs;
  for (std::size_t pos = 0; pos < text.size();) {
    const std::size_t nl = text.find('\n', pos);
    const std::string_view line = nl == std::string_view::npos
                                      ? text.substr(pos)
                                      : text.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? text.size() : nl + 1;
    if (!line.empty()) docs.push_back(ParseJson(line));
  }
  return docs;
}

inline std::string MakeCodeArgs(
    std::string_view code, std::optional<std::uint64_t> timeout_ms = {},
    std::optional<std::uint64_t> max_output_tokens = {}) {
  json::Writer w;
  w.BeginObject();
  w.Field("code", code);
  w.OptField("timeout_ms", timeout_ms);
  w.OptField("max_output_tokens", max_output_tokens);
  w.EndObject();
  return w.Finish();
}

inline std::string MakeReadArgs(std::string_view path,
                                std::optional<std::int64_t> offset = {},
                                std::optional<std::int64_t> limit = {}) {
  json::Writer w;
  w.BeginObject();
  w.Field("path", path);
  w.OptField("offset", offset);
  w.OptField("limit", limit);
  w.EndObject();
  return w.Finish();
}

inline std::string MakeEditArgs(
    std::string_view path,
    std::span<const std::pair<std::string_view, std::string_view>> edits) {
  json::Writer w;
  w.BeginObject();
  w.Field("path", path);
  w.Key("edits");
  w.BeginArray();
  for (const auto& [old_t, new_t] : edits) {
    w.BeginObject();
    w.Field("old_text", old_t);
    w.Field("new_text", new_t);
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
  return w.Finish();
}

// ---- 6. ToolPipeline, Codemode & MCP Test Helpers ----

template <typename ResultType, typename Start>
ResultType RunOpSync(EventLoop& loop, Start start,
                     std::chrono::milliseconds timeout, ResultType on_timeout) {
  auto result = std::make_shared<std::optional<ResultType>>();
  const auto started =
      start([result](ResultType value) { result->emplace(std::move(value)); });
  if (!result->has_value()) {
    OpId op;
    if constexpr (requires { started.op; }) {
      op = started.op;
    } else {
      op = started;
    }
    (void)loop.RunUntil(op, EventLoop::Now() + timeout);
  }
  return std::move(*result).value_or(std::move(on_timeout));
}

inline std::vector<tools::ToolOutcome> ExecuteBatchSync(
    EventLoop& loop, tools::ToolPipeline& pipeline,
    std::span<const tools::ToolCallRequest> calls,
    tools::ToolBatchContext context,
    std::chrono::milliseconds timeout = std::chrono::seconds{60}) {
  return RunOpSync(
      loop,
      [&](auto complete) {
        return pipeline.StartBatch(calls, std::move(context),
                                   std::move(complete));
      },
      timeout, std::vector<tools::ToolOutcome>{});
}

inline std::vector<tools::ToolOutcome> ExecuteBatchSync(
    EventLoop& loop, tools::ToolPipeline& pipeline,
    std::span<const tools::ToolCallRequest> calls,
    std::chrono::milliseconds timeout = std::chrono::seconds{60}) {
  return RunOpSync(
      loop,
      [&](auto complete) {
        return pipeline.StartBatch(calls, std::move(complete));
      },
      timeout, std::vector<tools::ToolOutcome>{});
}

inline Result<tools::McpHost> StartMcpHostSync(
    EventLoop& loop, tools::ToolPipeline& pipeline,
    const tools::McpConfig& config, HttpClient* shared_http = nullptr,
    tools::McpHost::OAuthPromptCallback on_oauth = {},
    std::chrono::milliseconds timeout = std::chrono::seconds{30},
    bool fail_fast = true) {
  return RunOpSync<Result<tools::McpHost>>(
      loop,
      [&](auto complete) {
        return tools::McpHost::Start(loop, pipeline, config,
                                     std::move(complete),
                                     {.shared_http = shared_http,
                                      .on_oauth = std::move(on_oauth),
                                      .fail_fast = fail_fast});
      },
      timeout, Fail(ErrorCode::kTimeout, "McpHost::Start timed out in test"));
}

inline tools::bash_kernel::BashDetailsWire ParseBashDetailsJson(
    std::string_view json) {
  return ParseBashDetailsValue(ParseJson(json));
}

inline tools::bash_kernel::BashDetailsWire ParseBashDetails(
    const tools::ToolOutcome& outcome) {
  REQUIRE(outcome.structured_json.has_value());
  return ParseBashDetailsJson(*outcome.structured_json);
}

inline json::Value ToolDetails(const tools::ToolOutcome& outcome) {
  REQUIRE(outcome.structured_json.has_value());
  return ParseJson(*outcome.structured_json);
}

inline std::optional<ai::ToolSchema> FindToolSchema(
    const tools::ToolPipeline& pipeline, std::string_view name) {
  const auto schemas = pipeline.ToolSchemas();
  const auto it = std::ranges::find(schemas, name, &ai::ToolSchema::name);
  return it != schemas.end() ? std::optional<ai::ToolSchema>{*it}
                             : std::nullopt;
}

inline json::Value ToolParameters(const tools::ToolPipeline& pipeline,
                                  std::string_view name) {
  const auto schema = FindToolSchema(pipeline, name);
  REQUIRE(schema.has_value());
  return ParseJson(schema->parameters_json);
}

inline std::string_view StripCodemodeHeader(std::string_view content) {
  const std::size_t sep = content.find("\n\n");
  REQUIRE(sep != std::string_view::npos);
  const std::string_view header = content.substr(0U, sep);
  CHECK(header.starts_with("[codemode completed in "));
  CHECK(header.ends_with("ms]"));
  return content.substr(sep + 2U);
}

inline tools::DynamicTool MakeStaticDynamicTool(
    std::string name, std::string reply = "ok",
    tools::ToolExposure exposure = tools::ToolExposure::kDirect,
    bool read_only = true,
    std::optional<tools::ToolNamespace> ns = std::nullopt,
    std::string description = "test tool",
    std::string parameters_json = R"({"type":"object"})",
    std::optional<std::string> output_schema = std::nullopt) {
  return {
      .schema = {.name = std::move(name),
                 .description = std::move(description),
                 .parameters_json = std::move(parameters_json)},
      .exposure = exposure,
      .tool_namespace = std::move(ns),
      .read_only = read_only,
      .output_schema_json = std::move(output_schema),
      .start = [reply = std::move(reply)](
                   const tools::ToolCallRequest&,
                   tools::DynamicTool::CompletionCallback done) -> AsyncOp {
        done(tools::DynamicToolResult{.content = reply});
        return {};
      },
  };
}

inline tools::DynamicTool MakeDelayedTool(
    EventLoop& loop, std::string name, std::chrono::milliseconds delay,
    std::string reply, bool read_only = true, bool fail_on_cancel = false,
    std::function<void(const tools::ToolCallRequest&)> on_start = {},
    std::function<void(const tools::ToolCallRequest&)> on_finish = {},
    std::function<void()> on_cancel = {}) {
  return {.schema = {.name = std::move(name),
                     .description = "delayed tool",
                     .parameters_json = R"({"type":"object"})"},
          .read_only = read_only,
          .start = [&loop, delay, reply = std::move(reply), fail_on_cancel,
                    on_start = std::move(on_start),
                    on_finish = std::move(on_finish),
                    on_cancel = std::move(on_cancel)](
                       const tools::ToolCallRequest& req,
                       tools::DynamicTool::CompletionCallback done) -> AsyncOp {
            if (on_start) on_start(req);
            auto shared =
                std::make_shared<tools::DynamicTool::CompletionCallback>(
                    std::move(done));
            const OpId tid = loop.ScheduleTimerAfter(
                delay, [shared, reply, req, on_finish]() {
                  if (on_finish) on_finish(req);
                  if (*shared) {
                    auto cb = std::move(*shared);
                    cb(tools::DynamicToolResult{.content = reply});
                  }
                });
            return AsyncOp{
                .op = tid,
                .cancel = [&loop, tid, shared, fail_on_cancel, on_cancel]() {
                  const bool cancelled = loop.CancelTimer(tid);
                  if (on_cancel && cancelled) on_cancel();
                  if (fail_on_cancel && *shared) {
                    auto cb = std::move(*shared);
                    cb(Fail(ErrorCode::kCancelled, "Operation aborted"));
                  } else {
                    *shared = {};
                  }
                }};
          }};
}

inline tools::McpServerDefinition MakeHttpMcpServer(
    std::string name, std::string url,
    tools::ToolExposure exposure = tools::ToolExposure::kDirect) {
  tools::McpServerDefinition d;
  d.transport = tools::McpTransport::kHttp;
  d.exposure = exposure;
  d.http = {.name = std::move(name),
            .url = std::move(url),
            .initialize_timeout = std::chrono::milliseconds{5000},
            .request_timeout = std::chrono::milliseconds{5000}};
  return d;
}

struct ToolHarness {
  EventLoop loop{};
  TempDir workspace{};
  TempDir artifacts{};
  tools::ToolPipeline pipeline;

  static tools::ToolPipeline::Config ResolveConfig(
      const std::string& ws, const std::string& art,
      tools::ToolPipeline::Config cfg = {}, bool with_artifacts = false) {
    if (cfg.workspace_root.empty()) cfg.workspace_root = ws;
    if (with_artifacts && cfg.artifacts_dir.empty()) cfg.artifacts_dir = art;
    return cfg;
  }

  explicit ToolHarness(tools::ToolPipeline::Config cfg = {},
                       bool with_artifacts = false)
      : pipeline(loop, ResolveConfig(workspace.Path(), artifacts.Path(),
                                     std::move(cfg), with_artifacts)) {}

  [[nodiscard]] std::string Path(std::string_view rel) const {
    return workspace.Path() + "/" + std::string{rel};
  }
  void Write(std::string_view rel, std::string_view content) const {
    WriteFileWithParents(Path(rel), content);
  }
  [[nodiscard]] std::string ReadDisk(std::string_view rel) const {
    return ReadFile(Path(rel));
  }

  std::vector<tools::ToolOutcome> Batch(
      std::span<const tools::ToolCallRequest> calls,
      tools::ToolBatchContext ctx = {}) {
    return ExecuteBatchSync(loop, pipeline, calls, std::move(ctx));
  }
  std::vector<tools::ToolOutcome> Batch(
      std::initializer_list<tools::ToolCallRequest> calls,
      tools::ToolBatchContext ctx = {}) {
    return ExecuteBatchSync(loop, pipeline,
                            std::span<const tools::ToolCallRequest>{calls},
                            std::move(ctx));
  }

  tools::ToolOutcome Call(std::string name, std::string args,
                          std::string id = "c1",
                          tools::ToolBatchContext ctx = {}) {
    const std::vector<tools::ToolCallRequest> calls{
        {.id = std::move(id),
         .name = std::move(name),
         .arguments = std::move(args)}};
    auto out = Batch(calls, std::move(ctx));
    REQUIRE(out.size() == 1U);
    return std::move(out.front());
  }

  tools::ToolOutcome Bash(std::string args, std::string id = "b1",
                          tools::ToolBatchContext ctx = {}) {
    return Call("bash", std::move(args), std::move(id), std::move(ctx));
  }
  tools::ToolOutcome Read(std::string args, std::string id = "r1",
                          tools::ToolBatchContext ctx = {}) {
    return Call("read", std::move(args), std::move(id), std::move(ctx));
  }
  tools::ToolOutcome ReadSpill(std::string_view spill_path,
                               std::optional<std::int64_t> offset = {},
                               std::optional<std::int64_t> limit = {},
                               std::string id = "read_spill") {
    return Read(MakeReadArgs(spill_path, offset, limit), std::move(id));
  }
  tools::ToolOutcome CodeRaw(std::string args, std::string id = "cm_1") {
    return Call("codemode", std::move(args), std::move(id));
  }
  tools::ToolOutcome Code(std::string_view code, std::string id = "cm_1",
                          std::optional<std::uint64_t> timeout_ms = {},
                          std::optional<std::uint64_t> max_output_tokens = {}) {
    return CodeRaw(MakeCodeArgs(code, timeout_ms, max_output_tokens),
                   std::move(id));
  }
  json::Value CodeJson(std::string_view code, std::string id = "cm_1") {
    const auto r = Code(code, std::move(id));
    CAPTURE(r.content);
    REQUIRE(r.success);
    return ParseJson(StripCodemodeHeader(r.content));
  }
  [[nodiscard]] bool HasActive(std::string_view name) const {
    return ContainsName(pipeline.ActiveToolNames(), name);
  }
  void Register(tools::DynamicTool tool) {
    REQUIRE(pipeline.RegisterTool(std::move(tool)).has_value());
  }
};

// ---- 7. CLI / E2E Shared Environment & Stream Verifiers ----

struct IsolatedCliEnv {
  TempDir root{};

  [[nodiscard]] const std::string& Root() const noexcept { return root.Path(); }
  [[nodiscard]] std::string ConfigDir() const {
    return root.Path() + "/config";
  }
  [[nodiscard]] std::string DataDir() const { return root.Path() + "/data"; }
  [[nodiscard]] std::string StateDir() const { return root.Path() + "/state"; }

  [[nodiscard]] std::vector<std::string> Env(
      std::vector<std::string> extra = {}) const {
    std::vector<std::string> out{
        "HOME=" + root.Path(),           "PIKE_CONFIG_DIR=" + ConfigDir(),
        "PIKE_DATA_DIR=" + DataDir(),    "PIKE_STATE_DIR=" + StateDir(),
        "PIKE_WORKSPACE=" + root.Path(),
    };
    for (auto& e : extra) out.push_back(std::move(e));
    return out;
  }

  void WriteConfig(std::string_view json) const {
    WriteFileWithParents(ConfigDir() + "/config.json", json);
  }
};

inline std::string Make2x2Png() {
  return {
      "\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR\x00\x00\x00\x02\x00\x00\x00"
      "\x02\x08\x02\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x01IDAT\x00"
      "\x00\x00\x00\x00\x00\x00\x00\x00IEND\xAE\x42\x60\x82",
      58};
}

inline void VerifyReadToolDetails(std::string_view cid, const json::Value& det,
                                  std::string_view text_id,
                                  std::string_view secret_needle,
                                  std::int64_t expected_offset,
                                  bool check_extended = false) {
  REQUIRE(det.IsObject());
  CheckContainsNone(json::Write(det), {secret_needle, "iVBORw0KGgo"});
  if (check_extended) {
    CHECK(det.GetString("file_kind") == "regular");
    const auto hash = det.GetString("page_hash");
    REQUIRE(hash.has_value());
    CHECK(hash->size() == 16U);
  }
  if (cid == text_id) {
    CHECK(det.GetString("page_stop") == "line_limit_reached");
    CHECK(RequireField(det, "next_read").GetInt64("offset") == expected_offset);
  } else {
    if (check_extended) CHECK_FALSE(det.Contains("data"));
    const auto& img_meta = RequireField(det, "image_meta");
    CHECK(img_meta.GetString("mime_type") == "image/png");
    if (check_extended) CHECK(img_meta.GetUint64("width") == 2U);
  }
}

inline void VerifyCodemodeEventStream(
    std::span<const json::Value> docs, std::string_view call_id,
    std::initializer_list<std::string_view> forbidden_tokens,
    bool check_budget_lines = false) {
  std::vector<std::string> started_tools;
  std::vector<std::string> ended_tools;
  std::vector<tools::codemode::CodemodeProgressWire> progress_updates;
  std::optional<tools::codemode::CodemodeDetailsWire> terminal_details;

  for (const json::Value& d : docs) {
    const auto type_opt = d.GetString("type");
    REQUIRE(type_opt.has_value());
    const std::string_view type = *type_opt;
    if (type == "tool_execution_start") {
      const auto tn = d.GetString("toolName");
      REQUIRE(tn.has_value());
      started_tools.emplace_back(*tn);
    } else if (type == "tool_execution_update") {
      CHECK(d.GetString("toolCallId") == call_id);
      CHECK(d.GetString("toolName") == "codemode");
      const auto& partial = RequireField(d, "partialResult");
      REQUIRE(partial.IsObject());
      const auto* partial_content = partial.GetArray("content");
      REQUIRE(partial_content != nullptr);
      CHECK(partial_content->empty());
      const auto& det_val = RequireField(partial, "details");
      CheckContainsNone(json::Write(det_val), forbidden_tokens);
      progress_updates.push_back(ParseCodemodeProgressValue(det_val));
    } else if (type == "tool_execution_end") {
      const auto tn = d.GetString("toolName");
      REQUIRE(tn.has_value());
      ended_tools.emplace_back(*tn);
      CHECK(d.GetString("toolCallId") == call_id);
      CHECK(d.GetBool("isError") == false);
      const auto& det_val = RequireField(RequireField(d, "result"), "details");
      CheckContainsNone(json::Write(det_val), forbidden_tokens);
      terminal_details = ParseCodemodeDetailsValue(det_val);
    }
  }

  CHECK(started_tools == std::vector<std::string>{"codemode"});
  CHECK(ended_tools == std::vector<std::string>{"codemode"});
  REQUIRE(progress_updates.size() >= 2U);
  const auto& last = progress_updates.back();
  CHECK(last.nested_calls_total == 2U);
  CHECK(last.nested_calls_running == 0U);
  CHECK(last.nested_calls_ok == 2U);
  REQUIRE(last.calls.size() == 2U);
  CHECK(last.calls[0].name == "read");
  CHECK(last.calls[1].name == "bash");
  REQUIRE(terminal_details.has_value());
  CHECK(terminal_details->script_stop == "completed");
  CHECK(terminal_details->nested_calls_total == 2U);
  CHECK(terminal_details->nested_calls_ok == 2U);
  if (check_budget_lines) CHECK(terminal_details->budget_used.lines >= 1U);
  REQUIRE(terminal_details->calls.size() == 2U);
  CHECK(terminal_details->calls[0].name == "read");
  CHECK(terminal_details->calls[1].name == "bash");
}

// ---- 8. VirtualTerminal & TuiHarness (ADR-0011 Public Seam) ----

class VirtualTerminal final : public tui::TerminalPort {
 public:
  explicit VirtualTerminal(int cols = 80, int rows = 24)
      : cols_(std::max(1, cols)), rows_(std::max(1, rows)) {
    ClearGrid(main_grid_);
    ClearGrid(alt_grid_);
  }

  void Resize(int cols, int rows) {
    cols_ = std::max(1, cols);
    rows_ = std::max(1, rows);
    for (auto* g : {&main_grid_, &alt_grid_}) {
      g->resize(static_cast<std::size_t>(rows_));
      for (auto& line : *g) line.resize(static_cast<std::size_t>(cols_), " ");
    }
    row_ = std::clamp(row_, 0, rows_ - 1);
    col_ = std::clamp(col_, 0, cols_ - 1);
  }

  void WriteOutput(std::string_view bytes) override {
    raw_output_.append(bytes);
    Feed(bytes);
  }
  [[nodiscard]] std::optional<tui::TerminalSize> QuerySize() const override {
    return tui::TerminalSize{.columns = cols_, .rows = rows_};
  }
  void ReadClipboardAsync(
      std::function<void(tui::ClipboardPaste)> cb) override {
    ++clipboard_reads_;
    if (cb) cb(next_paste_);
  }
  Result<std::string> EditExternally(std::string_view editor_cmd,
                                     std::string_view initial_text) override {
    alt_screen_during_edit_ = alt_screen_;
    last_editor_cmd_ = std::string{editor_cmd};
    last_editor_initial_ = std::string{initial_text};
    if (on_edit_) on_edit_();
    return edit_result_.value_or(std::string{initial_text});
  }
  void SetKeepAwake(bool active) override {
    keep_awake_history_.push_back(active);
  }
  void NotifyTurnComplete() override { ++notify_count_; }
  void SuspendProcess() override {
    alt_screen_during_suspend_ = alt_screen_;
    ++suspend_count_;
    if (on_suspend_) on_suspend_();
  }
  void RequestExit(int code) override { exit_code_ = code; }

  void SetNextPaste(tui::ClipboardPaste p) { next_paste_ = std::move(p); }
  void SetEditResult(Result<std::string> r) { edit_result_ = std::move(r); }
  void SetOnEdit(std::function<void()> hook) { on_edit_ = std::move(hook); }
  void SetOnSuspend(std::function<void()> hook) {
    on_suspend_ = std::move(hook);
  }
  void ClearRawOutput() { raw_output_.clear(); }

  [[nodiscard]] int Columns() const noexcept { return cols_; }
  [[nodiscard]] int Rows() const noexcept { return rows_; }
  [[nodiscard]] bool AltScreen() const noexcept { return alt_screen_; }
  [[nodiscard]] std::optional<bool> AltScreenDuringEdit() const noexcept {
    return alt_screen_during_edit_;
  }
  [[nodiscard]] std::optional<bool> AltScreenDuringSuspend() const noexcept {
    return alt_screen_during_suspend_;
  }
  [[nodiscard]] bool CursorVisible() const noexcept { return cursor_visible_; }
  [[nodiscard]] int CursorRow() const noexcept { return row_; }
  [[nodiscard]] int CursorCol() const noexcept { return col_; }
  [[nodiscard]] const std::string& RawOutput() const noexcept {
    return raw_output_;
  }
  [[nodiscard]] const std::vector<std::string>& OscPayloads() const noexcept {
    return osc_payloads_;
  }
  [[nodiscard]] const std::vector<bool>& KeepAwakeHistory() const noexcept {
    return keep_awake_history_;
  }
  [[nodiscard]] int NotifyCount() const noexcept { return notify_count_; }
  [[nodiscard]] int SuspendCount() const noexcept { return suspend_count_; }
  [[nodiscard]] int ClipboardReads() const noexcept { return clipboard_reads_; }
  [[nodiscard]] std::optional<int> ExitCode() const noexcept {
    return exit_code_;
  }
  [[nodiscard]] const std::string& LastEditorInitial() const noexcept {
    return last_editor_initial_;
  }
  [[nodiscard]] std::string PlainStreamText() const { return plain_stream_; }

  [[nodiscard]] std::string Row(int r) const {
    const auto& g = ActiveGrid();
    if (r < 0 || r >= static_cast<int>(g.size())) return {};
    std::string line;
    for (const auto& cell : g[static_cast<std::size_t>(r)]) line += cell;
    while (!line.empty() && line.back() == ' ') line.pop_back();
    return line;
  }
  [[nodiscard]] std::string ScreenText() const {
    std::string out;
    for (int r = 0; r < rows_; ++r) {
      if (r > 0) out.push_back('\n');
      out += Row(r);
    }
    return out;
  }
  [[nodiscard]] bool Contains(std::string_view needle) const {
    return ScreenText().find(needle) != std::string::npos;
  }
  [[nodiscard]] bool HasOsc(std::string_view payload) const {
    return std::ranges::find(osc_payloads_, payload) != osc_payloads_.end();
  }
  [[nodiscard]] std::size_t CountOscPrefix(std::string_view prefix) const {
    return static_cast<std::size_t>(std::ranges::count_if(
        osc_payloads_,
        [&](const std::string& s) { return s.starts_with(prefix); }));
  }
  [[nodiscard]] std::string LastOscPrefix(std::string_view prefix) const {
    for (auto it = osc_payloads_.rbegin(); it != osc_payloads_.rend(); ++it) {
      if (it->starts_with(prefix)) return *it;
    }
    return {};
  }
  // Returns {row, display_col} (counting each UTF-8 codepoint before `needle`
  // as 1 display cell; suitable for ASCII + box-drawing prefixes).
  [[nodiscard]] std::optional<std::pair<int, int>> FindCell(
      std::string_view needle) const {
    for (int r = 0; r < rows_; ++r) {
      const std::string line = Row(r);
      const std::size_t pos = line.find(needle);
      if (pos == std::string::npos) continue;
      int cell = 0;
      for (std::size_t i = 0; i < pos; ++cell) {
        const auto ch = static_cast<unsigned char>(line[i]);
        i += (ch < 0x80U)              ? 1U
             : ((ch & 0xE0U) == 0xC0U) ? 2U
             : ((ch & 0xF0U) == 0xE0U) ? 3U
                                       : 4U;
      }
      return std::pair{r, cell};
    }
    return std::nullopt;
  }

  static std::string SgrMouse(int btn, int col_0, int row_0, char final_ch) {
    return "\x1b[<" + std::to_string(btn) + ";" + std::to_string(col_0 + 1) +
           ";" + std::to_string(row_0 + 1) + std::string(1, final_ch);
  }
  static std::string SgrClick(int col_0, int row_0, int clicks = 1) {
    std::string s;
    for (int i = 0; i < clicks; ++i) {
      s += SgrMouse(0, col_0, row_0, 'M') + SgrMouse(0, col_0, row_0, 'm');
    }
    return s;
  }
  static std::string SgrDrag(int c0, int r0, int c1, int r1,
                             bool release = true) {
    std::string s = SgrMouse(0, c0, r0, 'M') + SgrMouse(32, c1, r1, 'M');
    if (release) s += SgrMouse(0, c1, r1, 'm');
    return s;
  }

 private:
  using Grid = std::vector<std::vector<std::string>>;

  Grid& ActiveGrid() noexcept { return alt_screen_ ? alt_grid_ : main_grid_; }
  const Grid& ActiveGrid() const noexcept {
    return alt_screen_ ? alt_grid_ : main_grid_;
  }
  void ClearGrid(Grid& g) {
    g.assign(static_cast<std::size_t>(rows_),
             std::vector<std::string>(static_cast<std::size_t>(cols_), " "));
  }
  void ScrollUp() {
    auto& g = ActiveGrid();
    if (g.empty()) return;
    g.erase(g.begin());
    g.emplace_back(static_cast<std::size_t>(cols_), " ");
  }
  void PutChar(std::string_view utf8_char) {
    if (col_ >= cols_) {
      col_ = 0;
      if (row_ + 1 < rows_) {
        ++row_;
      } else {
        ScrollUp();
      }
    }
    ActiveGrid()[static_cast<std::size_t>(row_)]
                [static_cast<std::size_t>(col_)] = std::string{utf8_char};
    ++col_;
    plain_stream_.append(utf8_char);
  }
  static std::vector<int> ParseParams(std::string_view params) {
    std::vector<int> out;
    int cur = 0;
    bool has_digit = false;
    for (const char ch : params) {
      if (ch >= '0' && ch <= '9') {
        cur = cur * 10 + (ch - '0');
        has_digit = true;
      } else if (ch == ';') {
        out.push_back(has_digit ? cur : 0);
        cur = 0;
        has_digit = false;
      }
    }
    if (has_digit || !params.empty()) out.push_back(has_digit ? cur : 0);
    return out;
  }
  void HandleCsi(std::string_view body, char final_ch) {
    const bool priv = !body.empty() && body[0] == '?';
    if (priv) body.remove_prefix(1);
    const auto params = ParseParams(body);
    const auto param = [&](std::size_t idx, int def) {
      return (idx >= params.size() || params[idx] == 0) ? def : params[idx];
    };
    if (priv) {
      for (const int p : params) {
        if (p == 1049) {
          if (final_ch == 'h') {
            alt_screen_ = true;
            ClearGrid(alt_grid_);
            row_ = col_ = 0;
          } else if (final_ch == 'l') {
            alt_screen_ = false;
          }
        } else if (p == 25) {
          cursor_visible_ = (final_ch == 'h');
        }
      }
      return;
    }
    switch (final_ch) {
      case 'H':
      case 'f':
        row_ = std::clamp(param(0, 1) - 1, 0, rows_ - 1);
        col_ = std::clamp(param(1, 1) - 1, 0, cols_ - 1);
        break;
      case 'A':
        row_ = std::clamp(row_ - param(0, 1), 0, rows_ - 1);
        break;
      case 'B':
        row_ = std::clamp(row_ + param(0, 1), 0, rows_ - 1);
        break;
      case 'C':
        col_ = std::clamp(col_ + param(0, 1), 0, cols_ - 1);
        break;
      case 'D':
        col_ = std::clamp(col_ - param(0, 1), 0, cols_ - 1);
        break;
      case 'G':
        col_ = std::clamp(param(0, 1) - 1, 0, cols_ - 1);
        break;
      case 'J': {
        const int mode = params.empty() ? 0 : params[0];
        auto& g = ActiveGrid();
        if (mode == 2 || mode == 3) {
          ClearGrid(g);
        } else if (mode == 0) {
          for (int c = col_; c < cols_; ++c) {
            g[static_cast<std::size_t>(row_)][static_cast<std::size_t>(c)] =
                " ";
          }
          for (int r = row_ + 1; r < rows_; ++r) {
            std::ranges::fill(g[static_cast<std::size_t>(r)], " ");
          }
        }
        break;
      }
      case 'K': {
        const int mode = params.empty() ? 0 : params[0];
        auto& line = ActiveGrid()[static_cast<std::size_t>(row_)];
        if (mode == 0) {
          for (int c = col_; c < cols_; ++c) {
            line[static_cast<std::size_t>(c)] = " ";
          }
        } else if (mode == 1) {
          for (int c = 0; c <= std::min(col_, cols_ - 1); ++c) {
            line[static_cast<std::size_t>(c)] = " ";
          }
        } else if (mode == 2) {
          std::ranges::fill(line, " ");
        }
        break;
      }
      default:
        break;
    }
  }
  void Feed(std::string_view bytes) {
    std::string combined;
    std::string_view input = bytes;
    if (!pending_bytes_.empty()) {
      combined = pending_bytes_ + std::string{bytes};
      pending_bytes_.clear();
      input = combined;
    }
    for (std::size_t i = 0; i < input.size();) {
      const auto ch = static_cast<unsigned char>(input[i]);
      if (ch == 0x1b) {
        if (i + 1 >= input.size()) {
          pending_bytes_.assign(input.substr(i));
          break;
        }
        const char next = input[i + 1];
        if (next == '[') {
          std::size_t j = i + 2;
          while (j < input.size() &&
                 !(static_cast<unsigned char>(input[j]) >= 0x40 &&
                   static_cast<unsigned char>(input[j]) <= 0x7e)) {
            ++j;
          }
          if (j >= input.size()) {
            pending_bytes_.assign(input.substr(i));
            break;
          }
          HandleCsi(input.substr(i + 2, j - (i + 2)), input[j]);
          i = j + 1;
          continue;
        }
        if (next == ']' || next == '_' || next == 'P') {
          std::size_t j = i + 2;
          bool closed = false;
          while (j < input.size()) {
            if (next == ']' && input[j] == '\x07') {
              osc_payloads_.emplace_back(input.substr(i + 2, j - (i + 2)));
              i = j + 1;
              closed = true;
              break;
            }
            if (input[j] == 0x1b && j + 1 < input.size() &&
                input[j + 1] == '\\') {
              if (next == ']') {
                osc_payloads_.emplace_back(input.substr(i + 2, j - (i + 2)));
              }
              i = j + 2;
              closed = true;
              break;
            }
            ++j;
          }
          if (closed) continue;
          pending_bytes_.assign(input.substr(i));
          break;
        }
        i += 2;
        continue;
      }
      if (ch == '\r') {
        col_ = 0;
        ++i;
      } else if (ch == '\n') {
        col_ = 0;
        if (row_ + 1 < rows_) {
          ++row_;
        } else {
          ScrollUp();
        }
        plain_stream_.push_back('\n');
        ++i;
      } else if (ch < 0x20) {
        ++i;
      } else {
        const std::size_t len = (ch & 0xE0U) == 0xC0U   ? 2U
                                : (ch & 0xF0U) == 0xE0U ? 3U
                                : (ch & 0xF8U) == 0xF0U ? 4U
                                                        : 1U;
        if (i + len > input.size()) {
          pending_bytes_.assign(input.substr(i));
          break;
        }
        PutChar(input.substr(i, len));
        i += len;
      }
    }
  }

  int cols_;
  int rows_;
  int row_{0};
  int col_{0};
  bool alt_screen_{false};
  bool cursor_visible_{true};
  Grid main_grid_{};
  Grid alt_grid_{};
  std::string raw_output_{};
  std::string pending_bytes_{};
  std::string plain_stream_{};
  std::vector<std::string> osc_payloads_{};
  std::vector<bool> keep_awake_history_{};
  tui::ClipboardPaste next_paste_{};
  std::optional<Result<std::string>> edit_result_{};
  std::function<void()> on_edit_{};
  std::function<void()> on_suspend_{};
  std::optional<bool> alt_screen_during_edit_{};
  std::optional<bool> alt_screen_during_suspend_{};
  std::string last_editor_cmd_{};
  std::string last_editor_initial_{};
  int notify_count_{0};
  int suspend_count_{0};
  int clipboard_reads_{0};
  std::optional<int> exit_code_{};
};

// Unified offline/live TuiSession test harness (ADR-0011).
struct TuiHarness {
  struct LiveTag {};

  TempDir workspace{};
  TempDir config_dir{};
  TempDir data_dir{};
  TempDir state_dir{};
  TempDir sse_dir{};
  std::string trace_path{state_dir.Path() + "/trace.sse"};
  IsolatedProviderEnv provider_env{};
  ScopedEnv env_agent_dir{"PIKE_AGENT_DIR", std::nullopt};
  ScopedEnv env_config{"PIKE_CONFIG_DIR", config_dir.Path()};
  ScopedEnv env_data{"PIKE_DATA_DIR", data_dir.Path()};
  ScopedEnv env_state{"PIKE_STATE_DIR", state_dir.Path()};
  ScopedEnv env_clear_sse{"PIKE_MOCK_SSE", std::nullopt};
  ScopedEnv env_clear_sse_dir{"PIKE_MOCK_SSE_DIR", std::nullopt};
  std::optional<ScopedEnv> env_sse{};
  std::optional<ScopedEnv> env_trace{};
  VirtualTerminal vt;
  std::unique_ptr<frontend::SessionChannel> channel;
  std::unique_ptr<tui::TuiSession> session;

  explicit TuiHarness(const std::vector<std::string>& sse_turns = {},
                      tui::TuiOptions options = {}, int cols = 100,
                      int rows = 30)
      : vt(cols, rows) {
    provider_env.provider.Set("mock");
    provider_env.offline.Set("1");
    if (sse_turns.size() <= 1U) {
      const std::string p = sse_dir.Path() + "/turn-0.sse";
      WriteFile(p,
                sse_turns.empty() ? sse::ChatTurn("mock reply") : sse_turns[0]);
      env_sse.emplace("PIKE_MOCK_SSE", p);
    } else {
      sse::WriteTurns(sse_dir.Path(), sse_turns);
      env_sse.emplace("PIKE_MOCK_SSE_DIR", sse_dir.Path());
    }
    StartSession(std::move(options), cols, rows, /*offline=*/true, "tui-spec");
  }

  TuiHarness(LiveTag, std::string_view initial_config_json = {}, int cols = 120,
             int rows = 36)
      : vt(cols, rows) {
    env_trace.emplace("PIKE_TRACE", trace_path);
    if (!initial_config_json.empty()) {
      WriteFile(config_dir.Path() + "/config.json", initial_config_json);
    }
    tui::TuiOptions opts;
    opts.tui_mode = "fullscreen";
    StartSession(std::move(opts), cols, rows, /*offline=*/false,
                 "tui-live-providers");
  }

  ~TuiHarness() {
    if (session) session->Stop();
  }

  void Type(std::string_view bytes) { session->SendInputBytes(bytes); }
  void SubmitLine(std::string_view line) {
    Type(line);
    Type("\r");
  }
  template <typename Pred>
  bool WaitUntil(Pred&& pred,
                 std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
    return PumpUntil(channel->Loop(), std::forward<Pred>(pred), timeout);
  }
  void WaitQuiescent(std::string_view needle = {},
                     std::chrono::milliseconds timeout = std::chrono::seconds{
                         5}) {
    REQUIRE(WaitUntil(
        [&] {
          return channel->Snapshot().quiescent() &&
                 (needle.empty() || vt.Contains(needle));
        },
        timeout));
  }
  void SubmitAndWait(std::string_view line, std::string_view needle = {},
                     std::chrono::milliseconds timeout = std::chrono::seconds{
                         5}) {
    SubmitLine(line);
    WaitQuiescent(needle, timeout);
  }
  void AddNoAuthProvider(std::string name, std::string base_url) {
    REQUIRE(channel->Models()
                .Providers()
                .Add({.name = std::move(name),
                      .base_url = std::move(base_url),
                      .protocol = ai::ProviderProtocol::kOpenAiChatCompletions,
                      .auth_mode = ai::ProviderAuthMode::kNoAuth})
                .has_value());
  }
  void RefreshCatalog(bool save_cache = true) {
    CHECK(RunTaskSync(channel->Loop(),
                      channel->Models().Catalog().Refresh(
                          {.force_refresh = true, .save_cache = save_cache}))
              .has_value());
  }

  struct Reopened {
    std::unique_ptr<frontend::SessionChannel> channel;
    VirtualTerminal vt;
    std::unique_ptr<tui::TuiSession> session;
    Reopened(std::unique_ptr<frontend::SessionChannel> ch,
             const tui::TuiOptions& opts, int cols, int rows)
        : channel(std::move(ch)),
          vt(cols, rows),
          session(std::make_unique<tui::TuiSession>(*channel, vt, opts, cols,
                                                    rows)) {
      session->Start();
    }
    ~Reopened() {
      if (session) session->Stop();
    }
  };
  std::unique_ptr<Reopened> ReopenPersisted(int cols, int rows) {
    const std::string loc = channel->Snapshot().session_locator;
    REQUIRE_FALSE(loc.empty());
    tui::TuiOptions opts;
    opts.runtime.session = session::SessionOpenSpec::Open(loc);
    ApplyDefaults(opts, /*offline=*/true, "");
    auto opened = frontend::SessionChannel::Open(opts.runtime);
    REQUIRE(opened.has_value());
    return std::make_unique<Reopened>(std::move(*opened), opts, cols, rows);
  }

 private:
  void ApplyDefaults(tui::TuiOptions& options, bool offline,
                     std::string_view default_name) {
    if (!default_name.empty() &&
        options.runtime.session.mode == session::SessionOpenSpec::Mode::kNew &&
        options.runtime.session.name.empty() &&
        options.runtime.session.session_arg.empty()) {
      options.runtime.session =
          session::SessionOpenSpec::New(std::string{default_name});
    }
    if (options.runtime.session.cwd.empty()) {
      options.runtime.session.cwd = workspace.Path();
    }
    if (options.runtime.resources.cwd.empty()) {
      options.runtime.resources.cwd = workspace.Path();
    }
    if (options.runtime.resources.config_dir.empty()) {
      options.runtime.resources.config_dir = config_dir.Path();
    }
    options.runtime.resources.project_trust_override = true;
    options.runtime.resources.has_ui = true;
    options.runtime.tools.no_mcp = true;
    options.runtime.offline = offline;
    options.runtime.background_tasks_enabled = true;
  }
  void StartSession(tui::TuiOptions options, int cols, int rows, bool offline,
                    std::string_view default_name) {
    ApplyDefaults(options, offline, default_name);
    auto opened = frontend::SessionChannel::Open(options.runtime);
    REQUIRE(opened.has_value());
    channel = std::move(*opened);
    session =
        std::make_unique<tui::TuiSession>(*channel, vt, options, cols, rows);
    session->Start();
  }
};

}  // namespace pike::test
