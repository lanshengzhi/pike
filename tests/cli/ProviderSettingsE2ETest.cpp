#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "TestPaths.hpp"
#include "TestUtils.hpp"
#include "pike/cli/ProbeCommand.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/frontend/SessionChannel.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace provider_settings_e2e_test {

using namespace pike;
using namespace pike::test;
using namespace pike::testing;
using pike::session::ProjectTrustAction;

constexpr std::string_view kProvider =
    R"({"protocol":"openai_chat_completions","base_url":"http://model.invalid/v1","api_key_env":"GW_KEY","models":[{"id":"m"}]})";

std::string ProvidersJson(std::string_view name, std::string_view extra = {}) {
  return R"({"providers":{")" + std::string{name} +
         "\":" + std::string{kProvider} + "}" + std::string{extra} + "}";
}

TEST_CASE("Provider settings: they follow the project trust decision") {
  IsolatedConfigEnv env;
  const ScopedEnv key{"GW_KEY", "k"};
  const std::string ws = env.Root() + "/ws";
  env.WriteUserConfig(ProvidersJson("user_gw"));
  env.WriteProjectConfig(
      ProvidersJson("project_gw", R"(,"enabled_models":["project_gw/m"])"), ws);
  EventLoop loop;
  frontend::SessionChannel::Options options;
  options.spec.session_mode = session::SessionOpenSpec::Mode::kInMemory;
  options.spec.cwd = ws;
  options.spec.config_dir = env.ConfigDir();
  options.spec.no_mcp = true;
  options.spec.offline = true;
  auto opened = frontend::SessionChannel::OpenOnLoop(loop, std::move(options));
  REQUIRE(opened.has_value());
  frontend::SessionChannel& channel = **opened;

  const auto knows = [&](std::string_view provider) {
    return channel.Models().Catalog().FindProvider(provider).has_value();
  };
  const auto scoped = [&] {
    std::vector<std::string> keys;
    for (const auto& m : channel.Models().Catalog().ScopedModels()) {
      keys.push_back(m.model.provider + "/" + m.model.id);
    }
    return keys;
  };
  const auto decide = [&](ProjectTrustAction action, bool trusted) {
    REQUIRE(
        channel.Submit(session::SetProjectTrust{.action = action}).has_value());
    REQUIRE(PumpUntil(loop, [&] {
      return channel.Snapshot().resources.project_trusted == trusted;
    }));
  };
  CHECK(knows("user_gw"));
  CHECK_FALSE(knows("project_gw"));

  decide(ProjectTrustAction::kTrust, true);
  CHECK(knows("user_gw"));
  CHECK(knows("project_gw"));
  CHECK(scoped() == std::vector<std::string>{"project_gw/m"});

  decide(ProjectTrustAction::kUntrust, false);
  CHECK(knows("user_gw"));
  CHECK_FALSE(knows("project_gw"));
}

TEST_CASE("Provider settings: probe reports a provider signed in with OAuth") {
  IsolatedConfigEnv env;
  env.WriteUserConfig("{}");
  REQUIRE(config::ProviderCredentialStore{env.DataDir()}
              .SetOAuth("anthropic", {.auth_type = "oauth",
                                      .access_token = "sk-ant-oat-x",
                                      .refresh_token = "rt",
                                      .is_subscription = true})
              .has_value());
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);
  auto probed =
      RunTaskSync(loop, cli::RunProbeAsync(http, {.config_dir = env.ConfigDir(),
                                                  .data_dir = env.DataDir(),
                                                  .state_dir = env.StateDir(),
                                                  .offline = true}));
  REQUIRE(probed.has_value());
  const auto it = std::ranges::find(probed->providers, "anthropic",
                                    &cli::ProbeProviderWire::name);
  REQUIRE(it != probed->providers.end());
  CHECK(it->ready);
}

// A user whose `http_proxy` points at a server that answers as the model.
struct ProxyRig {
  IsolatedCliEnv cli{};
  EventLoop loop{};
  std::vector<std::string> seen{};
  LoopbackHttpServer proxy{loop, [this](std::string_view raw) {
                             seen.emplace_back(raw.substr(0, raw.find('\r')));
                             return sse::OpenAiChatReply("through the proxy");
                           }};

  std::string ProxyField() const {
    return R"(,"http_proxy":")" + proxy.BaseUrl() + "\"";
  }
  RunResult Pike(const std::vector<std::string>& args) {
    return RunPikeOnLoop(loop, args,
                         cli.Env({"GW_KEY=k", "PIKE_RECOVERY_MAX_RETRIES=0"}),
                         cli.Root());
  }
};

TEST_CASE("Provider settings: a user's http_proxy serves the whole process") {
  ProxyRig rig;
  REQUIRE(rig.proxy.ok());
  rig.cli.WriteConfig(ProvidersJson("gw", rig.ProxyField()));
  SUBCASE("a session") {
    const auto run = rig.Pike({"-p", "--no-mcp", "--model", "gw/m", "hi"});
    CHECK(run.stdout_text == "through the proxy\n");
  }
  SUBCASE("a command that opens no session") {
    const auto run = rig.Pike({"provider", "test", "gw"});
    CAPTURE(run.stdout_text);
    CAPTURE(run.stderr_text);
    CHECK_FALSE(rig.seen.empty());
  }
}

TEST_CASE("Provider settings: a project cannot choose the proxy") {
  ProxyRig rig;
  REQUIRE(rig.proxy.ok());
  rig.cli.WriteConfig(ProvidersJson("gw"));
  WriteFileWithParents(rig.cli.Root() + "/.pike/config.json",
                       "{" + rig.ProxyField().substr(1) + "}");
  const auto run =
      rig.Pike({"-p", "--approve", "--no-mcp", "--model", "gw/m", "hi"});
  CHECK(run.exit_code != 0);
  CHECK(rig.seen.empty());
  CheckHas(run.stderr_text, "http_proxy");
}

}  // namespace provider_settings_e2e_test
