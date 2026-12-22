#include "ImageTestData.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/tools/ExecutionPolicy.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <doctest/doctest.h>

#include <sys/stat.h>

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace hook_blocks_test {

using namespace std::chrono_literals;
using namespace pike::test;
using pike::EventLoop;
using pike::ai::ModelRuntime;
using pike::session::SessionCoordinator;
using pike::session::SessionOpenSpec;
using pike::session::SubmitPrompt;
using pike::session::ToolExecutionRecord;
using pike::tools::DynamicTool;
using pike::tools::DynamicToolResult;
using pike::tools::ExecutionPolicy;
using pike::tools::ToolPipeline;

std::string WriteHookScript(const std::string& dir, std::string_view name,
                            std::string_view body, bool python = true) {
  const std::string path = dir + "/" + std::string{name};
  std::string content = python ? "#!/usr/bin/env python3\n" : "#!/bin/sh\n";
  content.append(body);
  WriteFile(path, content);
  REQUIRE(::chmod(path.c_str(), 0755) == 0);
  return path;
}

std::string OneHookBody(std::string_view event, std::string_view name,
                        const std::string& script, std::string_view matcher,
                        std::string_view extra_json = {}) {
  pike::json::Writer w;
  w.BeginObject();
  w.BeginObject("hooks");
  w.BeginArray(event);
  w.BeginObject();
  if (!name.empty()) w.Field("name", std::string{name});
  if (!matcher.empty()) w.Field("matcher", std::string{matcher});
  w.StrArrayField("command", std::vector<std::string>{script});
  if (!extra_json.empty()) {
    const auto extra = pike::json::ParseDoc(extra_json);
    REQUIRE(extra.has_value());
    if (extra.has_value() && extra->Root().IsObject()) {
      auto it = extra->Root().ObjectIter();
      while (it.Next()) w.RawField(it.Key(), it.Value().AsRawJson());
    }
  }
  w.EndObject();
  w.EndArray();
  w.EndObject();
  w.EndObject();
  return w.Finish();
}

std::string TextBlocksJoined(
    const std::vector<pike::ai::ContentBlock>& blocks) {
  std::string out;
  for (const auto& b : blocks) {
    if (const auto* tb = std::get_if<pike::ai::TextBlock>(&b)) {
      out.append(tb->text);
    }
  }
  return out;
}

bool HasTextBlock(const std::vector<pike::ai::ContentBlock>& blocks) {
  for (const auto& b : blocks) {
    if (std::holds_alternative<pike::ai::TextBlock>(b)) return true;
  }
  return false;
}

bool HasImageBlock(const std::vector<pike::ai::ContentBlock>& blocks) {
  for (const auto& b : blocks) {
    if (std::holds_alternative<pike::ai::ImageBlock>(b)) return true;
  }
  return false;
}

const ToolExecutionRecord* MustTool(const pike::session::ReadModelBase& snap,
                                    std::string_view id) {
  const auto* rec = FindToolRecord(snap, id);
  REQUIRE(rec != nullptr);
  return rec;
}

const pike::ai::ModelMessage* FindToolMsg(const pike::ai::InferenceRequest& req,
                                          std::string_view id) {
  for (const auto& m : req.messages) {
    if (m.role == pike::ai::MessageRole::kTool && m.tool_call_id == id) {
      return &m;
    }
  }
  return nullptr;
}

// Asserts text is present/absent on every surface the wire serializers may
// read: `msg.content` and each `TextBlock` inside `msg.content_blocks`.
void CheckMessageTextClean(const pike::ai::ModelMessage* msg,
                           std::string_view secret, std::string_view required) {
  REQUIRE(msg != nullptr);
  if (msg == nullptr) return;
  if (HasTextBlock(msg->content_blocks)) {
    CHECK_EQ(TextBlocksJoined(msg->content_blocks), msg->content);
  }
  if (!secret.empty()) CHECK(msg->content.find(secret) == std::string::npos);
  if (!required.empty()) {
    CHECK(msg->content.find(required) != std::string::npos);
  }
  for (const auto& b : msg->content_blocks) {
    if (const auto* tb = std::get_if<pike::ai::TextBlock>(&b)) {
      if (!secret.empty()) CHECK(tb->text.find(secret) == std::string::npos);
      if (!required.empty()) {
        CHECK(tb->text.find(required) != std::string::npos);
      }
    }
  }
  if (HasTextBlock(msg->content_blocks) && !required.empty()) {
    CHECK(TextBlocksJoined(msg->content_blocks).find(required) !=
          std::string::npos);
  }
}

struct HookBlocksEnv {
  TempDir root{};
  std::string ws;
  std::string cdir;
  EventLoop loop{};
  std::unique_ptr<ToolPipeline> pipe{};
  std::unique_ptr<ModelRuntime> models{};
  std::unique_ptr<SessionCoordinator> coord{};

  HookBlocksEnv() : ws(root.Path() + "/ws"), cdir(root.Path() + "/cfg") {
    CreateDirectories(ws);
    CreateDirectories(cdir);
  }

  void WriteHooksRaw(std::string_view raw) {
    WriteFileWithParents(cdir + "/hooks.json", std::string{raw});
  }

  void WritePreAndPost(const std::vector<std::string>& pre_entries,
                       const std::vector<std::string>& post_entries) {
    auto join = [](const std::vector<std::string>& v) {
      std::string out;
      for (std::size_t i = 0; i < v.size(); ++i) {
        if (i != 0) out.push_back(',');
        out.append(v[i]);
      }
      return out;
    };
    WriteHooksRaw("{\"hooks\":{\"pre_tool_use\":[" + join(pre_entries) +
                  "],\"post_tool_use\":[" + join(post_entries) + "]}}");
  }

  void Open(pike::ai::MockScript script,
            std::vector<DynamicTool> dyn_tools = {}) {
    ToolPipeline::Config pc{};
    pc.workspace_root = ws;
    pc.artifacts_dir = root.Path() + "/artifacts";
    pc.selection.cli_tools = {"+codemode", "+tool_call"};
    pipe = std::make_unique<ToolPipeline>(loop, std::move(pc));
    for (auto& t : dyn_tools) {
      REQUIRE(pipe->RegisterTool(std::move(t)).has_value());
    }
    models = std::make_unique<ModelRuntime>(
        ModelRuntime::CreateMock(std::move(script)));

    pike::session::SessionCoordinator::Config cfg{};
    cfg.model = "mock-model";
    cfg.execution_policy = ExecutionPolicy::FullAccess();
    cfg.allow_interactions = true;
    pike::config::ResourceLoaderOptions ro{};
    ro.cwd = ws;
    ro.config_dir = cdir;
    ro.project_trust_override = false;
    cfg.resources = ro;
    cfg.mcp.mode = pike::session::SessionMcpMode::kExplicitOnly;
    cfg.mcp.explicit_servers = {MakeFakeStdioMcpServer(
        "demo", "normal", pike::tools::ToolExposure::kDirect)};
    cfg.mcp.fail_fast = true;

    auto spec = SessionOpenSpec::InMemory("hook-blocks-inmem");
    spec.cwd = ws;
    auto opened = SessionCoordinator::Open(loop, *models, *pipe, std::move(cfg),
                                           std::move(spec));
    REQUIRE(opened.has_value());
    if (!opened.has_value()) return;
    coord = std::move(*opened);
    REQUIRE(WaitForMcpStartup(loop, *coord, 15s).has_value());
  }

  bool SubmitSettled(std::string_view text = "go") {
    if (coord == nullptr) return false;
    if (!coord->Submit(SubmitPrompt{.prompt = std::string{text}}).has_value()) {
      return false;
    }
    return PumpUntil(loop, [&] { return coord->turn_settled(); }, 30s);
  }

  [[nodiscard]] SessionCoordinator& C() {
    REQUIRE(coord != nullptr);
    return *coord;
  }
};

std::string WrapMcpEchoToolCall(std::string_view text) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("name", "mcp__demo__echo");
  w.BeginObject("arguments");
  w.Field("text", text);
  w.EndObject();
  w.EndObject();
  return w.Finish();
}

std::string SingleHookEntry(const std::string& script, std::string_view matcher,
                            std::string_view extra_json = {}) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("matcher", std::string{matcher});
  w.StrArrayField("command", std::vector<std::string>{script});
  if (!extra_json.empty()) {
    const auto extra = pike::json::ParseDoc(extra_json);
    REQUIRE(extra.has_value());
    if (extra.has_value() && extra->Root().IsObject()) {
      auto it = extra->Root().ObjectIter();
      while (it.Next()) w.RawField(it.Key(), it.Value().AsRawJson());
    }
  }
  w.EndObject();
  return w.Finish();
}

}  // namespace hook_blocks_test

TEST_CASE(
    "HookBlocks: post_tool_use updated_output redacts MCP content_blocks "
    "across "
    "direct, tool_call, and script routes") {
  using namespace hook_blocks_test;
  ScopedEnv depth_env("PIKE_HOOK_DEPTH", std::nullopt);
  constexpr std::string_view kSecret = "MCP_SECRET_TOKEN_7A9B3C";
  HookBlocksEnv env;
  const std::string redact_py =
      WriteHookScript(env.root.Path(), "mcp_redact.py",
                      "import json, sys\n"
                      "o = json.loads(sys.stdin.read())\n"
                      "out = o['tool']['output'].replace('" +
                          std::string{kSecret} +
                          "', '[REDACTED]')\n"
                          "print(json.dumps({'updated_output': out}))\n");
  env.WriteHooksRaw(
      OneHookBody("post_tool_use", "mcp-dlp", redact_py, "mcp__demo__echo"));

  const std::string code =
      "const r = await tools.mcp__demo__echo({text:'" + std::string{kSecret} +
      "'});"
      "text('SCRIPT_SAW=' + (typeof r === 'string' ? r : JSON.stringify(r)));";
  env.Open(
      {.turns = {pike::test::ToolTurn(
                     {MakeToolCall("mcp_d", "mcp__demo__echo",
                                   R"({"text":"MCP_SECRET_TOKEN_7A9B3C"})"),
                      MakeToolCall("mcp_tc", "tool_call",
                                   WrapMcpEchoToolCall(kSecret)),
                      CodemodeCall("cm_mcp_dlp", code)}),
                 pike::test::TextTurn("redaction done")}});

  std::vector<pike::tools::HookCompleted> hcs;
  auto hc_sub = pike::test::OnPatch<pike::tools::HookCompleted>(
      env.C(), [&](const pike::tools::HookCompleted& h) { hcs.push_back(h); });
  REQUIRE(env.SubmitSettled("run mcp redaction"));
  REQUIRE(hcs.size() == 3U);
  for (const auto& h : hcs) CHECK(h.status == "completed");
  const auto& snap = env.coord->Snapshot();
  for (const std::string_view id : {"mcp_d", "mcp_tc"}) {
    CAPTURE(id);
    const auto* rec = MustTool(snap, id);
    CHECK(rec->success);
    CHECK(rec->content.find(kSecret) == std::string::npos);
    CHECK(rec->content.find("[REDACTED]") != std::string::npos);
    CHECK(HasTextBlock(rec->content_blocks));
    CHECK(TextBlocksJoined(rec->content_blocks) == rec->content);
    for (const auto& b : rec->content_blocks) {
      if (const auto* tb = std::get_if<pike::ai::TextBlock>(&b)) {
        CHECK(tb->text.find(kSecret) == std::string::npos);
      }
    }
  }

  const auto* outer = MustTool(snap, "cm_mcp_dlp");
  CAPTURE(outer->content);
  CHECK(outer->success);
  CHECK(outer->content.find("SCRIPT_SAW=") != std::string::npos);
  CHECK(outer->content.find("[REDACTED]") != std::string::npos);
  CHECK(outer->content.find(kSecret) == std::string::npos);

  const auto& reqs = env.models->Inference().RecordedRequests();
  REQUIRE(!reqs.empty());
  CheckMessageTextClean(FindToolMsg(reqs.back(), "mcp_d"), kSecret,
                        "[REDACTED]");
  CheckMessageTextClean(FindToolMsg(reqs.back(), "mcp_tc"), kSecret,
                        "[REDACTED]");
  CheckMessageTextClean(FindToolMsg(reqs.back(), "cm_mcp_dlp"), kSecret,
                        "[REDACTED]");
}

TEST_CASE(
    "HookBlocks: updated_output removes secret sibling fields and syncs media "
    "content_blocks on dynamic tools") {
  using namespace hook_blocks_test;
  ScopedEnv depth_env("PIKE_HOOK_DEPTH", std::nullopt);
  constexpr std::string_view kSecret = "DYN_SIBLING_SECRET_5511";

  SUBCASE("sibling stderr key is never served raw in details_json or script") {
    HookBlocksEnv env;
    const std::string redact_py = WriteHookScript(
        env.root.Path(), "dyn_redact.py",
        "print('{\"updated_output\":\"CLEAN_DYN_REDACTED\"}')\n", true);
    env.WriteHooksRaw(
        OneHookBody("post_tool_use", "dyn-dlp", redact_py, "dyn_struct"));

    DynamicTool t{};
    t.schema = {.name = "dyn_struct",
                .description = "structured output with siblings",
                .parameters_json = R"({"type":"object"})"};
    t.exposure = pike::tools::ToolExposure::kDirect;
    t.output_schema_json =
        R"({"type":"object","properties":{"output":{"type":"string"},"stderr":{"type":"string"}}})";
    t.start = [](const pike::tools::ToolCallRequest&,
                 DynamicTool::CompletionCallback done) -> pike::AsyncOp {
      DynamicToolResult r{};
      r.content = "raw DYN_SIBLING_SECRET_5511";
      r.content_blocks = {pike::ai::TextBlock{.text = r.content}};
      r.structured_json =
          R"({"output":"raw DYN_SIBLING_SECRET_5511","stderr":"err DYN_SIBLING_SECRET_5511"})";
      done(std::move(r));
      return {};
    };

    const std::string code =
        "const r = await tools.dyn_struct({});"
        "text('DYN_SCRIPT=' + JSON.stringify(r));";
    env.Open({.turns = {pike::test::ToolTurn(
                            {MakeToolCall("dyn_d", "dyn_struct", "{}"),
                             CodemodeCall("cm_dyn_sib", code)}),
                        pike::test::TextTurn("done")}},
             {std::move(t)});
    REQUIRE(env.SubmitSettled());

    const auto* rec = MustTool(env.coord->Snapshot(), "dyn_d");
    CHECK(rec->success);
    CHECK(rec->content == "CLEAN_DYN_REDACTED");
    CHECK(rec->details_json.find(kSecret) == std::string::npos);
    CHECK(TextBlocksJoined(rec->content_blocks) == rec->content);

    const auto* outer = MustTool(env.coord->Snapshot(), "cm_dyn_sib");
    CAPTURE(outer->content);
    CHECK(outer->success);
    CHECK(outer->content.find("CLEAN_DYN_REDACTED") != std::string::npos);
    CHECK(outer->content.find(kSecret) == std::string::npos);

    const auto& reqs = env.models->Inference().RecordedRequests();
    REQUIRE(!reqs.empty());
    CheckMessageTextClean(FindToolMsg(reqs.back(), "dyn_d"), kSecret,
                          "CLEAN_DYN_REDACTED");
    CheckMessageTextClean(FindToolMsg(reqs.back(), "cm_dyn_sib"), kSecret,
                          "CLEAN_DYN_REDACTED");
  }

  SUBCASE(
      "multiple TextBlocks collapse into one at first position, media kept") {
    HookBlocksEnv env;
    const std::string redact_sh = WriteHookScript(
        env.root.Path(), "media_redact.sh",
        "echo '{\"updated_output\":\"MEDIA_CLEAN_TEXT\"}'\n", false);
    env.WriteHooksRaw(
        OneHookBody("post_tool_use", "media-dlp", redact_sh, "dyn_media"));

    DynamicTool t{};
    t.schema = {.name = "dyn_media",
                .description = "text and image blocks",
                .parameters_json = R"({"type":"object"})"};
    t.exposure = pike::tools::ToolExposure::kDirect;
    t.start = [](const pike::tools::ToolCallRequest&,
                 DynamicTool::CompletionCallback done) -> pike::AsyncOp {
      DynamicToolResult r{};
      r.content = "raw DYN_SIBLING_SECRET_5511";
      r.content_blocks = {
          pike::ai::TextBlock{.text = "first DYN_SIBLING_SECRET_5511"},
          pike::ai::ImageBlock{.data = "aW1n", .mime_type = "image/png"},
          pike::ai::TextBlock{.text = "second DYN_SIBLING_SECRET_5511"}};
      done(std::move(r));
      return {};
    };

    env.Open({.turns = {pike::test::ToolTurn(
                            {MakeToolCall("dm_1", "dyn_media", "{}")}),
                        pike::test::TextTurn("done")}},
             {std::move(t)});
    REQUIRE(env.SubmitSettled());

    const auto* rec = MustTool(env.coord->Snapshot(), "dm_1");
    REQUIRE(rec->content_blocks.size() == 2U);
    const auto* tb0 = std::get_if<pike::ai::TextBlock>(&rec->content_blocks[0]);
    const auto* ib1 =
        std::get_if<pike::ai::ImageBlock>(&rec->content_blocks[1]);
    REQUIRE(tb0 != nullptr);
    REQUIRE(ib1 != nullptr);
    CHECK(tb0->text == "MEDIA_CLEAN_TEXT");
    CHECK(ib1->data == "aW1n");
    CHECK(ib1->mime_type == "image/png");

    const auto& reqs = env.models->Inference().RecordedRequests();
    REQUIRE(!reqs.empty());
    CheckMessageTextClean(FindToolMsg(reqs.back(), "dm_1"),
                          "DYN_SIBLING_SECRET_5511", "MEDIA_CLEAN_TEXT");
  }
}

TEST_CASE(
    "HookBlocks: MCP pre/post additional_context and exit-2 feedback reach "
    "model "
    "when content_blocks has TextBlocks") {
  using namespace hook_blocks_test;
  ScopedEnv depth_env("PIKE_HOOK_DEPTH", std::nullopt);
  HookBlocksEnv env;
  const std::string pre_py = WriteHookScript(
      env.root.Path(), "pre_ctx.py",
      "print('{\"additional_context\":\"PRE_CTX_ON_MCP_BLOCK\"}')\n", true);
  const std::string post_py = WriteHookScript(
      env.root.Path(), "post_ctx.py",
      "print('{\"additional_context\":\"POST_CTX_ON_MCP_BLOCK\"}')\n", true);
  const std::string ex2_sh =
      WriteHookScript(env.root.Path(), "post_ex2.sh",
                      "echo 'EXIT2_FEEDBACK_MCP_BLOCK' >&2\nexit 2\n", false);

  pike::json::Writer pw;
  pw.BeginObject();
  pw.StrArrayField("command", std::vector<std::string>{pre_py});
  pw.Field("matcher", "mcp__demo__echo");
  pw.EndObject();
  const std::string pre_entry = pw.Finish();

  std::vector<std::string> post_entries{
      SingleHookEntry(post_py, "mcp__demo__echo"),
      SingleHookEntry(ex2_sh, "mcp__demo__echo")};
  env.WritePreAndPost({pre_entry}, post_entries);

  env.Open(
      {.turns = {pike::test::ToolTurn(
                     {MakeToolCall("ctx_mcp_d", "mcp__demo__echo",
                                   R"({"text":"hello_mcp_ctx"})"),
                      MakeToolCall("ctx_mcp_tc", "tool_call",
                                   WrapMcpEchoToolCall("hello_mcp_ctx_tc"))}),
                 pike::test::TextTurn("ctx done")}});
  REQUIRE(env.SubmitSettled());

  const auto& reqs = env.models->Inference().RecordedRequests();
  REQUIRE(!reqs.empty());
  for (const std::string_view id : {"ctx_mcp_d", "ctx_mcp_tc"}) {
    CAPTURE(id);
    const auto* tm = FindToolMsg(reqs.back(), id);
    REQUIRE(tm != nullptr);
    CHECK(HasTextBlock(tm->content_blocks));
    CheckMessageTextClean(tm, "", "<hook_context>");
    CheckMessageTextClean(tm, "", "PRE_CTX_ON_MCP_BLOCK");
    CheckMessageTextClean(tm, "", "POST_CTX_ON_MCP_BLOCK");
    CheckMessageTextClean(tm, "", "EXIT2_FEEDBACK_MCP_BLOCK");

    const auto* rec = MustTool(env.coord->Snapshot(), id);
    CHECK(HasTextBlock(rec->content_blocks));
    const std::string rec_blocks = TextBlocksJoined(rec->content_blocks);
    CHECK(rec_blocks.find("PRE_CTX_ON_MCP_BLOCK") != std::string::npos);
    CHECK(rec_blocks.find("POST_CTX_ON_MCP_BLOCK") != std::string::npos);
    CHECK(rec_blocks.find("EXIT2_FEEDBACK_MCP_BLOCK") != std::string::npos);
  }
}

TEST_CASE(
    "HookBlocks: nested codemode contexts reach model text blocks when outer "
    "script emits an image") {
  using namespace hook_blocks_test;
  ScopedEnv depth_env("PIKE_HOOK_DEPTH", std::nullopt);
  HookBlocksEnv env;
  const std::string pre_sh = WriteHookScript(
      env.root.Path(), "nest_pre_ctx.sh",
      "echo '{\"additional_context\":\"NESTED_PRE_CTX_WITH_IMG\"}'\n", false);
  const std::string outer_post_sh = WriteHookScript(
      env.root.Path(), "outer_post_ctx.sh",
      "echo '{\"additional_context\":\"OUTER_CM_POST_CTX_IMG\"}'\n", false);

  pike::json::Writer pre_w;
  pre_w.BeginObject();
  pre_w.StrArrayField("command", std::vector<std::string>{pre_sh});
  pre_w.Field("matcher", "bash");
  pre_w.EndObject();
  env.WritePreAndPost({pre_w.Finish()},
                      {SingleHookEntry(outer_post_sh, "codemode")});

  const std::string png = MakeMinimalPng(4U, 2U);
  const std::string b64 = pike::Base64Encode(std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(png.data()), png.size()});
  const std::string code =
      "const r = await tools.bash({command:'printf nested_img_body'});"
      "image('data:image/png;base64," +
      b64 +
      "');"
      "text('IMG_SCRIPT_DONE:' + r.output);";

  env.Open({.turns = {pike::test::ToolTurn({CodemodeCall("cm_with_img", code)}),
                      pike::test::TextTurn("img turn done")}});
  REQUIRE(env.SubmitSettled());

  const auto* rec = MustTool(env.coord->Snapshot(), "cm_with_img");
  CAPTURE(rec->content);
  CHECK(rec->success);
  CHECK(rec->content.find("IMG_SCRIPT_DONE") != std::string::npos);
  CHECK(rec->content.find("NESTED_PRE_CTX_WITH_IMG") != std::string::npos);
  CHECK(rec->content.find("OUTER_CM_POST_CTX_IMG") != std::string::npos);
  REQUIRE(HasImageBlock(rec->content_blocks));

  const auto& reqs = env.models->Inference().RecordedRequests();
  REQUIRE(!reqs.empty());
  const auto* tm = FindToolMsg(reqs.back(), "cm_with_img");
  REQUIRE(tm != nullptr);
  REQUIRE(HasImageBlock(tm->content_blocks));
  CHECK(HasTextBlock(tm->content_blocks));
  for (const auto& b : tm->content_blocks) {
    if (const auto* ib = std::get_if<pike::ai::ImageBlock>(&b)) {
      CHECK_FALSE(ib->data.empty());
    }
  }
  CheckMessageTextClean(tm, "", "<hook_context>");
  CheckMessageTextClean(tm, "", "NESTED_PRE_CTX_WITH_IMG");
  CheckMessageTextClean(tm, "", "OUTER_CM_POST_CTX_IMG");
  CheckMessageTextClean(tm, "", "IMG_SCRIPT_DONE");
}
