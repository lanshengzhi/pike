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
         "Subcommands:", "provider", "mcp", "session"});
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
    CHECK(r->runtime.tools.no_mcp);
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
    auto rpc = Parse({"pike", "--mode", "rpc"}, tty);
    REQUIRE(rpc.has_value());
    CHECK(rpc->action == CliAction::kRpc);
    CHECK_FALSE(rpc->runtime.async_mcp_startup);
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
              {{"pike", "--mode", "rpc"}, {}, CliAction::kRpc, true, false},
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
             {"pike", "-p", "--mode", "rpc"},
             {"pike", "-p", "--mode", "agents"},
             {"pike", "--mode", "rpc", "hello"},
             {"pike", "--mode", "agents", "hello"},
             {"pike", "--max-concurrency", "2"},
             {"pike", "--mode", "agents", "--max-concurrency", "0"},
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
             {"pike", "session", "delete"}}) {
      CAPTURE(args);
      CheckErr(ParsePikeCli(args), pike::ErrorCode::kInvalidArgument);
    }
  }
}
