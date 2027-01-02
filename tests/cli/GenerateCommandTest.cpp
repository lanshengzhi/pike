#include <doctest/doctest.h>

#include "ImageTestData.hpp"
#include "LoopbackHttpServer.hpp"
#include "PikeE2ERunner.hpp"
#include "TestUtils.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/cli/CliApp.hpp"
#include "pike/cli/DaemonCommand.hpp"
#include "pike/cli/GenerateCommand.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/MediaBlobStore.hpp"
#include "pike/support/UniqueFd.hpp"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace generate_cmd_test {

using pike::EventLoop;
using pike::HttpClient;
using pike::ai::DeclaredModelEntry;
using pike::ai::InputModality;
using pike::ai::ModelRuntime;
using pike::ai::ProviderProtocol;
using pike::ai::RuntimeConfig;
using pike::ai::ThinkingLevel;
using pike::cli::DaemonServer;
using pike::cli::GenerateInvestigateOptions;
using pike::cli::GenerateOutputSchemaWire;
using pike::cli::GenerateRuntimeOptions;
using pike::cli::GenerateTextRequest;
using pike::cli::GenerateTextResponse;
using pike::cli::MakeGenerateErrorWire;
using pike::cli::ParsePikeCli;
using pike::cli::RunGenerateTextCoroutine;
using pike::testing::HttpResponseScript;
using pike::testing::LoopbackHttpServer;

std::string ExtractHttpBody(std::string_view raw_req) {
  const std::size_t sep = raw_req.find("\r\n\r\n");
  if (sep == std::string_view::npos) {
    return {};
  }
  return std::string{raw_req.substr(sep + 4U)};
}

HttpResponseScript MakeOpenAiChatSse(std::string_view content,
                                     std::string_view model = "gpt-test",
                                     std::int64_t in_tok = 12,
                                     std::int64_t out_tok = 7) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("model", model);
  w.BeginArray("choices");
  w.BeginObject();
  w.BeginObject("delta");
  w.Field("content", content);
  w.EndObject();
  w.Field("finish_reason", "stop");
  w.EndObject();
  w.EndArray();
  w.BeginObject("usage");
  w.Field("prompt_tokens", in_tok);
  w.Field("completion_tokens", out_tok);
  w.Field("total_tokens", in_tok + out_tok);
  w.EndObject();
  w.EndObject();
  return HttpResponseScript{
      .status = 200,
      .headers = {{"Content-Type", "text/event-stream"}},
      .chunks = {"data: " + w.Finish() + "\n\ndata: [DONE]\n\n"},
  };
}

HttpResponseScript MakeOpenAiChatToolCallSse(std::string_view call_id,
                                             std::string_view tool_name,
                                             std::string_view args_json) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("model", "gpt-test");
  w.BeginArray("choices");
  w.BeginObject();
  w.BeginObject("delta");
  w.BeginArray("tool_calls");
  w.BeginObject();
  w.Field("index", 0);
  w.Field("id", call_id);
  w.Field("type", "function");
  w.BeginObject("function");
  w.Field("name", tool_name);
  w.Field("arguments", args_json);
  w.EndObject();
  w.EndObject();
  w.EndArray();
  w.EndObject();
  w.Field("finish_reason", "tool_calls");
  w.EndObject();
  w.EndArray();
  w.EndObject();
  return HttpResponseScript{
      .status = 200,
      .headers = {{"Content-Type", "text/event-stream"}},
      .chunks = {"data: " + w.Finish() + "\n\ndata: [DONE]\n\n"},
  };
}

HttpResponseScript MakeHttp400(std::string body) {
  return HttpResponseScript{
      .status = 400,
      .status_text = "Bad Request",
      .headers = {{"Content-Type", "application/json"}},
      .chunks = {std::move(body)},
  };
}

std::string MakeMinimalPdf(int pages = 2) {
  return "%PDF-1.7\n"
         "1 0 obj << /Type /Catalog /Pages 2 0 R >> endobj\n"
         "2 0 obj << /Type /Pages /Count " +
         std::to_string(pages) +
         " >> endobj\n"
         "%%EOF\n";
}

pike::Result<GenerateTextResponse> RunGenerateSync(
    EventLoop& loop, GenerateTextRequest req, GenerateRuntimeOptions opts,
    pike::CancelToken token = {},
    std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
  std::optional<pike::Result<GenerateTextResponse>> out;
  const pike::OpId done = loop.CreateOp();
  pike::AsyncOp op = pike::StartTask(
      loop,
      RunGenerateTextCoroutine(loop, std::move(req), std::move(opts),
                               std::move(token)),
      [&out, &loop, done](pike::Result<GenerateTextResponse> res) {
        out.emplace(std::move(res));
        loop.Complete(done);
      });
  if (!out.has_value()) {
    const auto st = loop.RunUntil(done, EventLoop::Now() + timeout);
    if (!st.has_value()) {
      op.Cancel();
      return std::unexpected(st.error());
    }
  }
  REQUIRE(out.has_value());
  return std::move(*out);
}

pike::UniqueFd ConnectUnix(const std::string& socket_path) {
  const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  REQUIRE(fd >= 0);
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  REQUIRE(socket_path.size() < sizeof(addr.sun_path));
  std::memcpy(addr.sun_path, socket_path.data(), socket_path.size());
  REQUIRE(::connect(fd, reinterpret_cast<const sockaddr*>(&addr),
                    sizeof(addr)) == 0);
  return pike::UniqueFd{fd};
}

std::string SendLineAndReadOne(EventLoop& loop, const std::string& socket_path,
                               std::string_view line) {
  pike::UniqueFd fd = ConnectUnix(socket_path);
  std::string payload{line};
  payload.push_back('\n');
  REQUIRE(::write(fd.Get(), payload.data(), payload.size()) ==
          static_cast<ssize_t>(payload.size()));

  std::string resp;
  REQUIRE(pike::test::PumpUntil(
      loop,
      [&]() {
        char buf[4096];
        const ssize_t n = ::recv(fd.Get(), buf, sizeof(buf), MSG_DONTWAIT);
        if (n > 0) {
          resp.append(buf, static_cast<std::size_t>(n));
        }
        return resp.find('\n') != std::string::npos;
      },
      std::chrono::seconds{5}));
  const std::size_t nl = resp.find('\n');
  return resp.substr(0, nl);
}

}  // namespace generate_cmd_test

namespace {
using generate_cmd_test::ConnectUnix;
using generate_cmd_test::DaemonServer;
using generate_cmd_test::DeclaredModelEntry;
using generate_cmd_test::EventLoop;
using generate_cmd_test::ExtractHttpBody;
using generate_cmd_test::GenerateInvestigateOptions;
using generate_cmd_test::GenerateOutputSchemaWire;
using generate_cmd_test::GenerateRuntimeOptions;
using generate_cmd_test::GenerateTextRequest;
using generate_cmd_test::GenerateTextResponse;
using generate_cmd_test::HttpClient;
using generate_cmd_test::HttpResponseScript;
using generate_cmd_test::InputModality;
using generate_cmd_test::LoopbackHttpServer;
using generate_cmd_test::MakeGenerateErrorWire;
using generate_cmd_test::MakeHttp400;
using generate_cmd_test::MakeOpenAiChatSse;
using generate_cmd_test::MakeOpenAiChatToolCallSse;
using generate_cmd_test::ModelRuntime;
using generate_cmd_test::ParsePikeCli;
using generate_cmd_test::ProviderProtocol;
using generate_cmd_test::RunGenerateSync;
using generate_cmd_test::RuntimeConfig;
using generate_cmd_test::SendLineAndReadOne;
using generate_cmd_test::ThinkingLevel;
}  // namespace

TEST_CASE("GenerateCommand: CLI parsing and help surface") {
  const std::vector<std::string_view> argv = {
      "pike", "generate", "--json", "--model", "default", "--prompt", "hi"};
  const auto plan = ParsePikeCli(argv);
  REQUIRE(plan.has_value());
  CHECK(plan->action == pike::cli::CliAction::kGenerate);
  REQUIRE(plan->generate_args.size() == 5U);
  CHECK(plan->generate_args[0] == "--json");
  CHECK(plan->generate_args[4] == "hi");

  const std::vector<std::string_view> with_dir = {
      "pike", "--agent-dir", "/tmp/custom-agent", "generate", "--help"};
  const auto plan2 = ParsePikeCli(with_dir);
  REQUIRE(plan2.has_value());
  CHECK(plan2->action == pike::cli::CliAction::kGenerate);
  CHECK(plan2->agent_dir == "/tmp/custom-agent");

  CHECK(pike::cli::FormatPikeHelp().find("generate") != std::string::npos);
  CHECK(pike::cli::FormatGenerateHelp().find("--json") != std::string::npos);
}

TEST_CASE(
    "GenerateCommand: single-shot model resolution, thinking clamping, "
    "attachments, schema fallback, timeout, and error redaction") {
  EventLoop loop;
  auto http_res = HttpClient::Create(loop);
  REQUIRE(http_res.has_value());
  HttpClient& http = *http_res;

  std::vector<std::string> captured_bodies;
  std::deque<HttpResponseScript> queue;
  LoopbackHttpServer srv(loop, [&](std::string_view raw) {
    captured_bodies.push_back(ExtractHttpBody(raw));
    REQUIRE_FALSE(queue.empty());
    auto script = std::move(queue.front());
    queue.pop_front();
    return script;
  });
  REQUIRE(srv.ok());

  RuntimeConfig cfg{};
  cfg.providers["gw"] = {
      .protocol = ProviderProtocol::kOpenAiChatCompletions,
      .base_url = srv.BaseUrl() + "/v1",
      .stored_api_key = "sk-secret-key-12345",
  };
  cfg.default_provider = "gw";
  cfg.default_model = "gw/fast-model";
  cfg.declared_models["gw"] = {
      DeclaredModelEntry{
          .id = "fast-model",
          .input_modalities = {InputModality::kText, InputModality::kImage,
                               InputModality::kDocument},
          .reasoning_levels = std::vector<ThinkingLevel>{ThinkingLevel::kLow}},
      DeclaredModelEntry{.id = "text-only",
                         .input_modalities = {InputModality::kText},
                         .reasoning_levels = std::vector<ThinkingLevel>{}},
  };
  ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));
  const std::string branch_schema =
      R"({"type":"object","properties":{"branch":{"type":"string"}},"required":["branch"]})";

  SUBCASE(
      "default model, explicit unknown model fail-fast, and thinking "
      "clamping") {
    queue.push_back(MakeOpenAiChatSse("hello title", "gw/fast-model-v2"));
    GenerateTextRequest req{};
    req.model = "default";
    req.thinking = "high";  // Clamped to kLow by fast-model!
    req.system_prompt = "Be brief.";
    req.prompt = "Generate a title";
    req.max_tokens = 64;
    req.temperature = 0.2;

    const auto res =
        RunGenerateSync(loop, std::move(req), {.shared_runtime = &rt});
    REQUIRE(res.has_value());
    CHECK(res->text == "hello title");
    CHECK(res->provider == "gw");
    CHECK(res->model == "gw/fast-model");
    CHECK(res->response_model == "gw/fast-model-v2");
    REQUIRE(res->usage.has_value());
    CHECK(res->usage->input == 12);
    CHECK(res->usage->output == 7);
    REQUIRE(captured_bodies.size() == 1U);
    const auto doc = pike::json::ParseDoc(captured_bodies[0]);
    REQUIRE(doc.has_value());
    CHECK(doc->Root().GetString("reasoning_effort") == "low");
    CHECK(doc->Root().GetInt64("max_tokens") == 64);

    // Explicit unknown model slug fails fast without hitting upstream.
    GenerateTextRequest bad_req{};
    bad_req.model = "gw/does-not-exist";
    bad_req.prompt = "hi";
    const auto bad_res =
        RunGenerateSync(loop, std::move(bad_req), {.shared_runtime = &rt});
    REQUIRE_FALSE(bad_res.has_value());
    CHECK(bad_res.error().code == pike::ErrorCode::kNotFound);
    CHECK(captured_bodies.size() == 1U);
  }

  SUBCASE("HTTP 413 does not resend a text-only prompt") {
    const std::string png = pike::test::MakeMinimalPng(4, 4);
    const auto data = pike::Base64Encode(
        {reinterpret_cast<const std::uint8_t*>(png.data()), png.size()});
    queue.push_back(
        {.status = 413,
         .status_text = "Payload Too Large",
         .chunks = {R"({"error":{"message":"request too large"}})"}});
    queue.push_back(MakeOpenAiChatSse("unexpected retry"));
    GenerateTextRequest req{.prompt = "Summarize this screenshot"};
    req.attachments = {{.data = data, .filename = "image.png"}};
    const auto res =
        RunGenerateSync(loop, std::move(req), {.shared_runtime = &rt});
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().sys_or_http_code == 413);
    CHECK(captured_bodies.size() == 1U);
  }

  SUBCASE("attachments path/inline dedup and HTTP 400 text-only retry") {
    pike::test::TempDir tmp;
    const std::string png = pike::test::MakeMinimalPng(4, 4);
    const auto img_path = std::filesystem::path{tmp.Path()} / "shot.png";
    pike::test::WriteFile(img_path, png);
    const std::string png_b64 = pike::Base64Encode(
        {reinterpret_cast<const std::uint8_t*>(png.data()), png.size()});

    // Upstream rejects image on attempt 1 with HTTP 400, succeeds text-only on
    // attempt 2.
    queue.push_back(MakeHttp400(
        R"({"error":{"message":"This model does not support image_url inputs"}})"));
    queue.push_back(MakeOpenAiChatSse("fallback title"));

    GenerateTextRequest req{};
    req.prompt = "Summarize this screenshot";
    // Same image passed via path and inline base64 -> deduplicated to 1 block.
    req.attachments = {
        pike::AttachmentInput{.path = img_path.string()},
        pike::AttachmentInput{.data = png_b64, .filename = "dup.png"},
    };
    const auto res =
        RunGenerateSync(loop, std::move(req), {.shared_runtime = &rt});
    REQUIRE(res.has_value());
    CHECK(res->text == "fallback title");
    REQUIRE(captured_bodies.size() == 2U);

    // Attempt 1 sent 1 text + 1 deduplicated image_url block.
    const auto d1 = pike::json::ParseDoc(captured_bodies[0]);
    REQUIRE(d1.has_value());
    const auto c1 = d1->Root().Find("messages").At(0).Find("content");
    REQUIRE(c1.IsArray());
    CHECK(c1.Size() == 2U);
    CHECK(c1.At(1).GetString("type") == "image_url");

    // Attempt 2 retried text-only without image_url and recorded a warning.
    const auto d2 = pike::json::ParseDoc(captured_bodies[1]);
    REQUIRE(d2.has_value());
    CHECK(d2->Root().Find("messages").At(0).Find("content").IsString());
    REQUIRE_FALSE(res->warnings.empty());
  }

  SUBCASE("output_schema native success forwards schema natively in one POST") {
    queue.push_back(MakeOpenAiChatSse(R"({"branch":"feat/native"})"));

    GenerateTextRequest req{};
    req.prompt = "Generate a git branch name";
    req.output_schema = GenerateOutputSchemaWire{
        .name = "branch_name",
        .json_schema = pike::json::RawJson{branch_schema},
        .strict = true,
    };

    const auto res =
        RunGenerateSync(loop, std::move(req), {.shared_runtime = &rt});
    REQUIRE(res.has_value());
    REQUIRE(res->json.has_value());
    const auto parsed_json = pike::json::ParseDoc(res->json->str);
    REQUIRE(parsed_json.has_value());
    CHECK(parsed_json->Root().GetString("branch") == "feat/native");
    REQUIRE(captured_bodies.size() == 1U);

    const auto d1 = pike::json::ParseDoc(captured_bodies[0]);
    REQUIRE(d1.has_value());
    CHECK(d1->Root().Find("response_format").IsObject());
    // Native path does not inject prompt-enforced schema instructions: with no
    // caller system prompt, only the single user message is sent.
    CHECK(d1->Root().Find("messages").Size() == 1U);
  }

  SUBCASE("HTTP 400 schema fallback still requires one complete JSON value") {
    // Existing HTTP 400 fallback mechanics remain until #254 removes them
    // (decision: final reconciliation Q57 keeps fallback removal separate).
    // However, every structured reply -- including a fallback reply -- must
    // satisfy L1 §3 single-value JSON and normal completion (#349).
    GenerateTextRequest req{};
    req.prompt = "Generate a git branch name";
    req.output_schema = GenerateOutputSchemaWire{
        .name = "branch_name",
        .json_schema = pike::json::RawJson{branch_schema},
        .strict = true,
    };

    SUBCASE("clean JSON reply on fallback succeeds") {
      queue.push_back(MakeHttp400(
          R"({"error":{"message":"unknown field response_format"}})"));
      queue.push_back(MakeOpenAiChatSse(R"({"branch":"feat/blob-store"})"));

      const auto res =
          RunGenerateSync(loop, std::move(req), {.shared_runtime = &rt});
      REQUIRE(res.has_value());
      REQUIRE(res->json.has_value());
      const auto parsed_json = pike::json::ParseDoc(res->json->str);
      REQUIRE(parsed_json.has_value());
      CHECK(parsed_json->Root().GetString("branch") == "feat/blob-store");
      REQUIRE(captured_bodies.size() == 2U);

      const auto d1 = pike::json::ParseDoc(captured_bodies[0]);
      REQUIRE(d1.has_value());
      CHECK(d1->Root().Find("response_format").IsObject());

      const auto d2 = pike::json::ParseDoc(captured_bodies[1]);
      REQUIRE(d2.has_value());
      CHECK_FALSE(static_cast<bool>(d2->Root().Find("response_format")));
      CHECK(captured_bodies[1].find("Respond ONLY with valid JSON") !=
            std::string::npos);
      REQUIRE_FALSE(res->warnings.empty());
    }

    SUBCASE("fenced JSON reply on fallback is rejected without a third POST") {
      queue.push_back(MakeHttp400(
          R"({"error":{"message":"unknown field response_format"}})"));
      queue.push_back(
          MakeOpenAiChatSse("```json\n{\"branch\":\"feat/blob-store\"}\n```"));

      const auto res =
          RunGenerateSync(loop, std::move(req), {.shared_runtime = &rt});
      REQUIRE_FALSE(res.has_value());
      CHECK(res.error().code == pike::ErrorCode::kParseError);
      CHECK(captured_bodies.size() == 2U);
    }
  }

  SUBCASE("timeout_ms aborts hung request and redacts upstream errors") {
    queue.push_back(HttpResponseScript{.hang = true});
    GenerateTextRequest req{};
    req.prompt = "hang please";
    req.timeout_ms = 60U;

    const auto res =
        RunGenerateSync(loop, std::move(req), {.shared_runtime = &rt});
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().code == pike::ErrorCode::kTimeout);

    const auto err_wire = MakeGenerateErrorWire(
        pike::MakeError(pike::ErrorCode::kUpstreamBadRequest,
                        "HTTP 400 with Bearer sk-topsecret12345\n{\"error\":"
                        "\"raw upstream secret body\"}")
            .WithSysOrHttpCode(400));
    CHECK(err_wire.code == "upstream_bad_request");
    CHECK(err_wire.http_status == 400);
    CHECK(err_wire.message.find("sk-topsecret12345") == std::string::npos);
    CHECK(err_wire.message.find("raw upstream secret body") ==
          std::string::npos);
  }
}

TEST_CASE("GenerateCommand: standalone pike generate --json E2E") {
  pike::test::TempDir tmp;
  const auto agent_dir = std::filesystem::path{tmp.Path()} / "agent";
  const auto cwd_dir = std::filesystem::path{tmp.Path()} / "workspace";
  std::error_code ec;
  std::filesystem::create_directories(agent_dir, ec);
  std::filesystem::create_directories(cwd_dir, ec);

  // Poison workspace `.pike/config.json` with invalid JSON to verify
  // single-shot `pike generate` performs ZERO `.pike/` reads!
  pike::test::WriteFileWithParents(cwd_dir / ".pike" / "config.json",
                                   "{not valid json!!!");

  const auto sse_path = std::filesystem::path{tmp.Path()} / "reply.sse";
  pike::test::WriteFile(
      sse_path,
      "data: "
      R"({"choices":[{"delta":{"content":"{\"title\":\"Clean Title\"}"},"finish_reason":"stop"}],"usage":{"prompt_tokens":10,"completion_tokens":4,"total_tokens":14}})"
      "\n\ndata: [DONE]\n\n");

  const std::vector<std::string> env = {
      "PATH=/usr/bin:/bin",
      "PIKE_AGENT_DIR=" + agent_dir.string(),
      "PIKE_PROVIDER=mock",
      "PIKE_MOCK_SSE=" + sse_path.string(),
  };

  const std::string stdin_req =
      R"({"prompt":"Generate a thread title","output_schema":{"name":"title","json_schema":{"type":"object","properties":{"title":{"type":"string"}},"required":["title"]},"strict":true}})";

  const auto res = pike::test::RunPikeWithStreams(
      {"generate", "--json"}, env,
      {.cwd = cwd_dir.string(), .stdin_text = stdin_req});
  CAPTURE(res.stderr_text);
  CAPTURE(res.stdout_text);
  REQUIRE(res.exit_code == 0);

  const auto doc = pike::json::ParseDoc(res.stdout_text);
  REQUIRE(doc.has_value());
  CHECK(doc->Root().GetString("text") == R"({"title":"Clean Title"})");
  CHECK(doc->Root().Find("json").GetString("title") == "Clean Title");
  CHECK(doc->Root().GetString("provider") == "mock");

  // Invalid JSON stdin returns structured redacted error JSON and exits
  // non-zero.
  const auto bad = pike::test::RunPikeWithStreams(
      {"generate", "--json"}, env,
      {.cwd = cwd_dir.string(), .stdin_text = R"({"unknown_field":1})"});
  CHECK(bad.exit_code != 0);
  const auto bad_doc = pike::json::ParseDoc(bad.stdout_text);
  REQUIRE(bad_doc.has_value());
  CHECK(bad_doc->Root().Find("error").GetString("code") == "invalid_argument");
}

TEST_CASE("GenerateCommand: length preserves the partial reply and usage") {
  pike::test::TempDir tmp;
  const auto path = tmp.Path() + "/reply.sse";
  pike::test::WriteFile(
      path,
      R"(data: {"choices":[{"delta":{"content":"partial"},"finish_reason":"length"}],"usage":{"prompt_tokens":10,"completion_tokens":4,"total_tokens":14}})"
      "\n\ndata: [DONE]\n\n");
  const std::vector<std::string> env = {
      "PATH=/usr/bin:/bin", "PIKE_AGENT_DIR=" + tmp.Path() + "/agent",
      "PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + path};
  const auto result = pike::test::RunPike(
      {"generate", "--json", "--prompt", "question"}, env, tmp.Path());
  CHECK(result.exit_code == 1);
  const auto doc = pike::json::ParseDoc(result.stdout_text);
  REQUIRE(doc.has_value());
  CHECK(doc->Root().GetString("outcome") == "truncated");
  CHECK(doc->Root().GetString("text") == "partial");
  CHECK(doc->Root().Find("usage").GetInt64("output") == 4);
}

TEST_CASE("GenerateCommand: daemon_generate_text RPC and EOF cancellation") {
  EventLoop loop;
  std::deque<HttpResponseScript> queue;
  std::vector<std::string> bodies;
  LoopbackHttpServer srv(loop, [&](std::string_view raw) {
    bodies.push_back(ExtractHttpBody(raw));
    REQUIRE_FALSE(queue.empty());
    auto s = std::move(queue.front());
    queue.pop_front();
    return s;
  });
  REQUIRE(srv.ok());

  pike::test::TempDir tmp;
  const auto agent_dir = std::filesystem::path{tmp.Path()} / "agent";
  const auto sock_path =
      (std::filesystem::path{tmp.Path()} / "d.sock").string();
  pike::test::WriteFileWithParents(
      agent_dir / "config.json",
      R"({"default_provider":"gw","default_model":"gw/gen-1","providers":{"gw":{"protocol":"openai_chat_completions","base_url":")" +
          srv.BaseUrl() +
          R"(/v1","models":[{"id":"gen-1","input_modalities":["text","image"]}]}}})");
  const pike::test::ScopedEnv env_prov{"PIKE_PROVIDER", std::nullopt};
  const pike::test::ScopedEnv env_key{"OPENAI_API_KEY", std::nullopt};

  DaemonServer::Options dopts{};
  dopts.socket_path = sock_path;
  dopts.runtime.spec.config_dir = agent_dir.string();
  dopts.runtime.spec.api_key = "test-daemon-key";
  dopts.runtime.spec.offline = true;

  DaemonServer daemon{loop, std::move(dopts)};
  REQUIRE(daemon.Start().has_value());

  // 1. Direct daemon_generate_text with output_schema + HTTP 400 fallback.
  queue.push_back(
      MakeHttp400(R"({"error":{"message":"response_format unsupported"}})"));
  queue.push_back(MakeOpenAiChatSse(R"({"slug":"fix-auth"})", "gen-1-2026"));

  const std::string resp_line = SendLineAndReadOne(
      loop, sock_path,
      R"({"id":"g1","type":"daemon_generate_text","prompt":"Branch name","output_schema":{"name":"branch","json_schema":{"type":"object","properties":{"slug":{"type":"string"}},"required":["slug"]}}})");
  const auto resp_doc = pike::json::ParseDoc(resp_line);
  REQUIRE(resp_doc.has_value());
  CHECK(resp_doc->Root().GetBool("success") == true);
  CHECK(resp_doc->Root().GetString("command") == "daemon_generate_text");
  CHECK(resp_doc->Root().Find("data").Find("json").GetString("slug") ==
        "fix-auth");
  CHECK(resp_doc->Root().Find("data").GetString("response_model") ==
        "gen-1-2026");

  // Verify ZERO sessions were allocated on the daemon!
  const std::string list_line = SendLineAndReadOne(
      loop, sock_path, R"({"id":"ls1","type":"daemon_list_sessions"})");
  const auto list_doc = pike::json::ParseDoc(list_line);
  REQUIRE(list_doc.has_value());
  CHECK(list_doc->Root().Find("data").Find("sessions").Size() == 0U);

  // 2. Socket EOF mid-flight cancels the hung upstream HTTP transfer cleanly.
  queue.push_back(HttpResponseScript{.hang = true});
  {
    pike::UniqueFd client = ConnectUnix(sock_path);
    const std::string hang_req =
        R"({"id":"g2","type":"daemon_generate_text","prompt":"will disconnect"})"
        "\n";
    REQUIRE(::write(client.Get(), hang_req.data(), hang_req.size()) ==
            static_cast<ssize_t>(hang_req.size()));
    REQUIRE(pike::test::PumpUntil(
        loop, [&]() { return srv.ConnectionCount() == 1U; }));
    // Drop client socket -> daemon sees EOF -> cancels in-flight HTTP request.
  }
  REQUIRE(pike::test::PumpUntil(
      loop, [&]() { return srv.ConnectionCount() == 0U; },
      std::chrono::seconds{5}));

  // 3. Daemon remains healthy for subsequent RPCs after client EOF cancel.
  queue.push_back(MakeOpenAiChatSse("still warm"));
  const std::string after_line = SendLineAndReadOne(
      loop, sock_path,
      R"({"id":"g3","type":"daemon_generate_text","prompt":"ping"})");
  const auto after_doc = pike::json::ParseDoc(after_line);
  REQUIRE(after_doc.has_value());
  CHECK(after_doc->Root().GetBool("success") == true);
  CHECK(after_doc->Root().Find("data").GetString("text") == "still warm");

  daemon.Stop();
}

TEST_CASE("GenerateCommand: ephemeral read-only investigate mode") {
  EventLoop loop;
  auto http_res = HttpClient::Create(loop);
  REQUIRE(http_res.has_value());
  HttpClient& http = *http_res;

  pike::test::TempDir tmp;
  const auto agent_dir = std::filesystem::path{tmp.Path()} / "agent";
  const auto cwd_dir = std::filesystem::path{tmp.Path()} / "repo";
  const auto extra_dir = std::filesystem::path{tmp.Path()} / "attachments";
  const auto session_dir = std::filesystem::path{tmp.Path()} / "sessions";
  std::error_code ec;
  std::filesystem::create_directories(session_dir, ec);
  pike::test::WriteFileWithParents(cwd_dir / "README.md", "ALPHA_REPO_TOKEN\n");
  pike::test::WriteFileWithParents(extra_dir / "notes.txt",
                                   "BETA_EXTRA_ROOT_TOKEN\n");

  std::vector<std::string> captured_bodies;
  std::deque<HttpResponseScript> queue;
  LoopbackHttpServer srv(loop, [&](std::string_view raw) {
    captured_bodies.push_back(ExtractHttpBody(raw));
    REQUIRE_FALSE(queue.empty());
    auto s = std::move(queue.front());
    queue.pop_front();
    return s;
  });
  REQUIRE(srv.ok());

  pike::test::WriteFileWithParents(
      agent_dir / "config.json",
      R"({"default_provider":"gw","default_model":"gw/inv-model","providers":{"gw":{"protocol":"openai_chat_completions","base_url":")" +
          srv.BaseUrl() +
          R"(/v1","models":[{"id":"inv-model","input_modalities":["text"]}]}}})");

  const pike::test::ScopedEnv env_prov{"PIKE_PROVIDER", std::nullopt};
  const pike::test::ScopedEnv env_sdir{"PIKE_SESSION_DIR",
                                       session_dir.string()};
  const pike::test::ScopedEnv env_key{"OPENAI_API_KEY", "test-key"};

  // Turn 1: call `read` on README.md in cwd.
  // Turn 2: call `read` on notes.txt inside extra_read_roots.
  // Turn 3: return prose findings (non-JSON) -> triggers final output_schema
  //         synthesis call on Turn 4!
  queue.push_back(
      MakeOpenAiChatToolCallSse("call_1", "read", R"({"path":"README.md"})"));
  queue.push_back(MakeOpenAiChatToolCallSse(
      "call_2", "read",
      R"({"path":")" + (extra_dir / "notes.txt").string() + R"("})"));
  queue.push_back(
      MakeOpenAiChatSse("Found ALPHA_REPO_TOKEN and BETA_EXTRA_ROOT_TOKEN."));
  queue.push_back(MakeOpenAiChatSse(
      R"({"tokens":["ALPHA_REPO_TOKEN","BETA_EXTRA_ROOT_TOKEN"]})"));

  GenerateTextRequest req{};
  req.prompt = "Inspect README.md and extra notes.txt";
  req.output_schema = GenerateOutputSchemaWire{
      .name = "review_guide",
      .json_schema =
          pike::json::RawJson{
              R"({"type":"object","properties":{"tokens":{"type":"array","items":{"type":"string"}}},"required":["tokens"]})"},
      .strict = true,
  };
  req.investigate = GenerateInvestigateOptions{
      .cwd = cwd_dir.string(),
      .extra_read_roots = {extra_dir.string()},
      .max_turns = 6U,
      .timeout_ms = 10'000U,
  };

  const auto res = RunGenerateSync(loop, std::move(req),
                                   GenerateRuntimeOptions{
                                       .config_dir = agent_dir.string(),
                                       .offline = true,
                                       .allow_env_mock = false,
                                       .shared_http_client = &http,
                                   });
  REQUIRE(res.has_value());
  REQUIRE(res->json.has_value());
  const auto jdoc = pike::json::ParseDoc(res->json->str);
  REQUIRE(jdoc.has_value());
  REQUIRE(jdoc->Root().Find("tokens").IsArray());
  CHECK(jdoc->Root().Find("tokens").Size() == 2U);

  // Verify ONLY read-only tools were advertised (no write/edit/bash) and
  // both tool outputs reached the model.
  REQUIRE(captured_bodies.size() == 4U);
  const auto req0 = pike::json::ParseDoc(captured_bodies[0]);
  REQUIRE(req0.has_value());
  const auto tools = req0->Root().Find("tools");
  REQUIRE(tools.IsArray());
  for (auto it = tools.ArrayIter(); it.Next();) {
    const auto name =
        it.Value().Find("function").GetString("name").value_or("");
    CHECK(name != "bash");
    CHECK(name != "write");
    CHECK(name != "edit");
  }
  CHECK(captured_bodies[1].find("ALPHA_REPO_TOKEN") != std::string::npos);
  CHECK(captured_bodies[2].find("BETA_EXTRA_ROOT_TOKEN") != std::string::npos);

  // Verify Turn 4 synthesis carried native response_format output_schema.
  const auto req3 = pike::json::ParseDoc(captured_bodies[3]);
  REQUIRE(req3.has_value());
  CHECK(req3->Root().Find("response_format").IsObject());

  // Verify ZERO session JSONL files were persisted!
  std::size_t persisted_files = 0U;
  for (auto it = std::filesystem::recursive_directory_iterator(session_dir, ec);
       !ec && it != std::filesystem::recursive_directory_iterator();
       it.increment(ec)) {
    if (it->is_regular_file(ec)) {
      ++persisted_files;
    }
  }
  CHECK(persisted_files == 0U);
}
