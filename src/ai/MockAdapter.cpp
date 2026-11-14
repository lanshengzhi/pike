#include "pike/ai/MockAdapter.hpp"

#include "pike/ai/AnthropicStreamDecoder.hpp"
#include "pike/ai/OpenAiStreamDecoder.hpp"
#include "pike/ai/SseParser.hpp"

#include <cstdio>
#include <cstring>
#include <utility>

namespace pike::ai {
namespace {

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

}  // namespace

MockAdapter::MockAdapter(MockScript script) : script_(std::move(script)) {}

Result<void> MockAdapter::Stream(const InferenceRequest&, EventCallback on_event) {
  std::size_t emitted = 0;

  if (!script_.sse_replay.empty()) {
    const Result<std::size_t> replayed =
        script_.format == MockStreamFormat::kAnthropic
            ? ReplayRecordedSse<AnthropicStreamDecoder>(script_.sse_replay, on_event)
            : ReplayRecordedSse<OpenAiStreamDecoder>(script_.sse_replay, on_event);
    PIKE_TRY(replayed);
    emitted = *replayed;
  } else {
    for (const StreamEvent& ev : script_.events) {
      ++emitted;
      on_event(ev);
    }
  }

  if (script_.terminal_error.has_value()) {
    Error err = *script_.terminal_error;
    if (emitted > 0) {
      err.partial_output_emitted = true;
    }
    return std::unexpected(std::move(err));
  }
  return Ok();
}

Result<MockScript> MockScriptFromEnv() {
  MockScript script;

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
    script.terminal_error =
        MakeError(code, message.empty() ? "mock adapter scripted failure" : std::move(message));
  } else {
    // Deterministic canned greeting so bare `PIKE_PROVIDER=mock pike --print`
    // works offline with no fixture.
    script.events = {TextDelta{.text = "Hello from the pike mock adapter."},
                     StreamFinished{.reason = FinishReason::kStop}};
  }

  if (const char* format = std::getenv("PIKE_MOCK_FORMAT"); format != nullptr) {
    const std::string_view value{format};
    if (value == "openai") {
      script.format = MockStreamFormat::kOpenAi;
    } else if (value == "anthropic") {
      script.format = MockStreamFormat::kAnthropic;
    } else {
      return Fail(ErrorCode::kInvalidArgument,
                  std::string{"Unknown PIKE_MOCK_FORMAT: '"} + std::string{value} +
                      "' (expected 'openai' or 'anthropic')");
    }
  }

  if (const char* fixture = std::getenv("PIKE_MOCK_SSE"); fixture != nullptr) {
    PIKE_ASSIGN_OR_RETURN(script.sse_replay, ReadFile(fixture));
  }

  return script;
}

}  // namespace pike::ai
