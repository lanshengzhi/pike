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
using pike::test::ExtractHeaderValue;
using pike::test::IsolatedCliEnv;
using pike::test::RunPike;
using pike::test::RunPikeOnLoop;
using pike::test::sse::JsonResponse;
using pike::test::sse::OpenAiChatReply;

std::string LocalGwConfig(std::string_view base_url,
                          std::string_view extra_top = {},
                          std::string_view models_json = {}) {
  std::string out = "{";
  if (!extra_top.empty()) {
    out += std::string{extra_top} + ",";
  }
  out +=
      R"("providers":{"local_gw":{"protocol":"openai_chat_completions","base_url":")" +
      std::string{base_url} + "/v1\"";
  if (!models_json.empty()) {
    out += R"(,"models":)" + std::string{models_json};
  }
  out += "}}}";
  return out;
}

}  // namespace

TEST_CASE(
    "pike --list-models with zero ready providers prints actionable onboarding "
    "hint and --all lists inactive Provider Presets") {
  IsolatedCliEnv cli;
  REQUIRE_FALSE(cli.Root().empty());
  const auto env = cli.Env();

  const auto empty = RunPike({"--list-models"}, env, cli.Root());
  CHECK(empty.exit_code == 0);
  CHECK(empty.stderr_text.empty());
  CHECK(empty.stdout_text.find("pike provider add") != std::string::npos);
  std::istringstream output{empty.stdout_text};
  bool saw_model_table = false;
  for (std::string line; std::getline(output, line);) {
    std::istringstream cols{line};
    std::string p, m, c;
    if (cols >> p >> m >> c) {
      saw_model_table |= (p == "provider" && m == "model" && c == "context");
    }
  }
  CHECK_FALSE(saw_model_table);

  const auto with_all = RunPike({"--list-models", "--all"}, env, cli.Root());
  CHECK(with_all.exit_code == 0);
  CheckContainsAll(with_all.stdout_text,
                   {"Inactive providers", "anthropic", "ANTHROPIC_API_KEY",
                    "openai", "OPENAI_API_KEY", "gemini", "openrouter"});
}

TEST_CASE(
    "pike --list-models --all surfaces invalid config.json protocol as unready "
    "without guessing") {
  IsolatedCliEnv cli;
  REQUIRE_FALSE(cli.Root().empty());
  cli.WriteConfig(
      R"({"providers":{"broken_gw":{"protocol":"bogus_protocol","base_url":"http://127.0.0.1:4000/v1","models":[{"id":"broken-model"}]}}})");

  const auto res =
      RunPike({"--list-models", "--all", "--offline"}, cli.Env(), cli.Root());
  CHECK(res.exit_code == 0);
  CHECK(res.stderr_text.find("bogus_protocol") != std::string::npos);
  CheckContainsAll(res.stdout_text,
                   {"No ready providers configured", "Inactive providers",
                    "broken_gw", "bogus_protocol"});
  CheckContainsNone(
      res.stdout_text,
      {"broken-model", "broken_gw  configured  openai_chat_completions"});
}

TEST_CASE(
    "pike --list-models discovers live loopback /models with provenance, "
    "caches for --offline, revalidates with --refresh ETag 304, and degrades "
    "with stderr notice when unreachable") {
  IsolatedCliEnv cli;
  REQUIRE_FALSE(cli.Root().empty());

  pike::EventLoop loop;
  int models_hits = 0;
  bool return_304 = false;
  bool return_503 = false;
  std::string last_if_none_match;

  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        ++models_hits;
        last_if_none_match = ExtractHeaderValue(req, "if-none-match");
        if (return_503) {
          return JsonResponse(R"({"error":{"message":"gateway offline"}})", 503,
                              {}, "Service Unavailable");
        }
        if (return_304) {
          return {.status = 304,
                  .status_text = "Not Modified",
                  .headers = {{"ETag", "\"gw-v1\""}}};
        }
        return JsonResponse(
            R"({"data":[
              {"id":"alpha-coder","name":"Alpha Coder","context_window":131072,
               "max_output_tokens":16384,"reasoning_levels":["low","high","xhigh"],
               "modalities":{"input":["text","image"]}},
              {"id":"opaque-local"}
            ]})",
            200, {{"ETag", "\"gw-v1\""}});
      }};
  REQUIRE(server.ok());

  cli.WriteConfig(LocalGwConfig(
      server.BaseUrl(), {},
      R"([{"id":"declared-fast","context_window":65536,"max_output_tokens":8192}])"));

  const auto env = cli.Env();
  const auto online = RunPikeOnLoop(loop, {"--list-models"}, env, cli.Root());
  REQUIRE(online.exit_code == 0);
  CHECK(online.stderr_text.empty());
  REQUIRE(models_hits == 1);

  SUBCASE("lists discovered and declared models with their provenance") {
    CheckContainsAll(online.stdout_text,
                     {"source", "local_gw", "alpha-coder", "discovered",
                      "declared-fast", "declared", "opaque-local", "—"});
  }

  SUBCASE(
      "offline listing reads cached models without contacting the gateway") {
    const auto offline =
        RunPikeOnLoop(loop, {"--list-models", "--offline"}, env, cli.Root());
    CHECK(offline.exit_code == 0);
    CHECK(offline.stderr_text.empty());
    CHECK(models_hits == 1);
    CheckContainsAll(offline.stdout_text, {"alpha-coder", "cached"});
  }

  SUBCASE("filters cached models by name") {
    const auto filtered = RunPikeOnLoop(
        loop, {"--list-models", "alpha", "--offline"}, env, cli.Root());
    CHECK(filtered.exit_code == 0);
    CHECK(filtered.stdout_text.find("alpha-coder") != std::string::npos);
    CHECK(filtered.stdout_text.find("opaque-local") == std::string::npos);
  }

  SUBCASE("refresh revalidates cached models using ETag") {
    return_304 = true;
    const auto refreshed =
        RunPikeOnLoop(loop, {"--list-models", "--refresh"}, env, cli.Root());
    CHECK(refreshed.exit_code == 0);
    CHECK(refreshed.stderr_text.empty());
    CHECK(models_hits == 2);
    CHECK(last_if_none_match.find("\"gw-v1\"") != std::string::npos);
    CHECK(refreshed.stdout_text.find("alpha-coder") != std::string::npos);
  }

  SUBCASE("failed refresh retains cached models and reports a warning") {
    return_503 = true;
    const auto fallback =
        RunPikeOnLoop(loop, {"--list-models", "--refresh"}, env, cli.Root());
    CHECK(fallback.exit_code == 0);
    CHECK(models_hits == 2);
    CheckContainsAll(fallback.stderr_text, {"Warning:", "local_gw"});
    CHECK(fallback.stdout_text.find("alpha-coder") != std::string::npos);
  }
}

TEST_CASE(
    "Headless prompts enforce zero-provider onboarding, unknown provider "
    "rejection, missing credential errors, and unknown context_window stderr "
    "warning") {
  IsolatedCliEnv cli;
  REQUIRE_FALSE(cli.Root().empty());

  SUBCASE("rejects unknown provider, missing preset creds, and empty config") {
    struct FailRow {
      const char* name;
      std::vector<std::string> extra_env;
      int exact_exit;  // 0 means check != 0
      std::string_view stderr_needle;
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
      const auto res = RunPike({"-p", "--no-session", "hi"},
                               cli.Env(tc.extra_env), cli.Root());
      if (tc.exact_exit != 0) {
        CHECK(res.exit_code == tc.exact_exit);
      } else {
        CHECK(res.exit_code != 0);
      }
      CHECK(res.stderr_text.find(tc.stderr_needle) != std::string::npos);
    }
  }

  SUBCASE("inference works and reports unknown context limits") {
    pike::EventLoop loop;
    pike::testing::LoopbackHttpServer server{
        loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
          if (req.starts_with("GET ")) {
            return JsonResponse(R"({"data":[{"id":"opaque-exec-model"}]})");
          }
          return OpenAiChatReply("exec-ok");
        }};
    REQUIRE(server.ok());
    cli.WriteConfig(LocalGwConfig(server.BaseUrl()));

    const auto exec_res =
        RunPikeOnLoop(loop, {"-p", "--no-session", "--no-mcp", "say hi"},
                      cli.Env(), cli.Root());
    CHECK(exec_res.exit_code == 0);
    CHECK(exec_res.stdout_text.find("exec-ok") != std::string::npos);
    CheckContainsAll(exec_res.stderr_text, {"context_window", "config.json"});
  }
}

TEST_CASE(
    "Cold pike -p probes /models before selecting bare CLI --model, "
    "config.json default_model, enabled_models, and --provider/--api-key") {
  std::string last_post_body;
  std::string last_auth_header;
  int models_hits = 0;
  pike::EventLoop loop;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        if (auto auth = ExtractHeaderValue(req, "authorization");
            !auth.empty()) {
          last_auth_header = std::move(auth);
        }
        if (req.starts_with("GET ")) {
          ++models_hits;
          return JsonResponse(R"({"data":[
            {"id":"first-model","context_window":131072},
            {"id":"bare-cli-model","context_window":131072},
            {"id":"bare-default-model","context_window":131072},
            {"id":"scoped-only-model","context_window":131072}
          ]})");
        }
        const auto sep = req.find("\r\n\r\n");
        last_post_body = sep != std::string_view::npos
                             ? std::string{req.substr(sep + 4)}
                             : std::string{};
        return OpenAiChatReply("cold-ok");
      }};
  REQUIRE(server.ok());

  struct ColdCase {
    const char* name;
    std::string_view extra_config;
    std::vector<std::string> extra_args;
    std::string_view expected_model;
    std::string_view expected_auth;
  };
  for (const auto& tc : std::array<ColdCase, 4>{{
           {"bare CLI model with provider+api-key",
            "",
            {"--provider", "local_gw", "--api-key", "sk-cli-override-key",
             "--model", "bare-cli-model"},
            "\"bare-cli-model\"",
            "Bearer sk-cli-override-key"},
           {"bare default_model from config.json",
            R"("default_model":"bare-default-model")",
            {},
            "\"bare-default-model\"",
            ""},
           {"enabled_models scope from config.json",
            R"("enabled_models":["local_gw/scoped-only-model"])",
            {},
            "\"scoped-only-model\"",
            ""},
           {"CLI --api-key paired with --models provider scope",
            "",
            {"--models", "local_gw/scoped-only-model", "--api-key",
             "sk-scoped-cli-key"},
            "",
            "Bearer sk-scoped-cli-key"},
       }}) {
    CAPTURE(tc.name);
    IsolatedCliEnv cli;
    REQUIRE_FALSE(cli.Root().empty());
    cli.WriteConfig(LocalGwConfig(server.BaseUrl(), tc.extra_config));
    models_hits = 0;
    last_post_body.clear();
    last_auth_header.clear();

    std::vector<std::string> args{"-p", "--no-session", "--no-mcp"};
    args.insert(args.end(), tc.extra_args.begin(), tc.extra_args.end());
    args.push_back("hi");
    const auto res = RunPikeOnLoop(loop, args, cli.Env(), cli.Root());
    CHECK(res.exit_code == 0);
    CHECK(res.stdout_text.find("cold-ok") != std::string::npos);
    CHECK(models_hits == 1);
    if (!tc.expected_model.empty()) {
      CHECK(last_post_body.find(tc.expected_model) != std::string::npos);
    }
    if (!tc.expected_auth.empty()) {
      CHECK(last_auth_header == tc.expected_auth);
    }
  }
}
