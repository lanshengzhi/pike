#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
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

constexpr string_view kPikePrefix = "  pike ";
constexpr string_view kModeOption = "--mode";
constexpr string_view kHelloOut = "Hello, world \xf0\x9f\x8e\x89\n";
constexpr string_view kInitFrame =
    R"({"type":"request","id":"init-1","command":"initialize","params":{"protocol_version":1}})"
    "\n";
constexpr std::array<string_view, 7> kTopCommands = {
    "session", "daemon", "generate", "probe", "provider", "mcp", "hooks"};

vector<string> CleanEnv(const IsolatedCliEnv& cli) {
  return cli.Env({"PIKE_OFFLINE=1", "PATH=/usr/bin:/bin",
                  "XDG_RUNTIME_DIR=" + cli.Root()});
}

vector<string> MockEnv(const IsolatedCliEnv& cli) {
  return cli.Env({"PIKE_PROVIDER=mock",
                  "PIKE_MOCK_SSE=" + pike::test::HelloFixturePath(),
                  "PIKE_OFFLINE=1", "PATH=/usr/bin:/bin"});
}

vector<string> OfflineBaseArgs() {
  return {"--no-session", "--offline", "--no-mcp", "--no-hooks", "--no-tools"};
}

vector<string> ModeArgs(string_view mode) {
  vector<string> args{"--mode", string{mode}};
  const auto base = OfflineBaseArgs();
  args.insert(args.end(), base.begin(), base.end());
  return args;
}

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

vector<string> SplitPipe(string_view spec) {
  vector<string> out;
  std::size_t start = 0;
  while (start <= spec.size()) {
    const std::size_t bar = spec.find('|', start);
    out.emplace_back(spec.substr(
        start, bar == string_view::npos ? string_view::npos : bar - start));
    if (bar == string_view::npos) break;
    start = bar + 1;
  }
  return out;
}

vector<string> SortUnique(vector<string> items) {
  std::sort(items.begin(), items.end());
  items.erase(std::unique(items.begin(), items.end()), items.end());
  return items;
}

bool HasName(const vector<string>& names, string_view target) {
  return std::ranges::any_of(names,
                             [target](const string& n) { return n == target; });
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
    if (line.starts_with(kPikePrefix)) out.push_back(line);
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

vector<string> BracketedAlternatives(string_view text) {
  const std::size_t open = text.find('<');
  if (open == string_view::npos) return {};
  const std::size_t close = text.find('>', open);
  if (close == string_view::npos) return {};
  return SplitPipe(text.substr(open + 1, close - open - 1));
}

vector<string> ParenthesizedSubcommands(string_view row) {
  const std::size_t open = row.find('(');
  const std::size_t close = row.rfind(')');
  if (open == string_view::npos || close == string_view::npos ||
      close <= open) {
    return {};
  }
  return SortUnique(SplitPipe(row.substr(open + 1, close - open - 1)));
}

bool UsageLineAdvertisesMode(string_view line, string_view mode) {
  const std::size_t pos = line.find(kModeOption);
  if (pos == string_view::npos) return false;
  string_view rest = TrimLeft(line.substr(pos + kModeOption.size()));
  if (rest.starts_with('=')) rest = TrimLeft(rest.substr(1));

  vector<string> advertised;
  if (rest.starts_with('<')) {
    advertised = BracketedAlternatives(rest);
  } else {
    advertised.push_back(string{rest.substr(0, rest.find(' '))});
  }
  return HasName(advertised, mode);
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
  return SortUnique(std::move(names));
}

vector<string> UsageCommandNames(string_view help) {
  vector<string> names;
  for (const auto& line : HelpUsageLines(help)) {
    const string first =
        FirstToken(string_view{line}.substr(kPikePrefix.size()));
    if (first.empty() || first.front() == '-' || first.front() == '[') {
      continue;
    }
    names.push_back(first);
  }
  return SortUnique(std::move(names));
}

vector<string> SubcommandRowNames(string_view help) {
  vector<string> names;
  for (const auto& row : HelpSubcommandRows(help)) {
    names.push_back(FirstToken(row));
  }
  return SortUnique(std::move(names));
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
  const vector<string> clean_env = CleanEnv(cli);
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
    for (const vector<string>& args :
         {vector<string>{"--mode", "host", "hello"},
          vector<string>{"--mode", "agents", "hello"},
          vector<string>{"-p", "--mode", "host"},
          vector<string>{"-p", "--mode", "agents"}}) {
      CAPTURE(args);
      const RunResult r = RunPike(args, clean_env, cli.Root());
      CHECK(r.exit_code == 2);
      CHECK(r.stdout_text.empty());
      CHECK_FALSE(r.stderr_text.empty());
    }
  }

  SUBCASE("text and json modes accept prompts using offline fixture") {
    const vector<string> mock_env = MockEnv(cli);

    vector<string> text_args = ModeArgs("text");
    text_args.push_back("say hello");
    const RunResult text_run = RunPike(text_args, mock_env, cli.Root());
    CHECK(text_run.exit_code == 0);
    CHECK(text_run.stdout_text == kHelloOut);

    vector<string> json_args = ModeArgs("json");
    json_args.push_back("say hello");
    const RunResult json_run = RunPike(json_args, mock_env, cli.Root());
    CHECK(json_run.exit_code == 0);
    CHECK(HasAssistantTextDelta(json_run.stdout_text));
  }

  SUBCASE("host and agents succeed on stdin requests without positionals") {
    const vector<string> mock_env = MockEnv(cli);

    const RunResult host_run =
        RunPike(ModeArgs("host"), mock_env, cli.Root(), kInitFrame);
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

    const RunResult agents_run =
        RunPike(ModeArgs("agents"), mock_env, cli.Root(),
                "{\"id\":\"t1\",\"prompt\":\"hi\"}\n");
    CHECK(agents_run.exit_code == 0);
    CHECK(HasCompletedAgentResult(agents_run.stdout_text, "t1"));
  }
}

TEST_CASE(
    "CLI help: top-level provider summary matches provider subcommand help") {
  using namespace cli_help_test;

  IsolatedCliEnv cli;
  const vector<string> clean_env = CleanEnv(cli);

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
  vector<string> top_provider_alts;
  for (const auto& line : HelpUsageLines(top_help.stdout_text)) {
    if (!line.starts_with("  pike provider ")) continue;
    const auto alts = BracketedAlternatives(line);
    top_provider_alts.insert(top_provider_alts.end(), alts.begin(), alts.end());
  }
  top_provider_alts = SortUnique(std::move(top_provider_alts));
  const string provider_row =
      HelpSubcommandRow(top_help.stdout_text, "provider");
  REQUIRE_FALSE(provider_row.empty());
  const auto row_subs = ParenthesizedSubcommands(provider_row);

  CHECK(top_provider_alts == provider_subs);
  CHECK(row_subs == provider_subs);
  CHECK(HasName(top_provider_alts, "print-api-key"));
  CHECK(HasName(top_provider_alts, "print-bearer-token"));
  CHECK(HasName(row_subs, "print-api-key"));
  CHECK(HasName(row_subs, "print-bearer-token"));
}

TEST_CASE("CLI help: top-level help covers every command entry") {
  using namespace cli_help_test;

  IsolatedCliEnv cli;
  const RunResult top_help = RunPike({"--help"}, CleanEnv(cli), cli.Root());
  REQUIRE(top_help.exit_code == 0);

  const auto usage_cmds = UsageCommandNames(top_help.stdout_text);
  const auto row_cmds = SubcommandRowNames(top_help.stdout_text);
  for (const string_view name : kTopCommands) {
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
  const vector<string> clean_env = CleanEnv(cli);

  SUBCASE("top-level --help and -h") {
    for (const string_view flag : {string_view{"--help"}, string_view{"-h"}}) {
      CAPTURE(flag);
      const RunResult r = RunPike({string{flag}}, clean_env, cli.Root());
      CHECK(r.exit_code == 0);
      CHECK(r.stderr_text.empty());
      CHECK(r.stdout_text.starts_with("pike "));
      CHECK(UsageCommandNames(r.stdout_text).size() == kTopCommands.size());
    }
  }

  SUBCASE("version flags --version and -v") {
    const RunResult v_long = RunPike({"--version"}, clean_env, cli.Root());
    const RunResult v_short = RunPike({"-v"}, clean_env, cli.Root());
    CHECK(v_long.exit_code == 0);
    CHECK(v_short.exit_code == 0);
    CHECK(v_long.stdout_text == v_short.stdout_text);
    CHECK(v_long.stdout_text.starts_with("pike "));
    CHECK(v_long.stderr_text.empty());
  }

  SUBCASE("every command's --help") {
    for (const string_view sub : kTopCommands) {
      CAPTURE(sub);
      const RunResult r =
          RunPike({string{sub}, "--help"}, clean_env, cli.Root());
      CHECK(r.exit_code == 0);
      CHECK(r.stdout_text.find("Usage:") != string::npos);
      CHECK_FALSE(HelpUsageLines(r.stdout_text).empty());
    }
  }
}
