#include "InternalProviderAdapter.hpp"
#include "OpenAiStreamDecoder.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/SseParser.hpp"
#include "pike/support/UniqueFd.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string_view>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <variant>

namespace pike::ai {
namespace {

Result<std::string> ReadFile(const char* path) {
  auto content = pike::ReadFileToString(path);
  if (!content.has_value()) {
    return Fail(ErrorCode::kIoError,
                std::string{"Failed to read mock SSE fixture: "} + path + ": " +
                    content.error().message);
  }
  return content;
}

template <typename Decoder, typename AlivePred>
Result<std::size_t> ReplayRecordedSse(
    const std::string& bytes, const detail::StreamEventCallback& on_event,
    const AlivePred& is_alive) {
  std::size_t emitted = 0;
  std::optional<Error> decode_error;
  Decoder decoder{
      [&on_event, &emitted, &decode_error, &is_alive](const StreamEvent& ev) {
        if (decode_error.has_value()) {
          return;
        }
        ++emitted;
        if (on_event) {
          on_event(ev);
        }
        if (!is_alive()) {
          decode_error = pike::MakeError(ErrorCode::kCancelled,
                                         "mock runtime destroyed during stream")
                             .WithPartialOutputEmitted(true);
        }
      }};
  SseParser parser{[&decoder, &decode_error](const SseParser::Event& ev) {
    if (decode_error.has_value()) {
      return;
    }
    if (const auto st = decoder.FeedSseEvent(ev); !st.has_value()) {
      decode_error = st.error();
    }
  }};

  for (std::size_t i = 0; i < bytes.size() && !decode_error.has_value(); ++i) {
    if (!parser.Feed(std::string_view{bytes.data() + i, 1})) {
      decode_error = parser.status().error();
      break;
    }
  }
  if (!decode_error.has_value()) {
    if (!parser.Complete()) {
      decode_error = parser.status().error();
    }
  }
  if (decode_error.has_value()) {
    if (emitted > 0 && !decode_error->partial_output_emitted) {
      decode_error->partial_output_emitted = true;
    }
    return std::unexpected(*decode_error);
  }
  return emitted;
}

std::string_view CaptureRoleName(MessageRole role) noexcept {
  switch (role) {
    case MessageRole::kSystem:
      return "system";
    case MessageRole::kUser:
      return "user";
    case MessageRole::kAssistant:
      return "assistant";
    case MessageRole::kTool:
      return "tool";
  }
  return "user";
}

// Deterministic request capture for the CLI E2E seam: each Stream() call
// writes request-<n>.json directly into yyjson's arena without intermediate
// mirror structs (ADR-0001, ADR-0013).
Result<void> WriteRequestCapture(const std::string& dir, std::size_t index,
                                 const InferenceRequest& request) {
  const std::string_view retention =
      CacheRetentionName(request.cache.retention);
  pike::json::Writer w;
  w.BeginObject();
  w.Field("model", request.model);
  w.Field("system", request.system);
  w.Field("thinking", ThinkingLevelName(request.thinking));
  w.Field("session_id", request.session_id);
  w.Field("cache_retention", retention);
  w.BeginObject("cache");
  w.Field("retention", retention);
  w.Field("cache_system", request.cache.cache_system);
  w.Field("cache_tools", request.cache.cache_tools);
  w.BeginArray("message_breakpoints");
  for (const std::size_t bp : request.cache.message_breakpoints) {
    w.Elem(bp);
  }
  w.EndArray();
  w.Field("routing_key", request.cache.routing_key);
  w.EndObject();
  w.BeginArray("tools");
  for (const ToolSchema& tool : request.tools) {
    w.Elem(tool.name);
  }
  w.EndArray();
  w.BeginArray("messages");
  for (const ModelMessage& msg : request.messages) {
    w.BeginObject();
    w.Field("role", CaptureRoleName(msg.role));
    w.Field("content", msg.content);
    w.Field("tool_call_id", msg.tool_call_id);
    w.BeginArray("content_blocks");
    for (const ContentBlock& block : msg.content_blocks) {
      w.BeginObject();
      std::visit(pike::Overloaded{
                     [&](const TextBlock& t) {
                       w.Field("type", "text");
                       w.Field("text", t.text);
                       if (!t.signature.empty()) {
                         w.Field("signature", t.signature);
                       }
                     },
                     [&](const ImageBlock& img) {
                       w.Field("type", "image");
                       w.Field("mime_type", img.mime_type);
                       w.Field("data", img.data);
                     },
                 },
                 block);
      w.EndObject();
    }
    w.EndArray();
    w.BeginArray("blocks");
    for (const AssistantBlock& block : msg.blocks) {
      w.BeginObject();
      std::visit(pike::Overloaded{
                     [&](const TextBlock& t) {
                       w.Field("type", "text");
                       w.Field("text", t.text);
                       if (!t.signature.empty()) {
                         w.Field("signature", t.signature);
                       }
                     },
                     [&](const ThinkingBlock& th) {
                       w.Field("type", "thinking");
                       w.Field("thinking", th.thinking);
                       if (!th.signature.empty()) {
                         w.Field("signature", th.signature);
                       }
                     },
                     [&](const ToolUseBlock& tu) {
                       w.Field("type", "tool_use");
                       w.Field("id", tu.id);
                       w.Field("name", tu.name);
                       w.Field("input_json", tu.input_json);
                     },
                 },
                 block);
      w.EndObject();
    }
    w.EndArray();
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();

  const std::string text = w.Finish();
  if (text.empty()) {
    return Fail(ErrorCode::kInternal, "Failed to encode mock request capture");
  }
  const std::string path = dir + "/request-" + std::to_string(index) + ".json";
  pike::UniqueFile f = pike::OpenFile(path.c_str(), "wb");
  if (f == nullptr) {
    return Fail(ErrorCode::kIoError,
                std::string{"Failed to open mock request capture: "} + path);
  }
  const bool ok =
      std::fwrite(text.data(), 1, text.size(), f.get()) == text.size();
  const bool close_ok = pike::CloseFile(f) == 0;
  if (!ok || !close_ok) {
    return Fail(ErrorCode::kIoError,
                std::string{"Failed to write mock request capture: "} + path);
  }
  return Ok();
}

}  // namespace

MockTurn MockTurn::Text(std::string text, FinishReason reason) {
  MockTurn turn{};
  if (!text.empty()) {
    turn.events.push_back(TextDelta{.text = std::move(text)});
  }
  turn.events.push_back(StreamFinished{.reason = reason});
  return turn;
}

MockTurn MockTurn::ToolCall(std::string id, std::string name,
                            std::string arguments, std::string leading_text) {
  MockTurn turn{};
  if (!leading_text.empty()) {
    turn.events.push_back(TextDelta{.text = std::move(leading_text)});
  }
  turn.events.push_back(ai::ToolCall{
      .index = 0,
      .id = std::move(id),
      .name = std::move(name),
      .arguments = std::move(arguments),
  });
  turn.events.push_back(StreamFinished{.reason = FinishReason::kToolCalls});
  return turn;
}

MockTurn MockTurn::Fail(pike::Error error) {
  return MockTurn{.terminal_error = std::move(error)};
}

MockTurn MockTurn::Fail(pike::ErrorCode code, std::string message) {
  return MockTurn{.terminal_error = pike::MakeError(code, std::move(message))};
}

MockTurn MockTurn::Sse(std::string sse_replay_bytes) {
  return MockTurn{.sse_replay = std::move(sse_replay_bytes)};
}

namespace detail {
namespace {

class InternalMockAdapterImpl final : public InternalMockAdapter {
 public:
  explicit InternalMockAdapterImpl(MockScript script)
      : script_(std::move(script)) {
    if (const char* dir = std::getenv("PIKE_MOCK_CAPTURE_DIR");
        dir != nullptr && dir[0] != '\0') {
      capture_dir_ = dir;
    }
  }

  ~InternalMockAdapterImpl() override {
    lifetime_.Invalidate();
    auto hooks = std::move(active_hooks_);
    active_hooks_.clear();
    for (auto& [_, state] : hooks) {
      CancelHookState(state);
    }
  }

  InternalMockAdapterImpl(const InternalMockAdapterImpl&) = delete;
  InternalMockAdapterImpl& operator=(const InternalMockAdapterImpl&) = delete;
  InternalMockAdapterImpl(InternalMockAdapterImpl&&) = delete;
  InternalMockAdapterImpl& operator=(InternalMockAdapterImpl&&) = delete;

  pike::Result<pike::OpId> StartStream(
      const InferenceRequest& request, StreamEventCallback on_event,
      StreamCompletionCallback on_complete) override {
    const std::size_t request_index = requests_.size();
    if (!capture_dir_.empty()) {
      PIKE_TRY(WriteRequestCapture(capture_dir_, request_index, request));
    }
    requests_.push_back(request);

    const pike::OpId op = next_op_id_++;
    if (script_.hook) {
      auto state = std::make_shared<HookStreamState>();
      state->op = op;
      state->on_event = std::move(on_event);
      state->on_complete = std::move(on_complete);
      active_hooks_.emplace(op, state);

      const auto weak = lifetime_.Weak();
      auto emit_fn = [state](const StreamEvent& ev) {
        if (state->completed) {
          return;
        }
        state->emitted_any = true;
        auto cb = state->on_event;
        if (cb) {
          cb(ev);
        }
      };
      auto finish_fn = [weak, state](pike::Status st) {
        if (state->completed) {
          return;
        }
        state->completed = true;
        if (!st.has_value() && state->emitted_any &&
            !st.error().partial_output_emitted) {
          st.error().partial_output_emitted = true;
        }
        if (auto* self = weak.Get()) {
          self->active_hooks_.erase(state->op);
        }
        state->cancel_cb = {};
        state->on_event = {};
        auto done = std::move(state->on_complete);
        if (done) {
          done(std::move(st));
        }
      };
      auto replay_fn = [weak, state, emit_fn, finish_fn]() {
        if (state->completed) {
          return;
        }
        auto* self = weak.Get();
        if (self == nullptr) {
          finish_fn(pike::Fail(ErrorCode::kCancelled,
                               "mock runtime destroyed during replay"));
          return;
        }
        StreamEventCallback cb = emit_fn;
        pike::Status st = self->PlayNextScriptedTurn(cb);
        finish_fn(std::move(st));
      };

      MockStreamControl control{
          .emit = std::move(emit_fn),
          .finish = std::move(finish_fn),
          .turn_index = request_index,
          .replay_scripted = std::move(replay_fn),
      };
      auto hook_copy = script_.hook;
      MockCancelCallback cancel_cb = hook_copy(request, std::move(control));
      if (!state->completed) {
        state->cancel_cb = std::move(cancel_cb);
      }
      return op;
    }

    const auto weak = lifetime_.Weak();
    active_sync_op_ = op;
    cancel_requested_ = false;
    pike::Status result = PlayNextScriptedTurn(on_event);
    if (weak.Alive()) {
      active_sync_op_.reset();
      cancel_requested_ = false;
    }
    if (on_complete) {
      on_complete(std::move(result));
    }
    return op;
  }

  bool Cancel(pike::OpId op) override {
    if (const auto it = active_hooks_.find(op); it != active_hooks_.end()) {
      auto state = std::move(it->second);
      active_hooks_.erase(it);
      return CancelHookState(state);
    }
    if (active_sync_op_.has_value() && *active_sync_op_ == op) {
      cancel_requested_ = true;
      return true;
    }
    return false;
  }

  std::span<const InferenceRequest> RecordedRequests() const noexcept override {
    return requests_;
  }

  const std::vector<ModelInfo>& Models() const noexcept override {
    return script_.models;
  }

 private:
  struct HookStreamState {
    pike::OpId op{0};
    StreamEventCallback on_event{};
    StreamCompletionCallback on_complete{};
    MockCancelCallback cancel_cb{};
    bool emitted_any{false};
    bool completed{false};
  };

  static bool CancelHookState(const std::shared_ptr<HookStreamState>& state) {
    if (state == nullptr || state->completed) {
      return false;
    }
    if (auto cancel_cb = std::move(state->cancel_cb)) {
      cancel_cb();
    }
    if (!state->completed) {
      state->completed = true;
      state->on_event = {};
      auto done = std::move(state->on_complete);
      if (done) {
        done(pike::Fail(ErrorCode::kCancelled, "mock stream cancelled")
                 .WithPartialOutputEmitted(state->emitted_any));
      }
    }
    return true;
  }

  pike::Status PlayNextScriptedTurn(StreamEventCallback& on_event) {
    if (!script_.turns.empty()) {
      if (next_turn_ >= script_.turns.size()) {
        return Fail(ErrorCode::kInternal,
                    "mock script exhausted: every scripted turn was consumed");
      }
      // Copy the turn onto the stack so destroying the runtime/adapter inside
      // synchronous `on_event` does not invalidate `turn` before we observe
      // `!weak.Alive()`.
      const MockTurn turn = script_.turns[next_turn_++];
      return StreamOne(turn, on_event);
    }
    const MockTurn turn{
        .sse_replay = script_.sse_replay,
        .events = script_.events,
        .terminal_error = script_.terminal_error,
    };
    return StreamOne(turn, on_event);
  }

  pike::Status StreamOne(const MockTurn& turn, StreamEventCallback& on_event) {
    const auto weak = lifetime_.Weak();
    std::size_t emitted = 0;
    if (cancel_requested_) {
      return Fail(ErrorCode::kCancelled, "mock stream cancelled");
    }

    if (!turn.sse_replay.empty()) {
      const Result<std::size_t> replayed =
          ReplayRecordedSse<OpenAiStreamDecoder>(
              turn.sse_replay, on_event,
              [weak]() noexcept { return weak.Alive(); });
      PIKE_TRY(replayed);
      emitted = *replayed;
    } else {
      for (const StreamEvent& ev : turn.events) {
        if (!weak.Alive()) {
          return Fail(ErrorCode::kCancelled,
                      "mock runtime destroyed during stream")
              .WithPartialOutputEmitted(emitted > 0);
        }
        if (cancel_requested_) {
          return Fail(ErrorCode::kCancelled, "mock stream cancelled")
              .WithPartialOutputEmitted(emitted > 0);
        }
        ++emitted;
        if (on_event) {
          on_event(ev);
        }
        if (!weak.Alive()) {
          return Fail(ErrorCode::kCancelled,
                      "mock runtime destroyed during stream")
              .WithPartialOutputEmitted(true);
        }
      }
    }

    if (turn.terminal_error.has_value()) {
      Error err = *turn.terminal_error;
      if (emitted > 0) {
        err.partial_output_emitted = true;
      }
      return std::unexpected(std::move(err));
    }
    return Ok();
  }

  MockScript script_;
  std::size_t next_turn_{0};
  std::vector<InferenceRequest> requests_{};
  std::string capture_dir_{};
  pike::OpId next_op_id_{1};
  std::optional<pike::OpId> active_sync_op_{};
  bool cancel_requested_{false};
  std::unordered_map<pike::OpId, std::shared_ptr<HookStreamState>>
      active_hooks_{};
  pike::LifetimeOwner<InternalMockAdapterImpl> lifetime_{this};
};

}  // namespace

std::unique_ptr<InternalMockAdapter> CreateInternalMockAdapter(
    MockScript script) {
  return std::make_unique<InternalMockAdapterImpl>(std::move(script));
}

}  // namespace detail

namespace {

void ParseMockModalities(pike::json::View obj, ModelInfo& info) {
  const pike::json::View arr = obj.Find("input_modalities");
  if (!arr.IsArray()) {
    return;
  }
  info.input_modalities.clear();
  for (auto it = arr.ArrayIter(); it.Next();) {
    const auto mod = it.Value().AsString();
    if (!mod.has_value()) continue;
    if (const auto parsed_mod = ParseInputModality(*mod);
        parsed_mod.has_value()) {
      info.input_modalities.push_back(*parsed_mod);
    }
  }
  if (info.input_modalities.empty()) {
    info.input_modalities.push_back(InputModality::kText);
  }
}

void ParseMockReasoningLevels(pike::json::View obj, ModelInfo& info) {
  if (const pike::json::View arr = obj.Find("reasoning_levels");
      arr.IsArray()) {
    for (auto it = arr.ArrayIter(); it.Next();) {
      const auto lvl = it.Value().AsString();
      if (!lvl.has_value()) continue;
      const auto parsed_lvl = ParseThinkingLevel(*lvl);
      if (!parsed_lvl.has_value() || *parsed_lvl == ThinkingLevel::kOff) {
        continue;
      }
      info.reasoning_levels.push_back(*parsed_lvl);
    }
  }
  if (const auto reasoning = obj.GetBool("reasoning");
      reasoning.has_value() && *reasoning && info.reasoning_levels.empty()) {
    info.reasoning_levels = ThinkingLevelsUpTo(ThinkingLevel::kMax);
  }
}

std::optional<ModelInfo> ParseSingleMockModel(pike::json::View item) {
  if (!item.IsObject()) {
    return std::nullopt;
  }
  ModelInfo info;
  if (const auto id = item.GetString("id"); id.has_value()) {
    info.id = std::string{*id};
  }
  if (info.id.empty()) {
    return std::nullopt;
  }
  if (const auto name = item.GetString("name"); name.has_value()) {
    info.name = std::string{*name};
  } else {
    info.name = info.id;
  }
  if (const auto provider = item.GetString("provider"); provider.has_value()) {
    info.provider = std::string{*provider};
  } else {
    info.provider = "mock";
  }
  if (const pike::json::View cw = item.Find("context_window"); cw) {
    if (const auto i = cw.AsInt64(); i.has_value()) {
      info.context_window = *i;
    } else if (const auto d = cw.AsDouble();
               d.has_value() && std::isfinite(*d)) {
      info.context_window = static_cast<std::int64_t>(*d);
    }
  }
  if (const pike::json::View mo = item.Find("max_output_tokens"); mo) {
    if (const auto i = mo.AsInt64(); i.has_value()) {
      info.max_output_tokens = *i;
    } else if (const auto d = mo.AsDouble();
               d.has_value() && std::isfinite(*d)) {
      info.max_output_tokens = static_cast<std::int64_t>(*d);
    }
  }
  ParseMockModalities(item, info);
  ParseMockReasoningLevels(item, info);
  return info;
}

Result<std::vector<ModelInfo>> ParseMockModelsFromEnv() {
  const char* raw = std::getenv("PIKE_MOCK_MODELS");
  if (raw == nullptr || raw[0] == '\0') {
    return std::vector<ModelInfo>{};
  }
  std::string json_text{raw};
  const std::size_t first_non_ws = json_text.find_first_not_of(" \t\r\n");
  if (first_non_ws != std::string::npos && json_text[first_non_ws] != '[') {
    PIKE_ASSIGN_OR_RETURN(json_text, ReadFile(raw));
  }
  const auto parsed = pike::json::ParseDoc(json_text);
  if (!parsed.has_value() || !parsed->Root().IsArray()) {
    return Fail(ErrorCode::kInvalidArgument,
                "PIKE_MOCK_MODELS must be a JSON array of model entries");
  }
  std::vector<ModelInfo> out;
  for (auto it = parsed->Root().ArrayIter(); it.Next();) {
    if (auto model = ParseSingleMockModel(it.Value()); model.has_value()) {
      out.push_back(std::move(*model));
    }
  }
  return out;
}

}  // namespace

Result<MockScript> MockScriptFromEnv() {
  MockScript script;
  PIKE_ASSIGN_OR_RETURN(script.models, ParseMockModelsFromEnv());

  std::optional<Error> parsed_error;
  if (const char* error_spec = std::getenv("PIKE_MOCK_ERROR");
      error_spec != nullptr) {
    const std::string_view spec{error_spec};
    const auto sep = spec.find(':');
    const std::string_view name = spec.substr(0, sep);
    std::string message = sep == std::string_view::npos
                              ? std::string{"mock adapter scripted failure"}
                              : std::string{spec.substr(sep + 1)};
    const ErrorCode code = pike::ErrorCodeFromName(name);
    if (code == ErrorCode::kUnknown) {
      return Fail(ErrorCode::kInvalidArgument,
                  std::string{"Unknown PIKE_MOCK_ERROR code name: '"} +
                      std::string{name} + "'");
    }
    parsed_error =
        MakeError(code, message.empty() ? "mock adapter scripted failure"
                                        : std::move(message));
  }

  const char* turn_dir = std::getenv("PIKE_MOCK_SSE_DIR");
  const char* single_fixture = std::getenv("PIKE_MOCK_SSE");
  if (turn_dir != nullptr && single_fixture != nullptr) {
    return Fail(ErrorCode::kInvalidArgument,
                "PIKE_MOCK_SSE and PIKE_MOCK_SSE_DIR are mutually exclusive");
  }

  if (turn_dir != nullptr) {
    for (std::size_t index = 0;; ++index) {
      const std::string path =
          std::string{turn_dir} + "/turn-" + std::to_string(index) + ".sse";
      if (::access(path.c_str(), R_OK) != 0) {
        break;
      }
      PIKE_ASSIGN_OR_RETURN(std::string bytes, ReadFile(path.c_str()));
      script.turns.push_back(MockTurn{.sse_replay = std::move(bytes)});
    }
    if (script.turns.empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  std::string{"PIKE_MOCK_SSE_DIR '"} + turn_dir +
                      "' contains no turn-0.sse fixture");
    }
    if (parsed_error.has_value()) {
      script.turns.back().terminal_error = parsed_error;
    }
    return script;
  }

  if (parsed_error.has_value()) {
    script.terminal_error = parsed_error;
  } else {
    script.events = {TextDelta{.text = "Hello from the pike mock adapter."},
                     StreamFinished{.reason = FinishReason::kStop}};
  }

  if (single_fixture != nullptr) {
    PIKE_ASSIGN_OR_RETURN(script.sse_replay, ReadFile(single_fixture));
  }

  return script;
}

}  // namespace pike::ai
