#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace cli_help_test {

using pike::json::Value;
using pike::test::IsolatedCliEnv;
using pike::test::ParseJsonLines;
using pike::test::RunPike;
using pike::test::RunResult;
using std::string;
using std::string_view;
using std::vector;

constexpr string_view kHelloOut = "Hello, world \xf0\x9f\x8e\x89\n";
constexpr string_view kInitFrame =
    R"({"type":"request","id":"init-1","command":"initialize","params":{"protocol_version":1}})"
    "\n";

vector<string> SplitLines(string_view text) {
  vector<string> out;
  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t nl = text.find('\n', pos);
    const std::size_t end = nl == string_view::npos ? text.size() : nl;
    string line{text.substr(pos, end - pos)};
    if (!line.empty() && line.back() == '\r') line.pop_back();
    out.push_back(std::move(line));
    if (nl == string_view::npos) break;
    pos = nl + 1;
  }
  return out;
}

string_view TrimLeft(string_view text) {
  while (!text.empty() && text.front() == ' ') text.remove_prefix(1);
  return text;
}

vector<string> HelpUsageLines(string_view help) {
  const auto lines = SplitLines(help);
  vector<string> out;
  bool in_usage = false;
  for (const auto& line : lines) {
    if (!in_usage) {
      if (line == "Usage:") in_usage = true;
      continue;
    }
    if (line.empty()) break;
    if (line.starts_with("  pike ")) out.push_back(line);
  }
  return out;
}

vector<string> HelpSubcommandRows(string_view help) {
  const auto lines = SplitLines(help);
  vector<string> out;
  bool in_subs = false;
  for (const auto& line : lines) {
    if (!in_subs) {
      if (line == "Subcommands:") in_subs = true;
      continue;
    }
    if (line.empty()) break;
    if (line.starts_with("  ")) out.push_back(line);
  }
  return out;
}

string FirstToken(string_view line) {
  const string_view trimmed = TrimLeft(line);
  const std::size_t end = trimmed.find(' ');
  return string{trimmed.substr(0, end)};
}

string HelpSubcommandRow(string_view help, string_view name) {
  for (const auto& row : HelpSubcommandRows(help)) {
    if (FirstToken(row) == name) return row;
  }
  return {};
}

bool UsageLineAdvertisesMode(string_view line, string_view mode) {
  const std::size_t pos = line.find("--mode");
  if (pos == string_view::npos) return false;
  string_view rest = TrimLeft(line.substr(pos + 6));
  if (rest.starts_with('=')) rest = TrimLeft(rest.substr(1));

  string_view spec;
  if (rest.starts_with('<')) {
    const std::size_t close = rest.find('>');
    if (close == string_view::npos) return false;
    spec = rest.substr(1, close - 1);
  } else {
    spec = rest.substr(0, rest.find(' '));
  }

  std::size_t start = 0;
  while (start <= spec.size()) {
    const std::size_t bar = spec.find('|', start);
    const string_view part = spec.substr(
        start, bar == string_view::npos ? string_view::npos : bar - start);
    if (part == mode) return true;
    if (bar == string_view::npos) break;
    start = bar + 1;
  }
  return false;
}

bool UsageLineHasPromptPlaceholder(string_view line) {
  return line.find("prompt") != string_view::npos ||
         line.find("PROMPT") != string_view::npos ||
         line.find("@files") != string_view::npos;
}

bool AnyLineHasBoth(string_view text, string_view a, string_view b) {
  for (const auto& line : SplitLines(text)) {
    if (line.find(a) != string::npos && line.find(b) != string::npos) {
      return true;
    }
  }
  return false;
}

vector<string> ProviderHelpSubcommands(string_view provider_help) {
  vector<string> names;
  for (const auto& line : HelpUsageLines(provider_help)) {
    constexpr string_view kPrefix = "  pike provider ";
    if (!line.starts_with(kPrefix)) continue;
    const string_view rest{line.data() + kPrefix.size(),
                           line.size() - kPrefix.size()};
    if (rest.starts_with('[')) continue;
    const string name = FirstToken(rest);
    if (!name.empty()) names.push_back(name);
  }
  std::sort(names.begin(), names.end());
  names.erase(std::unique(names.begin(), names.end()), names.end());
  return names;
}

vector<string> UsageCommandNames(string_view help) {
  vector<string> names;
  for (const auto& line : HelpUsageLines(help)) {
    const string first = FirstToken(string_view{line}.substr(7));
    if (first.empty() || first.front() == '-' || first.front() == '[') {
      continue;
    }
    names.push_back(first);
  }
  std::sort(names.begin(), names.end());
  names.erase(std::unique(names.begin(), names.end()), names.end());
  return names;
}

vector<string> SubcommandRowNames(string_view help) {
  vector<string> names;
  for (const auto& row : HelpSubcommandRows(help)) {
    names.push_back(FirstToken(row));
  }
  std::sort(names.begin(), names.end());
  names.erase(std::unique(names.begin(), names.end()), names.end());
  return names;
}

bool HasName(const vector<string>& names, string_view target) {
  return std::ranges::any_of(names,
                             [target](const string& n) { return n == target; });
}

bool HasCompletedAgentResult(string_view stdout_text, string_view id) {
  for (const Value& doc : ParseJsonLines(stdout_text)) {
    if (doc.GetString("type") != string_view{"agent_result"}) continue;
    if (doc.GetString("id") != id) continue;
    if (doc.GetString("status") == string_view{"completed"} &&
        doc.GetString("text").value_or("").size() > 0U) {
      return true;
    }
  }
  return false;
}

bool HasAssistantTextDelta(string_view stdout_text) {
  for (const Value& doc : ParseJsonLines(stdout_text)) {
    if (doc.GetString("type") != string_view{"event"}) continue;
    if (doc.GetString("event") != string_view{"patch"}) continue;
    const Value* patch = doc.Find("patch");
    if (patch == nullptr) continue;
    const auto text = patch->GetString("text");
    if (patch->GetString("kind") == string_view{"assistant_text_delta"} &&
        text && !text->empty()) {
      return true;
    }
  }
  return false;
}

}  // namespace cli_help_test

TEST_CASE("CLI help: top-level synopsis matches accepted mode inputs") {
  using namespace cli_help_test;

  IsolatedCliEnv cli;
  const vector<string> clean_env =
      cli.Env({"PIKE_OFFLINE=1", "PATH=/usr/bin:/bin",
               "XDG_RUNTIME_DIR=" + cli.Root()});
  const RunResult help = RunPike({"--help"}, clean_env, cli.Root());
  REQUIRE(help.exit_code == 0);
  REQUIRE(help.stderr_text.empty());

  SUBCASE(
      "synopsis advertises prompts only for prompt modes and stdin for "
      "stdin modes") {
    const auto usage_lines = HelpUsageLines(help.stdout_text);
    REQUIRE_FALSE(usage_lines.empty());

    // Help must show how each stdin-request mode is invoked without implying
    // positional prompts, and explain that these modes read on stdin.
    for (const string_view mode :
         {string_view{"host"}, string_view{"agents"}}) {
      CAPTURE(mode);
      int lines_for_mode = 0;
      for (const auto& line : usage_lines) {
        if (!UsageLineAdvertisesMode(line, mode)) continue;
        ++lines_for_mode;
        CHECK_FALSE(UsageLineHasPromptPlaceholder(line));
      }
      CHECK(lines_for_mode > 0);
      CHECK(AnyLineHasBoth(help.stdout_text, mode, "stdin"));
    }
  }

  SUBCASE("host and agents reject positional prompts and -p with status 2") {
    for (const std::vector<string>& args :
         {std::vector<string>{"--mode", "host", "hello"},
          std::vector<string>{"--mode", "agents", "hello"},
          std::vector<string>{"-p", "--mode", "host"},
          std::vector<string>{"-p", "--mode", "agents"}}) {
      CAPTURE(args);
      const RunResult r = RunPike(args, clean_env, cli.Root());
      CHECK(r.exit_code == 2);
      CHECK(r.stdout_text.empty());
      CHECK_FALSE(r.stderr_text.empty());
    }
  }

  SUBCASE("text and json modes accept prompts using offline fixture") {
    const vector<string> mock_env =
        cli.Env({"PIKE_PROVIDER=mock",
                 "PIKE_MOCK_SSE=" + pike::test::HelloFixturePath(),
                 "PIKE_OFFLINE=1", "PATH=/usr/bin:/bin"});
    const std::vector<string> common{"--no-session", "--offline", "--no-mcp",
                                     "--no-hooks", "--no-tools"};

    std::vector<string> text_args{"--mode", "text"};
    text_args.insert(text_args.end(), common.begin(), common.end());
    text_args.push_back("say hello");
    const RunResult text_run = RunPike(text_args, mock_env, cli.Root());
    CHECK(text_run.exit_code == 0);
    CHECK(text_run.stdout_text == kHelloOut);

    std::vector<string> json_args{"--mode", "json"};
    json_args.insert(json_args.end(), common.begin(), common.end());
    json_args.push_back("say hello");
    const RunResult json_run = RunPike(json_args, mock_env, cli.Root());
    CHECK(json_run.exit_code == 0);
    CHECK(HasAssistantTextDelta(json_run.stdout_text));
  }

  SUBCASE("host and agents succeed on stdin requests without positionals") {
    const vector<string> mock_env =
        cli.Env({"PIKE_PROVIDER=mock",
                 "PIKE_MOCK_SSE=" + pike::test::HelloFixturePath(),
                 "PIKE_OFFLINE=1", "PATH=/usr/bin:/bin"});
    const std::vector<string> common{"--no-session", "--offline", "--no-mcp",
                                     "--no-hooks", "--no-tools"};

    std::vector<string> host_args{"--mode", "host"};
    host_args.insert(host_args.end(), common.begin(), common.end());
    const RunResult host_run =
        RunPike(host_args, mock_env, cli.Root(), kInitFrame);
    CHECK(host_run.exit_code == 0);
    bool init_ok = false;
    bool snapshot = false;
    for (const Value& f : ParseJsonLines(host_run.stdout_text)) {
      if (f.GetString("type") == string_view{"response"} &&
          f.GetString("command") == string_view{"initialize"}) {
        init_ok = f.GetBool("success").value_or(false);
      }
      if (f.GetString("event") == string_view{"snapshot"}) snapshot = true;
    }
    CHECK(init_ok);
    CHECK(snapshot);

    std::vector<string> agents_args{"--mode", "agents"};
    agents_args.insert(agents_args.end(), common.begin(), common.end());
    const RunResult agents_run = RunPike(agents_args, mock_env, cli.Root(),
                                         "{\"id\":\"t1\",\"prompt\":\"hi\"}\n");
    CHECK(agents_run.exit_code == 0);
    CHECK(HasCompletedAgentResult(agents_run.stdout_text, "t1"));
  }
}

TEST_CASE(
    "CLI help: top-level provider summary matches provider subcommand help") {
  using namespace cli_help_test;

  IsolatedCliEnv cli;
  const vector<string> clean_env =
      cli.Env({"PIKE_OFFLINE=1", "PATH=/usr/bin:/bin",
               "XDG_RUNTIME_DIR=" + cli.Root()});

  // `provider --help` runs in an empty credential store with no live service;
  // exit 0 proves neither print subcommand was invoked.
  const RunResult provider_help =
      RunPike({"provider", "--help"}, clean_env, cli.Root());
  REQUIRE(provider_help.exit_code == 0);
  CHECK(provider_help.stderr_text.empty());
  const auto provider_subs = ProviderHelpSubcommands(provider_help.stdout_text);
  CHECK(HasName(provider_subs, "print-api-key"));
  CHECK(HasName(provider_subs, "print-bearer-token"));

  const RunResult top_help = RunPike({"--help"}, clean_env, cli.Root());
  REQUIRE(top_help.exit_code == 0);
  string provider_usage_block;
  vector<string> top_provider_alts;
  for (const auto& line : HelpUsageLines(top_help.stdout_text)) {
    if (!line.starts_with("  pike provider ")) continue;
    provider_usage_block += line + "\n";
    const std::size_t open = line.find('<');
    const std::size_t close = line.find('>', open);
    if (open == string::npos || close == string::npos) continue;
    const string_view spec{line.data() + open + 1, close - open - 1};
    std::size_t start = 0;
    while (start <= spec.size()) {
      const std::size_t bar = spec.find('|', start);
      top_provider_alts.emplace_back(spec.substr(
          start, bar == string_view::npos ? string_view::npos : bar - start));
      if (bar == string_view::npos) break;
      start = bar + 1;
    }
  }
  REQUIRE_FALSE(provider_usage_block.empty());
  std::sort(top_provider_alts.begin(), top_provider_alts.end());
  top_provider_alts.erase(
      std::unique(top_provider_alts.begin(), top_provider_alts.end()),
      top_provider_alts.end());
  CHECK(top_provider_alts == provider_subs);
  const string provider_row =
      HelpSubcommandRow(top_help.stdout_text, "provider");
  REQUIRE_FALSE(provider_row.empty());

  for (const auto& name : provider_subs) {
    CAPTURE(name);
    CHECK(provider_usage_block.find(name) != string::npos);
    CHECK(provider_row.find(name) != string::npos);
  }
  CHECK(provider_usage_block.find("print-api-key") != string::npos);
  CHECK(provider_row.find("print-api-key") != string::npos);
  CHECK(provider_usage_block.find("print-bearer-token") != string::npos);
  CHECK(provider_row.find("print-bearer-token") != string::npos);
}

TEST_CASE("CLI help: top-level help covers every command entry") {
  using namespace cli_help_test;

  IsolatedCliEnv cli;
  const vector<string> clean_env =
      cli.Env({"PIKE_OFFLINE=1", "PATH=/usr/bin:/bin",
               "XDG_RUNTIME_DIR=" + cli.Root()});
  const RunResult top_help = RunPike({"--help"}, clean_env, cli.Root());
  REQUIRE(top_help.exit_code == 0);

  const auto usage_cmds = UsageCommandNames(top_help.stdout_text);
  const auto row_cmds = SubcommandRowNames(top_help.stdout_text);
  for (const string_view name :
       {"session", "daemon", "generate", "probe", "provider", "mcp", "hooks"}) {
    CAPTURE(name);
    CHECK(HasName(usage_cmds, name));
    CHECK(HasName(row_cmds, name));
  }
  CHECK(usage_cmds == row_cmds);
}

TEST_CASE(
    "CLI help: help and version work without credentials or a live service") {
  using namespace cli_help_test;

  IsolatedCliEnv cli;
  const vector<string> clean_env =
      cli.Env({"PIKE_OFFLINE=1", "PATH=/usr/bin:/bin",
               "XDG_RUNTIME_DIR=" + cli.Root()});

  for (const string_view flag : {string_view{"--help"}, string_view{"-h"}}) {
    CAPTURE(flag);
    const RunResult r = RunPike({string{flag}}, clean_env, cli.Root());
    CHECK(r.exit_code == 0);
    CHECK(r.stderr_text.empty());
    CHECK(r.stdout_text.starts_with("pike "));
    CHECK(HelpUsageLines(r.stdout_text).size() >= 7U);
  }

  const RunResult v_long = RunPike({"--version"}, clean_env, cli.Root());
  const RunResult v_short = RunPike({"-v"}, clean_env, cli.Root());
  CHECK(v_long.exit_code == 0);
  CHECK(v_short.exit_code == 0);
  CHECK(v_long.stdout_text == v_short.stdout_text);
  CHECK(v_long.stdout_text.starts_with("pike "));
  CHECK(v_long.stderr_text.empty());

  for (const string_view sub :
       {"session", "daemon", "generate", "probe", "provider", "mcp", "hooks"}) {
    CAPTURE(sub);
    const RunResult r = RunPike({string{sub}, "--help"}, clean_env, cli.Root());
    CHECK(r.exit_code == 0);
    CHECK(r.stdout_text.find("Usage:") != string::npos);
  }
}
