#include "HostClient.hpp"
#include "TestDsl.hpp"
#include "pike/cli/HostProtocol.hpp"

#include <string>
#include <vector>

namespace {

using namespace pike;
using namespace pike::test;

TEST_CASE("Compaction: only an explicit overflow code authorizes recovery") {
  IsolatedCliEnv cli;
  EventLoop loop;
  std::vector<std::string> posts;
  testing::HttpResponseScript error;
  bool recover = false;
  bool seed = true;
  bool truncated = false;
  SUBCASE("length below the output limit") {
    truncated = true;
    error = sse::SseResponse({sse::ChatTurn("partial", {}, "length")});
  }
  SUBCASE("first prompt") {
    seed = false;
    error = sse::JsonResponse(R"({"error":{"code":"context_length_exceeded"}})",
                              400);
  }
  SUBCASE("413 without a code") {
    error = sse::JsonResponse(R"({"error":{"message":"body too large"}})", 413);
  }
  SUBCASE("overflow words in the message") {
    error = sse::JsonResponse(
        R"({"error":{"message":"maximum context length exceeded"}})", 400);
  }
  SUBCASE("similar structured code") {
    error =
        sse::JsonResponse(R"({"error":{"code":"token_limit_warning"}})", 400);
  }
  SUBCASE("explicit code with older history") {
    recover = true;
    error = sse::JsonResponse(R"({"error":{"code":"context_length_exceeded"}})",
                              413);
  }
  SUBCASE("explicit streamed code with older history") {
    recover = true;
    error = sse::SseResponse(
        {"data: {\"error\":{\"code\":\"context_length_exceeded\"}}\n\n"});
  }

  testing::LoopbackHttpServer server{
      loop, [&](std::string_view request) {
        if (request.starts_with("GET "))
          return sse::JsonResponse(R"({"data":[]})");
        posts.emplace_back(request.substr(request.find("\r\n\r\n") + 4));
        if (seed && posts.size() == 1)
          return sse::SseResponse({sse::ChatTurn("old answer")});
        if (posts.size() == (seed ? 2U : 1U)) return error;
        return sse::SseResponse(
            {sse::ChatTurn(posts.size() == 3 ? "summary" : "answer")});
      }};
  REQUIRE(server.ok());
  cli.WriteConfig(
      R"({"default_model":"oai/test-m","providers":{"oai":{"protocol":"openai_chat_completions","base_url":")" +
      server.BaseUrl() + R"(","models":[{"id":"test-m"}]}}})");
  HostTestClient client{loop};
  REQUIRE(client.SpawnStdio({"--mode", "host", "--no-mcp", "--no-hooks"},
                            cli.Env(), cli.Root()));
  client.SendRequest("init", "initialize", [](json::Writer& w) {
    w.Field("protocol_version", cli::kHostProtocolVersion);
    w.Field("history_projection", "full");
  });
  (void)client.WaitResponse("init");
  auto prompt = [&](std::string_view id, std::string_view text) {
    client.SendRequest(id, "submit_prompt",
                       [&](json::Writer& w) { w.Field("prompt", text); });
    (void)client.WaitResponse(id);
    return client.WaitPatch("run_finished");
  };
  if (seed) CheckHas(prompt("old", "old question"), "completed");
  const auto frame = prompt("current", "current question");
  const auto finished = json::ParseDoc(frame);
  REQUIRE(finished.has_value());
  const auto patch = finished->Root().Find("patch");
  if (recover) {
    CHECK(patch.GetString("outcome") == "completed");
    REQUIRE(posts.size() == 4);
    CheckHas(posts[2], "old question");
    CheckLacks(posts[2], "current question");
    CheckContainsAll(posts[3], {"summary", "current question"});
  } else {
    CHECK(patch.GetString("outcome") == (truncated ? "truncated" : "error"));
    CHECK(posts.size() == (seed ? 2U : 1U));
    if (truncated) CHECK(patch.GetString("finish_reason") == "length");
    if (!seed)
      CheckHas(patch.GetString("error_message").value_or(""), "no safe cut");
  }
}

}  // namespace
