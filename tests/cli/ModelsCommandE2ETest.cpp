#include "LoopbackHttpServer.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "pike/support/EventLoop.hpp"

#include <doctest/doctest.h>

#include <array>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::test::CheckContainsAll;
using pike::test::CheckContainsNone;
using pike::test::CheckHas;
using pike::test::CheckLacks;
using pike::test::ExtractHeaderValue;
using pike::test::IsolatedCliEnv;
using pike::test::RunPike;
using pike::test::RunPikeOnLoop;
using pike::test::sse::JsonResponse;
using pike::test::sse::OpenAiChatReply;

std::string LocalGwConfig(std::string_view url, std::string_view extra = {},
                          std::string_view models = {}) {
  std::string out = "{";
  if (!extra.empty()) out += std::string{extra} + ",";
  out +=
      R"("providers":{"local_gw":{"protocol":"openai_chat_completions","base_url":")" +
      std::string{url} + "/v1\"";
  if (!models.empty()) out += R"(,"models":)" + std::string{models};
  return out + "}}}";
}

}  // namespace

TEST_CASE("ModelsCommand E2E: onboarding, invalid protocol, discovery, ETag") {
  SUBCASE("zero ready providers, --all presets, and invalid protocol") {
    IsolatedCliEnv cli;
    const auto env = cli.Env();
    const auto empty = RunPike({"--list-models"}, env, cli.Root());
    CHECK(empty.exit_code == 0);
    CHECK(empty.stderr_text.empty());
    CheckHas(empty.stdout_text, "pike provider add");
    std::istringstream ss{empty.stdout_text};
    bool saw_tbl = false;
    for (std::string l; std::getline(ss, l);) {
      std::istringstream c{l};
      std::string p, m, x;
      if (c >> p >> m >> x)
        saw_tbl |= (p == "provider" && m == "model" && x == "context");
    }
    CHECK_FALSE(saw_tbl);

    const auto all = RunPike({"--list-models", "--all"}, env, cli.Root());
    CHECK(all.exit_code == 0);
    CheckContainsAll(all.stdout_text,
                     {"Inactive providers", "anthropic", "ANTHROPIC_API_KEY",
                      "openai", "OPENAI_API_KEY", "gemini", "openrouter"});

    cli.WriteConfig(
        R"({"providers":{"broken_gw":{"protocol":"bogus_protocol","base_url":"http://127.0.0.1:4000/v1","models":[{"id":"broken-model"}]}}})");
    const auto bad =
        RunPike({"--list-models", "--all", "--offline"}, env, cli.Root());
    CHECK(bad.exit_code == 0);
    CheckHas(bad.stderr_text, "bogus_protocol");
    CheckContainsAll(bad.stdout_text,
                     {"No ready providers configured", "Inactive providers",
                      "broken_gw", "bogus_protocol"});
    CheckContainsNone(
        bad.stdout_text,
        {"broken-model", "broken_gw  configured  openai_chat_completions"});
  }

  SUBCASE("live /models discovery, offline cache, filter, ETag 304, 503") {
    IsolatedCliEnv cli;
    pike::EventLoop loop;
    int hits = 0;
    bool ret_304 = false, ret_503 = false;
    std::string last_inm;
    pike::testing::LoopbackHttpServer srv{
        loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
          ++hits;
          last_inm = ExtractHeaderValue(req, "if-none-match");
          if (ret_503)
            return JsonResponse(R"({"error":{"message":"gateway offline"}})",
                                503, {}, "Service Unavailable");
          if (ret_304)
            return {.status = 304,
                    .status_text = "Not Modified",
                    .headers = {{"ETag", "\"gw-v1\""}}};
          return JsonResponse(
              R"({"data":[{"id":"alpha-coder","name":"Alpha Coder","context_window":131072,"max_output_tokens":16384,"reasoning_levels":["low","high","xhigh"],"modalities":{"input":["text","image"]}},{"id":"opaque-local"}]})",
              200, {{"ETag", "\"gw-v1\""}});
        }};
    REQUIRE(srv.ok());
    cli.WriteConfig(LocalGwConfig(
        srv.BaseUrl(), {},
        R"([{"id":"declared-fast","context_window":65536,"max_output_tokens":8192}])"));
    const auto env = cli.Env();

    const auto on = RunPikeOnLoop(loop, {"--list-models"}, env, cli.Root());
    REQUIRE(on.exit_code == 0);
    CHECK(on.stderr_text.empty());
    REQUIRE(hits == 1);
    CheckContainsAll(on.stdout_text,
                     {"source", "local_gw", "alpha-coder", "discovered",
                      "declared-fast", "declared", "opaque-local", "—"});

    const auto off =
        RunPikeOnLoop(loop, {"--list-models", "--offline"}, env, cli.Root());
    CHECK(off.exit_code == 0);
    CHECK(off.stderr_text.empty());
    CHECK(hits == 1);
    CheckContainsAll(off.stdout_text, {"alpha-coder", "cached"});

    const auto flt = RunPikeOnLoop(
        loop, {"--list-models", "alpha", "--offline"}, env, cli.Root());
    CHECK(flt.exit_code == 0);
    CheckHas(flt.stdout_text, "alpha-coder");
    CheckLacks(flt.stdout_text, "opaque-local");

    ret_304 = true;
    const auto ref =
        RunPikeOnLoop(loop, {"--list-models", "--refresh"}, env, cli.Root());
    CHECK(ref.exit_code == 0);
    CHECK(ref.stderr_text.empty());
    CHECK(hits == 2);
    CheckHas(last_inm, "\"gw-v1\"");
    CheckHas(ref.stdout_text, "alpha-coder");

    ret_304 = false;
    ret_503 = true;
    const auto fb =
        RunPikeOnLoop(loop, {"--list-models", "--refresh"}, env, cli.Root());
    CHECK(fb.exit_code == 0);
    CHECK(hits == 3);
    CheckContainsAll(fb.stderr_text, {"Warning:", "local_gw"});
    CheckHas(fb.stdout_text, "alpha-coder");
  }

  SUBCASE("headless provider errors, opaque context warning, and cold probe") {
    IsolatedCliEnv cli;
    struct FailRow {
      const char* name;
      std::vector<std::string> extra;
      int exact;
      std::string_view needle;
    };
    for (const auto& tc : std::array<FailRow, 3>{{
             {"unknown provider",
              {"PIKE_PROVIDER=nonexistent-provider"},
              2,
              "nonexistent-provider"},
             {"missing preset key",
              {"PIKE_PROVIDER=openai", "OPENAI_API_KEY="},
              0,
              "OPENAI_API_KEY"},
             {"no ready providers", {}, 0, "pike provider add"},
         }}) {
      CAPTURE(tc.name);
      const auto r =
          RunPike({"-p", "--no-session", "hi"}, cli.Env(tc.extra), cli.Root());
      if (tc.exact != 0)
        CHECK(r.exit_code == tc.exact);
      else
        CHECK(r.exit_code != 0);
      CheckHas(r.stderr_text, tc.needle);
    }

    pike::EventLoop loop;
    std::string last_body, last_auth;
    int hits = 0;
    bool opaque_only = true;
    pike::testing::LoopbackHttpServer srv{
        loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
          if (auto a = ExtractHeaderValue(req, "authorization"); !a.empty())
            last_auth = std::move(a);
          if (req.starts_with("GET ")) {
            ++hits;
            return JsonResponse(
                opaque_only
                    ? R"({"data":[{"id":"opaque-exec-model"}]})"
                    : R"({"data":[{"id":"first-model","context_window":131072},{"id":"bare-cli-model","context_window":131072},{"id":"bare-default-model","context_window":131072},{"id":"scoped-only-model","context_window":131072}]})");
          }
          const auto sep = req.find("\r\n\r\n");
          last_body = sep != std::string_view::npos
                          ? std::string{req.substr(sep + 4)}
                          : std::string{};
          return OpenAiChatReply(opaque_only ? "exec-ok" : "cold-ok");
        }};
    REQUIRE(srv.ok());
    cli.WriteConfig(LocalGwConfig(srv.BaseUrl()));
    const auto ex =
        RunPikeOnLoop(loop, {"-p", "--no-session", "--no-mcp", "say hi"},
                      cli.Env(), cli.Root());
    CHECK(ex.exit_code == 0);
    CheckHas(ex.stdout_text, "exec-ok");
    CheckContainsAll(ex.stderr_text, {"context_window", "config.json"});

    opaque_only = false;
    struct ColdCase {
      const char* name;
      std::string_view cfg;
      std::vector<std::string> extra;
      std::string_view model, auth;
    };
    for (const auto& tc : std::array<ColdCase, 4>{{
             {"bare CLI model + key",
              "",
              {"--provider", "local_gw", "--api-key", "sk-cli-override-key",
               "--model", "bare-cli-model"},
              "\"bare-cli-model\"",
              "Bearer sk-cli-override-key"},
             {"bare default_model",
              R"("default_model":"bare-default-model")",
              {},
              "\"bare-default-model\"",
              ""},
             {"enabled_models scope",
              R"("enabled_models":["local_gw/scoped-only-model"])",
              {},
              "\"scoped-only-model\"",
              ""},
             {"--api-key with --models",
              "",
              {"--models", "local_gw/scoped-only-model", "--api-key",
               "sk-scoped-cli-key"},
              "",
              "Bearer sk-scoped-cli-key"},
         }}) {
      CAPTURE(tc.name);
      IsolatedCliEnv ic;
      ic.WriteConfig(LocalGwConfig(srv.BaseUrl(), tc.cfg));
      hits = 0;
      last_body.clear();
      last_auth.clear();
      std::vector<std::string> args{"-p", "--no-session", "--no-mcp"};
      args.insert(args.end(), tc.extra.begin(), tc.extra.end());
      args.push_back("hi");
      const auto res = RunPikeOnLoop(loop, args, ic.Env(), ic.Root());
      CHECK(res.exit_code == 0);
      CheckHas(res.stdout_text, "cold-ok");
      CHECK(hits == 1);
      if (!tc.model.empty()) CheckHas(last_body, tc.model);
      if (!tc.auth.empty()) CHECK(last_auth == tc.auth);
    }
  }
}
