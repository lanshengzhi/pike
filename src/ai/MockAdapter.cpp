#include "pike/ai/MockAdapter.hpp"

#include "pike/ai/AnthropicStreamDecoder.hpp"
#include "pike/ai/OpenAiStreamDecoder.hpp"
#include "pike/ai/SseParser.hpp"

#include <glaze/glaze.hpp>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <unistd.h>
#include <utility>

namespace pike::ai {

// Deterministic request capture for the CLI E2E seam: each Stream() call
// writes request-<n>.json so a test can prove later turns observed the tool
// results produced by earlier turns.
//
// Named (not anonymous): glaze's reflection instantiates cross-TU templates
// over these types, which requires linkage.
namespace mock_capture {

struct CaptureToolCall {
  std::string id{};
  std::string name{};
  std::string arguments{};
};

struct CaptureMessage {
  std::string role{};
  std::string content{};
  std::string tool_use_id{};
  std::string tool_call_id{};
  std::vector<CaptureToolCall> tool_calls{};
};

struct CaptureRequest {
  std::string model{};
  std::string system{};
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
Result<std::size_t> ReplayRecordedSse(const std::string& bytes,
                                      const ProviderAdapter::EventCallback& on_event) {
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

Result<void> WriteRequestCapture(const std::string& dir, std::size_t index,
                                 const InferenceRequest& request) {
  CaptureRequest capture;
  capture.model = request.model;
  capture.system = request.system;
  capture.tools.reserve(request.tools.size());
  for (const ToolSchema& tool : request.tools) {
    capture.tools.push_back(tool.name);
  }
  capture.messages.reserve(request.messages.size());
  for (const ModelMessage& message : request.messages) {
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
    capture.messages.push_back(std::move(wire));
  }

  std::string text;
  if (const auto ec = glz::write_json(capture, text)) {
    return Fail(ErrorCode::kInternal,
                "Failed to encode mock request capture: " +
                    glz::format_error(ec, text));
  }
  const std::string path =
      dir + "/request-" + std::to_string(index) + ".json";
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

bool MockAdapter::CancelActive() {
  cancel_requested_ = true;
  return true;
}

Result<void> MockAdapter::Stream(const InferenceRequest& request,
                                 EventCallback on_event) {
  const std::size_t request_index = requests_.size();
  if (!capture_dir_.empty()) {
    PIKE_TRY(WriteRequestCapture(capture_dir_, request_index, request));
  }
  requests_.push_back(request);

  if (!script_.turns.empty()) {
    if (next_turn_ >= script_.turns.size()) {
      return Fail(ErrorCode::kInternal,
                  "mock script exhausted: every scripted turn was consumed");
    }
    const MockTurn& turn = script_.turns[next_turn_++];
    return StreamOne(turn, on_event);
  }

  // Single-turn script described by the flat fields.
  MockTurn turn{.sse_replay = script_.sse_replay,
                .events = script_.events,
                .terminal_error = script_.terminal_error,
                .format = script_.format};
  return StreamOne(turn, on_event);
}

Result<void> MockAdapter::StreamOne(const MockTurn& turn, EventCallback& on_event) {
  std::size_t emitted = 0;
  if (cancel_requested_) {
    return Fail(ErrorCode::kCancelled, "mock stream cancelled");
  }

  if (!turn.sse_replay.empty()) {
    const Result<std::size_t> replayed =
        turn.format == MockStreamFormat::kAnthropic
            ? ReplayRecordedSse<AnthropicStreamDecoder>(turn.sse_replay, on_event)
            : ReplayRecordedSse<OpenAiStreamDecoder>(turn.sse_replay, on_event);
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

Result<MockScript> MockScriptFromEnv() {
  MockScript script;

  std::optional<Error> parsed_error;
  if (const char* error_spec = std::getenv("PIKE_MOCK_ERROR"); error_spec != nullptr) {
    const std::string_view spec{error_spec};
    const auto sep = spec.find(':');
    const std::string_view name = spec.substr(0, sep);
    std::string message =
        sep == std::string_view::npos
            ? std::string{"mock adapter scripted failure"}
            : std::string{spec.substr(sep + 1)};
    const ErrorCode code = pike::ErrorCodeFromName(name);
    if (code == ErrorCode::kUnknown) {
      return Fail(ErrorCode::kInvalidArgument,
                  std::string{"Unknown PIKE_MOCK_ERROR code name: '"} +
                      std::string{name} + "'");
    }
    parsed_error =
        MakeError(code, message.empty() ? "mock adapter scripted failure" : std::move(message));
  }

  if (const char* format = std::getenv("PIKE_MOCK_FORMAT"); format != nullptr) {
    const std::string_view value{format};
    if (value == "openai") script.format = MockStreamFormat::kOpenAi;
    else if (value == "anthropic") script.format = MockStreamFormat::kAnthropic;
    else return Fail(ErrorCode::kInvalidArgument, "Unknown PIKE_MOCK_FORMAT: " + std::string{value});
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
      script.turns.push_back(MockTurn{.sse_replay = std::move(bytes), .format = script.format});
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
