#include "LoopbackHttpServer.hpp"
#include "PikeE2ERunner.hpp"
#include "PtyHarness.hpp"
#include "TestDsl.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Json.hpp"

#include <doctest/doctest.h>

#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::test::CheckBoolFields;
using pike::test::CheckContainsAll;
using pike::test::IsolatedCliEnv;
using pike::test::ParseJson;
using pike::test::ReadFileOrEmpty;
using pike::test::RunPikeOnLoop;
using pike::test::sse::JsonResponse;

pike::json::Value ListProviders(pike::EventLoop& loop,
                                const std::vector<std::string>& env,
                                const std::string& cwd) {
  const auto listed =
      RunPikeOnLoop(loop, {"provider", "list", "--json"}, env, cwd);
  REQUIRE(listed.exit_code == 0);
  CHECK(listed.stderr_text.empty());
  auto doc = ParseJson(listed.stdout_text);
  REQUIRE(doc.GetArray("providers") != nullptr);
  return doc;
}

const pike::json::Value* FindProvider(const pike::json::Value& listing,
                                      std::string_view name) {
  const auto* providers = listing.GetArray("providers");
  REQUIRE(providers != nullptr);
  const auto found = std::ranges::find_if(*providers, [&](const auto& row) {
    return row.GetString("name") == name;
  });
  return found == providers->end() ? nullptr : &*found;
}

}  // namespace

TEST_CASE("ProviderCommand E2E: manages provider routes and credentials") {
  IsolatedCliEnv cli;
  REQUIRE_FALSE(cli.Root().empty());
  const auto env = cli.Env();

  pike::EventLoop loop;
  pike::testing::RecordedHttpRequest probe;
  int probe_count = 0;
  bool fail_probe = false;

  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        probe = pike::testing::ParseRecordedRequest(req);
        ++probe_count;
        if (fail_probe) {
          return JsonResponse(R"({"error":{"message":"bad token"}})", 401, {},
                              "Unauthorized");
        }
        return JsonResponse(R"({"data":[
          {"id":"gw-alpha","context_window":131072,"max_output_tokens":16384},
          {"id":"gw-beta"}
        ]})");
      }};
  REQUIRE(server.ok());

  auto run = [&](const std::vector<std::string>& args,
                 const std::vector<std::string>& run_env,
                 std::string_view stdin_text = {}) {
    return RunPikeOnLoop(loop, args, run_env, cli.Root(), stdin_text);
  };
  auto list = [&] { return ListProviders(loop, env, cli.Root()); };

  SUBCASE("lists inactive built-in presets without credentials") {
    const auto initial = list();
    const auto* providers = initial.GetArray("providers");
    REQUIRE(providers != nullptr);
    REQUIRE(providers->size() == 4);
    for (const char* name : {"anthropic", "openai", "gemini", "openrouter"}) {
      CAPTURE(name);
      const auto* row = FindProvider(initial, name);
      REQUIRE(row != nullptr);
      CheckBoolFields(*row, {{"is_preset", true}, {"ready", false}});
      CHECK(row->GetString("auth_source") == "missing");
    }
  }

  SUBCASE("rejects an API key passed as a command-line argument") {
    const auto rejected =
        run({"provider", "add", "bad_gw", "--url", server.BaseUrl() + "/v1",
             "--api-key", "sk-leak"},
            env);
    CHECK(rejected.exit_code == 2);
    CHECK_FALSE(rejected.stderr_text.empty());
    CHECK(probe_count == 0);
    CHECK(FindProvider(list(), "bad_gw") == nullptr);
  }

  SUBCASE("requires explicit opt-in for plaintext HTTP outside loopback") {
    auto add_http = [&](bool allow) {
      std::vector<std::string> args{"provider",
                                    "add",
                                    "lan_gw",
                                    "--url",
                                    "http://192.0.2.10:4000/v1",
                                    "--api-key-env",
                                    "LAN_GW_KEY"};
      if (allow) args.push_back("--allow-insecure-http");
      return run(args, env);
    };
    CHECK(add_http(false).exit_code == 2);
    CHECK(FindProvider(list(), "lan_gw") == nullptr);
    CHECK(add_http(true).exit_code == 0);
    const auto allowed = list();
    const auto* gw = FindProvider(allowed, "lan_gw");
    REQUIRE(gw != nullptr);
    CHECK(gw->GetBool("configured") == true);
    CHECK(gw->GetString("base_url") == "http://192.0.2.10:4000/v1");
  }

  SUBCASE("a configured gateway can be used across CLI invocations") {
    const std::string secret = "sk-e2e-live-secret-42";
    const auto added =
        run({"provider", "add", "local_gw", "--url", server.BaseUrl() + "/v1/",
             "--protocol", "openai_chat_completions", "--api-key-stdin",
             "--default-model", "gw-alpha"},
            env, secret + "\n");
    REQUIRE(added.exit_code == 0);
    CHECK(added.stdout_text.find(secret) == std::string::npos);
    CHECK(added.stderr_text.find(secret) == std::string::npos);
    CHECK(probe.method == "GET");
    CHECK(probe.target == "/v1/models");
    CHECK(probe.Header("Authorization") == "Bearer " + secret);

    SUBCASE(
        "adding a gateway keeps the key private and makes discovered models "
        "available offline") {
      const auto listing = list();
      CHECK(listing.GetString("default_model") == "local_gw/gw-alpha");
      const auto* gw = FindProvider(listing, "local_gw");
      REQUIRE(gw != nullptr);
      CheckBoolFields(*gw, {{"ready", true}, {"is_preset", false}});
      CHECK(gw->GetString("auth_source") == "stored");

      CHECK(ReadFileOrEmpty(cli.ConfigDir() + "/config.json").find(secret) ==
            std::string::npos);
      const std::string path =
          pike::config::ProviderCredentialsPath(cli.DataDir());
      struct stat st{};
      REQUIRE(::stat(path.c_str(), &st) == 0);
      CHECK((st.st_mode & 0777) == 0600);

      const int before = probe_count;
      const auto offline = run({"--list-models", "--offline"}, env);
      CHECK(offline.exit_code == 0);
      CheckContainsAll(offline.stdout_text, {"gw-alpha", "gw-beta"});
      CHECK(probe_count == before);

      const auto text_table = run({"provider", "list"}, env);
      CHECK(text_table.exit_code == 0);
      CheckContainsAll(text_table.stdout_text,
                       {"provider", "endpoint", "local_gw", "ready", "stored"});
    }

    SUBCASE(
        "testing a saved gateway sends its key and reports gateway rejection") {
      const auto accepted = run({"provider", "test", "local_gw"}, env);
      CHECK(accepted.exit_code == 0);
      CheckContainsAll(
          accepted.stdout_text,
          {"http_status: 200", "latency:", "models: 2", "gw-alpha"});
      CHECK(probe.Header("Authorization") == "Bearer " + secret);
      fail_probe = true;
      const auto rejected = run({"provider", "test", "local_gw"}, env);
      CHECK(rejected.exit_code == 1);
      CHECK(rejected.stderr_text.find("401") != std::string::npos);
    }

    SUBCASE("removing the gateway clears its route, default model, and key") {
      CHECK(run({"provider", "remove", "local_gw"}, env).exit_code == 0);
      const auto listing = list();
      CHECK(FindProvider(listing, "local_gw") == nullptr);
      const auto* def = listing.Find("default_model");
      CHECK_FALSE((def != nullptr && !def->IsNull()));
      CHECK(run({"provider", "test", "local_gw"}, env).exit_code == 1);
      CHECK(run({"provider", "remove", "local_gw"}, env).exit_code == 1);
    }
  }

  SUBCASE(
      "logging in activates a preset and logging out returns it to missing "
      "credentials") {
    const std::string secret = "sk-openai-preset-token";
    const auto login = run({"provider", "login", "openai", "--api-key-stdin"},
                           env, secret + "\n");
    REQUIRE(login.exit_code == 0);
    CHECK(login.stdout_text.find(secret) == std::string::npos);
    const auto logged_in = list();
    const auto* active = FindProvider(logged_in, "openai");
    REQUIRE(active != nullptr);
    CHECK(active->GetBool("ready") == true);
    CHECK(active->GetString("auth_source") == "stored");

    CHECK(run({"provider", "logout", "openai"}, env).exit_code == 0);
    const auto logged_out = list();
    const auto* inactive = FindProvider(logged_out, "openai");
    REQUIRE(inactive != nullptr);
    CHECK(inactive->GetBool("ready") == false);
    CHECK(inactive->GetString("auth_source") == "missing");
  }

  SUBCASE("rejects the unsupported skip-probe switch") {
    const auto rejected = run(
        {"provider", "add", "openrouter", "--api-key-stdin", "--skip-probe"},
        env, "sk-or-preset-key\n");
    CHECK(rejected.exit_code == 2);
    CHECK_FALSE(rejected.stderr_text.empty());
  }

  SUBCASE(
      "adding a preset uses its default route and removing it leaves the "
      "preset available") {
    const auto added = run({"provider", "add", "openrouter", "--api-key-stdin"},
                           cli.Env({"PIKE_OFFLINE=1"}), "sk-or-preset-key\n");
    REQUIRE(added.exit_code == 0);
    CHECK(added.stdout_text.find("sk-or-preset-key") == std::string::npos);
    const auto configured = list();
    const auto* route = FindProvider(configured, "openrouter");
    REQUIRE(route != nullptr);
    CHECK(route->GetBool("configured") == true);
    CHECK(route->GetString("base_url") == "https://openrouter.ai/api/v1");
    CHECK(route->GetString("protocol") == "openai_chat_completions");

    CHECK(run({"provider", "remove", "openrouter"}, env).exit_code == 0);
    const auto removed = list();
    const auto* preset = FindProvider(removed, "openrouter");
    REQUIRE(preset != nullptr);
    CheckBoolFields(
        *preset,
        {{"is_preset", true}, {"configured", false}, {"ready", false}});
  }

  SUBCASE(
      "surfaces an invalid config.json protocol as unready without guessing") {
    cli.WriteConfig(
        R"({"providers":{"broken_gw":{"protocol":"bogus_protocol","base_url":"http://127.0.0.1:4000/v1","models":[{"id":"broken-model"}]}}})");

    const auto json_listed = run({"provider", "list", "--json"}, env);
    REQUIRE(json_listed.exit_code == 0);
    CHECK(json_listed.stderr_text.find("bogus_protocol") != std::string::npos);
    const auto doc = ParseJson(json_listed.stdout_text);
    const auto* broken = FindProvider(doc, "broken_gw");
    REQUIRE(broken != nullptr);
    CHECK(broken->GetBool("ready") == false);
    CHECK(broken->GetString("protocol") == "bogus_protocol");
    const auto missing_reason = broken->GetString("missing_reason");
    REQUIRE(missing_reason.has_value());
    CHECK(missing_reason->find("bogus_protocol") != std::string_view::npos);

    const auto text_listed = run({"provider", "list"}, env);
    REQUIRE(text_listed.exit_code == 0);
    CheckContainsAll(text_listed.stdout_text, {"No ready providers configured",
                                               "broken_gw", "bogus_protocol"});

    const auto tested = run({"provider", "test", "broken_gw"}, env);
    CHECK(tested.exit_code == 1);
    CHECK(tested.stderr_text.find("bogus_protocol") != std::string::npos);
  }
}

TEST_CASE(
    "ProviderCommand interactive add wizard supports custom gateway, live "
    "/models probe, default model selection, and non-loopback HTTP "
    "confirmation") {
  IsolatedCliEnv cli;
  REQUIRE_FALSE(cli.Root().empty());

  pike::EventLoop loop;
  pike::testing::RecordedHttpRequest probe;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        probe = pike::testing::ParseRecordedRequest(req);
        return JsonResponse(
            R"({"data":[{"id":"wizard-model-1"},{"id":"wizard-model-2"}]})");
      }};
  REQUIRE(server.ok());

  const auto env = cli.Env();
  const std::vector<std::string> args{"provider", "add"};
  constexpr int kTimeoutMs = 5'000;

  SUBCASE(
      "probes a custom gateway without exposing the key and saves the selected "
      "model") {
    auto wizard = pike::test::OpenPtySession(args, env, cli.Root());
    REQUIRE(wizard.DisableEcho());
    REQUIRE(
        wizard.WaitFor("Select provider preset or custom gateway", kTimeoutMs));
    REQUIRE(wizard.Write("5\nwiz_gw\n" + server.BaseUrl() + "/v1\n\n2\n"));
    REQUIRE(wizard.WaitFor("API key (masked)", kTimeoutMs));
    REQUIRE(wizard.Write("sk-wiz-secret\n"));
    REQUIRE(
        wizard.WaitForOnLoop(loop, "Default model [Enter to skip]",
                             pike::EventLoop::Now() + std::chrono::seconds{5}));
    CHECK(probe.method == "GET");
    CHECK(probe.target == "/v1/models");
    CHECK(probe.Header("Authorization") == "Bearer sk-wiz-secret");
    REQUIRE(wizard.Write("2\n"));
    REQUIRE(wizard.WaitExit(kTimeoutMs));
    INFO(wizard.output());
    CHECK(wizard.exit_code() == 0);
    CHECK(wizard.output().find("HTTP 200") != std::string::npos);
    CHECK(ListProviders(loop, env, cli.Root()).GetString("default_model") ==
          "wiz_gw/wizard-model-2");
    CHECK(wizard.output().find("sk-wiz-secret") == std::string::npos);
    CHECK(ReadFileOrEmpty(cli.ConfigDir() + "/config.json")
              .find("sk-wiz-secret") == std::string::npos);
  }

  SUBCASE("declining insecure HTTP leaves the gateway unconfigured") {
    auto declined = pike::test::OpenPtySession(args, env, cli.Root());
    REQUIRE(declined.WaitFor("Select provider preset or custom gateway",
                             kTimeoutMs));
    REQUIRE(declined.Write("5\nbad_remote\nhttp://198.51.100.9:4000/v1\n"));
    REQUIRE(declined.WaitFor("Allow insecure plaintext HTTP?", kTimeoutMs));
    REQUIRE(declined.Write("n\n"));
    REQUIRE(declined.WaitExit(kTimeoutMs));
    CHECK(declined.exit_code() == 1);
    CHECK(FindProvider(ListProviders(loop, env, cli.Root()), "bad_remote") ==
          nullptr);
  }
}
