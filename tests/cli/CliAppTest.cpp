#include "TestDsl.hpp"
#include "pike/cli/CliApp.hpp"

#include <doctest/doctest.h>

#include <array>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::cli::CliAction;
using pike::cli::CliEnvironment;
using pike::cli::ParsePikeCli;
using pike::cli::SessionSubcommand;
using pike::test::CheckContainsAll;
using pike::test::CheckContainsNone;

auto Parse(std::initializer_list<std::string_view> args,
           CliEnvironment env = {}) {
  return ParsePikeCli(std::vector<std::string_view>(args), env);
}

}  // namespace

TEST_CASE("ParsePikeCli handles version, help, subcommands, flags, and modes") {
  SUBCASE("--version/-v and --help/-h") {
    auto v1 = Parse({"pike", "--version"});
    auto v2 = Parse({"pike", "-v"});
    REQUIRE(v1.has_value());
    REQUIRE(v2.has_value());
    CHECK(v1->action == CliAction::kVersion);
    CHECK(v1->output.starts_with("pike "));
    CHECK(v2->output == v1->output);

    auto h = Parse({"pike", "--help"});
    REQUIRE(h.has_value());
    CHECK(h->action == CliAction::kHelp);
    CheckContainsAll(
        h->output,
        {"Usage:", "--version", "--provider", "--model", "--api-key", "--print",
         "--mode", "--list-models", "--agent-dir", "--fork", "--approve",
         "Subcommands:", "provider", "mcp", "session"});
    CheckContainsNone(h->output,
                      {"--export", "--json", "pike exec", "--connect"});
  }

  SUBCASE("leading subcommands forward verbatim; non-leading stays prompt") {
    auto m1 = Parse({"pike", "mcp", "add", "--project", "demo", "https://x"});
    REQUIRE(m1.has_value());
    CHECK(m1->action == CliAction::kMcp);
    CHECK(m1->mcp_args ==
          std::vector<std::string>{"add", "--project", "demo", "https://x"});

    auto m2 = Parse({"pike", "--agent-dir", "/tmp/p", "mcp", "list"});
    REQUIRE(m2.has_value());
    CHECK(m2->action == CliAction::kMcp);
    CHECK(m2->agent_dir == std::optional<std::string>{"/tmp/p"});
    CHECK(m2->mcp_args == std::vector<std::string>{"list"});

    auto p1 = Parse({"pike", "provider", "add", "gw", "--no-auth"});
    REQUIRE(p1.has_value());
    CHECK(p1->action == CliAction::kProvider);
    CHECK(p1->provider_args ==
          std::vector<std::string>{"add", "gw", "--no-auth"});

    struct PromptRow {
      std::vector<std::string_view> argv;
      std::vector<std::string> expected;
    };
    for (const auto& row : std::array<PromptRow, 2>{
             {{{"pike", "-p", "provider"}, {"provider"}},
              {{"pike", "--verbose", "mcp", "status"}, {"mcp", "status"}}}}) {
      CAPTURE(row.argv);
      auto r = ParsePikeCli(row.argv);
      REQUIRE(r.has_value());
      CHECK(r->action == CliAction::kPrint);
      CHECK(r->prompt_parts == row.expected);
    }

    auto s1 = Parse({"pike", "session", "export", "in.jsonl", "out.jsonl"});
    REQUIRE(s1.has_value());
    CHECK(s1->action == CliAction::kSession);
    CHECK(s1->session_cli.subcommand == SessionSubcommand::kExport);
    CHECK(s1->session_cli.target == "in.jsonl");
    CHECK(s1->session_cli.output_path == "out.jsonl");

    auto s2 = Parse({"pike", "session", "search", "ref", "--all", "--limit=5"});
    REQUIRE(s2.has_value());
    CHECK(s2->session_cli.subcommand == SessionSubcommand::kSearch);
    CHECK(s2->session_cli.all_workspaces);
    CHECK(s2->session_cli.limit == 5);

    auto s3 = Parse({"pike", "--agent-dir", "/tmp/p", "session", "ls", "-a",
                     "--session-dir", "/tmp/s", "--limit", "0"});
    REQUIRE(s3.has_value());
    CHECK(s3->action == CliAction::kSession);
    CHECK(s3->agent_dir == std::optional<std::string>{"/tmp/p"});
    CHECK(s3->session_cli.subcommand == SessionSubcommand::kList);
    CHECK(s3->session_cli.all_workspaces);
    CHECK(s3->session_cli.session_dir == "/tmp/s");
    CHECK(s3->session_cli.limit == 1U);

    auto s4 = Parse({"pike", "session", "rm", "abc", "--session-dir=/tmp/s"});
    REQUIRE(s4.has_value());
    CHECK(s4->session_cli.subcommand == SessionSubcommand::kDelete);
    CHECK(s4->session_cli.target == "abc");
    CHECK(s4->session_cli.session_dir == "/tmp/s");

    auto s_help = Parse({"pike", "session", "--help"});
    REQUIRE(s_help.has_value());
    CHECK(s_help->action == CliAction::kHelp);
    CHECK(s_help->output.find("pike session list") != std::string::npos);

    auto lm_eq = Parse({"pike", "--list-models=sonnet"});
    REQUIRE(lm_eq.has_value());
    CHECK(lm_eq->action == CliAction::kModels);
    CHECK(lm_eq->list_models_search == std::optional<std::string>{"sonnet"});

    auto lm_empty = Parse({"pike", "--list-models="});
    REQUIRE(lm_empty.has_value());
    CHECK(lm_empty->action == CliAction::kModels);
    CHECK_FALSE(lm_empty->list_models_search.has_value());
  }

  SUBCASE("core flags, repeatable options, --, and --agent-dir value safety") {
    auto r = Parse({"pike",
                    "-p",
                    "--provider",
                    "anthropic",
                    "--api-key",
                    "sk-x",
                    "--agent-dir=/tmp/a",
                    "--model=anthropic/sonnet:high",
                    "--models",
                    "anthropic/*,openai/*",
                    "--thinking",
                    "xhigh",
                    "--skill",
                    "a",
                    "--skill=b",
                    "--tools",
                    "read,bash",
                    "--exclude-tools=write",
                    "--no-mcp",
                    "--no-context-files",
                    "-a",
                    "-na",
                    "--approve",
                    "--system-prompt",
                    "sys",
                    "--",
                    "-dash",
                    "tail"});
    REQUIRE(r.has_value());
    CHECK(r->action == CliAction::kPrint);
    CHECK(r->explicit_non_interactive);
    CHECK(r->agent_dir == std::optional<std::string>{"/tmp/a"});
    CHECK(r->runtime.provider_override == "anthropic");
    CHECK(r->runtime.api_key_override == "sk-x");
    CHECK(r->runtime.model_pattern == "anthropic/sonnet:high");
    CHECK(r->runtime.model_scope_patterns ==
          std::vector<std::string>{"anthropic/*,openai/*"});
    CHECK(r->runtime.thinking_level == pike::ai::ThinkingLevel::kXHigh);
    CHECK(r->runtime.resources.additional_skill_paths ==
          std::vector<std::string>{"a", "b"});
    CHECK(r->runtime.tools.tools == std::vector<std::string>{"read,bash"});
    CHECK(r->runtime.tools.exclude_tools == std::vector<std::string>{"write"});
    CHECK(r->runtime.tools.no_mcp);
    CHECK(r->runtime.resources.no_context_files);
    CHECK(r->runtime.resources.project_trust_override ==
          std::optional<bool>{true});
    CHECK(r->runtime.resources.system_prompt ==
          std::optional<std::string>{"sys"});
    CHECK(r->prompt_parts == std::vector<std::string>{"-dash", "tail"});

    auto safe = Parse({"pike", "-p", "--system-prompt", "--agent-dir", "hi"});
    REQUIRE(safe.has_value());
    CHECK_FALSE(safe->agent_dir.has_value());
    CHECK(safe->runtime.resources.system_prompt ==
          std::optional<std::string>{"--agent-dir"});

    auto empty_sys = Parse({"pike", "--system-prompt="});
    REQUIRE(empty_sys.has_value());
    CHECK(empty_sys->runtime.resources.system_prompt ==
          std::optional<std::string>{""});
  }

  SUBCASE(
      "modes, --list-models, offline operation, MCP startup, and session "
      "selection") {
    const CliEnvironment tty{.stdin_tty = true, .stdout_tty = true};

    auto tui =
        Parse({"pike", "--resume", "--tui-mode", "regular", "--use-theme",
               "nord", "hi"},
              {.stdin_tty = true, .stdout_tty = true, .env_offline = "1"});
    REQUIRE(tui.has_value());
    CHECK(tui->action == CliAction::kTui);
    CHECK(tui->open_resume_picker);
    CHECK(tui->tui_mode == "regular");
    CHECK(tui->use_theme == "nord");
    CHECK(tui->runtime.async_mcp_startup);
    CHECK(tui->runtime.offline);

    auto js = Parse({"pike", "-p", "--mode", "json", "hi"}, tty);
    REQUIRE(js.has_value());
    CHECK(js->action == CliAction::kPrint);
    CHECK(js->json_mode);
    CHECK_FALSE(js->runtime.async_mcp_startup);

    auto rpc = Parse({"pike", "--mode", "rpc"}, tty);
    REQUIRE(rpc.has_value());
    CHECK(rpc->action == CliAction::kRpc);
    CHECK_FALSE(rpc->runtime.async_mcp_startup);

    auto lm1 =
        Parse({"pike", "--list-models", "sonnet"}, {.env_offline = "TRUE"});
    REQUIRE(lm1.has_value());
    CHECK(lm1->action == CliAction::kModels);
    CHECK(lm1->list_models_search == std::optional<std::string>{"sonnet"});
    CHECK(lm1->offline);

    auto lm2 = Parse({"pike", "--list-models", "--refresh", "--all", "coder"});
    REQUIRE(lm2.has_value());
    CHECK(lm2->list_models_refresh);
    CHECK(lm2->list_models_all);
    CHECK(lm2->list_models_search == std::optional<std::string>{"coder"});

    CHECK(Parse({"pike", "-p", "--api-key", "sk", "--models", "openai/*"})
              .has_value());

    using Mode = pike::session::SessionOpenSpec::Mode;
    struct SessRow {
      std::vector<std::string_view> argv;
      Mode mode;
      std::string_view arg{};
      std::string_view id{};
      std::string_view dir{};
      std::string_view name{};
    };
    for (const auto& tc : std::array<SessRow, 5>{{
             {{"pike", "--no-session", "--session-id=id1"},
              Mode::kInMemory,
              "",
              "id1",
              "",
              ""},
             {{"pike", "--fork", "src", "--session-dir", "/tmp/s"},
              Mode::kFork,
              "src",
              "",
              "/tmp/s",
              ""},
             {{"pike", "--session", "abc", "-n", "  trimmed  "},
              Mode::kOpen,
              "abc",
              "",
              "",
              "trimmed"},
             {{"pike", "-c"}, Mode::kContinue},
             {{"pike", "--session-id", "custom.id_1"},
              Mode::kSessionId,
              "",
              "custom.id_1"},
         }}) {
      CAPTURE(tc.argv);
      auto r = ParsePikeCli(tc.argv);
      REQUIRE(r.has_value());
      CHECK(r->runtime.session.mode == tc.mode);
      if (!tc.arg.empty()) CHECK(r->runtime.session.session_arg == tc.arg);
      if (!tc.id.empty()) CHECK(r->runtime.session.session_id == tc.id);
      if (!tc.dir.empty()) CHECK(r->runtime.session.session_dir == tc.dir);
      if (!tc.name.empty()) CHECK(r->runtime.session.name == tc.name);
    }
  }
}

TEST_CASE("ParsePikeCli rejects invalid flags, values, and conflicts") {
  const std::vector<std::vector<std::string_view>> cases{
      {"pike", "--does-not-exist"},
      {"pike", "--json"},
      {"pike", "--export"},
      {"pike", "--connect"},
      {"pike", "--socket"},
      {"pike", "--idle-timeout-ms"},
      {"pike", "--model"},
      {"pike", "--agent-dir"},
      {"pike", "-p", "--provider", "openai"},
      {"pike", "-p", "--api-key", "sk"},
      {"pike", "--list-models", "--api-key", "sk", "--model", "openai/x"},
      {"pike", "--mode", "xml"},
      {"pike", "-p", "--mode", "rpc"},
      {"pike", "--mode", "rpc", "hello"},
      {"pike", "--refresh"},
      {"pike", "--tui-mode", "mini"},
      {"pike", "--tui-mode="},
      {"pike", "--thinking", "ultra"},
      {"pike", "--thinking="},
      {"pike", "--fork", "a", "--session", "b"},
      {"pike", "--fork", "a", "--continue", "--no-session"},
      {"pike", "--fork=", "--continue"},
      {"pike", "--fork="},
      {"pike", "--session-id", "id1", "--resume", "--continue"},
      {"pike", "--session-id", "../escape"},
      {"pike", "--session-id="},
      {"pike", "-n", "   "},
      {"pike", "-p", "--resume"},
      {"pike", "--mode", "rpc", "--resume"},
      {"pike", "--agent-dir=", "mcp", "list"},
      {"pike", "session", "bogus"},
      {"pike", "session", "list", "extra"},
      {"pike", "session", "list", "--bogus"},
      {"pike", "session", "list", "--session-dir"},
      {"pike", "session", "list", "--limit", "abc"},
      {"pike", "session", "search"},
      {"pike", "session", "export"},
      {"pike", "session", "export", "a", "b", "c"},
      {"pike", "session", "import"},
      {"pike", "session", "delete"},
  };
  for (const auto& args : cases) {
    CAPTURE(args);
    auto res = ParsePikeCli(args);
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().code == pike::ErrorCode::kInvalidArgument);
  }
}

TEST_CASE(
    "ParsePikeCli enables background jobs for interactive and RPC sessions") {
  struct BgRow {
    std::vector<std::string_view> argv;
    CliEnvironment env;
    CliAction action;
    bool bg_enabled;
    bool json_mode;
  };
  for (const auto& tc : std::array<BgRow, 4>{{
           {{"pike"},
            {.stdin_tty = true, .stdout_tty = true},
            CliAction::kTui,
            true,
            false},
           {{"pike", "--mode", "rpc"}, {}, CliAction::kRpc, true, false},
           {{"pike", "-p", "hello"}, {}, CliAction::kPrint, false, false},
           {{"pike", "--mode", "json", "hello"},
            {},
            CliAction::kPrint,
            false,
            true},
       }}) {
    CAPTURE(tc.argv);
    auto r = ParsePikeCli(tc.argv, tc.env);
    REQUIRE(r.has_value());
    CHECK(r->action == tc.action);
    CHECK(r->runtime.background_tasks_enabled == tc.bg_enabled);
    CHECK(r->json_mode == tc.json_mode);
  }
}
