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

TEST_CASE("ParsePikeCli handles --version, --help, and mcp subcommand") {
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

  SUBCASE("--help and -h include real options, subcommands, and daemon opts") {
    const std::array<std::string_view, 2> args{"pike", "--help"};
    auto res = ParsePikeCli(args);
    REQUIRE(res.has_value());
    if (res.has_value()) {
      CHECK(res->action == CliAction::kHelp);
      CHECK(res->output.find("Usage:") != std::string::npos);
      CHECK(res->output.find("--version") != std::string::npos);
      CHECK(res->output.find("--model") != std::string::npos);
      CHECK(res->output.find("--json") != std::string::npos);
      CHECK(res->output.find("--fork") != std::string::npos);
      CHECK(res->output.find("--approve") != std::string::npos);
      CHECK(res->output.find("Subcommands:") != std::string::npos);
      CHECK(res->output.find("provider") != std::string::npos);
      CHECK(res->output.find("mcp") != std::string::npos);
      CHECK(res->output.find("--print") == std::string::npos);
      CHECK(res->output.find("--list-models") == std::string::npos);
      CHECK(res->output.find("--mode ") == std::string::npos);
      CHECK(res->output.find("--export") == std::string::npos);
      CHECK(res->output.find("Auto-shutdown daemon") == std::string::npos);
    }

    const std::array<std::string_view, 3> daemon_help{"pike", "daemon",
                                                      "--help"};
    auto dres = ParsePikeCli(daemon_help);
    REQUIRE(dres.has_value());
    if (dres.has_value()) {
      CHECK(dres->action == CliAction::kHelp);
      CHECK(dres->output.find("--socket <PATH>") != std::string::npos);
      CHECK(dres->output.find("Auto-shutdown daemon") != std::string::npos);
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

    const std::array<std::string_view, 3> help_args{"pike", "mcp", "--help"};
    auto help_res = ParsePikeCli(help_args);
    REQUIRE(help_res.has_value());
    if (help_res.has_value()) {
      CHECK(help_res->action == CliAction::kMcp);
      CHECK(help_res->mcp_args == std::vector<std::string>{"--help"});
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

    const std::array<std::string_view, 3> exec_provider{"pike", "exec",
                                                        "provider"};
    auto exec_res = ParsePikeCli(exec_provider);
    REQUIRE(exec_res.has_value());
    if (exec_res.has_value()) {
      CHECK(exec_res->action == CliAction::kExec);
      CHECK(exec_res->prompt_parts == std::vector<std::string>{"provider"});
    }
  }

  SUBCASE("non-leading mcp token stays a normal prompt argument") {
    const std::array<std::string_view, 3> exec_mcp{"pike", "exec", "mcp"};
    auto res = ParsePikeCli(exec_mcp);
    REQUIRE(res.has_value());
    if (res.has_value()) {
      CHECK(res->action == CliAction::kExec);
      CHECK(res->explicit_non_interactive);
      CHECK(res->prompt_parts == std::vector<std::string>{"mcp"});
    }

    const std::array<std::string_view, 4> verbose_mcp{"pike", "--verbose",
                                                      "mcp", "status"};
    auto res2 = ParsePikeCli(verbose_mcp);
    REQUIRE(res2.has_value());
    if (res2.has_value()) {
      CHECK(res2->action == CliAction::kExec);
      CHECK(res2->prompt_parts == std::vector<std::string>{"mcp", "status"});
    }
  }
}

TEST_CASE("ParsePikeCli parses flags, repeatable options, --, and env") {
  SUBCASE("core flags, repeatable options, --approve precedence, and --") {
    const std::array<std::string_view, 22> args{
        "pike",
        "exec",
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
    };
    auto res = ParsePikeCli(args);
    REQUIRE(res.has_value());
    if (!res.has_value()) {
      return;
    }
    CHECK(res->action == CliAction::kExec);
    CHECK(res->explicit_non_interactive);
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
    CHECK(res->prompt_parts == std::vector<std::string>{"-leading-dash"});
  }

  SUBCASE("'pike models' handles bare, query, --offline, and PIKE_OFFLINE") {
    {
      const std::array<std::string_view, 3> args{"pike", "models", "--offline"};
      auto res = ParsePikeCli(args);
      REQUIRE(res.has_value());
      if (res.has_value()) {
        CHECK(res->action == CliAction::kModels);
        CHECK_FALSE(res->list_models_search.has_value());
        CHECK(res->offline);
      }
    }
    {
      const std::array<std::string_view, 3> args{"pike", "models", "sonnet"};
      auto res = ParsePikeCli(args, CliEnvironment{.env_offline = "TRUE"});
      REQUIRE(res.has_value());
      if (res.has_value()) {
        CHECK(res->action == CliAction::kModels);
        CHECK(res->list_models_search == std::optional<std::string>{"sonnet"});
        CHECK(res->offline);
      }
    }
    {
      const std::array<std::string_view, 3> args{"pike", "models", "claude"};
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
      const std::array<std::string_view, 5> args{"pike", "models", "--refresh",
                                                 "--all", "coder"};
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

  SUBCASE("exec, --json, acp, daemon, models, and --connect subcommands") {
    const CliEnvironment tty{.stdin_tty = true, .stdout_tty = true};

    const std::array<std::string_view, 3> json_args{"pike", "--json", "hi"};
    auto json_res = ParsePikeCli(json_args, tty);
    REQUIRE(json_res.has_value());
    if (json_res.has_value()) {
      CHECK(json_res->action == CliAction::kExec);
      CHECK(json_res->json_mode);
      CHECK(json_res->explicit_non_interactive);
    }

    const std::array<std::string_view, 5> exec_args{
        "pike", "exec", "--json", "--connect", "inspect workspace"};
    auto exec_res = ParsePikeCli(exec_args, tty);
    REQUIRE(exec_res.has_value());
    if (exec_res.has_value()) {
      CHECK(exec_res->action == CliAction::kExec);
      CHECK(exec_res->json_mode);
      CHECK(exec_res->connect_socket == std::optional<std::string>{""});
      CHECK(exec_res->prompt_parts ==
            std::vector<std::string>{"inspect workspace"});
    }

    const std::array<std::string_view, 2> acp_args{"pike", "acp"};
    auto acp_res = ParsePikeCli(acp_args, tty);
    REQUIRE(acp_res.has_value());
    if (acp_res.has_value()) {
      CHECK(acp_res->action == CliAction::kAcp);
      CHECK_FALSE(acp_res->runtime.open_initial_session);
    }

    const std::array<std::string_view, 6> daemon_args{
        "pike", "daemon", "--socket", "/tmp/piked.sock", "--idle-timeout-ms",
        "5000"};
    auto daemon_res = ParsePikeCli(daemon_args, tty);
    REQUIRE(daemon_res.has_value());
    if (daemon_res.has_value()) {
      CHECK(daemon_res->action == CliAction::kDaemon);
      CHECK_FALSE(daemon_res->runtime.open_initial_session);
      CHECK(daemon_res->daemon_socket_path == "/tmp/piked.sock");
      CHECK(daemon_res->daemon_idle_timeout_ms ==
            std::optional<std::uint64_t>{5000});
    }

    const std::array<std::string_view, 3> models_args{"pike", "models",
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
  }

  SUBCASE("invalid --tui-mode, --thinking, and retired flags") {
    for (const std::string_view retired :
         {"--print", "-p", "--mode", "--list-models", "--export"}) {
      const std::array<std::string_view, 2> bad{"pike", retired};
      auto r = ParsePikeCli(bad);
      REQUIRE_FALSE(r.has_value());
      if (!r.has_value()) {
        CHECK(r.error().message.find("Unknown option") != std::string::npos);
      }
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

  SUBCASE("mode-specific rejections: positionals in acp/daemon, --resume") {
    const std::array<std::string_view, 3> acp_file{"pike", "acp", "@notes.txt"};
    auto r1 = ParsePikeCli(acp_file);
    REQUIRE_FALSE(r1.has_value());
    if (!r1.has_value()) {
      CHECK(r1.error().message.find("pike acp") != std::string::npos);
    }

    const std::array<std::string_view, 3> acp_resume{"pike", "acp", "--resume"};
    auto r2 = ParsePikeCli(acp_resume);
    REQUIRE_FALSE(r2.has_value());
    if (!r2.has_value()) {
      CHECK(r2.error().message.find("in ACP mode") != std::string::npos);
    }

    const std::array<std::string_view, 3> exec_resume{"pike", "exec",
                                                      "--resume"};
    auto r3 = ParsePikeCli(exec_resume);
    REQUIRE_FALSE(r3.has_value());
    if (!r3.has_value()) {
      CHECK(r3.error().message.find("in exec mode") != std::string::npos);
    }
  }

  SUBCASE("async_mcp_startup and offline flags propagate by mode") {
    const std::array<std::string_view, 3> acp_args{"pike", "acp", "--offline"};
    auto acp = ParsePikeCli(acp_args);
    REQUIRE(acp.has_value());
    if (acp.has_value()) {
      CHECK(acp->action == CliAction::kAcp);
      CHECK(acp->runtime.async_mcp_startup);
      CHECK(acp->runtime.offline);
    }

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

    const std::array<std::string_view, 3> exec_args{"pike", "exec", "hi"};
    auto exec = ParsePikeCli(exec_args);
    REQUIRE(exec.has_value());
    if (exec.has_value()) {
      CHECK(exec->action == CliAction::kExec);
      CHECK_FALSE(exec->runtime.async_mcp_startup);
      CHECK_FALSE(exec->runtime.offline);
    }
  }
}
