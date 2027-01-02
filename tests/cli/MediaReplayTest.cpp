#include "HttpTestRequest.hpp"
#include "ImageTestData.hpp"
#include "LoopbackHttpServer.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/MediaBlobStore.hpp"
#include "pike/support/Sha256.hpp"

#include <doctest/doctest.h>

#include <string>
#include <string_view>
#include <vector>

TEST_CASE("Print mode verifies stored images on replay and resubmission") {
  using namespace pike;
  using namespace pike::test;
  IsolatedCliEnv cli;
  EventLoop loop;
  std::vector<std::string> requests;
  testing::LoopbackHttpServer gateway{
      loop, [&](std::string_view raw) {
        const auto request = testing::ParseRecordedRequest(raw);
        if (request.method == "GET") return sse::JsonResponse(R"({"data":[]})");
        requests.push_back(request.body);
        return sse::SseResponse({sse::ChatTurn("ok")});
      }};
  REQUIRE(gateway.ok());
  cli.WriteConfig(
      R"({"default_model":"oai/test-m","providers":{"oai":{"protocol":"openai_chat_completions","base_url":")" +
      gateway.BaseUrl() +
      R"(","models":[{"id":"test-m","context_window":64000}]}}})");

  const auto original = MakeMinimalPng(2, 3);
  const auto replacement = MakeMinimalPng(3, 2);
  REQUIRE(original.size() == replacement.size());
  REQUIRE(original != replacement);
  WriteFile(cli.Root() + "/pic.png", original);
  const auto path = MediaBlobStore{cli.DataDir()}.BlobPath(Sha256Hex(original));
  REQUIRE(path.has_value());

  auto send = [&](bool attach) {
    std::vector<std::string> args{"-p", "--session-id", "media", "--no-mcp",
                                  "--no-hooks"};
    if (attach) args.push_back("@pic.png");
    args.push_back("inspect");
    requests.clear();
    const auto run = RunPikeOnLoop(loop, args, cli.Env(), cli.Root());
    REQUIRE_MESSAGE(run.exit_code == 0, run.stderr_text);
    REQUIRE(requests.size() == 1U);
    const auto body = ParseJson(requests.front());
    std::vector<std::string> images;
    for (const auto& message : RequireArray(body, "messages")) {
      const auto& content = RequireField(message, "content");
      if (!content.IsArray()) continue;
      for (const auto& part : RequireArray(message, "content")) {
        if (part.GetString("type") != "image_url") continue;
        const auto url = RequireField(part, "image_url").GetString("url");
        constexpr std::string_view prefix = "data:image/png;base64,";
        REQUIRE(url.has_value());
        REQUIRE(url->starts_with(prefix));
        const auto bytes = Base64Decode(url->substr(prefix.size()));
        REQUIRE(bytes.has_value());
        images.push_back(*bytes);
      }
    }
    return images;
  };

  REQUIRE(send(true) == std::vector<std::string>{original});
  CHECK(send(false) == std::vector<std::string>{original});
  WriteFile(*path, replacement);
  SUBCASE("replay omits the replacement") {
    CHECK(send(false).empty());
    CHECK(requests.front().contains("[Attachment unavailable: pic.png]"));
  }
  SUBCASE("resubmission restores both references") {
    CHECK(send(true) == std::vector<std::string>{original, original});
    CHECK(send(false) == std::vector<std::string>{original, original});
  }
}
