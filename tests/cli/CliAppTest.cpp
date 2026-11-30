#include <doctest/doctest.h>

#include "pike/cli/CliApp.hpp"

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::cli::CliAction;
using pike::cli::CliEnvironment;
using pike::cli::ParsePikeCli;

}  // namespace

TEST_CASE(
    "ParsePikeCli handles --version, --help, --agent-dir, and subcommands") {
  SUBCASE("--version and -v return formatted version") {
    const std::array<std::string_view, 2> args{"pike", "--version"};
    auto res = ParsePikeCli(args);
    REQUIRE(res.has_value());
    if (res.has_value()) {
      CHECK(res->action == CliAction::kVersion);
      CHECK(res->output.find("pike ") == 0);
    }

    const std::array<std::string_view, 2> short_args{"pike", "-v"};
    auto short_res = ParsePikeCli(short_args);
    REQUIRE(short_res.has_value());
    if (short_res.has_value() && res.has_value()) {
      CHECK(short_res->action == CliAction::kVersion);
      CHECK(short_res->output == res->output);
    }
  }

  SUBCASE("--help and -h include real options and subcommands") {
    const std::array<std::string_view, 2> args{"pike", "--help"};
    auto res = ParsePikeCli(args);
    REQUIRE(res.has_value());
    if (res.has_value()) {
      CHECK(res->action == CliAction::kHelp);
      CHECK(res->output.find("Usage:") != std::string::npos);
      CHECK(res->output.find("--version") != std::string::npos);
      CHECK(res->output.find("--provider") != std::string::npos);
      CHECK(res->output.find("--model") != std::string::npos);
      CHECK(res->output.find("--api-key") != std::string::npos);
      CHECK(res->output.find("--print") != std::string::npos);
      CHECK(res->output.find("--mode") != std::string::npos);
      CHECK(res->output.find("--list-models") != std::string::npos);
      CHECK(res->output.find("--agent-dir") != std::string::npos);
      CHECK(res->output.find("--fork") != std::string::npos);
      CHECK(res->output.find("--approve") != std::string::npos);
      CHECK(res->output.find("Subcommands:") != std::string::npos);
      CHECK(res->output.find("provider") != std::string::npos);
      CHECK(res->output.find("mcp") != std::string::npos);
      CHECK(res->output.find("session") != std::string::npos);
      CHECK(res->output.find("--export") == std::string::npos);
      CHECK(res->output.find("--json") == std::string::npos);
      CHECK(res->output.find("pike exec") == std::string::npos);
      CHECK(res->output.find("--connect") == std::string::npos);
    }
  }

  SUBCASE("leading mcp token forwards all arguments verbatim") {
    const std::array<std::string_view, 6> args{
        "pike", "mcp", "add", "--project", "demo", "https://example.com"};
    auto res = ParsePikeCli(args);
    REQUIRE(res.has_value());
    if (res.has_value()) {
      CHECK(res->action == CliAction::kMcp);
      CHECK(res->mcp_args == std::vector<std::string>{"add", "--project",
                                                      "demo",
                                                      "https://example.com"});
    }

    const std::array<std::string_view, 5> with_agent{
        "pike", "--agent-dir", "/tmp/profile", "mcp", "list"};
    auto res_agent = ParsePikeCli(with_agent);
    REQUIRE(res_agent.has_value());
    if (res_agent.has_value()) {
      CHECK(res_agent->action == CliAction::kMcp);
      CHECK(res_agent->agent_dir == std::optional<std::string>{"/tmp/profile"});
      CHECK(res_agent->mcp_args == std::vector<std::string>{"list"});
    }
  }

  SUBCASE("leading provider token forwards all arguments verbatim") {
    const std::array<std::string_view, 7> args{
        "pike",     "provider", "add",
        "gw",       "--url",    "http://127.0.0.1:4000/v1",
        "--no-auth"};
    auto res = ParsePikeCli(args);
    REQUIRE(res.has_value());
    if (res.has_value()) {
      CHECK(res->action == CliAction::kProvider);
      CHECK(res->provider_args ==
            std::vector<std::string>{"add", "gw", "--url",
                                     "http://127.0.0.1:4000/v1", "--no-auth"});
    }

    const std::array<std::string_view, 3> print_provider{"pike", "-p",
                                                         "provider"};
    auto print_res = ParsePikeCli(print_provider);
    REQUIRE(print_res.has_value());
    if (print_res.has_value()) {
      CHECK(print_res->action == CliAction::kPrint);
      CHECK(print_res->prompt_parts == std::vector<std::string>{"provider"});
    }
  }

  SUBCASE("non-leading mcp token stays a normal prompt argument") {
    const std::array<std::string_view, 3> print_mcp{"pike", "-p", "mcp"};
    auto res = ParsePikeCli(print_mcp);
    REQUIRE(res.has_value());
    if (res.has_value()) {
      CHECK(res->action == CliAction::kPrint);
      CHECK(res->explicit_non_interactive);
      CHECK(res->prompt_parts == std::vector<std::string>{"mcp"});
    }

    const std::array<std::string_view, 4> verbose_mcp{"pike", "--verbose",
                                                      "mcp", "status"};
    auto res2 = ParsePikeCli(verbose_mcp);
    REQUIRE(res2.has_value());
    if (res2.has_value()) {
      CHECK(res2->action == CliAction::kPrint);
      CHECK(res2->prompt_parts == std::vector<std::string>{"mcp", "status"});
    }
  }
}

TEST_CASE("ParsePikeCli parses flags, repeatable options, --, and env") {
  SUBCASE("core flags, repeatable options, --approve precedence, and --") {
    const std::array<std::string_view, 28> args{
        "pike",
        "-p",
        "--provider",
        "anthropic",
        "--api-key",
        "sk-inline-test",
        "--agent-dir=/tmp/pike-agent",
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
        "custom sys",
        "--",
        "-leading-dash",
        "tail",
    };
    auto res = ParsePikeCli(args);
    REQUIRE(res.has_value());
    if (!res.has_value()) {
      return;
    }
    CHECK(res->action == CliAction::kPrint);
    CHECK(res->explicit_non_interactive);
    CHECK(res->agent_dir == std::optional<std::string>{"/tmp/pike-agent"});
    CHECK(res->runtime.provider_override == "anthropic");
    CHECK(res->runtime.api_key_override == "sk-inline-test");
    CHECK(res->runtime.model_pattern == "anthropic/sonnet:high");
    CHECK(res->runtime.model_scope_patterns ==
          std::vector<std::string>{"anthropic/*,openai/*"});
    CHECK(res->runtime.thinking_level == pike::ai::ThinkingLevel::kXHigh);
    CHECK(res->runtime.resources.additional_skill_paths ==
          std::vector<std::string>{"a", "b"});
    CHECK(res->runtime.tools.tools == std::vector<std::string>{"read,bash"});
    CHECK(res->runtime.tools.exclude_tools ==
          std::vector<std::string>{"write"});
    CHECK(res->runtime.tools.no_mcp);
    CHECK(res->runtime.resources.no_context_files);
    CHECK(res->runtime.resources.project_trust_override ==
          std::optional<bool>{true});
    CHECK(res->runtime.resources.system_prompt ==
          std::optional<std::string>{"custom sys"});
    CHECK(res->prompt_parts ==
          std::vector<std::string>{"-leading-dash", "tail"});
  }

  SUBCASE("'--list-models' handles bare, query, --offline, --refresh, --all") {
    {
      const std::array<std::string_view, 3> args{"pike", "--list-models",
                                                 "--offline"};
      auto res = ParsePikeCli(args);
      REQUIRE(res.has_value());
      if (res.has_value()) {
        CHECK(res->action == CliAction::kModels);
        CHECK_FALSE(res->list_models_search.has_value());
        CHECK(res->offline);
      }
    }
    {
      const std::array<std::string_view, 3> args{"pike", "--list-models",
                                                 "sonnet"};
      auto res = ParsePikeCli(args, CliEnvironment{.env_offline = "TRUE"});
      REQUIRE(res.has_value());
      if (res.has_value()) {
        CHECK(res->action == CliAction::kModels);
        CHECK(res->list_models_search == std::optional<std::string>{"sonnet"});
        CHECK(res->offline);
      }
    }
    {
      const std::array<std::string_view, 2> args{"pike",
                                                 "--list-models=claude"};
      auto res = ParsePikeCli(args);
      REQUIRE(res.has_value());
      if (res.has_value()) {
        CHECK(res->action == CliAction::kModels);
        CHECK(res->list_models_search == std::optional<std::string>{"claude"});
        CHECK_FALSE(res->offline);
        CHECK_FALSE(res->list_models_refresh);
        CHECK_FALSE(res->list_models_all);
      }
    }
    {
      const std::array<std::string_view, 5> args{"pike", "--list-models",
                                                 "--refresh", "--all", "coder"};
      auto res = ParsePikeCli(args);
      REQUIRE(res.has_value());
      if (res.has_value()) {
        CHECK(res->action == CliAction::kModels);
        CHECK(res->list_models_search == std::optional<std::string>{"coder"});
        CHECK(res->list_models_refresh);
        CHECK(res->list_models_all);
        CHECK_FALSE(res->offline);
      }
    }
  }

  SUBCASE("'pike session' subcommands build SessionCliPlan") {
    const std::array<std::string_view, 5> args{"pike", "session", "export",
                                               "session.jsonl", "out.jsonl"};
    auto res = ParsePikeCli(args);
    REQUIRE(res.has_value());
    if (res.has_value()) {
      CHECK(res->action == CliAction::kSession);
      CHECK(res->session_cli.subcommand ==
            pike::cli::SessionSubcommand::kExport);
      CHECK(res->session_cli.target == "session.jsonl");
      CHECK(res->session_cli.output_path == "out.jsonl");
    }

    const std::array<std::string_view, 6> search_args{
        "pike", "session", "search", "refactor", "--all", "--limit=5"};
    auto search = ParsePikeCli(search_args);
    REQUIRE(search.has_value());
    if (search.has_value()) {
      CHECK(search->action == CliAction::kSession);
      CHECK(search->session_cli.subcommand ==
            pike::cli::SessionSubcommand::kSearch);
      CHECK(search->session_cli.target == "refactor");
      CHECK(search->session_cli.all_workspaces);
      CHECK(search->session_cli.limit == 5);
    }
  }

  SUBCASE("--agent-dir passed as another option's value is not stolen") {
    const std::array<std::string_view, 5> args{"pike", "-p", "--system-prompt",
                                               "--agent-dir", "hello"};
    auto res = ParsePikeCli(args);
    REQUIRE(res.has_value());
    if (res.has_value()) {
      CHECK(res->action == CliAction::kPrint);
      CHECK_FALSE(res->agent_dir.has_value());
      CHECK(res->runtime.resources.system_prompt ==
            std::optional<std::string>{"--agent-dir"});
      CHECK(res->prompt_parts == std::vector<std::string>{"hello"});
    }
  }
}

TEST_CASE("ParsePikeCli resolves session specs and runtime modes") {
  using Mode = pike::session::SessionOpenSpec::Mode;

  SUBCASE("TTY defaults to interactive TUI with --resume and theme flags") {
    const std::array<std::string_view, 7> args{
        "pike",        "--resume", "--tui-mode", "regular",
        "--use-theme", "nord",     "hello"};
    auto res = ParsePikeCli(
        args, CliEnvironment{.stdin_tty = true, .stdout_tty = true});
    REQUIRE(res.has_value());
    if (res.has_value()) {
      CHECK(res->action == CliAction::kTui);
      CHECK(res->open_resume_picker);
      CHECK(res->tui_mode == "regular");
      CHECK(res->use_theme == "nord");
      CHECK(res->prompt_parts == std::vector<std::string>{"hello"});
    }
  }

  SUBCASE("--print, --mode text|json|rpc, and --list-models") {
    const CliEnvironment tty{.stdin_tty = true, .stdout_tty = true};

    const std::array<std::string_view, 4> json_args{"pike", "--mode", "json",
                                                    "hi"};
    auto json_res = ParsePikeCli(json_args, tty);
    REQUIRE(json_res.has_value());
    if (json_res.has_value()) {
      CHECK(json_res->action == CliAction::kPrint);
      CHECK(json_res->json_mode);
      CHECK(json_res->explicit_non_interactive);
      CHECK(json_res->prompt_parts == std::vector<std::string>{"hi"});
    }

    const std::array<std::string_view, 5> print_json_args{
        "pike", "-p", "--mode", "json", "inspect workspace"};
    auto print_json_res = ParsePikeCli(print_json_args, tty);
    REQUIRE(print_json_res.has_value());
    if (print_json_res.has_value()) {
      CHECK(print_json_res->action == CliAction::kPrint);
      CHECK(print_json_res->json_mode);
      CHECK(print_json_res->prompt_parts ==
            std::vector<std::string>{"inspect workspace"});
    }

    const std::array<std::string_view, 3> rpc_args{"pike", "--mode", "rpc"};
    auto rpc_res = ParsePikeCli(rpc_args, tty);
    REQUIRE(rpc_res.has_value());
    if (rpc_res.has_value()) {
      CHECK(rpc_res->action == CliAction::kRpc);
      CHECK(rpc_res->explicit_non_interactive);
      CHECK_FALSE(rpc_res->runtime.async_mcp_startup);
    }

    const std::array<std::string_view, 3> models_args{"pike", "--list-models",
                                                      "sonnet"};
    auto models_res = ParsePikeCli(models_args, tty);
    REQUIRE(models_res.has_value());
    if (models_res.has_value()) {
      CHECK(models_res->action == CliAction::kModels);
      CHECK(models_res->list_models_search ==
            std::optional<std::string>{"sonnet"});
    }
  }

  SUBCASE(
      "SessionOpenSpec maps --no-session, --fork, --session, -c, "
      "--session-id") {
    {
      const std::array<std::string_view, 3> args{"pike", "--no-session",
                                                 "--session-id=id1"};
      auto res = ParsePikeCli(args);
      REQUIRE(res.has_value());
      if (res.has_value()) {
        CHECK(res->runtime.session.mode == Mode::kInMemory);
        CHECK(res->runtime.session.session_id == "id1");
      }
    }
    {
      const std::array<std::string_view, 5> args{
          "pike", "--fork", "src-id", "--session-dir", "/tmp/sessions"};
      auto res = ParsePikeCli(args);
      REQUIRE(res.has_value());
      if (res.has_value()) {
        CHECK(res->runtime.session.mode == Mode::kFork);
        CHECK(res->runtime.session.session_arg == "src-id");
        CHECK(res->runtime.session.session_dir == "/tmp/sessions");
        CHECK(res->has_session_selection_flag);
      }
    }
    {
      const std::array<std::string_view, 5> args{"pike", "--session", "abc",
                                                 "-n", "my-session"};
      auto res = ParsePikeCli(args);
      REQUIRE(res.has_value());
      if (res.has_value()) {
        CHECK(res->runtime.session.mode == Mode::kOpen);
        CHECK(res->runtime.session.session_arg == "abc");
        CHECK(res->runtime.session.name == "my-session");
        CHECK(res->has_session_selection_flag);
      }
    }
    {
      const std::array<std::string_view, 2> args{"pike", "-c"};
      auto res = ParsePikeCli(args);
      REQUIRE(res.has_value());
      if (res.has_value()) {
        CHECK(res->runtime.session.mode == Mode::kContinue);
        CHECK(res->has_session_selection_flag);
      }
    }
    {
      const std::array<std::string_view, 3> args{"pike", "--session-id",
                                                 "custom.id_1"};
      auto res = ParsePikeCli(args);
      REQUIRE(res.has_value());
      if (res.has_value()) {
        CHECK(res->runtime.session.mode == Mode::kSessionId);
        CHECK(res->runtime.session.session_id == "custom.id_1");
        CHECK(res->has_session_selection_flag);
      }
    }
    {
      const std::array<std::string_view, 3> args{"pike", "-n",
                                                 "  trimmed name  "};
      auto res = ParsePikeCli(args);
      REQUIRE(res.has_value());
      if (res.has_value()) {
        CHECK(res->runtime.session.name == "trimmed name");
      }
    }
    {
      const std::array<std::string_view, 2> args{"pike", "--system-prompt="};
      auto res = ParsePikeCli(args);
      REQUIRE(res.has_value());
      if (res.has_value()) {
        CHECK(res->runtime.resources.system_prompt ==
              std::optional<std::string>{""});
      }
    }
  }
}

TEST_CASE("ParsePikeCli rejects invalid flags, enum values, and conflicts") {
  SUBCASE("unknown option and missing option value") {
    const std::array<std::string_view, 2> unknown{"pike", "--does-not-exist"};
    auto res = ParsePikeCli(unknown);
    REQUIRE_FALSE(res.has_value());
    if (!res.has_value()) {
      CHECK(res.error().code == pike::ErrorCode::kInvalidArgument);
      CHECK(res.error().message == "Error: Unknown option: '--does-not-exist'");
    }

    const std::array<std::string_view, 2> missing{"pike", "--model"};
    auto res2 = ParsePikeCli(missing);
    REQUIRE_FALSE(res2.has_value());
    if (!res2.has_value()) {
      CHECK(res2.error().code == pike::ErrorCode::kInvalidArgument);
      CHECK(res2.error().message == "Error: Option '--model' requires a value");
    }

    const std::array<std::string_view, 2> missing_agent{"pike", "--agent-dir"};
    auto res3 = ParsePikeCli(missing_agent);
    REQUIRE_FALSE(res3.has_value());
    if (!res3.has_value()) {
      CHECK(res3.error().message.find("--agent-dir") != std::string::npos);
    }
  }

  SUBCASE("invalid --mode, --tui-mode, --thinking, and retired flags") {
    for (const std::string_view retired :
         {"--json", "--export", "--connect", "--socket", "--idle-timeout-ms"}) {
      const std::array<std::string_view, 2> bad{"pike", retired};
      auto r = ParsePikeCli(bad);
      REQUIRE_FALSE(r.has_value());
      if (!r.has_value()) {
        CHECK(r.error().message.find("Unknown option") != std::string::npos);
      }
    }

    const std::array<std::string_view, 4> prov_only{"pike", "-p", "--provider",
                                                    "openai"};
    auto rprov = ParsePikeCli(prov_only);
    REQUIRE_FALSE(rprov.has_value());
    if (!rprov.has_value()) {
      CHECK(rprov.error().message.find("--provider requires --model") !=
            std::string::npos);
    }

    const std::array<std::string_view, 4> key_only{"pike", "-p", "--api-key",
                                                   "sk-test"};
    auto rkey = ParsePikeCli(key_only);
    REQUIRE_FALSE(rkey.has_value());
    if (!rkey.has_value()) {
      CHECK(rkey.error().message.find("--api-key requires a model") !=
            std::string::npos);
    }

    const std::array<std::string_view, 6> key_with_models{
        "pike", "-p", "--api-key", "sk-test", "--models", "openai/*"};
    auto rkey_ok = ParsePikeCli(key_with_models);
    REQUIRE(rkey_ok.has_value());

    const std::array<std::string_view, 6> key_with_list{
        "pike", "--list-models", "--api-key", "sk-test", "--model", "openai/x"};
    auto rkey_list = ParsePikeCli(key_with_list);
    REQUIRE_FALSE(rkey_list.has_value());
    if (!rkey_list.has_value()) {
      CHECK(rkey_list.error().message.find(
                "--api-key cannot be combined with --list-models") !=
            std::string::npos);
    }

    const std::array<std::string_view, 3> bad_mode{"pike", "--mode", "xml"};
    auto rm = ParsePikeCli(bad_mode);
    REQUIRE_FALSE(rm.has_value());
    if (!rm.has_value()) {
      CHECK(rm.error().message.find("Invalid --mode") != std::string::npos);
    }

    const std::array<std::string_view, 4> print_rpc{"pike", "-p", "--mode",
                                                    "rpc"};
    auto rpr = ParsePikeCli(print_rpc);
    REQUIRE_FALSE(rpr.has_value());
    if (!rpr.has_value()) {
      CHECK(rpr.error().message.find("--print cannot be combined") !=
            std::string::npos);
    }

    const std::array<std::string_view, 4> rpc_pos{"pike", "--mode", "rpc",
                                                  "hello"};
    auto rpos = ParsePikeCli(rpc_pos);
    REQUIRE_FALSE(rpos.has_value());
    if (!rpos.has_value()) {
      CHECK(rpos.error().message.find("positional prompts") !=
            std::string::npos);
    }

    const std::array<std::string_view, 2> refresh_alone{"pike", "--refresh"};
    auto rref = ParsePikeCli(refresh_alone);
    REQUIRE_FALSE(rref.has_value());
    if (!rref.has_value()) {
      CHECK(rref.error().message.find("--list-models") != std::string::npos);
    }

    const std::array<std::string_view, 3> bad_tui{"pike", "--tui-mode", "mini"};
    auto r2 = ParsePikeCli(bad_tui);
    REQUIRE_FALSE(r2.has_value());
    if (!r2.has_value()) {
      CHECK(r2.error().message.find("Invalid --tui-mode") != std::string::npos);
    }

    const std::array<std::string_view, 3> bad_think{"pike", "--thinking",
                                                    "ultra"};
    auto r3 = ParsePikeCli(bad_think);
    REQUIRE_FALSE(r3.has_value());
    if (!r3.has_value()) {
      CHECK(r3.error().message.find("Invalid thinking level") !=
            std::string::npos);
    }
  }

  SUBCASE("conflicting --fork and --session-id flags and invalid IDs") {
    const std::array<std::string_view, 5> fork_session{"pike", "--fork", "s-a",
                                                       "--session", "s-b"};
    auto r1 = ParsePikeCli(fork_session);
    REQUIRE_FALSE(r1.has_value());
    if (!r1.has_value()) {
      CHECK(r1.error().message ==
            "Error: --fork cannot be combined with --session");
    }

    const std::array<std::string_view, 5> fork_multi{
        "pike", "--fork", "s-a", "--continue", "--no-session"};
    auto r2 = ParsePikeCli(fork_multi);
    REQUIRE_FALSE(r2.has_value());
    if (!r2.has_value()) {
      CHECK(r2.error().message ==
            "Error: --fork cannot be combined with --continue, --no-session");
    }

    const std::array<std::string_view, 5> sid_conflict{
        "pike", "--session-id", "id1", "--resume", "--continue"};
    auto r3 = ParsePikeCli(sid_conflict);
    REQUIRE_FALSE(r3.has_value());
    if (!r3.has_value()) {
      CHECK(r3.error().message ==
            "Error: --session-id cannot be combined with --continue, --resume");
    }

    const std::array<std::string_view, 3> bad_sid{"pike", "--session-id",
                                                  "../escape"};
    auto r4 = ParsePikeCli(bad_sid);
    REQUIRE_FALSE(r4.has_value());
    if (!r4.has_value()) {
      CHECK(r4.error().message.find("Session id must be non-empty") !=
            std::string::npos);
    }
  }

  SUBCASE("explicit empty option values do not bypass validation") {
    const std::array<std::string_view, 2> empty_sid{"pike", "--session-id="};
    auto r1 = ParsePikeCli(empty_sid);
    REQUIRE_FALSE(r1.has_value());
    if (!r1.has_value()) {
      CHECK(r1.error().message.find("Session id must be non-empty") !=
            std::string::npos);
    }

    const std::array<std::string_view, 3> empty_fork_conflict{
        "pike", "--fork=", "--continue"};
    auto r2 = ParsePikeCli(empty_fork_conflict);
    REQUIRE_FALSE(r2.has_value());
    if (!r2.has_value()) {
      CHECK(r2.error().message ==
            "Error: --fork cannot be combined with --continue");
    }

    const std::array<std::string_view, 2> empty_fork{"pike", "--fork="};
    auto r3 = ParsePikeCli(empty_fork);
    REQUIRE_FALSE(r3.has_value());
    if (!r3.has_value()) {
      CHECK(r3.error().message == "Error: Option '--fork' requires a value");
    }

    const std::array<std::string_view, 2> empty_tui{"pike", "--tui-mode="};
    auto r5 = ParsePikeCli(empty_tui);
    REQUIRE_FALSE(r5.has_value());
    if (!r5.has_value()) {
      CHECK(r5.error().message.find("Invalid --tui-mode") != std::string::npos);
    }

    const std::array<std::string_view, 2> empty_think{"pike", "--thinking="};
    auto r6 = ParsePikeCli(empty_think);
    REQUIRE_FALSE(r6.has_value());
    if (!r6.has_value()) {
      CHECK(r6.error().message.find("Invalid thinking level") !=
            std::string::npos);
    }

    const std::array<std::string_view, 3> blank_name{"pike", "-n", "   "};
    auto r8 = ParsePikeCli(blank_name);
    REQUIRE_FALSE(r8.has_value());
    if (!r8.has_value()) {
      CHECK(r8.error().message == "Error: --name requires a non-empty value");
    }
  }

  SUBCASE("mode-specific rejections: --resume in print and rpc modes") {
    const std::array<std::string_view, 3> print_resume{"pike", "-p",
                                                       "--resume"};
    auto r3 = ParsePikeCli(print_resume);
    REQUIRE_FALSE(r3.has_value());
    if (!r3.has_value()) {
      CHECK(r3.error().message.find("in print mode") != std::string::npos);
    }

    const std::array<std::string_view, 4> rpc_resume{"pike", "--mode", "rpc",
                                                     "--resume"};
    auto r4 = ParsePikeCli(rpc_resume);
    REQUIRE_FALSE(r4.has_value());
    if (!r4.has_value()) {
      CHECK(r4.error().message.find("in rpc mode") != std::string::npos);
    }
  }

  SUBCASE("async_mcp_startup and offline flags propagate by mode") {
    const std::array<std::string_view, 1> tui_args{"pike"};
    auto tui = ParsePikeCli(tui_args, CliEnvironment{.stdin_tty = true,
                                                     .stdout_tty = true,
                                                     .env_offline = "1"});
    REQUIRE(tui.has_value());
    if (tui.has_value()) {
      CHECK(tui->action == CliAction::kTui);
      CHECK(tui->runtime.async_mcp_startup);
      CHECK(tui->runtime.offline);
    }

    const std::array<std::string_view, 3> print_args{"pike", "-p", "hi"};
    auto pr = ParsePikeCli(print_args);
    REQUIRE(pr.has_value());
    if (pr.has_value()) {
      CHECK(pr->action == CliAction::kPrint);
      CHECK_FALSE(pr->runtime.async_mcp_startup);
      CHECK_FALSE(pr->runtime.offline);
    }
  }

  SUBCASE("background_tasks_enabled defaults by host mode") {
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
}
