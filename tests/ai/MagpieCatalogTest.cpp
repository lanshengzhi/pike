#include <doctest/doctest.h>

#include <pike/ai/MagpieCatalog.hpp>
#include "../support/LoopbackHttpServer.hpp"

#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

namespace {
struct EnvGuard {
  std::string name;
  std::optional<std::string> old;
  EnvGuard(const char* key, const std::string& value) : name(key) {
    if (const char* v = std::getenv(key)) old = v;
    setenv(key, value.c_str(), 1);
  }
  ~EnvGuard() {
    if (old)
      setenv(name.c_str(), old->c_str(), 1);
    else
      unsetenv(name.c_str());
  }
};
}  // namespace

TEST_CASE("Magpie catalog discovers models and metadata over the reactor") {
  pike::EventLoop loop;
  std::vector<std::string> requests;
  pike::testing::LoopbackHttpServer server(loop, [&](std::string_view request) {
    requests.emplace_back(request);
    pike::testing::HttpResponseScript response;
    if (request.starts_with("GET /api/hello "))
      response.chunks = {R"({"name":"magpie","version":"1"})"};
    else
      response.chunks = {
          R"({"data":[{"id":"group/coder","context_window":128000,"max_output_tokens":8192,"reasoning_levels":["low","high"]},{"id":"vendor/model"}]})"};
    return response;
  });
  REQUIRE(server.ok());
  EnvGuard url("PIKE_MAGPIE_URL", server.BaseUrl());
  EnvGuard model("PIKE_MODEL", "group/coder");
  EnvGuard key("PIKE_MAGPIE_KEY", "magpie-test");
  const auto catalog = pike::ai::LoadMagpieCatalog(loop);
  REQUIRE(catalog);
  REQUIRE(catalog->models.size() == 2);
  CHECK(catalog->default_model == "group/coder");
  CHECK(catalog->models[0].context_window == 128000);
  CHECK(catalog->models[0].max_output == 8192);
  CHECK(catalog->models[0].thinking.max_level ==
        pike::ai::ThinkingLevel::kHigh);
  CHECK(catalog->base_url == server.BaseUrl() + "/v1");
  REQUIRE(requests.size() == 2);
  CHECK(requests[1].find("GET /v1/models ") != std::string::npos);
  CHECK(requests[1].find("Bearer magpie-test") != std::string::npos);
}

TEST_CASE("Magpie discovery refuses a different service") {
  pike::EventLoop loop;
  pike::testing::LoopbackHttpServer server(loop, [](std::string_view) {
    pike::testing::HttpResponseScript response;
    response.chunks = {R"({"name":"something-else"})"};
    return response;
  });
  REQUIRE(server.ok());
  EnvGuard url("PIKE_MAGPIE_URL", server.BaseUrl());
  CHECK_FALSE(pike::ai::LoadMagpieCatalog(loop));
}
