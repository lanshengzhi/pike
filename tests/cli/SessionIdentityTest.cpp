#include "HostClient.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Json.hpp"

#include <doctest/doctest.h>

#include <string>
#include <vector>

namespace {
using namespace pike::test;

TEST_CASE("Session identity: a new ID is busy before the first request") {
  TempDir dir;
  pike::EventLoop loop;
  HostTestClient owner{loop};
  const std::vector<std::string> env{"PIKE_PROVIDER=mock",
                                     "PIKE_MOCK_SSE=" + HelloFixturePath(),
                                     "PIKE_SESSION_DIR=" + dir.Path()};
  REQUIRE(owner.SpawnStdio({"--mode", "host", "--session-id", "reserved"}, env,
                           dir.Path()));
  owner.SendRequest("init", "initialize", [](pike::json::Writer& w) {
    w.Field("protocol_version", pike::cli::kHostProtocolVersion);
  });
  REQUIRE(ParseJson(owner.WaitResponse("init")).GetBool("success") == true);
  REQUIRE_FALSE(owner.WaitEvent("snapshot").empty());
  const auto list = RunPike({"session", "list", "--all"}, env);
  CHECK(list.exit_code == 0);
  CheckHas(list.stdout_text, "No persisted sessions");
  const std::vector<std::string> args{"-p", "--session-id", "reserved",
                                      "hello"};
  const auto contender = RunPike(args, env);
  CHECK(contender.exit_code != 0);
  CheckHas(contender.stderr_text, "Busy");
  CHECK(contender.stdout_text.empty());
  owner.Close();
  CHECK(RunPike(args, env).exit_code == 0);
}

TEST_CASE("Session identity: default workspaces share a writer reservation") {
  TempDir dir;
  pike::EventLoop loop;
  HostTestClient owner{loop};
  const std::vector<std::string> env{
      "PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
      "PIKE_DATA_DIR=" + dir.Path(), "PIKE_SESSION_DIR="};
  REQUIRE(owner.SpawnStdio({"--mode", "host", "--session-id", "reserved"}, env,
                           dir.Path()));
  owner.SendRequest("init", "initialize", [](pike::json::Writer& w) {
    w.Field("protocol_version", pike::cli::kHostProtocolVersion);
  });
  REQUIRE(ParseJson(owner.WaitResponse("init")).GetBool("success") == true);
  const auto contender =
      RunPike({"-p", "--session-id", "reserved", "hello"}, env);
  CHECK(contender.exit_code != 0);
  CheckHas(contender.stderr_text, "Busy");
}

TEST_CASE("Session identity: an ambiguous prefix names every candidate") {
  TempDir dir;
  const std::vector<std::string> env{"PIKE_PROVIDER=mock",
                                     "PIKE_MOCK_SSE=" + HelloFixturePath(),
                                     "PIKE_SESSION_DIR=" + dir.Path()};
  for (const auto* id : {"shared-one", "shared-two"}) {
    REQUIRE(RunPike({"-p", "--session-id", id, "hello"}, env).exit_code == 0);
  }
  const auto result = RunPike({"-p", "--session", "shared", "continue"}, env);
  CHECK(result.exit_code != 0);
  CheckHas(result.stderr_text, "shared-one");
  CheckHas(result.stderr_text, "shared-two");
  CHECK(result.stdout_text.empty());
  const auto fork = RunPike({"-p", "--fork", "shared", "fork"}, env);
  CHECK(fork.exit_code != 0);
  CheckHas(fork.stderr_text, "shared-one");
  CheckHas(fork.stderr_text, "shared-two");
  REQUIRE(RunPike({"-p", "--session-id", "shared", "exact"}, env).exit_code ==
          0);
  CHECK(RunPike({"-p", "--session", "shared", "resume"}, env).exit_code == 0);
}

TEST_CASE("Session identity: only a writer trims an incomplete trailing line") {
  TempDir dir;
  const std::vector<std::string> env{"PIKE_PROVIDER=mock",
                                     "PIKE_MOCK_SSE=" + HelloFixturePath(),
                                     "PIKE_SESSION_DIR=" + dir.Path()};
  const auto path = dir.Path() + "/torn.jsonl";
  const auto prefix = pike::session::EncodeSessionHeaderJson(
                          "torn", "2026-01-01T00:00:00.000Z", dir.Path()) +
                      "\n";
  const auto history = prefix + R"({"type":"user","id":"partial)";
  WriteFile(path, history);
  const auto list = RunPike({"session", "list", "--all"}, env);
  CHECK(list.exit_code == 0);
  CheckHas(list.stderr_text, "line 2");
  CHECK(ReadFileOrEmpty(path) == history);
  const auto resumed = RunPike({"-p", "--session", path, "hello"}, env);
  CHECK(resumed.exit_code == 0);
  CheckHas(resumed.stderr_text, "line 2");
  const auto saved = ReadFileOrEmpty(path);
  CHECK(saved.starts_with(prefix));
  CHECK_FALSE(saved.contains("partial"));
  CHECK(RunPike({"-p", "--session", path, "again"}, env).exit_code == 0);
}

TEST_CASE(
    "Session identity: committed damage is reported at the first bad line") {
  TempDir dir, output;
  const std::vector<std::string> env{
      "PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
      "PIKE_WORKSPACE=" + dir.Path(), "PIKE_SESSION_DIR=" + dir.Path()};
  const auto path = dir.Path() + "/damaged.jsonl";
  const auto history =
      pike::session::EncodeSessionHeaderJson(
          "damaged", "2026-01-01T00:00:00.000Z", dir.Path()) +
      "\n{broken}\n" +
      pike::session::EncodeSessionEntryJson(
          "u1", "", "2026-01-01T00:00:01.000Z",
          pike::session::UserPromptRecord{.text = "survived"}) +
      "\n";
  WriteFile(path, history);
  SUBCASE("missing required record field") {
    const auto invalid =
        history.substr(0, history.find('\n') + 1) +
        R"({"type":"user","id":"u1","parent_id":null,"timestamp":"2026-01-01T00:00:01.000Z"})"
        "\n";
    WriteFile(path, invalid);
    const auto result = RunPike({"-p", "--session", path, "continue"}, env);
    CHECK(result.exit_code != 0);
    CheckHas(result.stderr_text, "line 2");
    CHECK(ReadFileOrEmpty(path) == invalid);
    WriteFile(path, history);
  }
  SUBCASE("direct path") {
    const auto result = RunPike({"-p", "--session", path, "continue"}, env);
    CHECK(result.exit_code != 0);
    CheckHas(result.stderr_text, "line 2");
    CHECK(result.stdout_text.empty());
  }
  SUBCASE("list") {
    const auto list = RunPike({"session", "list", "--all"}, env);
    CHECK(list.exit_code == 0);
    CheckHas(list.stderr_text, "damaged.jsonl");
    CheckHas(list.stderr_text, "line 2");
  }
  SUBCASE("search") {
    const auto search =
        RunPike({"session", "search", "survived", "--all"}, env);
    CHECK(search.exit_code == 0);
    CheckHas(search.stderr_text, "damaged.jsonl");
    CheckHas(search.stderr_text, "line 2");
  }
  SUBCASE("explicit ID") {
    const auto by_id =
        RunPike({"-p", "--session-id", "damaged", "continue"}, env);
    CHECK(by_id.exit_code != 0);
    CheckHas(by_id.stderr_text, "line 2");
  }
  SUBCASE("most recent with an older healthy session") {
    const auto older = pike::session::EncodeSessionHeaderJson(
                           "older", "2025-01-01T00:00:00.000Z", dir.Path()) +
                       "\n";
    WriteFile(dir.Path() + "/older.jsonl", older);
    const auto recent = RunPike({"-p", "--continue", "continue"}, env);
    CHECK(recent.exit_code != 0);
    CheckHas(recent.stderr_text, "line 2");
    CHECK(ReadFileOrEmpty(dir.Path() + "/older.jsonl") == older);
  }
  SUBCASE("most recent") {
    const auto recent = RunPike({"-p", "--continue", "continue"}, env);
    CHECK(recent.exit_code != 0);
    CheckHas(recent.stderr_text, "line 2");
  }
  SUBCASE("inspection copy") {
    const auto exported = output.Path() + "/copy.jsonl";
    const auto copy = RunPike({"session", "export", "damaged", exported}, env);
    CHECK(copy.exit_code == 0);
    CheckHas(copy.stderr_text, "line 2");
    CHECK(ReadFileOrEmpty(exported) == history);
    CHECK(RunPike({"session", "import", exported}, env).exit_code != 0);
    CHECK(RunPike({"session", "export", "damaged", exported}, env).exit_code !=
          0);
  }
  CHECK(ReadFileOrEmpty(path) == history);
}

TEST_CASE("Session identity: a damaged header cannot free a saved ID") {
  TempDir dir;
  const std::vector<std::string> env{"PIKE_PROVIDER=mock",
                                     "PIKE_MOCK_SSE=" + HelloFixturePath(),
                                     "PIKE_SESSION_DIR=" + dir.Path()};
  const std::vector<std::string> args{"-p", "--session-id", "saved", "hello"};
  REQUIRE(RunPike(args, env).exit_code == 0);
  const auto saved =
      pike::session::FindSessionByExactId("saved", {}, dir.Path());
  REQUIRE(saved.has_value());
  REQUIRE(saved->has_value());
  WriteFile(**saved, "broken header\n");
  const auto result = RunPike(args, env);
  CHECK(result.exit_code != 0);
  CheckHas(result.stderr_text, "line 1");
  CHECK(ReadFileOrEmpty(**saved) == "broken header\n");
}

TEST_CASE(
    "Session identity: a failed encoding leaves the committed prefix intact") {
  TempDir dir;
  const std::vector<std::string> env{"PIKE_PROVIDER=mock",
                                     "PIKE_MOCK_SSE=" + HelloFixturePath(),
                                     "PIKE_SESSION_DIR=" + dir.Path()};
  REQUIRE(RunPike({"-p", "--session-id", "saved", "hello"}, env).exit_code ==
          0);
  const auto saved =
      pike::session::FindSessionByExactId("saved", {}, dir.Path());
  REQUIRE(saved.has_value());
  REQUIRE(saved->has_value());
  const auto prefix = ReadFileOrEmpty(**saved);
  const auto result = RunPike({"-p", "--session", "saved", "bad\xff"}, env);
  CHECK(result.exit_code != 0);
  CHECK(ReadFileOrEmpty(**saved) == prefix);
  CHECK(RunPike({"-p", "--session", "saved", "again"}, env).exit_code == 0);
}

TEST_CASE(
    "Session identity: unreadable files are visible beside healthy histories") {
  TempDir dir;
  const std::vector<std::string> env{"PIKE_PROVIDER=mock",
                                     "PIKE_MOCK_SSE=" + HelloFixturePath(),
                                     "PIKE_SESSION_DIR=" + dir.Path()};
  REQUIRE(
      RunPike({"-p", "--session-id", "healthy", "find me"}, env).exit_code ==
      0);
  WriteFile(dir.Path() + "/bad-header.jsonl", "not a session\n");
  const auto list = RunPike({"session", "list", "--all"}, env);
  CHECK(list.exit_code == 0);
  CheckHas(list.stdout_text, "healthy");
  CheckHas(list.stderr_text, "bad-header.jsonl");
  CheckHas(list.stderr_text, "line 1");
  const auto search = RunPike({"session", "search", "find me", "--all"}, env);
  CHECK(search.exit_code == 0);
  CheckHas(search.stdout_text, "healthy");
  CheckHas(search.stderr_text, "bad-header.jsonl");
}
}  // namespace
