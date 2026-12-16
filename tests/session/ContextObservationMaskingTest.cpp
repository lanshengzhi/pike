#include "TestDsl.hpp"
#include "pike/session/ObservationMasking.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;

std::string MakeLines(std::size_t line_count, std::size_t bytes_per_line,
                      char fill = 'x', bool trailing_newline = true) {
  std::string out;
  const std::string line(bytes_per_line > 0 ? bytes_per_line - 1 : 0, fill);
  out.reserve(line_count * std::max<std::size_t>(1, bytes_per_line));
  for (std::size_t i = 0; i < line_count; ++i) {
    out += line;
    if (i + 1 < line_count || trailing_newline) {
      out.push_back('\n');
    }
  }
  return out;
}

ModelMessage MakeUser(std::string text) {
  return ModelMessage{.role = MessageRole::kUser, .content = std::move(text)};
}

ModelMessage MakeAssistantToolCall(std::string call_id, std::string tool_name,
                                   std::string input_json = "{}") {
  ModelMessage msg;
  msg.role = MessageRole::kAssistant;
  msg.blocks.push_back(ToolUseBlock{
      .id = std::move(call_id),
      .name = std::move(tool_name),
      .input_json = std::move(input_json),
  });
  return msg;
}

ModelMessage MakeAssistantParallelCalls(
    std::vector<std::pair<std::string, std::string>> calls) {
  ModelMessage msg;
  msg.role = MessageRole::kAssistant;
  for (auto& [id, name] : calls) {
    msg.blocks.push_back(ToolUseBlock{
        .id = std::move(id),
        .name = std::move(name),
        .input_json = "{}",
    });
  }
  return msg;
}

ModelMessage MakeToolResult(std::string call_id, std::string content) {
  return ModelMessage{
      .role = MessageRole::kTool,
      .content = std::move(content),
      .tool_call_id = std::move(call_id),
  };
}

InferenceRequest BuildSampleMultiTurnRequest(std::size_t total_turns,
                                             std::size_t stale_bytes) {
  InferenceRequest req;
  req.model = "mock-model";
  req.system = "Frozen system prompt";
  req.system_suffix = "<cwd>/repo</cwd>";
  req.tools.push_back(ToolSchema{
      .name = "read",
      .description = "Read file",
      .parameters_json = R"({"type":"object"})",
  });
  for (std::size_t i = 0; i < total_turns; ++i) {
    const std::string cid = "call_" + std::to_string(i);
    req.messages.push_back(MakeUser("prompt " + std::to_string(i)));
    req.messages.push_back(
        MakeAssistantToolCall(cid, (i % 2 == 0) ? "read" : "bash"));
    req.messages.push_back(
        MakeToolResult(cid, MakeLines(100, (stale_bytes + 99) / 100,
                                      static_cast<char>('a' + (i % 26)))));
  }
  req.cache.message_breakpoints.push_back(req.messages.size() - 1);
  return req;
}

}  // namespace

TEST_CASE(
    "Context observation masking: below watermark preserves KV-cache prefix "
    "byte-identically") {
  const ObservationMaskingConfig cfg{};
  REQUIRE(cfg.enabled);
  REQUIRE(cfg.keep_recent_turns == 6);
  REQUIRE(cfg.min_mask_bytes == 4096);
  REQUIRE(cfg.trigger_ratio == doctest::Approx(0.75));

  InferenceRequest req = BuildSampleMultiTurnRequest(10, 6000);
  const std::vector<ModelMessage> snapshot_messages = req.messages;
  const std::string snapshot_system = req.system;
  const std::string snapshot_suffix = req.system_suffix;
  const std::vector<ToolSchema> snapshot_tools = req.tools;
  const CachePlan snapshot_cache = req.cache;

  SUBCASE("estimated tokens strictly below 75% watermark is a strict no-op") {
    CHECK_FALSE(ShouldMaskObservations(74'999, 100'000, cfg));
    const auto res = MaskStaleToolOutputs(req, cfg, 100'000, 74'999);
    CHECK_FALSE(res.active);
    CHECK(res.masked_count == 0);
    CHECK(res.bytes_before == 0);
    CHECK(res.bytes_after == 0);
    CHECK(req.messages == snapshot_messages);
    CHECK(req.system == snapshot_system);
    CHECK(req.system_suffix == snapshot_suffix);
    CHECK(req.tools == snapshot_tools);
    CHECK(req.cache == snapshot_cache);
  }

  SUBCASE("unknown context window (0) stays inactive and byte-identical") {
    CHECK_FALSE(ShouldMaskObservations(90'000, 0, cfg));
    const auto res = MaskStaleToolOutputs(req, cfg, 0, 90'000);
    CHECK_FALSE(res.active);
    CHECK(res.masked_count == 0);
    CHECK(req.messages == snapshot_messages);
  }

  SUBCASE("disabled config or explicit active=false stays byte-identical") {
    ObservationMaskingConfig disabled = cfg;
    disabled.enabled = false;
    CHECK_FALSE(ShouldMaskObservations(95'000, 100'000, disabled));
    const auto r1 = MaskStaleToolOutputs(req, disabled, 100'000, 95'000);
    CHECK_FALSE(r1.active);
    CHECK(req.messages == snapshot_messages);

    const auto r2 =
        MaskStaleToolOutputs(req, cfg, 100'000, 95'000, /*active=*/false);
    CHECK_FALSE(r2.active);
    CHECK(req.messages == snapshot_messages);
  }

  SUBCASE("implicit token estimate below watermark is a strict no-op") {
    // 10 turns * ~6000 chars ~ 15k tokens << 75% of 100k context window.
    const auto res = MaskStaleToolOutputs(req, cfg, 100'000);
    CHECK_FALSE(res.active);
    CHECK(res.masked_count == 0);
    CHECK(req.messages == snapshot_messages);
  }
}

TEST_CASE(
    "Context observation masking: above watermark masks only stale oversized "
    "tool results") {
  InferenceRequest req;
  req.model = "mock-model";
  req.system = "Frozen system prompt";
  req.system_suffix = "<cwd>/workspace</cwd>";
  req.tools.push_back(ToolSchema{.name = "read", .parameters_json = "{}"});

  const std::string old_big_read = MakeLines(100, 50, 'R');     // 5000 bytes
  const std::string old_small_bash = "exit 0\n";                // 7 bytes
  const std::string old_big_grep = MakeLines(60, 100, 'G');     // 6000 bytes
  const std::string old_boundary(4096, 'B');                    // == 4096 bytes
  const std::string recent_big_read = MakeLines(120, 50, 'N');  // 6000 bytes

  // Turn 1 (stale): oversized read
  req.messages.push_back(MakeUser("user turn 1"));
  req.messages.push_back(MakeAssistantToolCall("c1", "read"));
  req.messages.push_back(MakeToolResult("c1", old_big_read));

  // Turn 2 (stale): small bash
  req.messages.push_back(MakeUser("user turn 2"));
  req.messages.push_back(MakeAssistantToolCall("c2", "bash"));
  req.messages.push_back(MakeToolResult("c2", old_small_bash));

  // Turn 3 (stale): parallel tool calls (one > 4096, one == 4096)
  req.messages.push_back(
      MakeAssistantParallelCalls({{"c3a", "grep"}, {"c3b", "read"}}));
  req.messages.push_back(MakeToolResult("c3a", old_big_grep));
  req.messages.push_back(MakeToolResult("c3b", old_boundary));

  // Turns 4..9: 6 recent assistant turns (indices 9..20), including oversized
  // results at the boundary (turn 4) and at the tail (turn 9).
  for (int t = 4; t <= 9; ++t) {
    const std::string cid = "c" + std::to_string(t);
    req.messages.push_back(MakeUser("user turn " + std::to_string(t)));
    req.messages.push_back(MakeAssistantToolCall(cid, "read"));
    req.messages.push_back(MakeToolResult(
        cid, (t == 4 || t == 9) ? recent_big_read : "small recent\n"));
  }
  req.cache.message_breakpoints.push_back(req.messages.size() - 1);

  const std::vector<ModelMessage> original = req.messages;

  // Exactly at 75% watermark (75,000 / 100,000).
  REQUIRE(ShouldMaskObservations(75'000, 100'000));
  const ObservationMaskingResult res =
      MaskStaleToolOutputs(req, ObservationMaskingConfig{}, 100'000, 75'000);

  CHECK(res.active);
  CHECK(res.masked_count == 2);
  CHECK(res.bytes_before == old_big_read.size() + old_big_grep.size());
  CHECK(res.bytes_after < res.bytes_before);

  // Message vector length and cache breakpoint index preserved.
  REQUIRE(req.messages.size() == original.size());
  CHECK(req.cache.message_breakpoints ==
        std::vector<std::size_t>{original.size() - 1});
  CHECK(req.system == "Frozen system prompt");
  CHECK(req.system_suffix == "<cwd>/workspace</cwd>");

  // Turn 1: stale oversized read is masked with exact format and pairing.
  CHECK(req.messages[2].role == MessageRole::kTool);
  CHECK(req.messages[2].tool_call_id == "c1");
  CHECK(req.messages[2].content ==
        "[masked stale tool output: read (5000 bytes, 100 lines) "
        "\xE2\x80\x94 re-read file or inspect spill log if needed]");

  // Turn 2: stale small bash is kept verbatim.
  CHECK(req.messages[5] == original[5]);

  // Turn 3: oversized grep masked, exact-4096-byte boundary read kept verbatim.
  CHECK(req.messages[7].role == MessageRole::kTool);
  CHECK(req.messages[7].tool_call_id == "c3a");
  CHECK(req.messages[7].content ==
        "[masked stale tool output: grep (6000 bytes, 60 lines) "
        "\xE2\x80\x94 re-read file or inspect spill log if needed]");
  CHECK(req.messages[8] == original[8]);

  // User, assistant, and all recent 6 turns' tool messages remain untouched.
  CHECK(req.messages[0] == original[0]);
  CHECK(req.messages[1] == original[1]);
  CHECK(req.messages[3] == original[3]);
  CHECK(req.messages[4] == original[4]);
  CHECK(req.messages[6] == original[6]);
  for (std::size_t i = 9; i < req.messages.size(); ++i) {
    CAPTURE(i);
    CHECK(req.messages[i] == original[i]);
  }

  // Idempotent on re-invocation with the same thresholds, and already-masked
  // placeholders are never re-masked even under a tiny min_mask_bytes.
  const std::vector<ModelMessage> after_first = req.messages;
  const auto res2 =
      MaskStaleToolOutputs(req, ObservationMaskingConfig{}, 100'000, 90'000);
  CHECK(res2.active);
  CHECK(res2.masked_count == 0);
  CHECK(req.messages == after_first);

  InferenceRequest single_masked;
  single_masked.messages.push_back(MakeAssistantToolCall("s1", "read"));
  single_masked.messages.push_back(
      MakeToolResult("s1", after_first[2].content));
  const auto res3 = MaskStaleToolOutputs(
      single_masked, {.keep_recent_turns = 0, .min_mask_bytes = 10}, 0,
      std::nullopt, /*active_override=*/true);
  CHECK(res3.active);
  CHECK(res3.masked_count == 0);
  CHECK(single_masked.messages[1].content == after_first[2].content);
}

TEST_CASE(
    "Context observation masking: multimodal content_blocks, "
    "keep_recent_turns=0, and line counting") {
  SUBCASE(
      "text-only content_blocks collapses to masked content; media preserved") {
    InferenceRequest req;
    req.messages.push_back(MakeAssistantToolCall("m1", "codemode"));
    req.messages.push_back(ModelMessage{
        .role = MessageRole::kTool,
        .content = std::string(5000, 'T'),
        .tool_call_id = "m1",
        .content_blocks = {TextBlock{.text = std::string(5000, 'T')}},
    });
    req.messages.push_back(MakeAssistantToolCall("m2", "read"));
    req.messages.push_back(ModelMessage{
        .role = MessageRole::kTool,
        .content = "line1\nline2",
        .tool_call_id = "m2",
        .content_blocks =
            {
                TextBlock{.text = "line1\nline2" + std::string(4200, 'Z')},
                ImageBlock{.data = "AAAA", .mime_type = "image/png"},
            },
    });

    const auto res = MaskStaleToolOutputs(
        req, {.keep_recent_turns = 0, .min_mask_bytes = 4096}, 0, std::nullopt,
        /*active_override=*/true);
    CHECK(res.active);
    CHECK(res.masked_count == 2);

    CHECK(req.messages[1].tool_call_id == "m1");
    CHECK(req.messages[1].content ==
          "[masked stale tool output: codemode (5000 bytes, 1 lines) "
          "\xE2\x80\x94 re-read file or inspect spill log if needed]");
    CHECK(req.messages[1].content_blocks.empty());

    CHECK(req.messages[3].tool_call_id == "m2");
    CHECK(req.messages[3].content ==
          "[masked stale tool output: read (4211 bytes, 2 lines) "
          "\xE2\x80\x94 re-read file or inspect spill log if needed]");
    REQUIRE(req.messages[3].content_blocks.size() == 2);
    REQUIRE(
        std::holds_alternative<TextBlock>(req.messages[3].content_blocks[0]));
    CHECK(std::get<TextBlock>(req.messages[3].content_blocks[0]).text ==
          req.messages[3].content);
    REQUIRE(
        std::holds_alternative<ImageBlock>(req.messages[3].content_blocks[1]));
    CHECK(std::get<ImageBlock>(req.messages[3].content_blocks[1]).data ==
          "AAAA");
  }

  SUBCASE("missing ToolUseBlock falls back to 'tool'") {
    InferenceRequest req;
    req.messages.push_back(MakeToolResult("orphan_id", std::string(5000, 'Q')));
    const auto res = MaskStaleToolOutputs(
        req, {.keep_recent_turns = 0, .min_mask_bytes = 4096}, 0, std::nullopt,
        /*active_override=*/true);
    CHECK(res.active);
    CHECK(res.masked_count == 1);
    CHECK(req.messages[0].tool_call_id == "orphan_id");
    CHECK(req.messages[0].content ==
          "[masked stale tool output: tool (5000 bytes, 1 lines) "
          "\xE2\x80\x94 re-read file or inspect spill log if needed]");
  }
}

TEST_CASE(
    "Context observation masking: PromptRun activates before compaction and "
    "preserves KV prefix below watermark") {
  SessionTestFixture f;
  auto& [loop, ws, pipe] = f;

  // Big file read in turn 1 (~12,000 bytes -> ~3,000 tokens), followed by
  // subsequent turns that push total context over the 75% watermark (15,000
  // of 20,000) while staying below full compaction limit (18,000 = 20,000 -
  // 2,000).
  const std::string big_file = MakeLines(200, 60, 'F');  // 12,000 bytes
  WriteFile(ws.Path() + "/big_log.txt", big_file);
  const std::string pad_a(20'000, 'A');
  const std::string pad_b(20'000, 'B');
  const std::string pad_c(12'000, 'C');

  auto rt = ModelRuntime::CreateMock({
      .turns =
          {
              ToolTurn({MakeToolCall("r_stale", "read",
                                     R"({"path":"big_log.txt"})")}),
              TextTurn("acknowledged big log"),
              TextTurn(pad_a),
              TextTurn(pad_b),
              TextTurn(pad_c),
              TextTurn("masked reply without compaction"),
              TextTurn("still masked and prefix-identical"),
          },
      .models = {{.id = "mask-model",
                  .provider = "mock",
                  .context_window = 20'000}},
  });

  SessionCoordinator::Config cfg{
      .system_prompt = "You are pike.",
      .model = "mask-model",
      .provider = "mock",
  };
  cfg.compaction.enabled = true;
  cfg.compaction.reserve_tokens = 2'000;  // Compaction limit = 18,000.
  cfg.compaction.keep_recent_tokens = 200;
  cfg.compaction.observation_masking.keep_recent_turns = 2;
  cfg.compaction.observation_masking.min_mask_bytes = 4096;
  cfg.compaction.observation_masking.trigger_ratio = 0.75;  // 15,000 tokens.

  auto c = OpenInMemorySession(loop, rt, pipe, "s-obs-mask", cfg);

  // Turn 1: user -> tool call -> tool result -> assistant text.
  // Estimated tokens ~3,200 << 15,000 -> masking inactive.
  REQUIRE(PromptSync(loop, *c, "read big_log.txt").has_value());
  // Turn 2: adds 20,000 chars (~5,000 tokens) -> ~8,200 tokens << 15,000.
  REQUIRE(PromptSync(loop, *c, "step 2").has_value());
  // Turn 3: adds 20,000 chars (~5,000 tokens) -> ~13,200 tokens < 15,000.
  REQUIRE(PromptSync(loop, *c, "step 3").has_value());
  // Turn 4: adds 12,000 chars (~3,000 tokens) at the end of turn 4, so the
  // request sent at the start of turn 4 (reqs[4]) is still ~13,200 < 15,000.
  REQUIRE(PromptSync(loop, *c, "step 4").has_value());

  {
    const auto reqs = rt.Inference().RecordedRequests();
    REQUIRE(reqs.size() == 5);
    // Below watermark: every earlier prefix is 100% byte-identical and
    // r_stale carries its verbatim output.
    for (std::size_t idx = 1; idx < reqs.size(); ++idx) {
      REQUIRE(reqs[idx].messages.size() > reqs[idx - 1].messages.size());
      for (std::size_t m = 0; m < reqs[idx - 1].messages.size(); ++m) {
        CAPTURE(idx);
        CAPTURE(m);
        CHECK(reqs[idx].messages[m] == reqs[idx - 1].messages[m]);
      }
    }
    const auto it = std::ranges::find_if(reqs[4].messages, [](const auto& m) {
      return m.role == MessageRole::kTool && m.tool_call_id == "r_stale";
    });
    REQUIRE(it != reqs[4].messages.end());
    CHECK(it->content.find(std::string(59, 'F')) != std::string::npos);
  }

  // Turn 5: total unmasked ~16,200 tokens >= 15,000 (75% watermark) and
  // < 18,000 (compaction limit). r_stale is now older than keep_recent_turns=2.
  REQUIRE(PromptSync(loop, *c, "step 5").has_value());
  // Turn 6: stays masked and preserves reqs[5]'s prefix byte-identically.
  REQUIRE(PromptSync(loop, *c, "step 6").has_value());

  // Full compaction did NOT trigger.
  CHECK(Boundaries(c->Snapshot()).empty());

  const auto reqs = rt.Inference().RecordedRequests();
  REQUIRE(reqs.size() == 7);
  const InferenceRequest& masked_req = reqs[5];
  const auto masked_it =
      std::ranges::find_if(masked_req.messages, [](const auto& m) {
        return m.role == MessageRole::kTool && m.tool_call_id == "r_stale";
      });
  REQUIRE(masked_it != masked_req.messages.end());
  CHECK(masked_it->tool_call_id == "r_stale");
  CHECK(masked_it->content.starts_with("[masked stale tool output: read ("));
  CHECK(masked_it->content.find("lines) \xE2\x80\x94 re-read file or "
                                "inspect spill log if needed]") !=
        std::string::npos);
  CHECK(masked_it->content.find(std::string(59, 'F')) == std::string::npos);

  // Once masked, reqs[6] preserves reqs[5]'s prefix 100% byte-identically.
  REQUIRE(reqs[6].messages.size() > reqs[5].messages.size());
  for (std::size_t m = 0; m < reqs[5].messages.size(); ++m) {
    CAPTURE(m);
    CHECK(reqs[6].messages[m] == reqs[5].messages[m]);
  }
}
