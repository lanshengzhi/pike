#include "pike/ai/MockAdapter.hpp"

#include "pike/ai/OpenAiStreamDecoder.hpp"
#include "pike/ai/SseParser.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <glaze/glaze.hpp>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string_view>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <variant>

namespace pike::ai {

// Deterministic request capture for the CLI E2E seam: each Stream() call
// writes request-<n>.json so tests can verify thinking levels, cache
// retention, multimodal content blocks, opaque signatures, and tool feedback
// across turns offline (ADR-0011).
//
// Named (not anonymous): glaze's reflection instantiates cross-TU templates
// over these types, which requires linkage.
namespace mock_capture {

struct CaptureToolCall {
  std::string id{};
  std::string name{};
  std::string arguments{};
};

struct CaptureContentBlock {
  std::string type{};
  std::optional<std::string> text{};
  std::optional<std::string> signature{};
  std::optional<std::string> mime_type{};
  std::optional<std::string> data{};
};

struct CaptureAssistantBlock {
  std::string type{};
  std::optional<std::string> text{};
  std::optional<std::string> thinking{};
  std::optional<std::string> signature{};
  std::optional<std::string> id{};
  std::optional<std::string> name{};
  std::optional<std::string> input_json{};
};

struct CaptureMessage {
  std::string role{};
  std::string content{};
  std::string tool_use_id{};
  std::string tool_call_id{};
  std::vector<CaptureToolCall> tool_calls{};
  std::vector<CaptureContentBlock> content_blocks{};
  std::vector<CaptureAssistantBlock> blocks{};
};

struct CaptureRequest {
  std::string model{};
  std::string system{};
  std::string thinking{};
  std::optional<std::string> cache_retention{};
  std::vector<std::string> tools{};
  std::vector<CaptureMessage> messages{};
};

}  // namespace mock_capture

namespace {

using namespace mock_capture;

Result<std::string> ReadFile(const char* path) {
  std::FILE* f = std::fopen(path, "rb");
  if (f == nullptr) {
    return Fail(ErrorCode::kIoError,
                std::string{"Failed to open mock SSE fixture: "} + path);
  }
  std::string content;
  char buf[4096];
  while (const std::size_t n = std::fread(buf, 1, sizeof(buf), f)) {
    content.append(buf, n);
    if (n < sizeof(buf)) {
      break;
    }
  }
  const bool read_error = std::ferror(f) != 0;
  std::fclose(f);
  if (read_error) {
    return Fail(ErrorCode::kIoError,
                std::string{"Failed to read mock SSE fixture: "} + path);
  }
  return content;
}

// Replays recorded SSE bytes through the real incremental parser (1-byte
// feeds dogfood the chunk-boundary invariance) and the format's decoder.
// Returns the emitted-event count, or the decoder's terminal error with
// partial_output_emitted upgraded when output preceded it.
template <typename Decoder>
Result<std::size_t> ReplayRecordedSse(
    const std::string& bytes, const ProviderAdapter::EventCallback& on_event) {
  std::size_t emitted = 0;
  std::optional<Error> decode_error;
  Decoder decoder{[&on_event, &emitted](const StreamEvent& ev) {
    ++emitted;
    on_event(ev);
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
    parser.Feed(std::string_view{bytes.data() + i, 1});
  }
  if (!decode_error.has_value()) {
    parser.Complete();
  }
  if (decode_error.has_value()) {
    if (emitted > 0 && !decode_error->partial_output_emitted) {
      decode_error->partial_output_emitted = true;
    }
    return std::unexpected(*decode_error);
  }
  return emitted;
}

std::string_view CaptureRoleName(MessageRole role) {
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

CaptureMessage BuildCaptureMessage(const ModelMessage& message) {
  CaptureMessage wire{
      .role = std::string{CaptureRoleName(message.role)},
      .content = message.content,
      .tool_use_id = message.tool_use_id,
      .tool_call_id = message.tool_call_id,
  };
  wire.tool_calls.reserve(message.tool_calls.size());
  for (const ToolCallRef& call : message.tool_calls) {
    wire.tool_calls.push_back(CaptureToolCall{
        .id = call.id, .name = call.name, .arguments = call.arguments});
  }
  wire.content_blocks.reserve(message.content_blocks.size());
  for (const ContentBlock& block : message.content_blocks) {
    std::visit(
        [&wire](const auto& item) {
          using T = std::decay_t<decltype(item)>;
          if constexpr (std::is_same_v<T, TextBlock>) {
            CaptureContentBlock entry{.type = "text", .text = item.text};
            if (!item.signature.empty()) {
              entry.signature = item.signature;
            }
            wire.content_blocks.push_back(std::move(entry));
          } else if constexpr (std::is_same_v<T, ImageBlock>) {
            wire.content_blocks.push_back(CaptureContentBlock{
                .type = "image",
                .mime_type = item.mime_type,
                .data = item.data,
            });
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled content block");
          }
        },
        block);
  }
  wire.blocks.reserve(message.blocks.size());
  for (const AssistantBlock& block : message.blocks) {
    std::visit(
        [&wire](const auto& item) {
          using T = std::decay_t<decltype(item)>;
          if constexpr (std::is_same_v<T, TextBlock>) {
            CaptureAssistantBlock entry{.type = "text", .text = item.text};
            if (!item.signature.empty()) {
              entry.signature = item.signature;
            }
            wire.blocks.push_back(std::move(entry));
          } else if constexpr (std::is_same_v<T, ThinkingBlock>) {
            CaptureAssistantBlock entry{.type = "thinking",
                                        .thinking = item.thinking};
            if (!item.signature.empty()) {
              entry.signature = item.signature;
            }
            wire.blocks.push_back(std::move(entry));
          } else if constexpr (std::is_same_v<T, ToolUseBlock>) {
            wire.blocks.push_back(CaptureAssistantBlock{
                .type = "tool_use",
                .id = item.id,
                .name = item.name,
                .input_json = item.input_json,
            });
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled assistant block");
          }
        },
        block);
  }
  return wire;
}

Result<void> WriteRequestCapture(const std::string& dir, std::size_t index,
                                 const InferenceRequest& request) {
  CaptureRequest capture;
  capture.model = request.model;
  capture.system = request.system;
  capture.thinking = std::string{ThinkingLevelName(request.thinking)};
  if (request.cache_retention.has_value()) {
    capture.cache_retention =
        std::string{CacheRetentionName(*request.cache_retention)};
  }
  capture.tools.reserve(request.tools.size());
  for (const ToolSchema& tool : request.tools) {
    capture.tools.push_back(tool.name);
  }
  capture.messages.reserve(request.messages.size());
  for (const ModelMessage& message : request.messages) {
    capture.messages.push_back(BuildCaptureMessage(message));
  }

  std::string text;
  if (const auto ec = glz::write_json(capture, text)) {
    return Fail(ErrorCode::kInternal,
                "Failed to encode mock request capture: " +
                    glz::format_error(ec, text));
  }
  const std::string path = dir + "/request-" + std::to_string(index) + ".json";
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (f == nullptr) {
    return Fail(ErrorCode::kIoError,
                std::string{"Failed to open mock request capture: "} + path);
  }
  const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
  const bool close_ok = std::fclose(f) == 0;
  if (!ok || !close_ok) {
    return Fail(ErrorCode::kIoError,
                std::string{"Failed to write mock request capture: "} + path);
  }
  return Ok();
}

}  // namespace

MockAdapter::MockAdapter(MockScript script) : script_(std::move(script)) {
  if (const char* dir = std::getenv("PIKE_MOCK_CAPTURE_DIR");
      dir != nullptr && dir[0] != '\0') {
    capture_dir_ = dir;
  }
}

const std::vector<InferenceRequest>& MockAdapter::Requests() const noexcept {
  return requests_;
}

bool MockAdapter::Cancel(pike::OpId op) {
  if (!active_op_.has_value() || *active_op_ != op) {
    return false;
  }
  cancel_requested_ = true;
  return true;
}

bool MockAdapter::CancelActive() {
  cancel_requested_ = true;
  return true;
}

Result<void> MockAdapter::ValidateModel(std::string_view model) const {
  if (script_.models.empty() || model.empty()) {
    return Ok();
  }
  for (const ModelInfo& info : script_.models) {
    if (info.id == model) {
      return Ok();
    }
  }
  return Fail(ErrorCode::kNotFound,
              "mock model '" + std::string{model} + "' not found");
}

Result<void> MockAdapter::SelectModel(std::string_view model) {
  return ValidateModel(model);
}

std::optional<ModelInfo> MockAdapter::ResolveModel(
    std::string_view model) const {
  if (script_.models.empty()) {
    return std::nullopt;
  }
  if (model.empty()) {
    return script_.models.front();
  }
  for (const ModelInfo& info : script_.models) {
    if (info.id == model) {
      return info;
    }
  }
  return std::nullopt;
}

std::vector<ModelInfo> MockAdapter::CatalogModels() const {
  return script_.models;
}

Result<pike::OpId> MockAdapter::StartStream(const InferenceRequest& request,
                                            EventCallback on_event,
                                            CompletionCallback on_complete) {
  const std::size_t request_index = requests_.size();
  if (!capture_dir_.empty()) {
    PIKE_TRY(WriteRequestCapture(capture_dir_, request_index, request));
  }
  requests_.push_back(request);

  const pike::OpId op = next_op_id_++;
  active_op_ = op;
  Result<void> result;
  if (!script_.turns.empty()) {
    if (next_turn_ >= script_.turns.size()) {
      result = Fail(ErrorCode::kInternal,
                    "mock script exhausted: every scripted turn was consumed");
    } else {
      const MockTurn& turn = script_.turns[next_turn_++];
      result = StreamOne(turn, on_event);
    }
  } else {
    // Single-turn script described by the flat fields.
    MockTurn turn{.sse_replay = script_.sse_replay,
                  .events = script_.events,
                  .terminal_error = script_.terminal_error};
    result = StreamOne(turn, on_event);
  }
  active_op_.reset();
  cancel_requested_ = false;
  if (on_complete) {
    on_complete(std::move(result));
  }
  return op;
}

Result<void> MockAdapter::StreamOne(const MockTurn& turn,
                                    EventCallback& on_event) {
  std::size_t emitted = 0;
  if (cancel_requested_) {
    return Fail(ErrorCode::kCancelled, "mock stream cancelled");
  }

  if (!turn.sse_replay.empty()) {
    const Result<std::size_t> replayed =
        ReplayRecordedSse<OpenAiStreamDecoder>(turn.sse_replay, on_event);
    PIKE_TRY(replayed);
    emitted = *replayed;
  } else {
    for (const StreamEvent& ev : turn.events) {
      if (cancel_requested_) {
        return Fail(ErrorCode::kCancelled, "mock stream cancelled");
      }
      ++emitted;
      on_event(ev);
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

namespace {

void ParseMockModalities(const glz::generic::object_t& obj, ModelInfo& info) {
  const auto it = obj.find("input_modalities");
  if (it == obj.end() || !it->second.is_array()) {
    return;
  }
  info.input_modalities.clear();
  for (const glz::generic& mod : it->second.get_array()) {
    if (!mod.is_string()) continue;
    if (const auto parsed_mod = ParseInputModality(mod.get<std::string>());
        parsed_mod.has_value()) {
      info.input_modalities.push_back(*parsed_mod);
    }
  }
  if (info.input_modalities.empty()) {
    info.input_modalities.push_back(InputModality::kText);
  }
}

void ParseMockReasoningLevels(const glz::generic::object_t& obj,
                              ModelInfo& info) {
  if (auto it = obj.find("reasoning_levels");
      it != obj.end() && it->second.is_array()) {
    for (const glz::generic& lvl : it->second.get_array()) {
      if (!lvl.is_string()) continue;
      const auto parsed_lvl = ParseThinkingLevel(lvl.get<std::string>());
      if (!parsed_lvl.has_value() || *parsed_lvl == ThinkingLevel::kOff) {
        continue;
      }
      info.reasoning_levels.push_back(*parsed_lvl);
      if (static_cast<std::uint8_t>(*parsed_lvl) >
          static_cast<std::uint8_t>(info.thinking.max_level)) {
        info.thinking.max_level = *parsed_lvl;
      }
    }
  }
  if (auto it = obj.find("reasoning");
      it != obj.end() && it->second.is_boolean() && it->second.get<bool>() &&
      info.reasoning_levels.empty()) {
    info.reasoning_levels = {ThinkingLevel::kMinimal, ThinkingLevel::kLow,
                             ThinkingLevel::kMedium,  ThinkingLevel::kHigh,
                             ThinkingLevel::kXHigh,   ThinkingLevel::kMax};
    info.thinking.max_level = ThinkingLevel::kMax;
  }
}

std::optional<ModelInfo> ParseSingleMockModel(const glz::generic& item) {
  if (!item.is_object()) {
    return std::nullopt;
  }
  const auto& obj = item.get_object();
  ModelInfo info;
  if (auto it = obj.find("id"); it != obj.end() && it->second.is_string()) {
    info.id = it->second.get<std::string>();
  }
  if (info.id.empty()) {
    return std::nullopt;
  }
  if (auto it = obj.find("name"); it != obj.end() && it->second.is_string()) {
    info.name = it->second.get<std::string>();
  } else {
    info.name = info.id;
  }
  if (auto it = obj.find("provider");
      it != obj.end() && it->second.is_string()) {
    info.provider = it->second.get<std::string>();
  } else {
    info.provider = "mock";
  }
  if (auto it = obj.find("context_window");
      it != obj.end() && it->second.is_number()) {
    info.context_window = static_cast<std::int64_t>(it->second.get<double>());
  }
  if (auto it = obj.find("max_output_tokens");
      it != obj.end() && it->second.is_number()) {
    info.max_output_tokens =
        static_cast<std::int64_t>(it->second.get<double>());
  }
  ParseMockModalities(obj, info);
  ParseMockReasoningLevels(obj, info);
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
  glz::generic parsed{};
  if (const auto ec = glz::read_json(parsed, json_text);
      ec || !parsed.is_array()) {
    return Fail(ErrorCode::kInvalidArgument,
                "PIKE_MOCK_MODELS must be a JSON array of model entries");
  }
  std::vector<ModelInfo> out;
  for (const glz::generic& item : parsed.get_array()) {
    if (auto model = ParseSingleMockModel(item); model.has_value()) {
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
    // One recorded .sse fixture per model turn: turn-0.sse, turn-1.sse, ...
    // Discovery stops at the first missing index, so gaps are not allowed.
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
      // A scripted error terminates the final turn so earlier turns replay
      // their full tool loops first.
      script.turns.back().terminal_error = parsed_error;
    }
    return script;
  }

  if (parsed_error.has_value()) {
    script.terminal_error = parsed_error;
  } else {
    // Deterministic canned greeting so bare `PIKE_PROVIDER=mock pike --print`
    // works offline with no fixture.
    script.events = {TextDelta{.text = "Hello from the pike mock adapter."},
                     StreamFinished{.reason = FinishReason::kStop}};
  }

  if (single_fixture != nullptr) {
    PIKE_ASSIGN_OR_RETURN(script.sse_replay, ReadFile(single_fixture));
  }

  return script;
}

}  // namespace pike::ai
