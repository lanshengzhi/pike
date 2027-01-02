#include "HostClient.hpp"
#include "TestDsl.hpp"
#include "pike/cli/HostProtocol.hpp"

#include <string>
#include <vector>

namespace compaction_host_test {

using namespace pike;
using namespace pike::test;

struct HostRun {
  IsolatedCliEnv cli;
  EventLoop loop;
  std::vector<std::string> posts;
  testing::HttpResponseScript reply;
  testing::LoopbackHttpServer server{
      loop, [&](std::string_view request) {
        if (request.starts_with("GET "))
          return sse::JsonResponse(R"({"data":[]})");
        posts.emplace_back(request.substr(request.find("\r\n\r\n") + 4));
        if (posts.size() == 1 && seed)
          return sse::SseResponse({sse::ChatTurn("old answer")});
        if (posts.size() == (seed ? 2U : 1U)) return reply;
        return sse::SseResponse(
            {sse::ChatTurn(posts.size() == 3 ? "summary" : "answer")});
      }};
  HostTestClient client{loop};
  bool seed = true;

  std::string Run(bool with_history = true) {
    seed = with_history;
    REQUIRE(server.ok());
    cli.WriteConfig(
        R"({"default_model":"oai/test-m","providers":{"oai":{"protocol":"openai_chat_completions","base_url":")" +
        server.BaseUrl() + R"(","models":[{"id":"test-m"}]}}})");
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
    return prompt("current", "current question");
  }
};

TEST_CASE("Compaction: length ends a Host run without another request") {
  HostRun run;
  SUBCASE("text") {
    run.reply = sse::SseResponse({sse::ChatTurn("partial", {}, "length")});
  }
  SUBCASE("unfinished tool arguments") {
    run.reply = sse::SseResponse(
        {R"(data: {"choices":[{"delta":{"content":"partial","tool_calls":[{"index":0,"id":"call","function":{"name":"bash","arguments":"{"}}]},"finish_reason":"length"}],"usage":{"prompt_tokens":10,"completion_tokens":4,"total_tokens":14}})"
         "\n\ndata: [DONE]\n\n"});
  }
  const auto frame = run.Run();
  const auto finished = json::ParseDoc(frame);
  REQUIRE(finished.has_value());
  const auto patch = finished->Root().Find("patch");
  CHECK(patch.GetString("outcome") == "truncated");
  CHECK(patch.GetString("finish_reason") == "length");
  CHECK(run.posts.size() == 2);
}

TEST_CASE("Compaction: only an explicit overflow code authorizes recovery") {
  HostRun run;
  auto& error = run.reply;
  bool recover = false;
  bool seed = true;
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
  SUBCASE("conflicting error type") {
    error = sse::JsonResponse(
        R"({"error":{"code":"context_length_exceeded","type":"authentication_error"}})",
        400);
  }
  SUBCASE("conflicting stream error type") {
    error = sse::SseResponse(
        {R"(data: {"error":{"code":"context_length_exceeded","type":"authentication_error"}})"
         "\n\n"});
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

  const auto frame = run.Run(seed);
  const auto& posts = run.posts;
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
    CHECK(patch.GetString("outcome") == "error");
    CHECK(posts.size() == (seed ? 2U : 1U));
    if (!seed)
      CHECK_FALSE(patch.GetString("error_message").value_or("").empty());
  }
}

}  // namespace compaction_host_test
