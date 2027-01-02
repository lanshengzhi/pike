#include <doctest/doctest.h>

#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "TestPaths.hpp"
#include "TestUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"

#include <sys/stat.h>

#include <filesystem>
#include <string>
#include <vector>

namespace {

using namespace pike;
using namespace pike::test;

void WriteExecScript(const std::string& path, std::string_view body) {
  WriteFile(path, "#!/bin/sh\n" + std::string{body} + "\n");
  REQUIRE(::chmod(path.c_str(), 0755) == 0);
}

std::string HookEntryJson(const std::string& script,
                          std::string_view matcher = {}) {
  pike::json::Writer w;
  w.BeginObject();
  w.BeginArray("command");
  w.Elem(script);
  w.EndArray();
  if (!matcher.empty())
    w.StrArrayField("match", std::vector<std::string>{std::string{matcher}});
  w.EndObject();
  return w.Finish();
}

}  // namespace

TEST_CASE("Hooks recursion: nested pike -p requires explicit --no-hooks") {
  IsolatedCliEnv cli;
  const std::string ws = cli.Root();
  const std::string sse_file = ws + "/mock.sse";
  WriteFile(sse_file, pike::test::sse::ChatTurn("recursive mock reply ok"));

  const std::string invocations_log = ws + "/hook-invocations.log";
  const std::string inner_rc = ws + "/inner-rc.txt";
  const std::string inner_out = ws + "/inner-out.txt";
  const std::string inner_err = ws + "/inner-err.txt";

  // Hook records its PIKE_HOOK_DEPTH and spawns a REAL nested `pike -p` that
  // would discover the exact same hooks.json via PIKE_CONFIG_DIR if the
  // recursion guard failed. Nested run inherits PIKE_HOOK_DEPTH from hook env.
  const std::string hook_body =
      "export PIKE_CONFIG_DIR=\"" + cli.ConfigDir() +
      "\"\n"
      "export PIKE_PROVIDER=mock\n"
      "export PIKE_MOCK_SSE=\"" +
      sse_file +
      "\"\n"
      "printf 'hook depth=%s\\n' \"$PIKE_HOOK_DEPTH\" >> \"" +
      invocations_log +
      "\"\n"
      "/usr/bin/timeout 25 \"" +
      PikeBin() + "\" -p --no-session --no-mcp \"inner prompt\" > \"" +
      inner_out + "\" 2> \"" + inner_err +
      "\"\n"
      "rc=$?\n"
      "printf '%s\\n' \"$rc\" > \"" +
      inner_rc +
      "\"\n"
      "exit 0";
  WriteExecScript(ws + "/recurse-hook.sh", hook_body);

  WriteFileWithParents(cli.ConfigDir() + "/hooks.json",
                       R"({"hooks":{"user_prompt_submit":[)" +
                           HookEntryJson(ws + "/recurse-hook.sh") + R"(]}})");

  const std::vector<std::string> env =
      cli.Env({"PATH=/usr/bin:/bin", "PIKE_PROVIDER=mock",
               "PIKE_MOCK_SSE=" + sse_file});

  const auto r =
      RunPike({"-p", "--no-session", "--no-mcp", "outer prompt"}, env, ws);
  CAPTURE(r.stderr_text);
  CAPTURE(ReadFileOrEmpty(inner_err));
  REQUIRE(r.exit_code == 0);
  CheckHas(r.stdout_text, "recursive mock reply ok");

  // Outer hook ran exactly once and observed PIKE_HOOK_DEPTH=1.
  CHECK(std::string{pike::TrimAscii(ReadFileOrEmpty(invocations_log))} ==
        "hook depth=1");
  CHECK(std::string{pike::TrimAscii(ReadFileOrEmpty(inner_rc))} == "2");
  CHECK(ReadFileOrEmpty(inner_out).empty());
  CheckHas(ReadFileOrEmpty(inner_err), "--no-hooks");
}

TEST_CASE(
    "Hooks recursion: inherited PIKE_HOOK_DEPTH requires explicit opt-out") {
  for (const std::string& depth : {std::string{"1"}, std::string{"2"}}) {
    CAPTURE(depth);
    IsolatedCliEnv cli;
    const std::string ws = cli.Root();
    WriteFile(ws + "/note.txt", "note body for depth test\n");
    const std::string hits = ws + "/hits.log";

    const std::string script = ws + "/mark.sh";
    WriteExecScript(
        script, "printf 'hit\\n' >> \"" + hits +
                    "\"\n"
                    "printf '%s\\n' "
                    "'{\"decision\":\"deny\",\"reason\":\"should not run\"}'");
    WriteFileWithParents(cli.ConfigDir() + "/hooks.json",
                         R"({"hooks":{"user_prompt_submit":[)" +
                             HookEntryJson(script) + R"(],"pre_tool_use":[)" +
                             HookEntryJson(script, "read") + R"(]}})");
    WriteFileWithParents(ws + "/.pike/hooks.json",
                         R"({"hooks":{"user_prompt_submit":[)" +
                             HookEntryJson(script) + R"(]}})");
    REQUIRE(pike::config::ProjectTrustStore{cli.ConfigDir()}
                .Set(ws, pike::config::TrustDecision::kTrusted)
                .has_value());

    const std::string sse_dir = ws + "/mock-sse";
    CreateDirectories(sse_dir);
    pike::test::sse::WriteTurns(
        sse_dir,
        std::vector<std::string>{
            pike::test::sse::ToolCallTurn(
                {{"call-depth-1", "read", R"({"path":"note.txt"})"}}),
            pike::test::sse::ChatTurn("completed with hooks skipped")});

    const auto r =
        RunPike({"-p", "--no-session", "--no-mcp", "--provider", "mock",
                 "--model", "mock/mock-a", "--approve", "read note.txt"},
                cli.Env({"PATH=/usr/bin:/bin", "PIKE_MOCK_SSE_DIR=" + sse_dir,
                         "PIKE_HOOK_DEPTH=" + depth}),
                ws);
    CAPTURE(r.stderr_text);
    REQUIRE(r.exit_code == 2);
    CheckHas(r.stderr_text, "--no-hooks");
    CHECK(r.stdout_text.empty());
    CHECK_FALSE(std::filesystem::exists(hits));
    const auto opted_out = RunPike(
        {"-p", "--no-session", "--no-mcp", "--no-hooks", "hi"},
        cli.Env({"PATH=/usr/bin:/bin", "PIKE_PROVIDER=mock",
                 "PIKE_MOCK_SSE_DIR=" + sse_dir, "PIKE_HOOK_DEPTH=" + depth}),
        ws);
    CHECK(opted_out.exit_code == 0);
    CHECK_FALSE(std::filesystem::exists(hits));
  }
}
