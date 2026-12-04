#include <doctest/doctest.h>

#include "pike/cli/CliApp.hpp"

#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::cli::CliAction;
using pike::cli::CliEnvironment;
using pike::cli::ParsePikeCli;

auto Parse(std::initializer_list<std::string_view> args,
           CliEnvironment env = {}) {
  const std::vector<std::string_view> v(args);
  return ParsePikeCli(v, env);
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
    for (std::string_view req :
         {"Usage:", "--version", "--provider", "--model", "--api-key",
          "--print", "--mode", "--list-models", "--agent-dir", "--fork",
          "--approve", "Subcommands:", "provider", "mcp", "session"}) {
      CHECK(h->output.find(req) != std::string::npos);
    }
    for (std::string_view gone :
         {"--export", "--json", "pike exec", "--connect"}) {
      CHECK(h->output.find(gone) == std::string::npos);
    }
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

    auto p2 = Parse({"pike", "-p", "provider"});
    REQUIRE(p2.has_value());
    CHECK(p2->action == CliAction::kPrint);
    CHECK(p2->prompt_parts == std::vector<std::string>{"provider"});

    auto p3 = Parse({"pike", "--verbose", "mcp", "status"});
    REQUIRE(p3.has_value());
    CHECK(p3->action == CliAction::kPrint);
    CHECK(p3->prompt_parts == std::vector<std::string>{"mcp", "status"});

    auto s1 = Parse({"pike", "session", "export", "in.jsonl", "out.jsonl"});
    REQUIRE(s1.has_value());
    CHECK(s1->action == CliAction::kSession);
    CHECK(s1->session_cli.subcommand == pike::cli::SessionSubcommand::kExport);
    CHECK(s1->session_cli.target == "in.jsonl");
    CHECK(s1->session_cli.output_path == "out.jsonl");

    auto s2 = Parse({"pike", "session", "search", "ref", "--all", "--limit=5"});
    REQUIRE(s2.has_value());
    CHECK(s2->session_cli.subcommand == pike::cli::SessionSubcommand::kSearch);
    CHECK(s2->session_cli.all_workspaces);
    CHECK(s2->session_cli.limit == 5);

    auto s3 = Parse({"pike", "--agent-dir", "/tmp/p", "session", "ls", "-a",
                     "--session-dir", "/tmp/s", "--limit", "0"});
    REQUIRE(s3.has_value());
    CHECK(s3->action == CliAction::kSession);
    CHECK(s3->agent_dir == std::optional<std::string>{"/tmp/p"});
    CHECK(s3->session_cli.subcommand == pike::cli::SessionSubcommand::kList);
    CHECK(s3->session_cli.all_workspaces);
    CHECK(s3->session_cli.session_dir == "/tmp/s");
    CHECK(s3->session_cli.limit == 1U);

    auto s4 = Parse({"pike", "session", "rm", "abc", "--session-dir=/tmp/s"});
    REQUIRE(s4.has_value());
    CHECK(s4->session_cli.subcommand == pike::cli::SessionSubcommand::kDelete);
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
              CliEnvironment{
                  .stdin_tty = true, .stdout_tty = true, .env_offline = "1"});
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

    auto lm1 = Parse({"pike", "--list-models", "sonnet"},
                     CliEnvironment{.env_offline = "TRUE"});
    REQUIRE(lm1.has_value());
    CHECK(lm1->action == CliAction::kModels);
    CHECK(lm1->list_models_search == std::optional<std::string>{"sonnet"});
    CHECK(lm1->offline);

    auto lm2 = Parse({"pike", "--list-models", "--refresh", "--all", "coder"});
    REQUIRE(lm2.has_value());
    CHECK(lm2->list_models_refresh);
    CHECK(lm2->list_models_all);
    CHECK(lm2->list_models_search == std::optional<std::string>{"coder"});

    auto ok_key =
        Parse({"pike", "-p", "--api-key", "sk", "--models", "openai/*"});
    CHECK(ok_key.has_value());

    using Mode = pike::session::SessionOpenSpec::Mode;
    auto s_mem = Parse({"pike", "--no-session", "--session-id=id1"});
    REQUIRE(s_mem.has_value());
    CHECK(s_mem->runtime.session.mode == Mode::kInMemory);
    CHECK(s_mem->runtime.session.session_id == "id1");

    auto s_fork = Parse({"pike", "--fork", "src", "--session-dir", "/tmp/s"});
    REQUIRE(s_fork.has_value());
    CHECK(s_fork->runtime.session.mode == Mode::kFork);
    CHECK(s_fork->runtime.session.session_arg == "src");
    CHECK(s_fork->runtime.session.session_dir == "/tmp/s");

    auto s_open = Parse({"pike", "--session", "abc", "-n", "  trimmed  "});
    REQUIRE(s_open.has_value());
    CHECK(s_open->runtime.session.mode == Mode::kOpen);
    CHECK(s_open->runtime.session.name == "trimmed");

    auto s_cont = Parse({"pike", "-c"});
    REQUIRE(s_cont.has_value());
    CHECK(s_cont->runtime.session.mode == Mode::kContinue);

    auto s_id = Parse({"pike", "--session-id", "custom.id_1"});
    REQUIRE(s_id.has_value());
    CHECK(s_id->runtime.session.mode == Mode::kSessionId);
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
    auto res = ParsePikeCli(args);
    CAPTURE(args);
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().code == pike::ErrorCode::kInvalidArgument);
  }
}

TEST_CASE(
    "ParsePikeCli enables background jobs for interactive and RPC sessions") {
  const std::array<std::string_view, 1> tui_args{"pike"};
  auto tui = ParsePikeCli(
      tui_args, CliEnvironment{.stdin_tty = true, .stdout_tty = true});
  REQUIRE(tui.has_value());
  CHECK(tui->action == CliAction::kTui);
  CHECK(tui->runtime.background_tasks_enabled);

  const std::array<std::string_view, 3> rpc_args{"pike", "--mode", "rpc"};
  auto rpc = ParsePikeCli(rpc_args);
  REQUIRE(rpc.has_value());
  CHECK(rpc->action == CliAction::kRpc);
  CHECK(rpc->runtime.background_tasks_enabled);

  const std::array<std::string_view, 3> print_args{"pike", "-p", "hello"};
  auto pr = ParsePikeCli(print_args);
  REQUIRE(pr.has_value());
  CHECK(pr->action == CliAction::kPrint);
  CHECK_FALSE(pr->runtime.background_tasks_enabled);

  const std::array<std::string_view, 4> json_args{"pike", "--mode", "json",
                                                  "hello"};
  auto js = ParsePikeCli(json_args);
  REQUIRE(js.has_value());
  CHECK(js->action == CliAction::kPrint);
  CHECK(js->json_mode);
  CHECK_FALSE(js->runtime.background_tasks_enabled);
}
