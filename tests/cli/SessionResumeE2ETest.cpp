#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "pike/support/Json.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using pike::test::CheckHas;
using pike::test::HelloFixturePath;
using pike::test::ParseJson;
using pike::test::ReadFileOrEmpty;
using pike::test::ReadJsonFile;
using pike::test::RequireArray;
using pike::test::RunPike;
using pike::test::TempDir;
using pike::test::TempSessionDir;

std::vector<std::string> MockEnv(const std::string& sdir,
                                 const std::string& cap) {
  return {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
          "PIKE_SESSION_DIR=" + sdir, "PIKE_MOCK_CAPTURE_DIR=" + cap};
}

struct ListedSession {
  std::string id;
  std::size_t messages{};
};

std::vector<ListedSession> ListSessions(const std::string& sdir) {
  const auto r = RunPike({"session", "list", "--all", "--session-dir", sdir},
                         {"PIKE_PROVIDER=mock"});
  REQUIRE(r.exit_code == 0);
  CHECK(r.stderr_text.empty());
  std::istringstream ss{r.stdout_text};
  std::vector<ListedSession> out;
  for (std::string line; std::getline(ss, line);) {
    std::istringstream row{line};
    ListedSession s;
    if (row >> s.id >> s.messages) out.push_back(std::move(s));
  }
  return out;
}

void ExportSessionCli(const std::string& id, const std::string& out,
                      const std::string& sdir) {
  const auto r = RunPike({"session", "export", id, out, "--session-dir", sdir},
                         {"PIKE_PROVIDER=mock"});
  REQUIRE(r.exit_code == 0);
  CHECK(r.stderr_text.empty());
  std::error_code ec;
  CHECK(std::filesystem::is_regular_file(out, ec));
}

pike::json::Value RequireRequestMessages(const std::string& cap,
                                         std::size_t n) {
  auto req = ReadJsonFile(cap + "/request-0.json");
  REQUIRE(req.has_value());
  (void)RequireArray(*req, "messages", n);
  return std::move(*req);
}

}  // namespace

TEST_CASE("Session E2E: list, search, resume, export, import, delete, fork") {
  SUBCASE(
      "named session: list, search, resume/continue, export/import/delete") {
    TempSessionDir sdir;
    TempDir cap1;
    const auto first = RunPike({"-p", "-n", "my named session", "first prompt"},
                               MockEnv(sdir.path(), cap1.Path()));
    REQUIRE(first.exit_code == 0);
    CHECK(first.stdout_text == "Hello, world \xf0\x9f\x8e\x89\n");
    CHECK(first.stderr_text.empty());
    const auto listed = ListSessions(sdir.path());
    REQUIRE(listed.size() == 1);
    const auto& [sid, mcnt] = listed[0];
    CHECK(mcnt == 2);

    const auto l =
        RunPike({"session", "list", "--all", "--session-dir", sdir.path()},
                {"PIKE_PROVIDER=mock"});
    CHECK(l.exit_code == 0);
    CheckHas(l.stdout_text, "my named session");
    const auto srch = RunPike({"session", "search", "first prompt", "--all",
                               "--session-dir", sdir.path()},
                              {"PIKE_PROVIDER=mock"});
    CHECK(srch.exit_code == 0);
    CheckHas(srch.stdout_text, sid);

    // Export, import into another dir & delete, then open exported directly.
    TempDir edir, ecap;
    TempSessionDir dst;
    const std::string exported = edir.Path() + "/exported.jsonl";
    ExportSessionCli(sid, exported, sdir.path());
    CHECK(ListSessions(dst.path()).empty());
    const auto imp =
        RunPike({"session", "import", exported, "--session-dir", dst.path()},
                {"PIKE_PROVIDER=mock"});
    REQUIRE(imp.exit_code == 0);
    CHECK(imp.stderr_text.empty());
    const auto imps = ListSessions(dst.path());
    REQUIRE(imps.size() == 1);
    CHECK(imps[0].id == sid);
    CHECK(imps[0].messages == mcnt);
    const auto del =
        RunPike({"session", "delete", sid, "--session-dir", dst.path()},
                {"PIKE_PROVIDER=mock"});
    REQUIRE(del.exit_code == 0);
    CHECK(del.stderr_text.empty());
    CHECK(ListSessions(dst.path()).empty());
    CHECK(ListSessions(sdir.path()).size() == 1);

    const auto opened = RunPike({"-p", "--session", exported, "after export"},
                                MockEnv(dst.path(), ecap.Path()));
    REQUIRE(opened.exit_code == 0);
    CHECK(opened.stderr_text.empty());
    const auto ereq = RequireRequestMessages(ecap.Path(), 3);
    CHECK(RequireArray(ereq, "messages")[0].GetString("content") ==
          "first prompt");
    CHECK(RequireArray(ereq, "messages")[2].GetString("content") ==
          "after export");

    // Resume by ID prefix and continue (-c).
    TempDir rcap, ccap;
    const auto res =
        RunPike({"-p", "--session", sid.substr(0, 8), "second prompt"},
                MockEnv(sdir.path(), rcap.Path()));
    REQUIRE(res.exit_code == 0);
    CHECK(res.stdout_text == first.stdout_text);
    CHECK(res.stderr_text.empty());
    const auto rreq = RequireRequestMessages(rcap.Path(), 3);
    const auto& rm = RequireArray(rreq, "messages");
    CHECK(rm[0].GetString("role") == "user");
    CHECK(rm[0].GetString("content") == "first prompt");
    CHECK(rm[1].GetString("role") == "assistant");
    CHECK(std::string{*rm[1].GetString("content")} + "\n" == first.stdout_text);
    CHECK(rm[2].GetString("role") == "user");
    CHECK(rm[2].GetString("content") == "second prompt");

    const auto cont = RunPike({"-p", "-c", "third prompt"},
                              MockEnv(sdir.path(), ccap.Path()));
    REQUIRE(cont.exit_code == 0);
    CHECK(cont.stderr_text.empty());
    const auto creq = RequireRequestMessages(ccap.Path(), 5);
    const auto& cm = RequireArray(creq, "messages");
    CHECK(cm[0].GetString("content") == "first prompt");
    CHECK(cm[2].GetString("content") == "second prompt");
    CHECK(cm[4].GetString("content") == "third prompt");
  }

  SUBCASE("--fork links parent_session and leaves source untouched") {
    TempSessionDir temp;
    TempDir cap1, capf, edir, capp;
    REQUIRE(RunPike({"-p", "origin prompt"}, MockEnv(temp.path(), cap1.Path()))
                .exit_code == 0);
    const auto before = ListSessions(temp.path());
    REQUIRE(before.size() == 1);
    const auto& [oid, ocnt] = before[0];

    const auto fk = RunPike({"-p", "--fork", oid, "forked prompt"},
                            MockEnv(temp.path(), capf.Path()));
    CHECK(fk.exit_code == 0);
    CHECK(fk.stderr_text.empty());
    const auto freq = RequireRequestMessages(capf.Path(), 3);
    const auto& fm = RequireArray(freq, "messages");
    CHECK(fm[0].GetString("content") == "origin prompt");
    CHECK(fm[1].GetString("role") == "assistant");
    CHECK(fm[2].GetString("content") == "forked prompt");

    const auto ls = ListSessions(temp.path());
    REQUIRE(ls.size() == 2);
    const auto src = std::ranges::find(ls, oid, &ListedSession::id);
    REQUIRE(src != ls.end());
    CHECK(src->messages == ocnt);
    const auto br =
        std::ranges::find_if(ls, [&](const auto& r) { return r.id != oid; });
    REQUIRE(br != ls.end());
    CHECK(br->messages == ocnt + 2);

    const std::string exported = edir.Path() + "/fork.jsonl";
    ExportSessionCli(br->id, exported, temp.path());
    std::istringstream file{ReadFileOrEmpty(exported)};
    std::string line;
    REQUIRE(static_cast<bool>(std::getline(file, line)));
    const auto hdr = ParseJson(line);
    const auto psv = hdr.GetString("parent_session");
    REQUIRE(psv.has_value());
    const auto res =
        RunPike({"-p", "--session", std::string{*psv}, "resume origin"},
                MockEnv(temp.path(), capp.Path()));
    REQUIRE(res.exit_code == 0);
    CHECK(res.stderr_text.empty());
    const auto oreq = RequireRequestMessages(capp.Path(), 3);
    CHECK(RequireArray(oreq, "messages")[0].GetString("content") ==
          "origin prompt");
    CHECK(RequireArray(oreq, "messages")[2].GetString("content") ==
          "resume origin");
  }

  SUBCASE(
      "--no-session, --session-id reuse, invalid flags, and early failure") {
    TempSessionDir temp;
    TempDir cap;
    const std::vector<std::string> base{"PIKE_PROVIDER=mock",
                                        "PIKE_MOCK_SSE=" + HelloFixturePath()};
    std::error_code ec;
    CHECK(RunPike(
              {"-p", "--no-session", "--session-dir", temp.path(), "ephemeral"},
              base)
              .exit_code == 0);
    CHECK_FALSE(std::filesystem::exists(temp.path(), ec));

    // Early failed run leaves no empty session listed.
    const auto failed =
        RunPike({"-p", "aborted prompt"},
                {"PIKE_PROVIDER=mock", "PIKE_SESSION_DIR=" + temp.path(),
                 "PIKE_MOCK_ERROR=RateLimited:mock aborted before any record",
                 "PIKE_RECOVERY_MAX_RETRIES=0"});
    CHECK(failed.exit_code == 1);
    CheckHas(failed.stderr_text, "Error[RateLimited]");
    CHECK(ListSessions(temp.path()).empty());

    // Invalid/conflicting session flags exit 2 without creating sessions.
    const std::vector<std::string> env{"PIKE_PROVIDER=mock",
                                       "PIKE_SESSION_DIR=" + temp.path()};
    for (const auto& args : std::vector<std::vector<std::string>>{
             {"-p", "--session", "s-missing", "hello"},
             {"-p", "--fork", "s-1", "--continue", "hello"},
             {"-p", "--session-id", "id1", "--session", "s-1", "hello"},
             {"-p", "--session-id", "../escape", "hello"},
             {"--resume"}}) {
      CAPTURE(args);
      const auto r = RunPike(args, env);
      CHECK(r.exit_code == 2);
      CHECK(r.stdout_text.empty());
      CHECK_FALSE(r.stderr_text.empty());
    }
    CHECK(ListSessions(temp.path()).empty());

    // Explicit --session-id creates and reuses session.
    CHECK(RunPike({"-p", "--session-id", "my-custom.id_1", "--session-dir",
                   temp.path(), "first"},
                  base)
              .exit_code == 0);
    CHECK(RunPike({"-p", "--session-id", "my-custom.id_1", "--session-dir",
                   temp.path(), "second"},
                  {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
                   "PIKE_MOCK_CAPTURE_DIR=" + cap.Path()})
              .exit_code == 0);
    const auto req = RequireRequestMessages(cap.Path(), 3);
    CHECK(RequireArray(req, "messages")[0].GetString("content") == "first");
    CHECK(RequireArray(req, "messages")[2].GetString("content") == "second");
    const auto ls = ListSessions(temp.path());
    REQUIRE(ls.size() == 1);
    CHECK(ls[0].id == "my-custom.id_1");
  }
}
