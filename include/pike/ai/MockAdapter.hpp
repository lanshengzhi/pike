#pragma once

#include "pike/ai/ProviderAdapter.hpp"
#include "pike/support/Result.hpp"

#include <optional>
#include <string>
#include <vector>

namespace pike::ai {

// Deterministic Provider Adapter that replays a recorded OpenAI SSE stream
// through the real SseParser + OpenAiStreamDecoder, or emits scripted events,
// then optionally fails with a structured terminal error.
struct MockScript {
  std::string sse_replay{};           // Recorded SSE bytes (takes precedence).
  std::vector<StreamEvent> events{};  // Scripted events when sse_replay is empty.
  std::optional<pike::Error> terminal_error{};
};

// Builds a MockScript from the environment:
//   PIKE_MOCK_SSE=<path>           replay a recorded .sse fixture
//   PIKE_MOCK_ERROR=<Code[:msg]>   terminal structured error (Code = ErrorCodeName)
//   (neither set)                   canned deterministic greeting
[[nodiscard]] pike::Result<MockScript> MockScriptFromEnv();

class MockAdapter final : public ProviderAdapter {
 public:
  explicit MockAdapter(MockScript script);

  [[nodiscard]] pike::Result<void> Stream(const InferenceRequest& request,
                                          EventCallback on_event) override;

 private:
  MockScript script_;
};

}  // namespace pike::ai
