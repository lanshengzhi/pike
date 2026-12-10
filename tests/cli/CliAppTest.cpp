#include "TestDsl.hpp"
#include "pike/cli/CliApp.hpp"

#include <array>

namespace {

using namespace pike::cli;
using namespace pike::test;
using S = std::vector<std::string>;

auto Parse(std::initializer_list<std::string_view> a, CliEnvironment e = {}) {
  return ParsePikeCli(std::vector<std::string_view>(a), e);
}

}  // namespace

TEST_CASE("ParsePikeCli: version, help, subcommands, flags, modes, errors") {
  SUBCASE("version, help, subcommands, and --list-models") {
    auto v1 = Parse({"pike", "--version"}), v2 = Parse({"pike", "-v"});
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
         "--codemode-mode", "Subcommands:", "provider", "mcp", "session"});
    CheckContainsNone(h->output,
                      {"--export", "--json", "pike exec", "--connect"});

    auto m1 = Parse({"pike", "mcp", "add", "--project", "demo", "https://x"});
    REQUIRE(m1.has_value());
    CHECK(m1->action == CliAction::kMcp);
    CHECK(m1->mcp_args == S{"add", "--project", "demo", "https://x"});
    auto m2 = Parse({"pike", "--agent-dir", "/tmp/p", "mcp", "list"});
    REQUIRE(m2.has_value());
    CHECK(m2->action == CliAction::kMcp);
    CHECK(m2->agent_dir == std::optional<std::string>{"/tmp/p"});
    CHECK(m2->mcp_args == S{"list"});
    auto p1 = Parse({"pike", "provider", "add", "gw", "--no-auth"});
    REQUIRE(p1.has_value());
    CHECK(p1->action == CliAction::kProvider);
    CHECK(p1->provider_args == S{"add", "gw", "--no-auth"});
    auto pr1 = Parse(
        {"pike", "--agent-dir", "/tmp/p", "probe", "--json", "--refresh"});
    REQUIRE(pr1.has_value());
    CHECK(pr1->action == CliAction::kProbe);
    CHECK(pr1->agent_dir == std::optional<std::string>{"/tmp/p"});
    CHECK(pr1->probe_args == S{"--json", "--refresh"});

    struct PRow {
      std::vector<std::string_view> a;
      S exp;
    };
    for (const auto& r : std::array<PRow, 2>{
             {{{"pike", "-p", "provider"}, {"provider"}},
              {{"pike", "--verbose", "mcp", "status"}, {"mcp", "status"}}}}) {
      CAPTURE(r.a);
      auto p = ParsePikeCli(r.a);
      REQUIRE(p.has_value());
      CHECK(p->action == CliAction::kPrint);
      CHECK(p->prompt_parts == r.exp);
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

    auto sh = Parse({"pike", "session", "--help"});
    REQUIRE(sh.has_value());
    CHECK(sh->action == CliAction::kHelp);
    CheckHas(sh->output, "pike session list");

    auto lm1 = Parse({"pike", "--list-models=sonnet"});
    REQUIRE(lm1.has_value());
    CHECK(lm1->action == CliAction::kModels);
    CHECK(lm1->list_models_search == std::optional<std::string>{"sonnet"});
    auto lm0 = Parse({"pike", "--list-models="});
    REQUIRE(lm0.has_value());
    CHECK(lm0->action == CliAction::kModels);
    CHECK_FALSE(lm0->list_models_search.has_value());
  }

  SUBCASE("core flags, modes, sessions, background tasks, and rejections") {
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
    CHECK(r->runtime.model_scope_patterns == S{"anthropic/*,openai/*"});
    CHECK(r->runtime.thinking_level == pike::ai::ThinkingLevel::kXHigh);
    CHECK(r->runtime.resources.additional_skill_paths == S{"a", "b"});
    CHECK(r->runtime.tools.tools == S{"read,bash"});
    CHECK(r->runtime.tools.exclude_tools == S{"write"});
    CHECK_FALSE(r->runtime.tools.codemode_mode.has_value());
    CHECK(r->runtime.tools.no_mcp);

    auto cm_on = Parse({"pike", "-p", "--codemode-mode", "on", "hi"});
    REQUIRE(cm_on.has_value());
    CHECK(cm_on->runtime.tools.codemode_mode ==
          std::optional<pike::tools::CodemodeMode>{
              pike::tools::CodemodeMode::kOn});
    auto cm_only = Parse({"pike", "-p", "--codemode-mode=only", "hi"});
    REQUIRE(cm_only.has_value());
    CHECK(cm_only->runtime.tools.codemode_mode ==
          std::optional<pike::tools::CodemodeMode>{
              pike::tools::CodemodeMode::kOnly});
    CHECK(r->runtime.resources.no_context_files);
    CHECK(r->runtime.resources.project_trust_override ==
          std::optional<bool>{true});
    CHECK(r->runtime.resources.system_prompt ==
          std::optional<std::string>{"sys"});
    CHECK(r->prompt_parts == S{"-dash", "tail"});

    auto safe = Parse({"pike", "-p", "--system-prompt", "--agent-dir", "hi"});
    REQUIRE(safe.has_value());
    CHECK_FALSE(safe->agent_dir.has_value());
    CHECK(safe->runtime.resources.system_prompt ==
          std::optional<std::string>{"--agent-dir"});
    CHECK(
        Parse({"pike", "--system-prompt="})->runtime.resources.system_prompt ==
        std::optional<std::string>{""});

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
    auto host = Parse({"pike", "--mode", "host"}, tty);
    REQUIRE(host.has_value());
    CHECK(host->action == CliAction::kHost);
    CHECK(host->runtime.async_mcp_startup);
    CHECK(host->runtime.allow_interactions);
    CHECK_FALSE(host->runtime.prepare_exec_catalog);
    auto agents =
        Parse({"pike", "--mode", "agents", "--max-concurrency", "3"}, tty);
    REQUIRE(agents.has_value());
    CHECK(agents->action == CliAction::kAgents);
    CHECK(agents->agent_max_concurrency == 3U);
    CHECK_FALSE(agents->runtime.async_mcp_startup);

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
      std::vector<std::string_view> a;
      Mode m;
      std::string_view arg{}, id{}, dir{}, name{};
    };
    for (const auto& tc : std::array<SessRow, 5>{
             {{{"pike", "--no-session", "--session-id=id1"},
               Mode::kInMemory,
               "",
               "id1"},
              {{"pike", "--fork", "src", "--session-dir", "/tmp/s"},
               Mode::kFork,
               "src",
               "",
               "/tmp/s"},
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
               "custom.id_1"}}}) {
      CAPTURE(tc.a);
      auto s = ParsePikeCli(tc.a);
      REQUIRE(s.has_value());
      CHECK(s->runtime.session.mode == tc.m);
      if (!tc.arg.empty()) CHECK(s->runtime.session.session_arg == tc.arg);
      if (!tc.id.empty()) CHECK(s->runtime.session.session_id == tc.id);
      if (!tc.dir.empty()) CHECK(s->runtime.session.session_dir == tc.dir);
      if (!tc.name.empty()) CHECK(s->runtime.session.name == tc.name);
    }

    struct BgRow {
      std::vector<std::string_view> a;
      CliEnvironment e;
      CliAction act;
      bool bg, js;
    };
    for (const auto& tc : std::array<BgRow, 4>{
             {{{"pike"}, tty, CliAction::kTui, true, false},
              {{"pike", "--mode", "host"}, {}, CliAction::kHost, true, false},
              {{"pike", "-p", "hello"}, {}, CliAction::kPrint, false, false},
              {{"pike", "--mode", "json", "hello"},
               {},
               CliAction::kPrint,
               false,
               true}}}) {
      CAPTURE(tc.a);
      auto b = ParsePikeCli(tc.a, tc.e);
      REQUIRE(b.has_value());
      CHECK(b->action == tc.act);
      CHECK(b->runtime.background_tasks_enabled == tc.bg);
      CHECK(b->json_mode == tc.js);
    }

    for (const auto& args : std::vector<std::vector<std::string_view>>{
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
             {"pike", "--list-models", "--api-key", "sk", "--model",
              "openai/x"},
             {"pike", "--mode", "xml"},
             {"pike", "--mode", "rpc"},
             {"pike", "-p", "--mode", "host"},
             {"pike", "-p", "--mode", "agents"},
             {"pike", "--mode", "host", "hello"},
             {"pike", "--mode", "agents", "hello"},
             {"pike", "--max-concurrency", "2"},
             {"pike", "--mode", "agents", "--max-concurrency", "0"},
             {"pike", "--refresh"},
             {"pike", "--tui-mode", "mini"},
             {"pike", "--tui-mode="},
             {"pike", "--codemode-mode"},
             {"pike", "--codemode-mode="},
             {"pike", "--codemode-mode", "invalid"},
             {"pike", "--codemode-mode", "ONLY"},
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
             {"pike", "--mode", "host", "--resume"},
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
             {"pike", "session", "delete"}}) {
      CAPTURE(args);
      CheckErr(ParsePikeCli(args), pike::ErrorCode::kInvalidArgument);
    }
  }

  SUBCASE("daemon routing flags, PIKE_DAEMON env, and non-routed modes") {
    const CliEnvironment tty{.stdin_tty = true, .stdout_tty = true};

    // Default mode is kOff when neither --daemon nor PIKE_DAEMON is set.
    auto def = Parse({"pike", "-p", "hello"});
    REQUIRE(def.has_value());
    CHECK(def->action == CliAction::kPrint);
    CHECK(def->daemon_mode == DaemonRoutingMode::kOff);
    CHECK(def->daemon_socket.empty());
    CHECK(def->daemon_key.empty());

    // Bare --daemon maps to kAuto and must NOT swallow positional prompt text.
    auto bare = Parse({"pike", "-p", "--daemon", "hello", "world"});
    REQUIRE(bare.has_value());
    CHECK(bare->action == CliAction::kPrint);
    CHECK(bare->daemon_mode == DaemonRoutingMode::kAuto);
    CHECK(bare->prompt_parts == S{"hello", "world"});

    // Explicit --daemon=auto|on|off and --no-daemon (last flag wins).
    auto d_auto = Parse({"pike", "-p", "--daemon=auto", "hi"});
    REQUIRE(d_auto.has_value());
    CHECK(d_auto->daemon_mode == DaemonRoutingMode::kAuto);
    CHECK(d_auto->prompt_parts == S{"hi"});

    auto d_on = Parse({"pike", "--mode", "json", "--daemon=on", "hi"});
    REQUIRE(d_on.has_value());
    CHECK(d_on->action == CliAction::kPrint);
    CHECK(d_on->json_mode);
    CHECK(d_on->daemon_mode == DaemonRoutingMode::kRequire);
    CHECK(d_on->prompt_parts == S{"hi"});

    auto d_off = Parse({"pike", "-p", "--daemon=on", "--daemon=off", "hi"});
    REQUIRE(d_off.has_value());
    CHECK(d_off->daemon_mode == DaemonRoutingMode::kOff);

    auto no_d =
        Parse({"pike", "-p", "--no-daemon", "hi"}, {.env_daemon = "on"});
    REQUIRE(no_d.has_value());
    CHECK(no_d->daemon_mode == DaemonRoutingMode::kOff);

    // PIKE_DAEMON env var applies to routed modes (-p, --mode json, --mode
    // host).
    auto env_auto = Parse({"pike", "-p", "hi"}, {.env_daemon = "auto"});
    REQUIRE(env_auto.has_value());
    CHECK(env_auto->daemon_mode == DaemonRoutingMode::kAuto);

    auto env_on = Parse({"pike", "--mode", "host"}, {.env_daemon = "on"});
    REQUIRE(env_on.has_value());
    CHECK(env_on->action == CliAction::kHost);
    CHECK(env_on->daemon_mode == DaemonRoutingMode::kRequire);

    auto env_off = Parse({"pike", "-p", "hi"}, {.env_daemon = "off"});
    REQUIRE(env_off.has_value());
    CHECK(env_off->daemon_mode == DaemonRoutingMode::kOff);

    // --daemon-socket and --daemon-key; --daemon-key requires a live daemon
    // unless explicitly forced off via --no-daemon or --daemon=off.
    auto with_key = Parse({"pike", "-p", "--daemon-socket", "/tmp/d.sock",
                           "--daemon-key", "work-1", "hi"});
    REQUIRE(with_key.has_value());
    CHECK(with_key->daemon_mode == DaemonRoutingMode::kRequire);
    CHECK(with_key->daemon_socket == "/tmp/d.sock");
    CHECK(with_key->daemon_key == "work-1");
    CHECK(with_key->prompt_parts == S{"hi"});

    auto auto_with_key =
        Parse({"pike", "-p", "--daemon=auto", "--daemon-key=work-2", "hi"});
    REQUIRE(auto_with_key.has_value());
    CHECK(auto_with_key->daemon_mode == DaemonRoutingMode::kRequire);
    CHECK(auto_with_key->daemon_key == "work-2");

    auto forced_off_key =
        Parse({"pike", "-p", "--no-daemon", "--daemon-key", "work-3", "hi"});
    REQUIRE(forced_off_key.has_value());
    CHECK(forced_off_key->daemon_mode == DaemonRoutingMode::kOff);

    auto forced_off_eq_key =
        Parse({"pike", "-p", "--daemon=off", "--daemon-key", "work-4", "hi"});
    REQUIRE(forced_off_eq_key.has_value());
    CHECK(forced_off_eq_key->daemon_mode == DaemonRoutingMode::kOff);

    // PIKE_DAEMON is silently ignored on non-routed modes (TUI, --mode agents,
    // --list-models, subcommands).
    const CliEnvironment tty_env_on{
        .stdin_tty = true, .stdout_tty = true, .env_daemon = "on"};
    auto tui_env = Parse({"pike"}, tty_env_on);
    REQUIRE(tui_env.has_value());
    CHECK(tui_env->action == CliAction::kTui);
    CHECK(tui_env->daemon_mode == DaemonRoutingMode::kOff);

    auto agents_env = Parse({"pike", "--mode", "agents"}, tty_env_on);
    REQUIRE(agents_env.has_value());
    CHECK(agents_env->action == CliAction::kAgents);
    CHECK(agents_env->daemon_mode == DaemonRoutingMode::kOff);

    auto models_env = Parse({"pike", "--list-models"}, tty_env_on);
    REQUIRE(models_env.has_value());
    CHECK(models_env->action == CliAction::kModels);
    CHECK(models_env->daemon_mode == DaemonRoutingMode::kOff);

    for (const auto& sub : std::vector<std::vector<std::string_view>>{
             {"pike", "daemon", "status"},
             {"pike", "session", "list"},
             {"pike", "provider", "list"},
             {"pike", "mcp", "list"}}) {
      CAPTURE(sub);
      auto r = ParsePikeCli(sub, tty_env_on);
      REQUIRE(r.has_value());
      CHECK(r->daemon_mode == DaemonRoutingMode::kOff);
    }

    // Explicit --daemon=on or --daemon-key fails validation on non-routed
    // modes.
    for (const auto& bad : std::vector<std::vector<std::string_view>>{
             {"pike", "--daemon=on"},
             {"pike", "--daemon-key", "k1"},
             {"pike", "--mode", "agents", "--daemon=on"},
             {"pike", "--mode", "agents", "--daemon-key", "k1"},
             {"pike", "--list-models", "--daemon=on"},
             {"pike", "--list-models", "--daemon-key", "k1"},
             {"pike", "-p", "--daemon=bogus", "hi"},
             {"pike", "-p", "--daemon=", "hi"},
             {"pike", "-p", "--daemon-socket=", "hi"},
             {"pike", "-p", "--daemon-key=", "hi"}}) {
      CAPTURE(bad);
      CheckErr(ParsePikeCli(bad, tty), pike::ErrorCode::kInvalidArgument);
    }

    // Invalid PIKE_DAEMON fails on routed modes.
    CheckErr(Parse({"pike", "-p", "hi"}, {.env_daemon = "bogus"}),
             pike::ErrorCode::kInvalidArgument);
  }
}
