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

using namespace std::chrono_literals;
using pike::test::CheckBoolFields;
using pike::test::CheckContainsAll;
using pike::test::CheckHas;
using pike::test::CheckLacks;
using pike::test::CheckStrFields;
using pike::test::IsolatedCliEnv;
using pike::test::ParseJson;
using pike::test::ReadFileOrEmpty;
using pike::test::RequireArray;
using pike::test::RunPikeOnLoop;
using pike::test::sse::JsonResponse;

pike::json::Value ListProviders(pike::EventLoop& loop,
                                const std::vector<std::string>& env,
                                const std::string& cwd) {
  const auto r = RunPikeOnLoop(loop, {"provider", "list", "--json"}, env, cwd);
  REQUIRE(r.exit_code == 0);
  CHECK(r.stderr_text.empty());
  auto doc = ParseJson(r.stdout_text);
  REQUIRE(doc.GetArray("providers") != nullptr);
  return doc;
}

std::optional<pike::json::Value> FindProvider(const pike::json::Value& doc,
                                              std::string_view name) {
  const auto& ps = RequireArray(doc, "providers");
  const auto it = std::ranges::find_if(
      ps, [&](const auto& row) { return row.GetString("name") == name; });
  return it == ps.end() ? std::nullopt : std::optional<pike::json::Value>{*it};
}

}  // namespace

TEST_CASE("ProviderCommand E2E: routes, credentials, presets, and wizard") {
  IsolatedCliEnv cli;
  const auto env = cli.Env();
  pike::EventLoop loop;
  pike::testing::RecordedHttpRequest probe;
  int probe_count = 0;
  bool fail_probe = false;
  pike::testing::LoopbackHttpServer srv{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        probe = pike::testing::ParseRecordedRequest(req);
        ++probe_count;
        if (fail_probe)
          return JsonResponse(R"({"error":{"message":"bad token"}})", 401, {},
                              "Unauthorized");
        return JsonResponse(
            R"({"data":[{"id":"gw-alpha","context_window":131072,"max_output_tokens":16384},{"id":"gw-beta"}]})");
      }};
  REQUIRE(srv.ok());
  auto run = [&](const std::vector<std::string>& args,
                 const std::vector<std::string>& re, std::string_view in = {}) {
    return RunPikeOnLoop(loop, args, re, cli.Root(), in);
  };
  auto list = [&] { return ListProviders(loop, env, cli.Root()); };

  SUBCASE("presets, CLI rejections, insecure HTTP opt-in, and login/logout") {
    const auto init = list();
    REQUIRE(RequireArray(init, "providers").size() == 4);
    for (const char* name : {"anthropic", "openai", "gemini", "openrouter"}) {
      CAPTURE(name);
      const auto row = FindProvider(init, name);
      REQUIRE(row.has_value());
      CheckBoolFields(*row, {{"is_preset", true}, {"ready", false}});
      CHECK(row->GetString("auth_source") == "missing");
    }

    // Rejects --api-key on CLI and unsupported --skip-probe.
    const auto rej = run({"provider", "add", "bad_gw", "--url",
                          srv.BaseUrl() + "/v1", "--api-key", "sk-leak"},
                         env);
    CHECK(rej.exit_code == 2);
    CHECK_FALSE(rej.stderr_text.empty());
    CHECK(probe_count == 0);
    CHECK_FALSE(FindProvider(list(), "bad_gw").has_value());

    const auto sp = run(
        {"provider", "add", "openrouter", "--api-key-stdin", "--skip-probe"},
        env, "sk-or-preset-key\n");
    CHECK(sp.exit_code == 2);
    CHECK_FALSE(sp.stderr_text.empty());

    // Plaintext HTTP outside loopback requires --allow-insecure-http.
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
    CHECK_FALSE(FindProvider(list(), "lan_gw").has_value());
    CHECK(add_http(true).exit_code == 0);
    const auto gw = FindProvider(list(), "lan_gw");
    REQUIRE(gw.has_value());
    CHECK(gw->GetBool("configured") == true);
    CHECK(gw->GetString("base_url") == "http://192.0.2.10:4000/v1");

    // Preset login/logout & add/remove.
    const std::string sec = "sk-openai-preset-token";
    const auto li = run({"provider", "login", "openai", "--api-key-stdin"}, env,
                        sec + "\n");
    REQUIRE(li.exit_code == 0);
    CheckLacks(li.stdout_text, sec);
    const auto act = FindProvider(list(), "openai");
    REQUIRE(act.has_value());
    CHECK(act->GetBool("ready") == true);
    CHECK(act->GetString("auth_source") == "stored");
    CHECK(run({"provider", "logout", "openai"}, env).exit_code == 0);
    const auto inact = FindProvider(list(), "openai");
    REQUIRE(inact.has_value());
    CHECK(inact->GetBool("ready") == false);
    CHECK(inact->GetString("auth_source") == "missing");

    const auto oa = run({"provider", "add", "openrouter", "--api-key-stdin"},
                        cli.Env({"PIKE_OFFLINE=1"}), "sk-or-preset-key\n");
    REQUIRE(oa.exit_code == 0);
    CheckLacks(oa.stdout_text, "sk-or-preset-key");
    const auto orr = FindProvider(list(), "openrouter");
    REQUIRE(orr.has_value());
    CHECK(orr->GetBool("configured") == true);
    CheckStrFields(*orr, {{"base_url", "https://openrouter.ai/api/v1"},
                          {"protocol", "openai_chat_completions"}});
    CHECK(run({"provider", "remove", "openrouter"}, env).exit_code == 0);
    const auto pr = FindProvider(list(), "openrouter");
    REQUIRE(pr.has_value());
    CheckBoolFields(
        *pr, {{"is_preset", true}, {"configured", false}, {"ready", false}});
  }

  SUBCASE("gateway lifecycle (add, offline list, test, remove) and bad proto") {
    const std::string secret = "sk-e2e-live-secret-42";
    const auto added =
        run({"provider", "add", "local_gw", "--url", srv.BaseUrl() + "/v1/",
             "--protocol", "openai_chat_completions", "--api-key-stdin",
             "--default-model", "gw-alpha"},
            env, secret + "\n");
    REQUIRE(added.exit_code == 0);
    CheckLacks(added.stdout_text, secret);
    CheckLacks(added.stderr_text, secret);
    CHECK(probe.method == "GET");
    CHECK(probe.target == "/v1/models");
    CHECK(probe.Header("Authorization") == "Bearer " + secret);

    const auto listing = list();
    CHECK(listing.GetString("default_model") == "local_gw/gw-alpha");
    const auto gw = FindProvider(listing, "local_gw");
    REQUIRE(gw.has_value());
    CheckBoolFields(*gw, {{"ready", true}, {"is_preset", false}});
    CHECK(gw->GetString("auth_source") == "stored");
    CheckLacks(ReadFileOrEmpty(cli.ConfigDir() + "/config.json"), secret);
    struct stat st{};
    REQUIRE(::stat(pike::config::ProviderCredentialsPath(cli.DataDir()).c_str(),
                   &st) == 0);
    CHECK((st.st_mode & 0777) == 0600);

    const int before = probe_count;
    const auto off = run({"--list-models", "--offline"}, env);
    CHECK(off.exit_code == 0);
    CheckContainsAll(off.stdout_text, {"gw-alpha", "gw-beta"});
    CHECK(probe_count == before);
    const auto tbl = run({"provider", "list"}, env);
    CHECK(tbl.exit_code == 0);
    CheckContainsAll(tbl.stdout_text,
                     {"provider", "endpoint", "local_gw", "ready", "stored"});

    const auto ok = run({"provider", "test", "local_gw"}, env);
    CHECK(ok.exit_code == 0);
    CheckContainsAll(ok.stdout_text,
                     {"http_status: 200", "latency:", "models: 2", "gw-alpha"});
    CHECK(probe.Header("Authorization") == "Bearer " + secret);
    fail_probe = true;
    const auto bad_t = run({"provider", "test", "local_gw"}, env);
    CHECK(bad_t.exit_code == 1);
    CheckHas(bad_t.stderr_text, "401");

    CHECK(run({"provider", "remove", "local_gw"}, env).exit_code == 0);
    const auto after = list();
    CHECK_FALSE(FindProvider(after, "local_gw").has_value());
    const auto* def = after.Find("default_model");
    CHECK_FALSE((def != nullptr && !def->IsNull()));
    CHECK(run({"provider", "test", "local_gw"}, env).exit_code == 1);
    CHECK(run({"provider", "remove", "local_gw"}, env).exit_code == 1);

    // Invalid config.json protocol surfaces as unready without guessing.
    cli.WriteConfig(
        R"({"providers":{"broken_gw":{"protocol":"bogus_protocol","base_url":"http://127.0.0.1:4000/v1","models":[{"id":"broken-model"}]}}})");
    const auto jl = run({"provider", "list", "--json"}, env);
    REQUIRE(jl.exit_code == 0);
    CheckHas(jl.stderr_text, "bogus_protocol");
    const auto jdoc = ParseJson(jl.stdout_text);
    const auto broken = FindProvider(jdoc, "broken_gw");
    REQUIRE(broken.has_value());
    CHECK(broken->GetBool("ready") == false);
    CHECK(broken->GetString("protocol") == "bogus_protocol");
    const auto mr = broken->GetString("missing_reason");
    REQUIRE(mr.has_value());
    CheckHas(*mr, "bogus_protocol");
    const auto tl = run({"provider", "list"}, env);
    REQUIRE(tl.exit_code == 0);
    CheckContainsAll(tl.stdout_text, {"No ready providers configured",
                                      "broken_gw", "bogus_protocol"});
    const auto bt = run({"provider", "test", "broken_gw"}, env);
    CHECK(bt.exit_code == 1);
    CheckHas(bt.stderr_text, "bogus_protocol");
  }

  SUBCASE("interactive PTY wizard: custom gateway probe and insecure decline") {
    constexpr int kTo = 5000;
    const std::vector<std::string> args{"provider", "add"};
    auto wiz = pike::test::OpenPtySession(args, env, cli.Root());
    REQUIRE(wiz.DisableEcho());
    REQUIRE(wiz.WaitFor("Select provider preset or custom gateway", kTo));
    REQUIRE(wiz.Write("5\nwiz_gw\n" + srv.BaseUrl() + "/v1\n\n2\n"));
    REQUIRE(wiz.WaitFor("API key (masked)", kTo));
    REQUIRE(wiz.Write("sk-wiz-secret\n"));
    REQUIRE(wiz.WaitForOnLoop(loop, "Default model [Enter to skip]",
                              pike::EventLoop::Now() + 5s));
    CHECK(probe.method == "GET");
    CHECK(probe.target == "/v1/models");
    CHECK(probe.Header("Authorization") == "Bearer sk-wiz-secret");
    REQUIRE(wiz.Write("2\n"));
    REQUIRE(wiz.WaitExit(kTo));
    INFO(wiz.output());
    CHECK(wiz.exit_code() == 0);
    CheckHas(wiz.output(), "HTTP 200");
    CHECK(list().GetString("default_model") == "wiz_gw/gw-beta");
    CheckLacks(wiz.output(), "sk-wiz-secret");
    CheckLacks(ReadFileOrEmpty(cli.ConfigDir() + "/config.json"),
               "sk-wiz-secret");

    auto dec = pike::test::OpenPtySession(args, env, cli.Root());
    REQUIRE(dec.WaitFor("Select provider preset or custom gateway", kTo));
    REQUIRE(dec.Write("5\nbad_remote\nhttp://198.51.100.9:4000/v1\n"));
    REQUIRE(dec.WaitFor("Allow insecure plaintext HTTP?", kTo));
    REQUIRE(dec.Write("n\n"));
    REQUIRE(dec.WaitExit(kTo));
    CHECK(dec.exit_code() == 1);
    CHECK_FALSE(FindProvider(list(), "bad_remote").has_value());
  }

  SUBCASE(
      "OAuth login flows (anthropic PKCE, openrouter key exchange, "
      "github-copilot device code) and print-api-key / print-bearer-token") {
    int device_polls = 0;
    int ant_refresh_calls = 0;
    pike::testing::RecordedHttpRequest last_oauth_req;
    pike::testing::LoopbackHttpServer oauth_srv{
        loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
          last_oauth_req = pike::testing::ParseRecordedRequest(req);
          if (last_oauth_req.target == "/ant/token") {
            if (last_oauth_req.body.find("refresh_token") !=
                std::string::npos) {
              ++ant_refresh_calls;
              return JsonResponse(
                  R"({"access_token":"sk-ant-oat-refreshed","refresh_token":"rt-ant-2","expires_in":7200})");
            }
            return JsonResponse(
                R"({"access_token":"sk-ant-oat-initial","refresh_token":"rt-ant-1","expires_in":600})");
          }
          if (last_oauth_req.target == "/or/keys") {
            return JsonResponse(R"({"key":"sk-or-v1-oauth-key"})");
          }
          if (last_oauth_req.target == "/gh/device/code") {
            return JsonResponse(
                R"({"device_code":"dev-123","user_code":"ABCD-EFGH","verification_uri":"https://github.com/login/device","interval":0,"expires_in":60})");
          }
          if (last_oauth_req.target == "/gh/device/token") {
            ++device_polls;
            if (device_polls == 1) {
              return JsonResponse(R"({"error":"authorization_pending"})");
            }
            return JsonResponse(
                R"({"access_token":"gho_copilot_access_1","token_type":"bearer","scope":"read:user","expires_in":3600})");
          }
          return JsonResponse(R"({"error":"not_found"})", 404, {}, "Not Found");
        }};
    REQUIRE(oauth_srv.ok());

    // 1. Anthropic PKCE login via --redirect-url -> OAuth store + ready +
    //    print-bearer-token (and print-api-key rejects OAuth).
    const auto ant_login = run(
        {"provider", "login", "anthropic", "--oauth", "--no-browser",
         "--oauth-token-url", oauth_srv.BaseUrl() + "/ant/token",
         "--redirect-url", "http://localhost:53692/callback?code=ant-code-99"},
        env);
    INFO(ant_login.stderr_text);
    REQUIRE(ant_login.exit_code == 0);
    CheckHas(last_oauth_req.body, "ant-code-99");
    CheckHas(last_oauth_req.body, "code_verifier");
    const auto ant_row = FindProvider(list(), "anthropic");
    REQUIRE(ant_row.has_value());
    CHECK(ant_row->GetBool("ready") == true);
    CHECK(ant_row->GetString("auth_source") == "stored");

    const auto ant_tok =
        run({"provider", "print-bearer-token", "anthropic"}, env);
    REQUIRE(ant_tok.exit_code == 0);
    CHECK(ant_tok.stdout_text == "sk-ant-oat-initial\n");
    CHECK(ant_refresh_calls == 0);

    // Requesting larger --min-expiry forces automatic refresh + rotation!
    const auto ant_tok_ref = run(
        {"provider", "print-bearer-token", "anthropic", "--min-expiry", "1800"},
        env);
    INFO(ant_tok_ref.stderr_text);
    REQUIRE(ant_tok_ref.exit_code == 0);
    CHECK(ant_tok_ref.stdout_text == "sk-ant-oat-refreshed\n");
    CHECK(ant_refresh_calls == 1);

    // Subsequent print-bearer-token uses persisted rotated token without
    // another refresh.
    const auto ant_tok_again = run(
        {"provider", "print-bearer-token", "anthropic", "--min-expiry", "1800"},
        env);
    REQUIRE(ant_tok_again.exit_code == 0);
    CHECK(ant_tok_again.stdout_text == "sk-ant-oat-refreshed\n");
    CHECK(ant_refresh_calls == 1);

    // print-api-key rejects OAuth-configured provider.
    CHECK(run({"provider", "print-api-key", "anthropic"}, env).exit_code != 0);

    // 2. OpenRouter PKCE flow exchanges code for static API key.
    const auto or_login =
        run({"provider", "login", "openrouter", "--oauth", "--no-browser",
             "--oauth-token-url", oauth_srv.BaseUrl() + "/or/keys",
             "--redirect-url", "http://127.0.0.1:9999/cb?code=or-code-77"},
            env);
    INFO(or_login.stderr_text);
    REQUIRE(or_login.exit_code == 0);
    const auto or_key = run({"provider", "print-api-key", "openrouter"}, env);
    REQUIRE(or_key.exit_code == 0);
    CHECK(or_key.stdout_text == "sk-or-v1-oauth-key\n");
    CHECK(
        run({"provider", "print-bearer-token", "openrouter"}, env).exit_code !=
        0);

    // 3. GitHub Copilot RFC 8628 device-code flow polls past
    //    authorization_pending and persists OAuth token.
    const auto gh_login =
        run({"provider", "login", "github-copilot", "--oauth", "--no-browser",
             "--oauth-device-code-url", oauth_srv.BaseUrl() + "/gh/device/code",
             "--oauth-token-url", oauth_srv.BaseUrl() + "/gh/device/token"},
            env);
    INFO(gh_login.stderr_text);
    REQUIRE(gh_login.exit_code == 0);
    CheckContainsAll(gh_login.stdout_text,
                     {"https://github.com/login/device", "ABCD-EFGH"});
    CHECK(device_polls == 2);
    const auto gh_tok =
        run({"provider", "print-bearer-token", "github-copilot"}, env);
    REQUIRE(gh_tok.exit_code == 0);
    CHECK(gh_tok.stdout_text == "gho_copilot_access_1\n");
  }
}
