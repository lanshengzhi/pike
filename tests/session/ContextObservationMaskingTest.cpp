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
    req.messages.push_back(MakeAssistantToolCall(
        cid, (i % 2 == 0) ? "read" : "grep",
        R"({"path":"file_)" + std::to_string(i) + R"(.txt"})"));
    req.messages.push_back(
        MakeToolResult(cid, MakeLines(100, (stale_bytes + 99) / 100,
                                      static_cast<char>('a' + (i % 26)))));
  }
  req.cache.message_breakpoints.push_back(req.messages.size() - 1);
  return req;
}

}  // namespace

TEST_CASE(
    "Context observation masking: defaults, soft trigger, and below-watermark "
    "no-op") {
  const ObservationMaskingConfig cfg{};
  REQUIRE(cfg.enabled);
  REQUIRE(cfg.keep_recent_turns == 6);
  REQUIRE(cfg.epoch_step_turns == 12);
  REQUIRE(cfg.soft_trigger_tokens == 64'000);
  REQUIRE(cfg.trigger_ratio == doctest::Approx(0.75));
  REQUIRE(cfg.min_batch_saved_bytes == 32'768);
  REQUIRE(cfg.min_mask_bytes == 4'096);
  REQUIRE(cfg.min_superseded_read_bytes == 512);
  REQUIRE(cfg.min_superseded_bash_bytes == 2'048);

  InferenceRequest req = BuildSampleMultiTurnRequest(20, 6000);
  const std::vector<ModelMessage> snapshot_messages = req.messages;
  const std::string snapshot_system = req.system;
  const std::string snapshot_suffix = req.system_suffix;
  const std::vector<ToolSchema> snapshot_tools = req.tools;
  const CachePlan snapshot_cache = req.cache;

  SUBCASE("below both soft trigger and ratio watermark is a strict no-op") {
    CHECK_FALSE(ShouldMaskObservations(63'999, 100'000, cfg));
    const auto res = MaskStaleToolOutputs(req, cfg, 100'000, 63'999);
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

  SUBCASE("soft_trigger_tokens activates even on 1M-window or unknown window") {
    CHECK(ShouldMaskObservations(64'000, 1'000'000, cfg));
    CHECK(ShouldMaskObservations(64'000, 0, cfg));
    CHECK_FALSE(ShouldMaskObservations(63'999, 1'000'000, cfg));
  }

  SUBCASE("soft_trigger_tokens=0 relies solely on trigger_ratio * window") {
    ObservationMaskingConfig ratio_only = cfg;
    ratio_only.soft_trigger_tokens = 0;
    CHECK_FALSE(ShouldMaskObservations(74'999, 100'000, ratio_only));
    CHECK(ShouldMaskObservations(75'000, 100'000, ratio_only));
    CHECK_FALSE(ShouldMaskObservations(90'000, 0, ratio_only));
    const auto res = MaskStaleToolOutputs(req, ratio_only, 0, 90'000);
    CHECK_FALSE(res.active);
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
}

TEST_CASE(
    "Context observation masking: epoch-quantized frontier is KV-cache "
    "invariant between epochs") {
  ObservationMaskingConfig cfg{};
  cfg.keep_recent_turns = 6;
  cfg.epoch_step_turns = 12;
  cfg.min_batch_saved_bytes = 0;
  cfg.min_mask_bytes = 4'096;

  // Turn 17: eligible = 17 - 6 = 11 < 12 -> quantized_turns = 0 -> no-op.
  {
    InferenceRequest req17 = BuildSampleMultiTurnRequest(17, 5'000);
    const auto original17 = req17.messages;
    const auto res17 = MaskStaleToolOutputs(req17, cfg, 200'000, 70'000);
    CHECK_FALSE(res17.active);
    CHECK(res17.masked_count == 0);
    CHECK(req17.messages == original17);
  }

  // Turn 18: eligible = 12 -> quantized_turns = 12 -> first 12 tool results
  // masked; turns 12..17 untouched.
  InferenceRequest req18 = BuildSampleMultiTurnRequest(18, 5'000);
  const auto res18 = MaskStaleToolOutputs(req18, cfg, 200'000, 70'000);
  CHECK(res18.active);
  CHECK(res18.masked_count == 12);

  // Turns 19..29: quantized_turns remains 12; prefix messages [0..req18.size())
  // are 100% byte-identical to req18!
  for (std::size_t turns = 19; turns <= 29; ++turns) {
    InferenceRequest req_n = BuildSampleMultiTurnRequest(turns, 5'000);
    const auto res_n = MaskStaleToolOutputs(req_n, cfg, 200'000, 70'000);
    CAPTURE(turns);
    CHECK(res_n.active);
    CHECK(res_n.masked_count == 12);
    REQUIRE(req_n.messages.size() > req18.messages.size());
    for (std::size_t m = 0; m < req18.messages.size(); ++m) {
      CAPTURE(m);
      CHECK(req_n.messages[m] == req18.messages[m]);
    }
  }

  // Turn 30: eligible = 24 -> quantized_turns advances to 24.
  InferenceRequest req30 = BuildSampleMultiTurnRequest(30, 5'000);
  const auto res30 = MaskStaleToolOutputs(req30, cfg, 200'000, 70'000);
  CHECK(res30.active);
  CHECK(res30.masked_count == 24);

  // Mid-epoch edits/bash added AFTER epoch 1 activates (turns 19..29) MUST NOT
  // retroactively fold an unmasked pre-cutoff read (< 4096 B) until turn 30!
  InferenceRequest req_mid;
  req_mid.messages.push_back(MakeUser("start"));
  req_mid.messages.push_back(
      MakeAssistantToolCall("early_r", "read", R"({"path":"src/stable.cpp"})"));
  req_mid.messages.push_back(
      MakeToolResult("early_r", std::string(900, 'S')));  // >= 512, < 4096
  for (std::size_t t = 2; t <= 18; ++t) {
    const std::string id = "t" + std::to_string(t);
    req_mid.messages.push_back(MakeAssistantToolCall(id, "grep"));
    req_mid.messages.push_back(MakeToolResult(id, std::string(5'000, 'G')));
  }
  InferenceRequest snap18 = req_mid;
  (void)MaskStaleToolOutputs(snap18, cfg, 200'000, 70'000);
  CHECK(snap18.messages[2].content == std::string(900, 'S'));

  // Turn 19 edits src/stable.cpp mid-epoch: early_r MUST stay untouched at T19!
  req_mid.messages.push_back(MakeAssistantToolCall(
      "mid_edit", "edit", R"({"path":"src/stable.cpp"})"));
  req_mid.messages.push_back(
      MakeToolResult("mid_edit", "edited src/stable.cpp"));
  InferenceRequest snap19 = req_mid;
  (void)MaskStaleToolOutputs(snap19, cfg, 200'000, 70'000);
  for (std::size_t m = 0; m < snap18.messages.size(); ++m) {
    CHECK(snap19.messages[m] == snap18.messages[m]);
  }
}

TEST_CASE(
    "Context observation masking: causal-lossless folding for superseded read, "
    "superseded bash, and oversized outputs") {
  ObservationMaskingConfig cfg{};
  cfg.keep_recent_turns = 2;
  cfg.epoch_step_turns = 1;
  cfg.min_batch_saved_bytes = 0;
  cfg.min_mask_bytes = 4'096;
  cfg.min_superseded_read_bytes = 512;
  cfg.min_superseded_bash_bytes = 2'048;

  InferenceRequest req;
  req.model = "mock-model";
  req.system = "Frozen system prompt";

  const std::string superseded_read_body(800, 'R');   // >= 512, < 4096
  const std::string failed_edit_read_body(800, 'U');  // >= 512, < 4096
  const std::string below_general_body(4095, 'B');    // < 4096
  const std::string exact_general_body(4096, 'G');    // == 4096
  const std::string old_bash_body =
      "$ cmake --build build\n"
      "Compiling foo.cpp...\n"
      "src/foo.cpp:42:5: error: missing semicolon\n" +
      MakeLines(60, 50, 'b');  // > 2048
  const std::string latest_bash_body =
      "$ ctest\n" + MakeLines(45, 60, 'L');  // > 2048, < 4096

  // Turn 1: read ./src/foo.cpp (will be superseded by later succeeded edit)
  req.messages.push_back(MakeUser("read foo"));
  req.messages.push_back(
      MakeAssistantToolCall("r1", "read", R"({"path":"./src/foo.cpp"})"));
  req.messages.push_back(MakeToolResult("r1", superseded_read_body));

  // Turn 2: read src/bar.cpp (later edit FAILS -> must NOT be superseded)
  req.messages.push_back(MakeUser("read bar"));
  req.messages.push_back(
      MakeAssistantToolCall("r2", "read", R"({"path":"src/bar.cpp"})"));
  req.messages.push_back(MakeToolResult("r2", failed_edit_read_body));

  // Turn 3: stale bash with error marker (followed by later bash in turn 6)
  req.messages.push_back(MakeUser("build"));
  req.messages.push_back(MakeAssistantToolCall("b1", "bash", R"({"cmd":"b"})"));
  req.messages.push_back(MakeToolResult("b1", old_bash_body));

  // Turn 4: parallel grep: one 4095 bytes (verbatim), one 4096 bytes (masked)
  req.messages.push_back(
      MakeAssistantParallelCalls({{"g1", "grep"}, {"g2", "grep"}}));
  req.messages.push_back(MakeToolResult("g1", below_general_body));
  req.messages.push_back(MakeToolResult("g2", exact_general_body));

  // Turn 5: failed edit on src/bar.cpp (must not supersede r2)
  req.messages.push_back(
      MakeAssistantToolCall("e_fail", "edit", R"({"path":"src/bar.cpp"})"));
  req.messages.push_back(
      MakeToolResult("e_fail", "Error[InvalidArgument]: old_text not found"));

  // Turn 6 (recent window starts here, keep_recent_turns = 2):
  // succeeded edit on src//./foo.cpp (normalizes to src/foo.cpp)
  req.messages.push_back(
      MakeAssistantToolCall("e_ok", "edit", R"({"path":"src//./foo.cpp"})"));
  req.messages.push_back(MakeToolResult("e_ok", "Edited src/foo.cpp"));

  // Turn 7 (recent): latest bash (not superseded, also inside recent window)
  req.messages.push_back(MakeAssistantToolCall("b2", "bash", R"({"cmd":"t"})"));
  req.messages.push_back(MakeToolResult("b2", latest_bash_body));

  const auto original = req.messages;
  const auto res = MaskStaleToolOutputs(req, cfg, 100'000, 80'000);

  CHECK(res.active);
  CHECK(res.masked_count == 3);
  CHECK(res.bytes_after < res.bytes_before);

  // Case 1: superseded read of ./src/foo.cpp -> normalized src/foo.cpp
  CHECK(req.messages[2].tool_call_id == "r1");
  CHECK(req.messages[2].content ==
        "[stale read of src/foo.cpp (800 bytes) superseded by later edit]");

  // Failed edit did NOT supersede r2
  CHECK(req.messages[5] == original[5]);

  // Case 2: superseded bash compact causal summary <= 280 bytes
  CHECK(req.messages[8].tool_call_id == "b1");
  CHECK(req.messages[8].content.size() <= 280U);
  CheckHas(req.messages[8].content, "$ cmake --build build");
  CheckHas(req.messages[8].content,
           "src/foo.cpp:42:5: error: missing semicolon");
  CheckHas(req.messages[8].content, "[... stale bash output (");
  CheckHas(req.messages[8].content, " pruned ...]");

  // Case 3: 4095 bytes kept verbatim, 4096 bytes masked
  CHECK(req.messages[10] == original[10]);
  CHECK(req.messages[11].tool_call_id == "g2");
  CHECK(req.messages[11].content ==
        "[masked stale tool output: grep (4096 bytes, 1 lines) "
        "\xE2\x80\x94 re-read file or inspect spill log if needed]");

  // Recent turns untouched
  for (std::size_t i = 14; i < req.messages.size(); ++i) {
    CAPTURE(i);
    CHECK(req.messages[i] == original[i]);
  }

  // Idempotent on re-invocation with the same config.
  const auto after_first = req.messages;
  const auto res2 = MaskStaleToolOutputs(req, cfg, 100'000, 90'000);
  CHECK(res2.active);
  CHECK(res2.masked_count == 0);
  CHECK(req.messages == after_first);

  // Already-masked placeholders (all 3 formats) are never re-masked even under
  // tiny byte thresholds.
  InferenceRequest placeholders_only;
  placeholders_only.messages.push_back(
      MakeAssistantToolCall("p1", "read", R"({"path":"src/foo.cpp"})"));
  placeholders_only.messages.push_back(
      MakeToolResult("p1", after_first[2].content));
  placeholders_only.messages.push_back(
      MakeAssistantToolCall("p2", "bash", R"({"cmd":"b"})"));
  placeholders_only.messages.push_back(
      MakeToolResult("p2", after_first[8].content));
  placeholders_only.messages.push_back(MakeAssistantToolCall("p3", "grep"));
  placeholders_only.messages.push_back(
      MakeToolResult("p3", after_first[11].content));
  placeholders_only.messages.push_back(
      MakeAssistantToolCall("p4", "edit", R"({"path":"src/foo.cpp"})"));
  placeholders_only.messages.push_back(MakeToolResult("p4", "ok"));
  placeholders_only.messages.push_back(
      MakeAssistantToolCall("p5", "bash", R"({"cmd":"t"})"));
  placeholders_only.messages.push_back(MakeToolResult("p5", "ok"));

  ObservationMaskingConfig tiny = cfg;
  tiny.keep_recent_turns = 2;
  tiny.min_mask_bytes = 10;
  tiny.min_superseded_read_bytes = 10;
  tiny.min_superseded_bash_bytes = 10;
  const auto res3 = MaskStaleToolOutputs(placeholders_only, tiny, 100'000,
                                         90'000, /*active_override=*/true);
  CHECK(res3.active);
  CHECK(res3.masked_count == 0);
  CHECK(placeholders_only.messages[1].content == after_first[2].content);
  CHECK(placeholders_only.messages[3].content == after_first[8].content);
  CHECK(placeholders_only.messages[5].content == after_first[11].content);
}

TEST_CASE(
    "Context observation masking: net-savings gate prevents low-value prefix "
    "churn") {
  ObservationMaskingConfig cfg{};
  cfg.keep_recent_turns = 1;
  cfg.epoch_step_turns = 1;
  cfg.min_batch_saved_bytes = 32'768;
  cfg.min_mask_bytes = 4'096;

  // Only 1 stale tool result of 6,000 bytes -> saves < 32,768 -> no-op.
  InferenceRequest req = BuildSampleMultiTurnRequest(2, 6'000);
  const auto original = req.messages;
  const auto res_gated = MaskStaleToolOutputs(req, cfg, 100'000, 80'000);
  CHECK_FALSE(res_gated.active);
  CHECK(res_gated.masked_count == 0);
  CHECK(req.messages == original);

  // active_override bypasses the net-savings gate.
  const auto res_override =
      MaskStaleToolOutputs(req, cfg, 100'000, 80'000, /*active_override=*/true);
  CHECK(res_override.active);
  CHECK(res_override.masked_count == 1);

  // Enough aggregate savings (>= 32,768 bytes) passes the gate cleanly.
  InferenceRequest big_req = BuildSampleMultiTurnRequest(8, 6'000);
  const auto res_pass = MaskStaleToolOutputs(big_req, cfg, 100'000, 80'000);
  CHECK(res_pass.active);
  CHECK(res_pass.masked_count == 7);
  CHECK(res_pass.bytes_before - res_pass.bytes_after >= 32'768U);
}

TEST_CASE(
    "Context observation masking: multimodal content_blocks, "
    "keep_recent_turns=0, and line counting") {
  ObservationMaskingConfig cfg{};
  cfg.keep_recent_turns = 0;
  cfg.epoch_step_turns = 1;
  cfg.min_batch_saved_bytes = 0;
  cfg.min_mask_bytes = 4'096;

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

    const auto res = MaskStaleToolOutputs(req, cfg, 0, std::nullopt,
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
    const auto res = MaskStaleToolOutputs(req, cfg, 0, std::nullopt,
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
    "Context observation masking: PromptRun anchors to provider tokens and "
    "preserves KV prefix below watermark") {
  SessionTestFixture f;
  auto& [loop, ws, pipe] = f;

  const std::string big_file = MakeLines(200, 60, 'F');  // 12,000 bytes
  WriteFile(ws.Path() + "/big_log.txt", big_file);
  const std::string pad_a(20'000, 'A');
  const std::string pad_b(20'000, 'B');
  const std::string pad_c(12'000, 'C');

  MockTurn post_mask_turn = TextTurn("masked reply without compaction");
  post_mask_turn.events.insert(
      post_mask_turn.events.begin(),
      TokenUsage{.input = 200, .output = 20, .cache_read = 8'300});

  auto rt = ModelRuntime::CreateMock({
      .turns =
          {
              ToolTurn({MakeToolCall("r_stale", "read",
                                     R"({"path":"big_log.txt"})")}),
              TextTurn("acknowledged big log"),
              TextTurn(pad_a),
              TextTurn(pad_b),
              TextTurn(pad_c),
              std::move(post_mask_turn),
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
  cfg.compaction.observation_masking.epoch_step_turns = 2;
  cfg.compaction.observation_masking.soft_trigger_tokens = 0;
  cfg.compaction.observation_masking.min_batch_saved_bytes = 8'000;
  cfg.compaction.observation_masking.min_mask_bytes = 4'096;
  cfg.compaction.observation_masking.trigger_ratio = 0.75;  // 15,000 tokens.

  auto c = OpenInMemorySession(loop, rt, pipe, "s-obs-mask", cfg);

  // Turns 1..4 stay below the 15,000-token watermark.
  REQUIRE(PromptSync(loop, *c, "read big_log.txt").has_value());
  REQUIRE(PromptSync(loop, *c, "step 2").has_value());
  REQUIRE(PromptSync(loop, *c, "step 3").has_value());
  REQUIRE(PromptSync(loop, *c, "step 4").has_value());

  {
    const auto reqs = rt.Inference().RecordedRequests();
    REQUIRE(reqs.size() == 5);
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

  // Turn 5: crosses 15,000 watermark and epoch boundary -> r_stale masked.
  REQUIRE(PromptSync(loop, *c, "step 5").has_value());
  // Turn 6: stays in the same epoch -> prefix 100% byte-identical to reqs[5].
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

  REQUIRE(reqs[6].messages.size() > reqs[5].messages.size());
  for (std::size_t m = 0; m < reqs[5].messages.size(); ++m) {
    CAPTURE(m);
    CHECK(reqs[6].messages[m] == reqs[5].messages[m]);
  }
}
