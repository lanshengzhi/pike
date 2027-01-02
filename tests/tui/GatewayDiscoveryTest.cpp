#include "TestDsl.hpp"

TEST_CASE("Model Discovery shows Gateway error facts in the picker") {
  using namespace pike;
  using namespace pike::test;
  TuiHarness h{TuiHarness::LiveTag{}, R"({"providers":{}})", 120, 30};
  testing::LoopbackHttpServer server{
      h.channel->Loop(), [](std::string_view) -> testing::HttpResponseScript {
        return {
            .status = 429,
            .headers = {{"Retry-After-Ms", "750"}},
            .chunks = {
                R"({"error":{"code":"rate_limit_exceeded","message":"ECHO-KEY"}})"}};
      }};
  REQUIRE(server.ok());
  WriteFile(
      h.config_dir.Path() + "/config.json",
      R"({"default_model":"gw/m","providers":{"gw":{"protocol":"openai_chat_completions","base_url":")" +
          server.BaseUrl() + R"(","models":[{"id":"m"}]}}})");
  h.SubmitLine("/reload");
  REQUIRE(h.WaitUntil([&] {
    return h.channel->Models().Catalog().FindProvider("gw").has_value();
  }));
  h.SubmitLine("/model");
  REQUIRE(h.WaitUntil([&] { return h.vt.Contains("HTTP 429"); }));
  CheckContainsAll(h.vt.ScreenText(),
                   {"rate_limit_exceeded", "retry after 750 ms"});
  CHECK_FALSE(h.vt.Contains("ECHO-KEY"));
}
