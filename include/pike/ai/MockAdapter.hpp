#pragma once

#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/Result.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace pike::ai {

// Deterministic Provider Adapter that replays a recorded SSE stream through
// the real SseParser and Chat Completions decoder, or emits scripted
// events, then optionally fails with a structured terminal error.
struct MockTurn {
  std::string sse_replay{};  // Recorded SSE bytes (takes precedence).
  std::vector<StreamEvent>
      events{};  // Scripted events when sse_replay is empty.
  std::optional<pike::Error> terminal_error{};
};

struct MockScript {
  std::string sse_replay{};  // Recorded SSE bytes (takes precedence).
  std::vector<StreamEvent>
      events{};  // Scripted events when sse_replay is empty.
  std::optional<pike::Error> terminal_error{};
  // When non-empty, each Stream() call consumes the next turn in order and
  // the flat fields above are ignored (single-turn scripts leave this empty).
  std::vector<MockTurn> turns{};
  // Optional catalog of models advertised by MockAdapter (e.g., via
  // PIKE_MOCK_MODELS). When empty, MockAdapter remains an unmanaged adapter.
  std::vector<ModelInfo> models{};
};

// Builds a MockScript from the environment:
//   PIKE_MOCK_SSE=<path>           replay a recorded .sse fixture
//   PIKE_MOCK_SSE_DIR=<dir>        replay dir/turn-0.sse, dir/turn-1.sse, ...
//                                  as one turn per Stream() call (conflicts
//                                  with PIKE_MOCK_SSE)
//   PIKE_MOCK_ERROR=<Code[:msg]>   terminal structured error (Code =
//   ErrorCodeName);
//                                  with a turn directory it fails the last turn
//   PIKE_MOCK_CAPTURE_DIR=<dir>    write request-<n>.json for every Stream()
//                                  call (test/diagnostic seam)
//   PIKE_MOCK_MODELS=<json|path>   optional JSON array of mock catalog models
//   (neither set)                   canned deterministic greeting
[[nodiscard]] pike::Result<MockScript> MockScriptFromEnv();

class MockAdapter final : public ProviderAdapter {
 public:
  explicit MockAdapter(MockScript script);

  [[nodiscard]] pike::Result<pike::OpId> StartStream(
      const InferenceRequest& request, EventCallback on_event,
      CompletionCallback on_complete) override;

  // Every request received so far, in call order. Lets tests verify the
  // Tool Pipeline feedback (tool messages appended between turns).
  [[nodiscard]] const std::vector<InferenceRequest>& Requests() const noexcept;

  bool Cancel(pike::OpId op) override;
  bool CancelActive() override;
  [[nodiscard]] pike::Result<void> ValidateModel(
      std::string_view model) const override;
  [[nodiscard]] pike::Result<void> SelectModel(std::string_view model) override;
  [[nodiscard]] std::optional<ModelInfo> ResolveModel(
      std::string_view model) const override;
  [[nodiscard]] std::vector<ModelInfo> CatalogModels() const override;

 private:
  [[nodiscard]] pike::Result<void> StreamOne(const MockTurn& turn,
                                             EventCallback& on_event);

  MockScript script_;
  std::size_t next_turn_{0};
  std::vector<InferenceRequest> requests_;
  std::string capture_dir_{};  // PIKE_MOCK_CAPTURE_DIR at construction.
  pike::OpId next_op_id_{1};
  std::optional<pike::OpId> active_op_{};
  bool cancel_requested_{false};
};

}  // namespace pike::ai
