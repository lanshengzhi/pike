#include <doctest/doctest.h>

#include <pike/ai/ModelRuntime.hpp>
#include "LoopbackHttpServer.hpp"

TEST_CASE(
    "ModelRuntime uses one magpie gateway and validates model selection") {
  pike::EventLoop loop;
  std::vector<std::string> requests;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view request) {
        requests.emplace_back(request);
        return pike::testing::HttpResponseScript{
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks = {"data: "
                       "{\"choices\":[{\"delta\":{\"content\":\"ok\"},\"finish_"
                       "reason\":null}]}\n\n"
                       "data: "
                       "{\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}"
                       "]}\n\n"}};
      }};
  REQUIRE(server.ok());
  auto transport = pike::ai::HttpTransport::Create(loop);
  REQUIRE(transport);
  const std::string base = server.BaseUrl() + "/v1";
  pike::ai::Catalog catalog{.models = {{.id = "a", .context_window = 1000},
                                       {.id = "b", .context_window = 2000}},
                            .default_model = "a",
                            .base_url = base,
                            .api_key = "magpie-pike"};
  auto runtime = pike::ai::ModelRuntime::Create(loop, *transport, catalog);
  REQUIRE(runtime);
  runtime->SetSessionAffinity("session-1");
  REQUIRE(runtime->SelectModel("b"));
  CHECK(runtime->ResolveModel("")->context_window == 2000);
  CHECK_FALSE(runtime->SelectModel("missing"));
  CHECK(runtime->ActiveModel() == "b");
  REQUIRE(runtime->Stream({}, [](const pike::ai::StreamEvent&) {}));
  REQUIRE(requests.size() == 1);
  CHECK(requests[0].find("\"model\":\"b\"") != std::string::npos);
  CHECK(requests[0].find("Authorization: Bearer magpie-pike") !=
        std::string::npos);
  CHECK(requests[0].find("X-Magpie-Session: session-1") != std::string::npos);
}

TEST_CASE("ModelRuntime rejects stale and duplicate model ids") {
  pike::EventLoop loop;
  auto transport = pike::ai::HttpTransport::Create(loop);
  REQUIRE(transport);
  pike::ai::Catalog catalog{.models = {{.id = "one"}},
                            .default_model = "missing",
                            .base_url = "http://127.0.0.1:1/v1"};
  CHECK_FALSE(pike::ai::ModelRuntime::Create(loop, *transport, catalog));
  catalog.default_model = "one";
  catalog.models.push_back(catalog.models.front());
  CHECK_FALSE(pike::ai::ModelRuntime::Create(loop, *transport, catalog));
}
