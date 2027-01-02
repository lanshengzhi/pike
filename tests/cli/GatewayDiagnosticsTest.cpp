#include "HostClient.hpp"
#include "JsonTestHelpers.hpp"
#include "LoopbackHttpServer.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include <string>
#include <string_view>

TEST_CASE("External Host receives safe Gateway diagnostics") {
  using namespace pike::test;
  for (const std::string_view protocol :
       {"openai_chat_completions", "openai_responses"}) {
    CAPTURE(protocol);
    IsolatedCliEnv cli;
    pike::EventLoop loop;
    int posts = 0;
    pike::testing::LoopbackHttpServer server{
        loop,
        [&](std::string_view request) -> pike::testing::HttpResponseScript {
          if (request.starts_with("GET "))
            return {.chunks = {R"({"data":[]})"}};
          ++posts;
          if (posts <= 2) {
            const auto text = std::string(300, 'x');
            if (protocol == "openai_chat_completions") {
              return {.headers = {{"Content-Type", "text/event-stream"}},
                      .chunks = {MakeMockSimpleText(text)}};
            }
            return {
                .headers = {{"Content-Type", "text/event-stream"}},
                .chunks = {
                    "data: "
                    "{\"type\":\"response.output_text.delta\",\"delta\":\"" +
                    text +
                    "\"}\n\ndata: {\"type\":\"response.completed\"}\n\n"}};
          }
          if (request.contains("fail-agent")) {
            return {
                .status = 401,
                .chunks = {
                    R"({"error":{"code":"invalid_api_key","message":"ECHO-KEY ECHO-PROMPT"}})"}};
          }
          return {
              .headers = {{"Content-Type", "text/event-stream"}},
              .chunks = {
                  "data: "
                  "{\"type\":\"error\",\"error\":{\"code\":\"invalid_api_key\","
                  "\"message\":\"ECHO-KEY ECHO-PROMPT\"}}\n\n"}};
        }};
    REQUIRE(server.ok());
    cli.WriteConfig(
        std::string{
            R"({"compaction":{"keep_recent_tokens":11},"default_model":"gw/m","providers":{"gw":{"protocol":")"} +
        std::string{protocol} + R"(","base_url":")" + server.BaseUrl() +
        R"(","models":[{"id":"m","context_window":200000}]}}})");
    HostTestClient host{loop};
    REQUIRE(host.SpawnStdio(
        {"--mode", "host", "--no-session", "--no-mcp", "--no-tools"},
        cli.Env({"OPENAI_API_KEY=ECHO-KEY", "NO_PROXY=127.0.0.1"}),
        cli.Root()));
    host.SendRequest("init", "initialize", [](pike::json::Writer& w) {
      w.Field("protocol_version", 1U);
      w.Field("history_projection", "full");
    });
    REQUIRE(ParseJson(host.WaitResponse("init")).GetBool("success") == true);
    const auto prompt = [&](std::string_view id) {
      host.SendRequest(id, "submit_prompt", [&](pike::json::Writer& w) {
        w.Field("prompt", std::string{id} + std::string(300, 'p'));
      });
      REQUIRE(ParseJson(host.WaitResponse(id)).GetBool("success") == true);
      return ParseJson(host.WaitPatch("run_finished"));
    };
    const auto first = prompt("first");
    REQUIRE(JsonPath(first, "patch").GetString("outcome") == "completed");
    const auto second = prompt("second");
    REQUIRE(JsonPath(second, "patch").GetString("outcome") == "completed");
    SUBCASE("Agent") {
      const auto failed = prompt("fail-agent");
      CHECK(JsonPath(failed, "patch").GetString("outcome") == "error");
      CHECK(JsonPath(failed, "patch").GetString("error_code") == "AuthError");
      CHECK(JsonPath(failed, "patch")
                .GetString("error_message")
                .value_or("")
                .contains("HTTP 401"));
    }
    SUBCASE("Context Compaction") {
      host.SendRequest("compact", "compact_session");
      const auto compact = std::string{ParseJson(host.WaitResponse("compact"))
                                           .GetString("error")
                                           .value_or("")};
      CAPTURE(compact);
      CHECK(compact.contains("Summarization failed"));
      CHECK(compact.contains("invalid_api_key"));
    }
    SUBCASE("Branch summary") {
      host.SendRequest("branch", "switch_branch", [&](pike::json::Writer& w) {
        w.Field("turn_id",
                JsonPath(first, "patch").GetString("turn_id").value());
        w.Field("generate_summary", true);
      });
      REQUIRE(ParseJson(host.WaitResponse("branch")).GetBool("success") ==
              true);
      const auto finished =
          ParseJson(host.WaitPatch("branch_summary_finished"));
      const auto branch =
          JsonPath(finished, "patch").GetString("error_message").value_or("");
      CHECK(branch.contains("Branch summarization failed"));
      CHECK(branch.contains("invalid_api_key"));
    }
    host.SendRequest("history", "get_history");
    REQUIRE(ParseJson(host.WaitResponse("history")).GetBool("success") == true);
    host.Close();
    CHECK(posts == 3);
    for (const auto& frame : host.Transcript()) {
      if (frame.dir != "s2c") continue;
      CHECK_FALSE(frame.line.contains("ECHO-KEY"));
      CHECK_FALSE(frame.line.contains("ECHO-PROMPT"));
    }
    CHECK_FALSE(host.Stderr().contains("ECHO-KEY"));
    CHECK_FALSE(host.Stderr().contains("ECHO-PROMPT"));
  }
}
