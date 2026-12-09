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
#include "pike/session/SessionDirectory.hpp"
#include "pike/session/SessionMcpAttachment.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"
#include "pike/tools/ToolPipeline.hpp"
#include "pike/tui/TuiSession.hpp"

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

// ---- 1. Task Runners, EventLoop Pumps & OS Helpers ----

template <typename T>
T RunTaskSync(EventLoop& loop, Task<T> task,
              std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
  if constexpr (std::is_void_v<T>) {
    bool done = false;
    AsyncOp op = StartTask(loop, std::move(task), [&] { done = true; });
    if (!done && op.op != 0) {
      const Status st = loop.RunUntil(op.op, EventLoop::Now() + timeout);
      if (!st) op.Cancel();
      REQUIRE(st.has_value());
    }
    REQUIRE(done);
  } else {
    std::optional<T> out;
    AsyncOp op = StartTask(loop, std::move(task),
                           [&](T v) { out.emplace(std::move(v)); });
    if (!out && op.op != 0) {
      const Status st = loop.RunUntil(op.op, EventLoop::Now() + timeout);
      if (!st) op.Cancel();
      REQUIRE(st.has_value());
    }
    REQUIRE(out.has_value());
    return std::move(*out);
  }
}

template <typename T = Status>
struct ManualTaskRunner {
  struct promise_type {  // NOLINT(readability-identifier-naming)
    std::optional<T> outcome{};
    ManualTaskRunner get_return_object() noexcept {
      return ManualTaskRunner{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_never initial_suspend() const noexcept { return {}; }
    std::suspend_always final_suspend() const noexcept { return {}; }
    void return_value(T v) { outcome.emplace(std::move(v)); }
    void unhandled_exception() noexcept { __builtin_trap(); }
  };
  std::coroutine_handle<promise_type> h{};
  explicit ManualTaskRunner(std::coroutine_handle<promise_type> p = {}) noexcept
      : h(p) {}
  ~ManualTaskRunner() {
    if (h) h.destroy();
  }
  ManualTaskRunner(const ManualTaskRunner&) = delete;
  ManualTaskRunner& operator=(const ManualTaskRunner&) = delete;
  ManualTaskRunner(ManualTaskRunner&& o) noexcept : h(std::exchange(o.h, {})) {}
  [[nodiscard]] bool Done() const noexcept { return h && h.done(); }
  [[nodiscard]] T TakeOutcome() {
    REQUIRE(Done());
    REQUIRE(h.promise().outcome.has_value());
    return std::move(*h.promise().outcome);
  }
};
template <typename T = Status>
inline ManualTaskRunner<T> DriveTask(Task<T> task) {
  co_return co_await std::move(task);
}

inline Status PumpLoopFor(
    EventLoop& loop, std::chrono::milliseconds delay,
    std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
  const OpId m = loop.CreateOp();
  (void)loop.ScheduleTimerAfter(delay, [&loop, m] { loop.Complete(m); });
  return loop.RunUntil(m, EventLoop::Now() + timeout);
}

inline Result<HttpResponse> RunBufferedHttpSync(
    EventLoop& loop, HttpClient& client, HttpRequest req,
    std::size_t max_bytes = 0,
    std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
  std::optional<Result<HttpResponse>> out;
  auto op = client.StartBuffered(std::move(req), max_bytes,
                                 [&](auto r) { out = std::move(r); });
  if (!op) return std::unexpected(op.error());
  if (auto st = loop.RunUntil(*op, EventLoop::Now() + timeout); !st) {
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
  auto r = std::filesystem::canonical(path, ec);
  REQUIRE_FALSE(ec);
  return r.string();
}

inline std::optional<pid_t> ReadPidFile(const std::string& path) {
  auto c = pike::ReadFileToString(path);
  if (!c) return std::nullopt;
  std::string_view sv{*c};
  while (!sv.empty() &&
         (sv.back() == '\n' || sv.back() == '\r' || sv.back() == ' '))
    sv.remove_suffix(1);
  pid_t pid = 0;
  const auto [p, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), pid);
  return (ec == std::errc{} && p == sv.data() + sv.size() && pid > 1)
             ? std::optional<pid_t>{pid}
             : std::nullopt;
}

inline bool IsPidAlive(pid_t pid) noexcept {
  return pid > 1 && (::kill(pid, 0) == 0 || errno == EPERM);
}

inline bool WaitForPidDead(
    EventLoop& loop, pid_t pid,
    std::chrono::milliseconds timeout = std::chrono::seconds{4}) {
  return PumpUntil(loop, [pid] { return !IsPidAlive(pid); }, timeout);
}
inline pid_t WaitPid(EventLoop& loop, const std::string& path,
                     std::chrono::milliseconds timeout = std::chrono::seconds{
                         5}) {
  std::optional<pid_t> pid;
  REQUIRE(PumpUntil(
      loop,
      [&] {
        pid = ReadPidFile(path);
        return pid.has_value();
      },
      timeout));
  return *pid;
}

// ---- 2. Four-Protocol SSE Stream Builder & StreamEventCollector ----

namespace sse {

inline std::string Frame(std::string_view d) {
  return "data: " + std::string{d} + "\n\n";
}
inline std::string Frame(std::string_view ev, std::string_view d) {
  return "event: " + std::string{ev} + "\ndata: " + std::string{d} + "\n\n";
}

inline testing::HttpResponseScript SseResponse(
    std::vector<std::string> chunks, std::vector<int> delays = {},
    std::vector<std::pair<std::string, std::string>> extra = {}) {
  testing::HttpResponseScript s{
      .headers = {{"Content-Type", "text/event-stream"}},
      .chunks = std::move(chunks),
      .chunk_delays_ms = std::move(delays)};
  for (auto& h : extra) s.headers.push_back(std::move(h));
  return s;
}

inline testing::HttpResponseScript JsonResponse(
    std::string body, int status = 200,
    std::vector<std::pair<std::string, std::string>> extra = {},
    std::string status_text = "OK") {
  testing::HttpResponseScript s{
      .status = status,
      .status_text = std::move(status_text),
      .headers = {{"Content-Type", "application/json"}}};
  for (auto& h : extra) s.headers.push_back(std::move(h));
  if (!body.empty()) s.chunks.push_back(std::move(body));
  return s;
}

class StreamBuilder {
 public:
  StreamBuilder& Raw(std::string f) {
    chunks_.push_back(std::move(f));
    return *this;
  }
  StreamBuilder& Data(std::string_view d) { return Raw(Frame(d)); }
  StreamBuilder& Event(std::string_view n, std::string_view d) {
    return Raw(Frame(n, d));
  }
  StreamBuilder& AnthropicMessageStart(std::int64_t in,
                                       std::int64_t cache = 0) {
    std::string u = R"({"input_tokens":)" + std::to_string(in);
    if (cache > 0)
      u += R"(,"cache_read_input_tokens":)" + std::to_string(cache);
    return Event("message_start",
                 R"({"type":"message_start","message":{"usage":)" + u + "}}}");
  }
  StreamBuilder& AnthropicThinking(int idx, std::string_view th,
                                   std::string_view sig = {}) {
    Blk(idx, R"({"type":"thinking","thinking":""})");
    if (!th.empty())
      Delta(idx, R"({"type":"thinking_delta","thinking":)" + Q(th) + "}");
    if (!sig.empty())
      Delta(idx, R"({"type":"signature_delta","signature":)" + Q(sig) + "}");
    return *this;
  }
  StreamBuilder& AnthropicText(int idx, std::string_view text,
                               bool start = true) {
    if (start) Blk(idx, R"({"type":"text","text":""})");
    return Delta(idx, R"({"type":"text_delta","text":)" + Q(text) + "}");
  }
  StreamBuilder& AnthropicToolUse(int idx, std::string_view id,
                                  std::string_view name,
                                  std::span<const std::string_view> parts,
                                  bool emit_stop = true) {
    Blk(idx,
        R"({"type":"tool_use","id":)" + Q(id) + R"(,"name":)" + Q(name) + "}");
    for (std::string_view p : parts)
      Delta(idx, R"({"type":"input_json_delta","partial_json":)" + Q(p) + "}");
    if (emit_stop)
      Event("content_block_stop", R"({"type":"content_block_stop","index":)" +
                                      std::to_string(idx) + "}");
    return *this;
  }
  StreamBuilder& AnthropicMessageDelta(std::string_view stop,
                                       std::int64_t out) {
    return Event("message_delta",
                 R"({"type":"message_delta","delta":{"stop_reason":)" +
                     Q(stop) + R"(},"usage":{"output_tokens":)" +
                     std::to_string(out) + "}}");
  }
  StreamBuilder& AnthropicMessageStop() {
    return Event("message_stop", R"({"type":"message_stop"})");
  }
  StreamBuilder& AnthropicError(std::string_view ty, std::string_view msg) {
    return Event("error", R"({"type":"error","error":{"type":)" + Q(ty) +
                              R"(,"message":)" + Q(msg) + "}}");
  }
  StreamBuilder& ResponsesReasoningDelta(std::string_view d) {
    return Data(R"({"type":"response.reasoning_summary_text.delta","delta":)" +
                Q(d) + "}");
  }
  StreamBuilder& ResponsesReasoningDone(int idx, std::string_view enc) {
    return Item("response.output_item.done", idx,
                R"({"type":"reasoning","encrypted_content":)" + Q(enc) + "}");
  }
  StreamBuilder& ResponsesTextDelta(std::string_view d) {
    return Data(R"({"type":"response.output_text.delta","delta":)" + Q(d) +
                "}");
  }
  StreamBuilder& ResponsesFunctionCallAdded(int idx, std::string_view cid,
                                            std::string_view name) {
    return Item("response.output_item.added", idx,
                R"({"type":"function_call","call_id":)" + Q(cid) +
                    R"(,"name":)" + Q(name) + "}");
  }
  StreamBuilder& ResponsesFunctionCallArgsDelta(int idx, std::string_view d) {
    return Data(
        R"({"type":"response.function_call_arguments.delta","output_index":)" +
        std::to_string(idx) + R"(,"delta":)" + Q(d) + "}");
  }
  StreamBuilder& ResponsesFunctionCallDone(int idx, std::string_view cid,
                                           std::string_view name) {
    return Item("response.output_item.done", idx,
                R"({"type":"function_call","call_id":)" + Q(cid) +
                    R"(,"name":)" + Q(name) + "}");
  }
  StreamBuilder& ResponsesCompleted(std::string_view raw = "{}") {
    return Data(R"({"type":"response.completed","response":)" +
                std::string{raw} + "}");
  }
  StreamBuilder& ResponsesFailed(std::string_view code, std::string_view msg) {
    return Data(R"({"type":"response.failed","response":{"error":{"code":)" +
                Q(code) + R"(,"message":)" + Q(msg) + "}}}");
  }
  StreamBuilder& ChatDelta(std::string_view content = {},
                           std::string_view reasoning = {},
                           std::string_view finish = {},
                           std::string_view usage = {}) {
    std::string d;
    Opt(d, "reasoning_content", reasoning);
    Opt(d, "content", content);
    std::string out = R"({"choices":[{"index":0,"delta":{)" + d + "}";
    if (!finish.empty()) out += R"(,"finish_reason":)" + Q(finish);
    out += "}]";
    if (!usage.empty()) out += R"(,"usage":)" + std::string{usage};
    return Data(out + "}");
  }
  StreamBuilder& ChatToolCallDelta(int idx, std::string_view id,
                                   std::string_view name, std::string_view args,
                                   std::string_view content = {},
                                   std::string_view reasoning = {}) {
    std::string fn, d;
    Opt(fn, "name", name);
    Opt(fn, "arguments", args, true);
    std::string tc = R"({"index":)" + std::to_string(idx);
    if (!id.empty()) tc += R"(,"id":)" + Q(id) + R"(,"type":"function")";
    tc += R"(,"function":{)" + fn + "}}";
    Opt(d, "reasoning_content", reasoning);
    Opt(d, "content", content);
    if (!d.empty()) d += ',';
    return Data(R"({"choices":[{"index":0,"delta":{)" + d +
                R"("tool_calls":[)" + tc + R"(]},"finish_reason":null}]})");
  }
  StreamBuilder& ChatDone() { return Data("[DONE]"); }
  StreamBuilder& GeminiCandidate(std::string_view parts,
                                 std::string_view finish = {},
                                 std::string_view usage = {}) {
    std::string cand;
    if (!parts.empty())
      cand += R"("content":{"parts":)" + std::string{parts} + "}";
    if (!finish.empty()) {
      if (!cand.empty()) cand += ',';
      cand += R"("finishReason":)" + Q(finish);
    }
    std::string out = R"({"candidates":[{)" + cand + "}]";
    if (!usage.empty()) out += R"(,"usageMetadata":)" + std::string{usage};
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
      std::vector<int> delays = {},
      std::vector<std::pair<std::string, std::string>> extra = {}) const {
    return SseResponse(chunks_, std::move(delays), std::move(extra));
  }

 private:
  static std::string Q(std::string_view s) { return json::QuoteString(s); }
  static void Opt(std::string& dst, std::string_view k, std::string_view v,
                  bool always = false) {
    if (!always && v.empty()) return;
    if (!dst.empty()) dst += ',';
    dst += Q(k) + ':' + Q(v);
  }
  StreamBuilder& Blk(int i, std::string_view b) {
    return Event("content_block_start",
                 R"({"type":"content_block_start","index":)" +
                     std::to_string(i) + R"(,"content_block":)" +
                     std::string{b} + "}");
  }
  StreamBuilder& Delta(int i, std::string_view d) {
    return Event("content_block_delta",
                 R"({"type":"content_block_delta","index":)" +
                     std::to_string(i) + R"(,"delta":)" + std::string{d} + "}");
  }
  StreamBuilder& Item(std::string_view ty, int i, std::string_view it) {
    return Data(R"({"type":)" + Q(ty) + R"(,"output_index":)" +
                std::to_string(i) + R"(,"item":)" + std::string{it} + "}");
  }
  std::vector<std::string> chunks_{};
};

inline std::string MinimalStopFrame(ai::ProviderProtocol p) {
  switch (p) {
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
    std::string_view text, std::vector<int> delays = {}) {
  return StreamBuilder{}
      .ChatDelta(text)
      .ChatDelta({}, {}, "stop")
      .ChatDone()
      .Response(std::move(delays));
}

struct ScriptedToolCall {
  std::string id{}, name{}, arguments{};
};

inline std::string ChatTurn(std::string_view text,
                            std::span<const ScriptedToolCall> calls = {},
                            std::string_view finish = "stop") {
  StreamBuilder b;
  if (!text.empty()) b.ChatDelta(text);
  for (std::size_t i = 0; i < calls.size(); ++i)
    b.ChatToolCallDelta(static_cast<int>(i), calls[i].id, calls[i].name,
                        calls[i].arguments);
  return b.ChatDelta({}, {}, finish).ChatDone().Build();
}
inline std::string ToolCallTurn(std::initializer_list<ScriptedToolCall> calls,
                                std::string_view text = {}) {
  return ChatTurn(text, std::span<const ScriptedToolCall>{calls}, "tool_calls");
}
inline std::string BashTurn(std::string id, std::string args) {
  return ToolCallTurn(
      {{.id = std::move(id), .name = "bash", .arguments = std::move(args)}});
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
  for (std::size_t i = 0; i < turns.size(); ++i)
    WriteFile(dir + "/turn-" + std::to_string(i) + ".sse", turns[i]);
}

}  // namespace sse

struct StreamEventCollector {
  std::string text{}, reasoning{}, thinking_signature{}, text_signature{};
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

// ---- 3. Isolated Provider & Config Fixtures ----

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
    return {.cwd = root.Path(),
            .config_dir = ConfigDir(),
            .data_dir = DataDir(),
            .state_dir = StateDir(),
            .offline = offline};
  }
  void WriteUserConfig(std::string_view json) const {
    WriteFileWithParents(ConfigDir() + "/config.json", json);
  }
  void WriteProjectConfig(std::string_view json,
                          std::string_view dir = {}) const {
    WriteFileWithParents(
        (dir.empty() ? root.Path() : std::string{dir}) + "/.pike/config.json",
        json);
  }
  void TrustProject(config::TrustDecision d = config::TrustDecision::kTrusted,
                    std::string_view dir = {}) const {
    REQUIRE(config::ProjectTrustStore{ConfigDir()}
                .Set(dir.empty() ? root.Path() : std::string{dir}, d)
                .has_value());
  }
};

// ---- 4. Session Harness, Mock Builders & SessionChannel Helpers ----

struct TempSessionDir {
  TempDir root_{"/tmp/pike-session-test-XXXXXX"};
  [[nodiscard]] const std::string& dir() const { return root_.Path(); }
  [[nodiscard]] std::string path() const { return dir() + "/sessions"; }
};

inline std::unique_ptr<session::SessionCoordinator> OpenDurableSession(
    EventLoop& loop, ai::ModelRuntime& models, tools::ToolPipeline& pipeline,
    session::SessionOpenSpec spec,
    session::SessionCoordinator::Config cfg = {}) {
  if (spec.cwd.empty()) spec.cwd = pipeline.WorkspaceRoot();
  auto opened = session::SessionCoordinator::Open(
      loop, models, pipeline, std::move(cfg), std::move(spec));
  REQUIRE(opened.has_value());
  return std::move(*opened);
}
inline std::unique_ptr<session::SessionCoordinator> OpenInMemorySession(
    EventLoop& loop, ai::ModelRuntime& models, tools::ToolPipeline& pipeline,
    std::string id = {}, session::SessionCoordinator::Config cfg = {}) {
  return OpenDurableSession(loop, models, pipeline,
                            session::SessionOpenSpec::InMemory(std::move(id)),
                            std::move(cfg));
}

inline ai::MockTurn TextTurn(std::string t) {
  return {.events = {ai::TextDelta{.text = std::move(t)},
                     ai::StreamFinished{.reason = ai::FinishReason::kStop}}};
}
inline ai::MockTurn UsageTurn(std::string t, ai::TokenUsage u) {
  return {.events = {ai::TextDelta{.text = std::move(t)}, u,
                     ai::StreamFinished{.reason = ai::FinishReason::kStop}}};
}
inline ai::MockTurn ErrorTurn(Error e, std::vector<ai::StreamEvent> evs = {}) {
  return {.events = std::move(evs), .terminal_error = std::move(e)};
}
inline ai::MockTurn ErrorTurn(ErrorCode c, std::string m,
                              std::vector<ai::StreamEvent> evs = {}) {
  return ErrorTurn(MakeError(c, std::move(m)), std::move(evs));
}
inline ai::MockTurn ToolTurn(std::vector<ai::StreamEvent> evs) {
  evs.emplace_back(ai::StreamFinished{.reason = ai::FinishReason::kToolCalls});
  return {.events = std::move(evs)};
}
inline ai::ToolCall MakeToolCall(std::string id, std::string name,
                                 std::string args, std::size_t idx = 0) {
  return {.index = idx,
          .id = std::move(id),
          .name = std::move(name),
          .arguments = std::move(args)};
}
inline ai::ToolCall BashCall(std::string id, std::string cmd,
                             bool background = false) {
  json::Writer w;
  w.BeginObject();
  w.Field("command", cmd);
  if (background) w.Field("background", true);
  w.EndObject();
  return MakeToolCall(std::move(id), "bash", w.Finish());
}
inline ai::ToolCall BgBashCall(std::string id, std::string cmd) {
  return BashCall(std::move(id), std::move(cmd), true);
}
inline ai::ToolCall CodemodeCall(std::string id, std::string_view code,
                                 std::optional<std::uint64_t> timeout_ms = {}) {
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
    Run(EventLoop& loop, tools::ToolPipeline& pipe, ai::MockScript script,
        std::string id, session::SessionCoordinator::Config cfg = {})
        : models(ai::ModelRuntime::CreateMock(std::move(script))),
          owned_coordinator(OpenInMemorySession(loop, models, pipe,
                                                std::move(id), std::move(cfg))),
          coordinator(*owned_coordinator) {}
    ai::ModelRuntime models;
    std::unique_ptr<session::SessionCoordinator> owned_coordinator;
    session::SessionCoordinator& coordinator;
  };
};

class ManualStreamRuntime {
 public:
  struct PendingStream {
    OpId op;
    ai::MockStreamControl control;
  };
  explicit ManualStreamRuntime(OpId first_op = 1,
                               std::string cancel_msg = "stream cancelled",
                               ErrorCode cancel_code = ErrorCode::kCancelled)
      : state_(std::make_shared<State>(first_op, std::move(cancel_msg),
                                       cancel_code)),
        runtime_(MakeRuntime(state_)) {}
  [[nodiscard]] ai::ModelRuntime& Runtime() noexcept { return runtime_; }
  void EmitEvent(OpId op, const ai::StreamEvent& ev) {
    auto it = std::ranges::find(state_->streams, op, &PendingStream::op);
    REQUIRE(it != state_->streams.end());
    if (it != state_->streams.end() && it->control.emit) it->control.emit(ev);
  }
  void CompleteStream(OpId op, std::string reply) {
    auto it = std::ranges::find(state_->streams, op, &PendingStream::op);
    REQUIRE(it != state_->streams.end());
    auto p = std::move(*it);
    state_->streams.erase(it);
    if (p.control.emit)
      for (const auto& ev : TextTurn(std::move(reply)).events)
        p.control.emit(ev);
    if (p.control.finish) p.control.finish(Ok());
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
    std::string cancel_msg{};
    ErrorCode cancel_code{ErrorCode::kCancelled};
    std::vector<PendingStream> streams{};
    std::vector<OpId> cancelled_ops{};
    int started_count{0};
    State(OpId op, std::string m, ErrorCode c)
        : next_op(op), cancel_msg(std::move(m)), cancel_code(c) {}
  };
  static ai::ModelRuntime MakeRuntime(std::shared_ptr<State> st) {
    ai::MockScript s;
    s.hook = [st = std::move(st)](
                 const ai::InferenceRequest&,
                 ai::MockStreamControl ctrl) -> ai::MockCancelCallback {
      const OpId op = st->next_op++;
      st->streams.push_back({.op = op, .control = ctrl});
      ++st->started_count;
      return [st, op, fin = ctrl.finish] {
        auto it = std::ranges::find(st->streams, op, &PendingStream::op);
        if (it == st->streams.end()) return;
        st->streams.erase(it);
        st->cancelled_ops.push_back(op);
        if (fin) fin(Fail(st->cancel_code, st->cancel_msg));
      };
    };
    return ai::ModelRuntime::CreateMock(std::move(s));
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
      SessionLike& s,
      std::function<void(const session::ReadModelEvent&)> on_ev = {})
      : state_(std::make_shared<CapturedStream>()) {
    sub_ = s.Subscribe([st = state_, cb = std::move(on_ev)](
                           const session::ReadModelEvent& ev) {
      if (const auto* b = std::get_if<session::ReadModelBase>(&ev)) {
        st->initial = *b;
        st->saw_base = true;
      } else {
        st->patches.push_back(std::get<session::ReadModelPatch>(ev));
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
std::size_t CountPatches(const std::vector<session::ReadModelPatch>& ps) {
  return static_cast<std::size_t>(std::ranges::count_if(ps, [](const auto& p) {
    return std::holds_alternative<Patch>(p.payload);
  }));
}

template <typename PayloadT, typename SessionLike, typename Fn>
session::ReadModelSubscription OnPatch(SessionLike& s, Fn&& fn) {
  return s.Subscribe(
      [fn = std::forward<Fn>(fn)](const session::ReadModelEvent& ev) mutable {
        if (const auto* p = std::get_if<session::ReadModelPatch>(&ev))
          if (const auto* x = std::get_if<PayloadT>(&p->payload)) fn(*x);
      });
}
template <typename PayloadT, typename SessionLike, typename Fn>
StreamRecorder OnFirstPatch(SessionLike& s, Fn&& fn) {
  auto fired = std::make_shared<bool>(false);
  return StreamRecorder{
      s, [fired, fn = std::forward<Fn>(fn)](
             const session::ReadModelEvent& ev) mutable {
        const auto* p = std::get_if<session::ReadModelPatch>(&ev);
        if (p && !*fired && std::holds_alternative<PayloadT>(p->payload)) {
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
const session::ReadRecord* FindRecord(const session::ReadModelBase& snap,
                                      Predicate pred) {
  auto it = std::ranges::find_if(snap.records, [&](const auto& item) {
    const auto* r = std::get_if<Record>(item.record.get());
    return r && pred(*r);
  });
  return it == snap.records.end() ? nullptr : &*it;
}

inline const session::ToolExecutionRecord* FindToolRecord(
    const session::ReadModelBase& snap, std::string_view cid) {
  const auto* e = FindRecord<session::ToolExecutionRecord>(
      snap, [&](const auto& r) { return r.tool_call_id == cid; });
  return (e && e->record) ? &std::get<session::ToolExecutionRecord>(*e->record)
                          : nullptr;
}

inline std::string LastAssistantText(const session::ReadModelBase& snap) {
  for (std::size_t i = snap.records.size(); i > 0; --i)
    if (const auto* a = std::get_if<session::AssistantTurnRecord>(
            snap.records[i - 1].record.get()))
      return a->text;
  return {};
}

inline std::vector<session::CompactionBoundaryRecord> Boundaries(
    const session::ReadModelBase& snap) {
  std::vector<session::CompactionBoundaryRecord> out;
  for (const auto& r : snap.records)
    if (const auto* b =
            std::get_if<session::CompactionBoundaryRecord>(r.record.get()))
      out.push_back(*b);
  return out;
}

template <typename PatchT, typename SessionLike>
Status SubmitAndWaitPatch(
    EventLoop& loop, SessionLike& s, const session::SessionCommand& cmd,
    std::chrono::milliseconds timeout = std::chrono::seconds{10}) {
  const OpId done = loop.CreateOp();
  bool hit = false;
  [[maybe_unused]] auto sub =
      s.Subscribe([&](const session::ReadModelEvent& ev) {
        if (const auto* p = std::get_if<session::ReadModelPatch>(&ev);
            p && std::holds_alternative<PatchT>(p->payload)) {
          hit = true;
          loop.Complete(done);
        }
      });
  PIKE_TRY(s.Submit(cmd));
  if (!hit) PIKE_TRY(loop.RunUntil(done, EventLoop::Now() + timeout));
  return Ok();
}

template <typename SessionLike>
Result<void> SubmitPromptAndWait(
    EventLoop& loop, SessionLike& s, const session::SubmitPrompt& prompt,
    std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  const OpId done = loop.CreateOp();
  std::optional<session::RunFinished> fin{};
  [[maybe_unused]] auto sub =
      s.Subscribe([&](const session::ReadModelEvent& ev) {
        if (const auto* p = std::get_if<session::ReadModelPatch>(&ev))
          if (const auto* rf = std::get_if<session::RunFinished>(&p->payload)) {
            fin = *rf;
            loop.Complete(done);
          }
      });
  if (const Status adm = s.Submit(session::SessionCommand{prompt}); !adm) {
    loop.Complete(done);
    return std::unexpected(adm.error());
  }
  if (!fin) PIKE_TRY(loop.RunUntil(done, EventLoop::Now() + timeout));
  if (!fin)
    return Fail(ErrorCode::kInternal, "PromptRun ended without RunFinished");
  if (fin->outcome == session::RunOutcome::kCompleted) return Ok();
  if (const auto err = s.LastRunError(); err) return std::unexpected(*err);
  const ErrorCode code =
      ErrorCodeFromName(fin->error_code) != ErrorCode::kUnknown
          ? ErrorCodeFromName(fin->error_code)
          : (fin->outcome == session::RunOutcome::kAborted
                 ? ErrorCode::kCancelled
                 : ErrorCode::kInternal);
  return Fail(code, fin->error_message);
}

template <typename SessionLike>
Result<void> PromptSync(
    EventLoop& loop, SessionLike& s, std::string text,
    std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  return SubmitPromptAndWait(
      loop, s, session::SubmitPrompt{.prompt = std::move(text)}, timeout);
}

template <typename SessionLike>
Result<void> SubmitUserBashAndWait(
    EventLoop& loop, SessionLike& s, const session::RunUserBash& cmd,
    std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  const OpId done = loop.CreateOp();
  bool committed = false;
  [[maybe_unused]] auto sub =
      s.Subscribe([&](const session::ReadModelEvent& ev) {
        if (const auto* p = std::get_if<session::ReadModelPatch>(&ev))
          if (const auto* a = std::get_if<session::RecordAppended>(&p->payload);
              a && std::holds_alternative<session::UserBashRecord>(a->record)) {
            committed = true;
            loop.Complete(done);
          }
      });
  if (const Status adm = s.Submit(session::SessionCommand{cmd}); !adm) {
    loop.Complete(done);
    return std::unexpected(adm.error());
  }
  if (!committed) PIKE_TRY(loop.RunUntil(done, EventLoop::Now() + timeout));
  return Ok();
}

template <typename T>
T PumpChannelTask(frontend::SessionChannel& ch, Task<T> task,
                  std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
  return RunTaskSync(ch.Loop(), std::move(task), timeout);
}

template <typename PatchT>
Status SubmitChannelAndWaitPatch(
    frontend::SessionChannel& ch, const session::SessionCommand& cmd,
    std::chrono::milliseconds timeout = std::chrono::seconds{10}) {
  return SubmitAndWaitPatch<PatchT>(ch.Loop(), ch, cmd, timeout);
}

struct SessionHarness {
  EventLoop loop{};
  TempDir workspace{};
  tools::ToolPipeline pipeline;
  ai::ModelRuntime models;
  std::unique_ptr<session::SessionCoordinator> owned_coordinator;
  session::SessionCoordinator& coordinator;

  static tools::ToolPipeline::Config PipeCfg(const std::string& ws,
                                             tools::ToolPipeline::Config c) {
    if (c.workspace_root.empty()) c.workspace_root = ws;
    if (c.artifacts_dir.empty()) c.artifacts_dir = ws + "/artifacts";
    return c;
  }
  SessionHarness(
      ai::MockScript script, std::string id = "test-session",
      session::SessionCoordinator::Config sc = {.model = "mock-model"},
      tools::ToolPipeline::Config pc = {})
      : pipeline(loop, PipeCfg(workspace.Path(), std::move(pc))),
        models(ai::ModelRuntime::CreateMock(std::move(script))),
        owned_coordinator(OpenInMemorySession(loop, models, pipeline,
                                              std::move(id), std::move(sc))),
        coordinator(*owned_coordinator) {}

  Result<void> Prompt(std::string text,
                      std::chrono::milliseconds t = std::chrono::seconds{30}) {
    return SubmitPromptAndWait(
        loop, coordinator, session::SubmitPrompt{.prompt = std::move(text)}, t);
  }
  Result<void> Prompt(const session::SubmitPrompt& p,
                      std::chrono::milliseconds t = std::chrono::seconds{30}) {
    return SubmitPromptAndWait(loop, coordinator, p, t);
  }
  Result<void> Submit(const session::SessionCommand& c) {
    return coordinator.Submit(c);
  }
  [[nodiscard]] const session::ReadModelBase& Snapshot() const noexcept {
    return coordinator.Snapshot();
  }
  [[nodiscard]] std::span<const ai::InferenceRequest> RecordedRequests()
      const noexcept {
    return models.Inference().RecordedRequests();
  }
  [[nodiscard]] const session::ToolExecutionRecord* FindTool(
      std::string_view id) const {
    return FindToolRecord(coordinator.Snapshot(), id);
  }
};

inline tools::McpServerDefinition MakeFakeStdioMcpServer(
    std::string name, std::string mode,
    tools::ToolExposure exp = tools::ToolExposure::kDirect,
    std::vector<std::string> extra = {}) {
  tools::McpServerDefinition d;
  d.transport = tools::McpTransport::kStdio;
  d.scope = tools::McpConfigScope::kExplicit;
  d.source_path = "test";
  d.exposure = exp;
  d.stdio.name = std::move(name);
  d.stdio.argv = {FakeMcpServerBin(), std::move(mode)};
  for (auto& a : extra) d.stdio.argv.push_back(std::move(a));
  return d;
}

inline std::string MakeFakeProjectMcpJson(std::string_view name,
                                          std::string_view mode,
                                          std::string_view exp = "direct") {
  return std::string{R"({"mcp_servers":{")"} + std::string{name} +
         R"(":{"command":)" + json::QuoteString(FakeMcpServerBin()) +
         R"(,"args":[")" + std::string{mode} + R"("],"exposure":")" +
         std::string{exp} + R"("}}})";
}

inline Status WaitForMcpStartup(
    EventLoop& loop, session::SessionMcpAttachment& mcp,
    std::chrono::milliseconds timeout = std::chrono::seconds{10}) {
  std::optional<Status> st;
  AsyncOp w = mcp.WatchStartup([&](Status s) { st = std::move(s); });
  if (!st && w.op != 0)
    PIKE_TRY(loop.RunUntil(w.op, EventLoop::Now() + timeout));
  REQUIRE(st.has_value());
  return *st;
}

// ---- 5. Assertion, String, JSON & HTTP Helpers ----

inline std::size_t CountSubstr(std::string_view hay, std::string_view needle) {
  if (needle.empty()) return 0;
  std::size_t n = 0;
  for (std::size_t p = 0; (p = hay.find(needle, p)) != std::string_view::npos;
       p += needle.size())
    ++n;
  return n;
}
inline bool ContainsName(std::span<const std::string> names,
                         std::string_view target) {
  return std::ranges::find(names, target) != names.end();
}
inline void CheckContainsAll(std::string_view hay,
                             std::initializer_list<std::string_view> ns) {
  for (std::string_view n : ns) {
    CAPTURE(n);
    CHECK(hay.find(n) != std::string_view::npos);
  }
}
inline void CheckContainsNone(std::string_view hay,
                              std::initializer_list<std::string_view> ns) {
  for (std::string_view n : ns) {
    CAPTURE(n);
    CHECK(hay.find(n) == std::string_view::npos);
  }
}
inline void CheckBoolFields(
    const json::Value& obj,
    std::initializer_list<std::pair<std::string_view, bool>> exp) {
  for (const auto& [k, v] : exp) {
    CAPTURE(k);
    CHECK(obj.GetBool(k) == v);
  }
}
inline void CheckAllTrue(const json::Value& obj,
                         std::initializer_list<std::string_view> keys) {
  for (std::string_view k : keys) {
    CAPTURE(k);
    CHECK(obj.GetBool(k) == true);
  }
}
inline void CheckAllBoolFieldsTrue(const json::Value& obj,
                                   std::size_t expected_count = 0U) {
  const auto* map = obj.AsObject();
  REQUIRE(map != nullptr);
  if (expected_count > 0U) CHECK(map->size() == expected_count);
  for (const auto& [k, v] : *map) {
    CAPTURE(k);
    CHECK(v.AsBool() == true);
  }
}

inline std::string ExtractHeaderValue(std::string_view raw,
                                      std::string_view name) {
  return testing::ParseRecordedRequest(raw).Header(name);
}

inline std::optional<json::Value> ReadJsonFile(const std::string& path) {
  const std::string t = ReadFileOrEmpty(path);
  if (t.empty()) return std::nullopt;
  auto doc = json::Parse(t);
  return doc ? std::optional<json::Value>{std::move(*doc)} : std::nullopt;
}

inline std::vector<json::Value> ParseJsonLines(std::string_view text) {
  std::vector<json::Value> docs;
  for (std::size_t p = 0; p < text.size();) {
    const std::size_t nl = text.find('\n', p);
    const auto line =
        nl == std::string_view::npos ? text.substr(p) : text.substr(p, nl - p);
    p = nl == std::string_view::npos ? text.size() : nl + 1;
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
  for (const auto& [o, n] : edits) {
    w.BeginObject();
    w.Field("old_text", o);
    w.Field("new_text", n);
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
  return w.Finish();
}

// ---- 6. ToolPipeline, Codemode & MCP Test Helpers ----

template <typename R, typename Start>
R RunOpSync(EventLoop& loop, Start start, std::chrono::milliseconds timeout,
            R on_timeout) {
  auto res = std::make_shared<std::optional<R>>();
  const auto started = start([res](R v) { res->emplace(std::move(v)); });
  if (!res->has_value()) {
    OpId op;
    if constexpr (requires { started.op; })
      op = started.op;
    else
      op = started;
    (void)loop.RunUntil(op, EventLoop::Now() + timeout);
  }
  return std::move(*res).value_or(std::move(on_timeout));
}

inline std::vector<tools::ToolOutcome> ExecuteBatchSync(
    EventLoop& loop, tools::ToolPipeline& pipe,
    std::span<const tools::ToolCallRequest> calls, tools::ToolBatchContext ctx,
    std::chrono::milliseconds timeout = std::chrono::seconds{60}) {
  return RunOpSync(
      loop,
      [&](auto d) {
        return pipe.StartBatch(calls, std::move(ctx), std::move(d));
      },
      timeout, std::vector<tools::ToolOutcome>{});
}
inline std::vector<tools::ToolOutcome> ExecuteBatchSync(
    EventLoop& loop, tools::ToolPipeline& pipe,
    std::span<const tools::ToolCallRequest> calls,
    std::chrono::milliseconds timeout = std::chrono::seconds{60}) {
  return RunOpSync(
      loop, [&](auto d) { return pipe.StartBatch(calls, std::move(d)); },
      timeout, std::vector<tools::ToolOutcome>{});
}

inline Result<tools::McpHost> StartMcpHostSync(
    EventLoop& loop, tools::ToolPipeline& pipe, const tools::McpConfig& cfg,
    HttpClient* shared_http = nullptr,
    tools::McpHost::OAuthPromptCallback on_oauth = {},
    std::chrono::milliseconds timeout = std::chrono::seconds{30},
    bool fail_fast = true) {
  return RunOpSync<Result<tools::McpHost>>(
      loop,
      [&](auto d) {
        return tools::McpHost::Start(loop, pipe, cfg, std::move(d),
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
    const tools::ToolOutcome& o) {
  REQUIRE(o.structured_json.has_value());
  return ParseBashDetailsJson(*o.structured_json);
}
inline json::Value ToolDetails(const tools::ToolOutcome& o) {
  REQUIRE(o.structured_json.has_value());
  return ParseJson(*o.structured_json);
}
inline std::optional<ai::ToolSchema> FindToolSchema(
    const tools::ToolPipeline& p, std::string_view name) {
  const auto schemas = p.ToolSchemas();
  const auto it = std::ranges::find(schemas, name, &ai::ToolSchema::name);
  return it != schemas.end() ? std::optional<ai::ToolSchema>{*it}
                             : std::nullopt;
}
inline json::Value ToolParameters(const tools::ToolPipeline& p,
                                  std::string_view name) {
  const auto s = FindToolSchema(p, name);
  REQUIRE(s.has_value());
  return ParseJson(s->parameters_json);
}
inline std::string_view StripCodemodeHeader(std::string_view content) {
  const std::size_t sep = content.find("\n\n");
  REQUIRE(sep != std::string_view::npos);
  const std::string_view hdr = content.substr(0U, sep);
  CHECK(hdr.starts_with("[codemode completed in "));
  CHECK(hdr.ends_with("ms]"));
  return content.substr(sep + 2U);
}

inline tools::DynamicTool MakeStaticDynamicTool(
    std::string name, std::string reply = "ok",
    tools::ToolExposure exp = tools::ToolExposure::kDirect,
    bool read_only = true,
    std::optional<tools::ToolNamespace> ns = std::nullopt,
    std::string desc = "test tool", std::string params = R"({"type":"object"})",
    std::optional<std::string> out_schema = std::nullopt) {
  return {.schema = {.name = std::move(name),
                     .description = std::move(desc),
                     .parameters_json = std::move(params)},
          .exposure = exp,
          .tool_namespace = std::move(ns),
          .read_only = read_only,
          .output_schema_json = std::move(out_schema),
          .start = [r = std::move(reply)](
                       const tools::ToolCallRequest&,
                       tools::DynamicTool::CompletionCallback done) -> AsyncOp {
            done(tools::DynamicToolResult{.content = r});
            return {};
          }};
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
          .start = [&loop, delay, r = std::move(reply), fail_on_cancel,
                    on_start = std::move(on_start),
                    on_finish = std::move(on_finish),
                    on_cancel = std::move(on_cancel)](
                       const tools::ToolCallRequest& req,
                       tools::DynamicTool::CompletionCallback done) -> AsyncOp {
            if (on_start) on_start(req);
            auto sh = std::make_shared<tools::DynamicTool::CompletionCallback>(
                std::move(done));
            const OpId tid =
                loop.ScheduleTimerAfter(delay, [sh, r, req, on_finish] {
                  if (on_finish) on_finish(req);
                  if (*sh) {
                    auto cb = std::move(*sh);
                    cb(tools::DynamicToolResult{.content = r});
                  }
                });
            return {.op = tid,
                    .cancel = [&loop, tid, sh, fail_on_cancel, on_cancel] {
                      if (loop.CancelTimer(tid) && on_cancel) on_cancel();
                      if (fail_on_cancel && *sh) {
                        auto cb = std::move(*sh);
                        cb(Fail(ErrorCode::kCancelled, "Operation aborted"));
                      } else {
                        *sh = {};
                      }
                    }};
          }};
}

inline tools::McpServerDefinition MakeHttpMcpServer(
    std::string name, std::string url,
    tools::ToolExposure exp = tools::ToolExposure::kDirect) {
  tools::McpServerDefinition d;
  d.transport = tools::McpTransport::kHttp;
  d.exposure = exp;
  d.http = {.name = std::move(name),
            .url = std::move(url),
            .initialize_timeout = std::chrono::milliseconds{5000},
            .request_timeout = std::chrono::milliseconds{5000}};
  return d;
}

struct ToolHarness {
  EventLoop loop{};
  TempDir workspace{}, artifacts{};
  tools::ToolPipeline pipeline;

  static tools::ToolPipeline::Config Cfg(const std::string& ws,
                                         const std::string& art,
                                         tools::ToolPipeline::Config c,
                                         bool with_art) {
    if (c.workspace_root.empty()) c.workspace_root = ws;
    if (with_art && c.artifacts_dir.empty()) c.artifacts_dir = art;
    return c;
  }
  explicit ToolHarness(tools::ToolPipeline::Config c = {},
                       bool with_art = false)
      : pipeline(loop, Cfg(workspace.Path(), artifacts.Path(), std::move(c),
                           with_art)) {}

  [[nodiscard]] std::string Path(std::string_view rel) const {
    return workspace.Path() + "/" + std::string{rel};
  }
  void Write(std::string_view rel, std::string_view c) const {
    WriteFileWithParents(Path(rel), c);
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
    auto out = Batch({{.id = std::move(id),
                       .name = std::move(name),
                       .arguments = std::move(args)}},
                     std::move(ctx));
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
  tools::ToolOutcome ReadSpill(std::string_view p,
                               std::optional<std::int64_t> off = {},
                               std::optional<std::int64_t> lim = {},
                               std::string id = "read_spill") {
    return Read(MakeReadArgs(p, off, lim), std::move(id));
  }
  tools::ToolOutcome CodeRaw(std::string args, std::string id = "cm_1") {
    return Call("codemode", std::move(args), std::move(id));
  }
  tools::ToolOutcome Code(std::string_view code, std::string id = "cm_1",
                          std::optional<std::uint64_t> timeout_ms = {},
                          std::optional<std::uint64_t> max_tokens = {}) {
    return CodeRaw(MakeCodeArgs(code, timeout_ms, max_tokens), std::move(id));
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
  void Register(tools::DynamicTool t) {
    REQUIRE(pipeline.RegisterTool(std::move(t)).has_value());
  }
};

// ---- 7. CLI / E2E Environment & Stream Verifiers ----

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
        "HOME=" + root.Path(), "PIKE_CONFIG_DIR=" + ConfigDir(),
        "PIKE_DATA_DIR=" + DataDir(), "PIKE_STATE_DIR=" + StateDir(),
        "PIKE_WORKSPACE=" + root.Path()};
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
                                  std::string_view secret,
                                  std::int64_t expected_offset,
                                  bool extended = false) {
  REQUIRE(det.IsObject());
  CheckContainsNone(json::Write(det), {secret, "iVBORw0KGgo"});
  if (extended) {
    CHECK(det.GetString("file_kind") == "regular");
    const auto h = det.GetString("page_hash");
    REQUIRE(h.has_value());
    CHECK(h->size() == 16U);
  }
  if (cid == text_id) {
    CHECK(det.GetString("page_stop") == "line_limit_reached");
    CHECK(RequireField(det, "next_read").GetInt64("offset") == expected_offset);
  } else {
    if (extended) CHECK_FALSE(det.Contains("data"));
    const auto& im = RequireField(det, "image_meta");
    CHECK(im.GetString("mime_type") == "image/png");
    if (extended) CHECK(im.GetUint64("width") == 2U);
  }
}

inline void VerifyCodemodeEventStream(
    std::span<const json::Value> docs, std::string_view cid,
    std::initializer_list<std::string_view> forbidden,
    bool check_lines = false) {
  std::vector<std::string> started, ended;
  std::vector<tools::codemode::CodemodeProgressWire> prog;
  std::optional<tools::codemode::CodemodeDetailsWire> term;
  for (const auto& d : docs) {
    const auto ty = d.GetString("type");
    REQUIRE(ty.has_value());
    if (*ty == "tool_execution_start") {
      REQUIRE(d.GetString("toolName").has_value());
      started.emplace_back(*d.GetString("toolName"));
    } else if (*ty == "tool_execution_update") {
      CheckStrFields(d, {{"toolCallId", cid}, {"toolName", "codemode"}});
      const auto& p = RequireField(d, "partialResult");
      REQUIRE(p.IsObject());
      CHECK(RequireArray(p, "content").empty());
      const auto& dv = RequireField(p, "details");
      CheckContainsNone(json::Write(dv), forbidden);
      prog.push_back(ParseCodemodeProgressValue(dv));
    } else if (*ty == "tool_execution_end") {
      REQUIRE(d.GetString("toolName").has_value());
      ended.emplace_back(*d.GetString("toolName"));
      CHECK(d.GetString("toolCallId") == cid);
      CHECK(d.GetBool("isError") == false);
      const auto& dv = JsonPath(d, "result", "details");
      CheckContainsNone(json::Write(dv), forbidden);
      term = ParseCodemodeDetailsValue(dv);
    }
  }
  CHECK(started == std::vector<std::string>{"codemode"});
  CHECK(ended == std::vector<std::string>{"codemode"});
  REQUIRE(prog.size() >= 2U);
  const auto& last = prog.back();
  CHECK(last.nested_calls_total == 2U);
  CHECK(last.nested_calls_running == 0U);
  CHECK(last.nested_calls_ok == 2U);
  REQUIRE(last.calls.size() == 2U);
  CHECK(last.calls[0].name == "read");
  CHECK(last.calls[1].name == "bash");
  REQUIRE(term.has_value());
  CHECK(term->script_stop == "completed");
  CHECK(term->nested_calls_total == 2U);
  CHECK(term->nested_calls_ok == 2U);
  if (check_lines) CHECK(term->budget_used.lines >= 1U);
  REQUIRE(term->calls.size() == 2U);
  CHECK(term->calls[0].name == "read");
  CHECK(term->calls[1].name == "bash");
}

// ---- 8. VirtualTerminal & TuiHarness (Public Seam) ----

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
      for (auto& l : *g) l.resize(static_cast<std::size_t>(cols_), " ");
    }
    row_ = std::clamp(row_, 0, rows_ - 1);
    col_ = std::clamp(col_, 0, cols_ - 1);
    scroll_top_ = 0;
    scroll_bottom_ = rows_ - 1;
  }
  void WriteOutput(std::string_view b) override {
    raw_output_.append(b);
    Feed(b);
  }
  std::optional<tui::TerminalSize> QuerySize() const override {
    return tui::TerminalSize{.columns = cols_, .rows = rows_};
  }
  void ReadClipboardAsync(
      std::function<void(tui::ClipboardPaste)> cb) override {
    ++clipboard_reads_;
    if (cb) cb(next_paste_);
  }
  Result<std::string> EditExternally(std::string_view,
                                     std::string_view init) override {
    alt_screen_during_edit_ = alt_screen_;
    last_editor_initial_ = std::string{init};
    if (on_edit_) on_edit_();
    return edit_result_.value_or(std::string{init});
  }
  void SetKeepAwake(bool a) override { keep_awake_history_.push_back(a); }
  void NotifyTurnComplete() override { ++notify_count_; }
  void SuspendProcess() override {
    alt_screen_during_suspend_ = alt_screen_;
    ++suspend_count_;
    if (on_suspend_) on_suspend_();
  }
  void RequestExit(int c) override { exit_code_ = c; }

  void SetNextPaste(tui::ClipboardPaste p) { next_paste_ = std::move(p); }
  void SetEditResult(Result<std::string> r) { edit_result_ = std::move(r); }
  void SetOnEdit(std::function<void()> h) { on_edit_ = std::move(h); }
  void SetOnSuspend(std::function<void()> h) { on_suspend_ = std::move(h); }
  void ClearRawOutput() { raw_output_.clear(); }

  int Columns() const noexcept { return cols_; }
  int Rows() const noexcept { return rows_; }
  bool AltScreen() const noexcept { return alt_screen_; }
  std::optional<bool> AltScreenDuringEdit() const noexcept {
    return alt_screen_during_edit_;
  }
  std::optional<bool> AltScreenDuringSuspend() const noexcept {
    return alt_screen_during_suspend_;
  }
  bool CursorVisible() const noexcept { return cursor_visible_; }
  const std::string& RawOutput() const noexcept { return raw_output_; }
  const std::vector<std::string>& OscPayloads() const noexcept {
    return osc_payloads_;
  }
  const std::vector<bool>& KeepAwakeHistory() const noexcept {
    return keep_awake_history_;
  }
  int NotifyCount() const noexcept { return notify_count_; }
  int SuspendCount() const noexcept { return suspend_count_; }
  int ClipboardReads() const noexcept { return clipboard_reads_; }
  std::optional<int> ExitCode() const noexcept { return exit_code_; }
  const std::string& LastEditorInitial() const noexcept {
    return last_editor_initial_;
  }
  std::string PlainStreamText() const { return plain_stream_; }

  std::string Row(int r) const {
    const auto& g = GridRef();
    if (r < 0 || r >= static_cast<int>(g.size())) return {};
    std::string l;
    for (const auto& cell : g[static_cast<std::size_t>(r)]) l += cell;
    while (!l.empty() && l.back() == ' ') l.pop_back();
    return l;
  }
  std::string ScreenText() const {
    std::string out;
    for (int r = 0; r < rows_; ++r) {
      if (r > 0) out.push_back('\n');
      out += Row(r);
    }
    return out;
  }
  bool Contains(std::string_view n) const {
    return ScreenText().find(n) != std::string::npos;
  }
  bool HasOsc(std::string_view p) const {
    return std::ranges::find(osc_payloads_, p) != osc_payloads_.end();
  }
  std::size_t CountOscPrefix(std::string_view p) const {
    return static_cast<std::size_t>(std::ranges::count_if(
        osc_payloads_, [&](const std::string& s) { return s.starts_with(p); }));
  }
  std::string LastOscPrefix(std::string_view p) const {
    for (auto it = osc_payloads_.rbegin(); it != osc_payloads_.rend(); ++it)
      if (it->starts_with(p)) return *it;
    return {};
  }
  std::optional<std::pair<int, int>> FindCell(std::string_view needle) const {
    for (int r = 0; r < rows_; ++r) {
      const std::string line = Row(r);
      const std::size_t pos = line.find(needle);
      if (pos == std::string::npos) continue;
      int cell = 0;
      for (std::size_t i = 0; i < pos;) {
        const auto ch = static_cast<unsigned char>(line[i]);
        const std::size_t len = ch < 0x80U              ? 1U
                                : (ch & 0xE0U) == 0xC0U ? 2U
                                : (ch & 0xF0U) == 0xE0U ? 3U
                                                        : 4U;
        cell += CellWidth(std::string_view{line}.substr(i, len));
        i += len;
      }
      return std::pair{r, cell};
    }
    return std::nullopt;
  }
  static std::string SgrMouse(int b, int c, int r, char f) {
    return "\x1b[<" + std::to_string(b) + ";" + std::to_string(c + 1) + ";" +
           std::to_string(r + 1) + std::string(1, f);
  }
  static std::string SgrClick(int c, int r, int n = 1) {
    std::string s;
    for (int i = 0; i < n; ++i)
      s += SgrMouse(0, c, r, 'M') + SgrMouse(0, c, r, 'm');
    return s;
  }
  static std::string SgrDrag(int c0, int r0, int c1, int r1, bool rel = true) {
    return SgrMouse(0, c0, r0, 'M') + SgrMouse(32, c1, r1, 'M') +
           (rel ? SgrMouse(0, c1, r1, 'm') : std::string{});
  }

 private:
  static int CellWidth(std::string_view utf8) {
    if (utf8.empty()) return 0;
    const auto c0 = static_cast<unsigned char>(utf8[0]);
    if (c0 < 0x80U) return 1;
    std::uint32_t cp = 0;
    if ((c0 & 0xE0U) == 0xC0U && utf8.size() >= 2U) {
      cp = ((c0 & 0x1FU) << 6U) | (static_cast<unsigned char>(utf8[1]) & 0x3FU);
    } else if ((c0 & 0xF0U) == 0xE0U && utf8.size() >= 3U) {
      cp = ((c0 & 0x0FU) << 12U) |
           ((static_cast<unsigned char>(utf8[1]) & 0x3FU) << 6U) |
           (static_cast<unsigned char>(utf8[2]) & 0x3FU);
    } else if ((c0 & 0xF8U) == 0xF0U && utf8.size() >= 4U) {
      cp = ((c0 & 0x07U) << 18U) |
           ((static_cast<unsigned char>(utf8[1]) & 0x3FU) << 12U) |
           ((static_cast<unsigned char>(utf8[2]) & 0x3FU) << 6U) |
           (static_cast<unsigned char>(utf8[3]) & 0x3FU);
    } else {
      return 1;
    }
    if ((cp >= 0x0300U && cp <= 0x036FU) || (cp >= 0x1AB0U && cp <= 0x1AFFU) ||
        (cp >= 0x1DC0U && cp <= 0x1DFFU) || (cp >= 0x20D0U && cp <= 0x20FFU) ||
        (cp >= 0xFE00U && cp <= 0xFE0FU) ||
        (cp >= 0x1F3FBU && cp <= 0x1F3FFU) || cp == 0x200DU) {
      return 0;
    }
    return (cp >= 0x1100U &&
            (cp <= 0x115FU || cp == 0x2329U || cp == 0x232AU ||
             (cp >= 0x2E80U && cp <= 0xA4CFU && cp != 0x303FU) ||
             (cp >= 0xAC00U && cp <= 0xD7A3U) ||
             (cp >= 0xF900U && cp <= 0xFAFFU) ||
             (cp >= 0xFE10U && cp <= 0xFE19U) ||
             (cp >= 0xFE30U && cp <= 0xFE6FU) ||
             (cp >= 0xFF00U && cp <= 0xFF60U) ||
             (cp >= 0xFFE0U && cp <= 0xFFE6U) ||
             (cp >= 0x1F300U && cp <= 0x1FAFFU) ||
             (cp >= 0x20000U && cp <= 0x3FFFDU)))
               ? 2
               : 1;
  }

  using Grid = std::vector<std::vector<std::string>>;
  Grid& GridRef() noexcept { return alt_screen_ ? alt_grid_ : main_grid_; }
  const Grid& GridRef() const noexcept {
    return alt_screen_ ? alt_grid_ : main_grid_;
  }
  void ClearGrid(Grid& g) {
    g.assign(static_cast<std::size_t>(rows_),
             std::vector<std::string>(static_cast<std::size_t>(cols_), " "));
  }
  void NewLine() {
    col_ = 0;
    if (row_ + 1 < rows_) {
      ++row_;
    } else if (auto& g = GridRef(); !g.empty()) {
      g.erase(g.begin());
      g.emplace_back(static_cast<std::size_t>(cols_), " ");
    }
  }
  void HandleCsi(std::string_view b, char f) {
    const bool priv = !b.empty() && b[0] == '?';
    if (priv) b.remove_prefix(1);
    std::vector<int> ps;
    int cur = 0;
    bool dig = false;
    for (char ch : b) {
      if (ch >= '0' && ch <= '9') {
        cur = cur * 10 + (ch - '0');
        dig = true;
      } else if (ch == ';') {
        ps.push_back(dig ? cur : 0);
        cur = 0;
        dig = false;
      }
    }
    if (dig || !b.empty()) ps.push_back(dig ? cur : 0);
    auto pm = [&](std::size_t i, int def) {
      return (i >= ps.size() || ps[i] == 0) ? def : ps[i];
    };
    if (priv) {
      for (int p : ps) {
        if (p == 1049) {
          alt_screen_ = (f == 'h');
          if (f == 'h') {
            ClearGrid(alt_grid_);
            row_ = col_ = 0;
          }
        } else if (p == 25)
          cursor_visible_ = (f == 'h');
      }
      return;
    }
    const int m = ps.empty() ? 0 : ps[0];
    if (f == 'r') {
      const int top = pm(0, 1) - 1;
      const int bottom = pm(1, rows_) - 1;
      if (top >= 0 && bottom < rows_ && top < bottom) {
        scroll_top_ = top;
        scroll_bottom_ = bottom;
      }
      row_ = col_ = 0;
    } else if (f == 'S') {
      auto& g = GridRef();
      const int count = std::min(pm(0, 1), scroll_bottom_ - scroll_top_ + 1);
      const auto first = g.begin() + scroll_top_;
      g.erase(first, first + count);
      g.insert(g.begin() + scroll_bottom_ - count + 1,
               static_cast<std::size_t>(count),
               std::vector<std::string>(static_cast<std::size_t>(cols_), " "));
    } else if (f == 'H' || f == 'f') {
      row_ = std::clamp(pm(0, 1) - 1, 0, rows_ - 1);
      col_ = std::clamp(pm(1, 1) - 1, 0, cols_ - 1);
    } else if (f == 'A' || f == 'B') {
      row_ = std::clamp(row_ + (f == 'A' ? -pm(0, 1) : pm(0, 1)), 0, rows_ - 1);
    } else if (f == 'C' || f == 'D') {
      col_ = std::clamp(col_ + (f == 'D' ? -pm(0, 1) : pm(0, 1)), 0, cols_ - 1);
    } else if (f == 'G') {
      col_ = std::clamp(pm(0, 1) - 1, 0, cols_ - 1);
    } else if (f == 'J') {
      auto& g = GridRef();
      if (m == 2 || m == 3)
        ClearGrid(g);
      else if (m == 0) {
        for (int c = col_; c < cols_; ++c)
          g[static_cast<std::size_t>(row_)][static_cast<std::size_t>(c)] = " ";
        for (int r = row_ + 1; r < rows_; ++r)
          std::ranges::fill(g[static_cast<std::size_t>(r)], " ");
      }
    } else if (f == 'K') {
      auto& l = GridRef()[static_cast<std::size_t>(row_)];
      const int lo = m == 0 ? col_ : 0;
      const int hi = m == 1 ? std::min(col_ + 1, cols_) : cols_;
      for (int c = lo; c < hi; ++c) l[static_cast<std::size_t>(c)] = " ";
    }
  }
  void Feed(std::string_view bytes) {
    std::string combined;
    std::string_view in = bytes;
    if (!pending_.empty()) {
      combined = pending_ + std::string{bytes};
      pending_.clear();
      in = combined;
    }
    for (std::size_t i = 0; i < in.size();) {
      const auto ch = static_cast<unsigned char>(in[i]);
      if (ch == 0x1b) {
        if (i + 1 >= in.size()) {
          pending_.assign(in.substr(i));
          break;
        }
        const char nx = in[i + 1];
        if (nx == '[') {
          std::size_t j = i + 2;
          while (j < in.size() && !(static_cast<unsigned char>(in[j]) >= 0x40 &&
                                    static_cast<unsigned char>(in[j]) <= 0x7e))
            ++j;
          if (j >= in.size()) {
            pending_.assign(in.substr(i));
            break;
          }
          HandleCsi(in.substr(i + 2, j - (i + 2)), in[j]);
          i = j + 1;
        } else if (nx == ']' || nx == '_' || nx == 'P') {
          std::size_t j = i + 2;
          bool closed = false;
          for (; j < in.size(); ++j) {
            if (nx == ']' && in[j] == '\x07') {
              osc_payloads_.emplace_back(in.substr(i + 2, j - (i + 2)));
              i = j + 1;
              closed = true;
              break;
            }
            if (in[j] == 0x1b && j + 1 < in.size() && in[j + 1] == '\\') {
              if (nx == ']')
                osc_payloads_.emplace_back(in.substr(i + 2, j - (i + 2)));
              i = j + 2;
              closed = true;
              break;
            }
          }
          if (!closed) {
            pending_.assign(in.substr(i));
            break;
          }
        } else {
          i += 2;
        }
      } else if (ch == '\r') {
        col_ = 0;
        ++i;
      } else if (ch == '\n') {
        NewLine();
        plain_stream_.push_back('\n');
        ++i;
      } else if (ch < 0x20) {
        ++i;
      } else {
        const std::size_t len = (ch & 0xE0U) == 0xC0U   ? 2U
                                : (ch & 0xF0U) == 0xE0U ? 3U
                                : (ch & 0xF8U) == 0xF0U ? 4U
                                                        : 1U;
        if (i + len > in.size()) {
          pending_.assign(in.substr(i));
          break;
        }
        const auto s = in.substr(i, len);
        const int width = join_next_ ? 0 : CellWidth(s);
        join_next_ = s == "\xE2\x80\x8D";
        if (width == 0) {
          auto& line = GridRef()[static_cast<std::size_t>(row_)];
          for (int c = std::min(col_, cols_) - 1; c >= 0; --c) {
            if (!line[static_cast<std::size_t>(c)].empty()) {
              line[static_cast<std::size_t>(c)] += s;
              break;
            }
          }
        } else {
          if (col_ + width > cols_) NewLine();
          auto& line = GridRef()[static_cast<std::size_t>(row_)];
          line[static_cast<std::size_t>(col_)] = std::string{s};
          if (width == 2 && col_ + 1 < cols_) {
            line[static_cast<std::size_t>(col_ + 1)].clear();
          }
          col_ += width;
        }
        plain_stream_.append(s);
        i += len;
      }
    }
  }
  int cols_, rows_, row_{0}, col_{0};
  int scroll_top_{0}, scroll_bottom_{rows_ - 1};
  bool alt_screen_{false}, cursor_visible_{true}, join_next_{false};
  Grid main_grid_{}, alt_grid_{};
  std::string raw_output_{}, pending_{}, plain_stream_{},
      last_editor_initial_{};
  std::vector<std::string> osc_payloads_{};
  std::vector<bool> keep_awake_history_{};
  tui::ClipboardPaste next_paste_{};
  std::optional<Result<std::string>> edit_result_{};
  std::function<void()> on_edit_{}, on_suspend_{};
  std::optional<bool> alt_screen_during_edit_{}, alt_screen_during_suspend_{};
  int notify_count_{0}, suspend_count_{0}, clipboard_reads_{0};
  std::optional<int> exit_code_{};
};

struct TuiHarness {
  struct LiveTag {};
  TempDir workspace{}, config_dir{}, data_dir{}, state_dir{}, sse_dir{};
  std::string trace_path{state_dir.Path() + "/trace.sse"};
  IsolatedProviderEnv provider_env{};
  ScopedEnv env_agent_dir{"PIKE_AGENT_DIR", std::nullopt};
  ScopedEnv env_config{"PIKE_CONFIG_DIR", config_dir.Path()};
  ScopedEnv env_data{"PIKE_DATA_DIR", data_dir.Path()};
  ScopedEnv env_state{"PIKE_STATE_DIR", state_dir.Path()};
  ScopedEnv env_clear_sse{"PIKE_MOCK_SSE", std::nullopt};
  ScopedEnv env_clear_sse_dir{"PIKE_MOCK_SSE_DIR", std::nullopt};
  std::optional<ScopedEnv> env_sse{}, env_trace{};
  VirtualTerminal vt;
  std::unique_ptr<frontend::SessionChannel> channel;
  std::unique_ptr<tui::TuiSession> session;

  explicit TuiHarness(const std::vector<std::string>& turns = {},
                      tui::TuiOptions opts = {}, int cols = 100, int rows = 30)
      : vt(cols, rows) {
    provider_env.provider.Set("mock");
    provider_env.offline.Set("1");
    if (turns.size() <= 1U) {
      const std::string p = sse_dir.Path() + "/turn-0.sse";
      WriteFile(p, turns.empty() ? sse::ChatTurn("mock reply") : turns[0]);
      env_sse.emplace("PIKE_MOCK_SSE", p);
    } else {
      sse::WriteTurns(sse_dir.Path(), turns);
      env_sse.emplace("PIKE_MOCK_SSE_DIR", sse_dir.Path());
    }
    Start(std::move(opts), cols, rows, true, "tui-spec");
  }
  TuiHarness(LiveTag, std::string_view cfg = {}, int cols = 120, int rows = 36)
      : vt(cols, rows) {
    env_trace.emplace("PIKE_TRACE", trace_path);
    if (!cfg.empty()) WriteFile(config_dir.Path() + "/config.json", cfg);
    tui::TuiOptions opts;
    opts.tui_mode = "fullscreen";
    Start(std::move(opts), cols, rows, false, "tui-live-providers");
  }
  ~TuiHarness() {
    if (session) session->Stop();
  }

  void Type(std::string_view b) { session->SendInputBytes(b); }
  void SubmitLine(std::string_view l) {
    Type(l);
    Type("\r");
  }
  template <typename Pred>
  bool WaitUntil(Pred&& p,
                 std::chrono::milliseconds t = std::chrono::seconds{5}) {
    return PumpUntil(channel->Loop(), std::forward<Pred>(p), t);
  }
  void WaitQuiescent(std::string_view needle = {},
                     std::chrono::milliseconds t = std::chrono::seconds{5}) {
    REQUIRE(WaitUntil(
        [&] {
          return channel->Snapshot().quiescent() &&
                 (needle.empty() || vt.Contains(needle));
        },
        t));
  }
  void SubmitAndWait(std::string_view l, std::string_view needle = {},
                     std::chrono::milliseconds t = std::chrono::seconds{5}) {
    SubmitLine(l);
    WaitQuiescent(needle, t);
  }
  void AddNoAuthProvider(std::string name, std::string url) {
    REQUIRE(channel->Models()
                .Providers()
                .Add({.name = std::move(name),
                      .base_url = std::move(url),
                      .protocol = ai::ProviderProtocol::kOpenAiChatCompletions,
                      .auth_mode = ai::ProviderAuthMode::kNoAuth})
                .has_value());
  }
  void RefreshCatalog(bool save = true) {
    CHECK(RunTaskSync(channel->Loop(),
                      channel->Models().Catalog().Refresh(
                          {.force_refresh = true, .save_cache = save}))
              .has_value());
  }

  struct Reopened {
    std::unique_ptr<frontend::SessionChannel> channel;
    VirtualTerminal vt;
    std::unique_ptr<tui::TuiSession> session;
    Reopened(std::unique_ptr<frontend::SessionChannel> ch,
             const tui::TuiOptions& opts, int c, int r)
        : channel(std::move(ch)),
          vt(c, r),
          session(std::make_unique<tui::TuiSession>(*channel, vt, opts, c, r)) {
      session->Start();
    }
    ~Reopened() {
      if (session) session->Stop();
    }
  };
  std::unique_ptr<Reopened> ReopenPersisted(int c, int r) {
    const std::string loc = channel->Snapshot().session_locator;
    REQUIRE_FALSE(loc.empty());
    REQUIRE(channel->Submit(session::CloseSession{}).has_value());
    tui::TuiOptions opts;
    opts.runtime.session = session::SessionOpenSpec::Open(loc);
    Apply(opts, true, "");
    auto o = frontend::SessionChannel::Open(opts.runtime);
    REQUIRE(o.has_value());
    return std::make_unique<Reopened>(std::move(*o), opts, c, r);
  }

 private:
  void Apply(tui::TuiOptions& o, bool offline, std::string_view def) {
    if (!def.empty() &&
        o.runtime.session.mode == session::SessionOpenSpec::Mode::kNew &&
        o.runtime.session.name.empty() && o.runtime.session.session_arg.empty())
      o.runtime.session = session::SessionOpenSpec::New(std::string{def});
    if (o.runtime.session.cwd.empty()) o.runtime.session.cwd = workspace.Path();
    if (o.runtime.resources.cwd.empty())
      o.runtime.resources.cwd = workspace.Path();
    if (o.runtime.resources.config_dir.empty())
      o.runtime.resources.config_dir = config_dir.Path();
    o.runtime.resources.project_trust_override = true;
    o.runtime.resources.has_ui = true;
    o.runtime.tools.no_mcp = true;
    o.runtime.offline = offline;
    o.runtime.background_tasks_enabled = true;
  }
  void Start(tui::TuiOptions o, int c, int r, bool off, std::string_view def) {
    Apply(o, off, def);
    auto opened = frontend::SessionChannel::Open(o.runtime);
    REQUIRE(opened.has_value());
    channel = std::move(*opened);
    session = std::make_unique<tui::TuiSession>(*channel, vt, o, c, r);
    session->Start();
  }
};

}  // namespace pike::test
