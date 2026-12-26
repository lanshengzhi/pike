#include "TestDsl.hpp"

#include "pike/config/ProviderCredentialStore.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace credential_order_test {

using namespace pike;
using namespace pike::ai;
using namespace pike::test;
using namespace pike::testing;
namespace sse = pike::test::sse;

std::int64_t NowSec() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// Every place a key for one provider can come from, and the requests the
// provider receives.
struct Credentials {
  EventLoop loop{};
  HttpClient http{HttpClient::CreateUntraced(loop)};
  std::vector<std::string> requests{};
  LoopbackHttpServer srv;
  TempDir tmp{};
  config::ProviderCredentialStore store{tmp.Path() + "/data"};
  ScopedEnv env_key{"PIKE_TEST_ORDER_KEY", "key-env"};

  explicit Credentials(std::string_view provider, ProviderProtocol protocol)
      : srv(loop, [this, protocol](std::string_view raw) {
          const auto req = ParseRecordedRequest(raw);
          requests.push_back(req.target + " " + req.Header("Authorization") +
                             req.Header("x-api-key"));
          if (req.target == "/oauth/token") {
            return HttpResponseScript{.status = 400,
                                      .chunks = {R"({"error":"revoked"})"}};
          }
          return sse::SseResponse({sse::MinimalStopFrame(protocol)});
        }) {
    REQUIRE(srv.ok());
    WriteFileWithParents(
        tmp.Path() + "/cfg/config.json",
        R"({"providers":{")" + std::string{provider} + R"(":{"protocol":")" +
            std::string{ProviderProtocolName(protocol)} + R"(","base_url":")" +
            srv.BaseUrl() + R"(","api_key_env":"PIKE_TEST_ORDER_KEY"}}})");
  }

  void Login(std::string_view provider, std::string_view token,
             std::int64_t expires_in) {
    REQUIRE(store
                .SetOAuth(std::string{provider},
                          {.auth_type = "oauth",
                           .access_token = std::string{token},
                           .refresh_token = "rt",
                           .expires_at_unix_sec = NowSec() + expires_in,
                           .token_endpoint = srv.BaseUrl() + "/oauth/token",
                           .client_id = "client",
                           .scope = "user:inference",
                           .is_subscription = true})
                .has_value());
  }

  Status Ask(const std::string& model,
             std::optional<std::string> api_key = std::nullopt) {
    OpenOptions options{.cwd = tmp.Path(),
                        .config_dir = tmp.Path() + "/cfg",
                        .data_dir = tmp.Path() + "/data",
                        .state_dir = tmp.Path() + "/state",
                        .project_trusted = false};
    options.model_pattern = model;
    if (api_key) options.api_key_override = *api_key;
    auto models = ModelRuntime::Open(http, options);
    REQUIRE(models.has_value());
    return RunTaskSync(
        loop, models->Inference().Stream(
                  {.model = model,
                   .messages = {{.role = MessageRole::kUser, .content = "hi"}}},
                  {}));
  }
};

TEST_CASE("Credential order: --api-key, then the login, then the environment") {
  Credentials c{"anthropic", ProviderProtocol::kAnthropicMessages};
  const std::string model = "anthropic/claude-sonnet-4";

  REQUIRE(c.Ask(model).has_value());
  REQUIRE(c.store.Set("anthropic", "key-stored").has_value());
  REQUIRE(c.Ask(model).has_value());
  c.Login("anthropic", "oauth-token", 3600);
  REQUIRE(c.Ask(model).has_value());
  // The login is not what answers here, so its bearer form must not leak into
  // the request.
  REQUIRE(c.Ask(model, "key-direct").has_value());

  CHECK(c.requests == std::vector<std::string>{
                          "/v1/messages key-env", "/v1/messages key-stored",
                          "/v1/messages Bearer oauth-token",
                          "/v1/messages key-direct"});
}

TEST_CASE("Credential order: --api-key replaces a ChatGPT login completely") {
  Credentials c{"openai", ProviderProtocol::kOpenAiResponses};
  // A ChatGPT login has its own https endpoint; keep it away from the network.
  const ScopedEnv proxy{"https_proxy", c.srv.BaseUrl()};
  REQUIRE(
      c.store
          .SetOAuth("openai",
                    {.auth_type = "oauth",
                     .access_token = "chatgpt-token",
                     .refresh_token = "rt",
                     .expires_at_unix_sec = NowSec() + 3600,
                     .token_endpoint = "https://auth.openai.com/oauth/token",
                     .client_id = "app_EMoamEEZ73f0CkXaXp7hrann",
                     .scope = "openid profile email offline_access",
                     .account_id = "acct",
                     .is_subscription = true})
          .has_value());
  CHECK(c.Ask("openai/gpt-5", "key-direct").has_value());
  CHECK(c.requests ==
        std::vector<std::string>{"/v1/responses Bearer key-direct"});
}

TEST_CASE("Credential order: a refused refresh does not fall back to a key") {
  Credentials c{"anthropic", ProviderProtocol::kAnthropicMessages};
  c.Login("anthropic", "oauth-token", 10);

  const Status asked = c.Ask("anthropic/claude-sonnet-4");
  CheckErr(asked, ErrorCode::kAuthError);
  if (!asked) CheckHas(asked.error().message, "pike provider login anthropic");
  CHECK(c.requests == std::vector<std::string>{"/oauth/token "});
}

}  // namespace credential_order_test
