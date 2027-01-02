#include "PropertyTest.hpp"
#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include <unistd.h>

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace {

using pike::test::ToolHarness;

TEST_CASE("Native search preserves a match across chunks of a physical line") {
  ToolHarness h;
  constexpr std::size_t boundary = 4U * 1024U * 1024U + 256U * 1024U;
  h.Write("long.txt", std::string(boundary - 3U, 'x') + "needle\n");
  const auto result =
      h.Call("grep", R"({"pattern":"needle","path":"long.txt"})");
  REQUIRE(result.success);
  CHECK(result.content.find("long.txt:1:") != std::string::npos);
  CHECK(result.content.find("needle") != std::string::npos);
}

TEST_CASE("Native search centers a UTF-8 excerpt on the first hit") {
  ToolHarness h;
  std::string padding;
  for (int i = 0; i < 600; ++i) padding += "漢";
  h.Write("line", padding + "needle" + padding + "needle\n");
  const auto result = h.Call("grep", R"({"pattern":"nee[d]le"})");
  REQUIRE(result.success);
  CHECK(result.content.find("needle") != std::string::npos);
  CHECK(result.content.find("truncated") != std::string::npos);
  const auto detail = h.Code(R"(
    const r = await tools.grep({pattern: 'nee[d]le', structured: true});
    const m = r.matches[0];
    return [m.byte_offset, m.excerpt_clipped, m.partial_match, m.text.indexOf('needle'),
            m.text.lastIndexOf('needle')].join(':');
  )");
  REQUIRE(detail.success);
  CHECK(detail.content.ends_with("1800:true:false:250:250"));
}

TEST_CASE("Native search marks an excerpt that can only show part of a hit") {
  ToolHarness h;
  h.Write("line", std::string(600U, 'a') + "\n");
  const auto result = h.Call("grep", R"({"pattern":"a+"})");
  REQUIRE(result.success);
  CHECK(result.content.find("partial match") != std::string::npos);
}

TEST_CASE("Native search never emits a probe after four matches") {
  ToolHarness h;
  h.Write("a", "hit\nhit\nhit\nhit\n");
  h.Write("b", "hit\n");
  const auto result = h.Call("grep", R"({"pattern":"hit","limit":4})");
  REQUIRE(result.success);
  CHECK(result.content.find("b:1:") == std::string::npos);
  CHECK(result.content.find("limit reached") != std::string::npos);
  const auto structured = h.Code(R"(
    const r = await tools.grep({pattern: 'hit', limit: 4, structured: true});
    return [r.total_matches, r.matches.map(m => m.path).join(''), r.truncated].join(':');
  )");
  REQUIRE(structured.success);
  CHECK(structured.content.ends_with("4:aaaa:true"));
}

TEST_CASE("Native search agrees with a serial model of physical lines") {
  using namespace pike::test::property;
  pike::EventLoop loop;
  auto pool = pike::OffloadPool::Create(loop, 4);
  REQUIRE(pool.has_value());
  pike::test::TempDir workspace;
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path(), .offload_pool = pool->get()}};
  const Property<unsigned> model{
      .generate = [](Rng& rng) { return rng.Below(6); },
      .run =
          [&](const std::vector<unsigned>& rows) -> std::optional<std::string> {
        std::string expected;
        unsigned hits = 0;
        for (const std::string path : {"a.txt", "b.txt", "c.txt"}) {
          std::string file;
          std::vector<std::string> lines;
          for (unsigned row : rows) {
            if (row % 3U != static_cast<unsigned>(path[0] - 'a')) continue;
            lines.emplace_back(row < 3U ? "context: value" : "hit hit");
            file += lines.back() + "\n";
          }
          std::vector<bool> visible(lines.size());
          std::vector<bool> matching(lines.size());
          for (std::size_t i = 0; i < lines.size(); ++i) {
            if (lines[i].find("hit") == std::string::npos || ++hits > 4U)
              continue;
            matching[i] = true;
            visible[i] = true;
            if (i > 0U) visible[i - 1U] = true;
            if (i + 1U < lines.size()) visible[i + 1U] = true;
          }
          for (std::size_t i = 0; i < lines.size(); ++i) {
            if (!visible[i] || (!matching[i] && lines[i] == "hit hit"))
              continue;
            if (!expected.empty()) expected += '\n';
            const char sep = matching[i] ? ':' : '-';
            expected +=
                path + sep + std::to_string(i + 1U) + sep + " " + lines[i];
          }
          pike::test::WriteFile(workspace.Path() + "/" + path, file);
        }
        const std::vector<pike::tools::ToolCallRequest> calls{
            {.id = "search",
             .name = "grep",
             .arguments = R"({"pattern":"hit","limit":4,"context":1})"}};
        const auto outcomes =
            pike::test::ExecuteBatchSync(loop, pipeline, calls);
        if (outcomes.size() != 1U) return "missing search result";
        const auto& result = outcomes.front();
        if (!result.success) return result.error.message;
        if (hits == 0U) expected = "No matches found";
        if (hits > 4U) {
          if (result.content.find("limit reached") == std::string::npos)
            return "missing probe notice";
          expected += "\n\n";
          if (result.content.substr(0, result.content.find('[')) == expected)
            return std::nullopt;
        } else if (result.content == expected) {
          return std::nullopt;
        }
        return "expected " + expected + " but got " + result.content;
      },
      .print = [](unsigned row) { return std::to_string(row); },
  };
  Check(model);
  CheckExhaustive(model, {0U, 3U, 4U}, {.depth = 3});
}

TEST_CASE("Native search rejects more than 32 brace alternatives") {
  ToolHarness h;
  h.Write("a", "hit\n");
  const auto exact =
      h.Call("find", R"({"pattern":"{a,b}{1,2}{3,4}{5,6,7,8}"})");
  REQUIRE(exact.success);
  const auto result =
      h.Call("find", R"({"pattern":"{a,b,c,d,e,f}{1,2,3,4,5,6}"})");
  CHECK_FALSE(result.success);
  CHECK(result.error.message.find("32") != std::string::npos);
  const auto nested =
      h.Call("grep", R"({"pattern":"hit","glob":"{a,b}{c,d}{e,f}{g,h}{i,j}"})");
  CHECK_FALSE(nested.success);
  CHECK(nested.error.message.find("four") != std::string::npos);
}

TEST_CASE("Native search supports a worktree git marker") {
  ToolHarness h;
  h.Write(".git", "gitdir: ../repo/.git/worktrees/sub\n");
  h.Write("a", "hit\n");
  const auto result = h.Call("grep", R"({"pattern":"hit"})");
  REQUIRE(result.success);
  CHECK(result.content == "a:1: hit");
}

TEST_CASE("Native search reports oversized ignore sources") {
  ToolHarness h;
  h.Write(".gitignore", "#" + std::string(256U * 1024U - 1U, 'x'));
  REQUIRE(h.Call("find", R"({"pattern":"*.txt"})").success);
  h.Write(".gitignore", "#" + std::string(256U * 1024U, 'x'));
  const auto result = h.Call("grep", R"({"pattern":"absent"})");
  CHECK_FALSE(result.success);
  CHECK(result.error.message.find(".gitignore") != std::string::npos);
}

TEST_CASE(
    "Native search fails an unreadable ignore scope before reporting absence") {
  ToolHarness h;
  h.Write("sub/a", "hit\n");
  std::filesystem::create_symlink("missing", h.Path("sub/.fdignore"));
  const auto find = h.Call("find", R"({"pattern":"*.txt"})");
  CHECK_FALSE(find.success);
  CHECK(find.error.message.find(".fdignore") != std::string::npos);
  std::string rules;
  for (unsigned i = 0; i < 16385U; ++i) rules += "x\n";
  h.Write(".rgignore", rules);
  const auto grep = h.Call("grep", R"({"pattern":"absent"})");
  CHECK_FALSE(grep.success);
  CHECK(grep.error.message.find("16384") != std::string::npos);
}

TEST_CASE("Native search reports incomplete listings") {
  ToolHarness h{{.selection = {.cli_tools = std::vector<std::string>{"+ls"}}}};
  std::filesystem::create_symlink("missing", h.Path("broken"));
  const auto result = h.Call("ls", "{}");
  CHECK_FALSE(result.success);
  CHECK(result.error.message.find("broken") != std::string::npos);
}

TEST_CASE(
    "Native search proves directory completeness before returning a prefix") {
  ToolHarness h{{.selection = {.cli_tools = std::vector<std::string>{"+ls"}}}};
  h.Write("seed", "");
  const std::string seed = h.Path("seed");
  for (unsigned i = 1; i < 65536U; ++i) {
    REQUIRE(::link(seed.c_str(), h.Path(std::to_string(i)).c_str()) == 0);
  }
  const auto exact = h.Call("ls", R"({"limit":1})");
  REQUIRE(exact.success);
  CHECK(exact.content.starts_with("1\n"));
  h.Write("overflow", "");
  for (const auto& result :
       {h.Call("ls", R"({"limit":1})"), h.Read(R"({"path":"."})"),
        h.Call("find", R"({"pattern":"*.txt"})")}) {
    CHECK_FALSE(result.success);
    CHECK(result.error.message.find("65536") != std::string::npos);
  }
}

TEST_CASE("Native search reports inspection limits separately from absence") {
  ToolHarness h;
  h.Write("line", std::string(8U * 1024U * 1024U, 'x'));
  const auto exact = h.Call("grep", R"({"pattern":"none"})");
  REQUIRE(exact.success);
  CHECK(exact.content == "No matches found");
  h.Write("line", std::string(8U * 1024U * 1024U + 1U, 'x'));
  const auto incomplete = h.Call("grep", R"({"pattern":"none"})");
  CHECK_FALSE(incomplete.success);
  CHECK(incomplete.error.message.find("8 MiB") != std::string::npos);
}

TEST_CASE("Native search uses byte order before applying a result limit") {
  ToolHarness h{{.selection = {.cli_tools = std::vector<std::string>{"+ls"}}}};
  h.Write("a/first", "hit\n");
  h.Write("a.txt", "hit\n");
  h.Write("Z", "hit\n");
  const auto grep = h.Call("grep", R"({"pattern":"hit","limit":2})");
  REQUIRE(grep.success);
  CHECK(grep.content.starts_with("Z:1: hit\na.txt:1: hit\n"));
  const auto find = h.Call("find", R"({"pattern":"*","limit":2})");
  REQUIRE(find.success);
  CHECK(find.content.starts_with("Z\na\n"));
  const auto ls = h.Call("ls", "{}");
  REQUIRE(ls.success);
  CHECK(ls.content == "Z\na/\na.txt");
}

TEST_CASE("Native search rejects invalid numeric options") {
  ToolHarness h;
  for (const auto* args :
       {R"({"pattern":"x","limit":0})", R"({"pattern":"x","limit":1001})",
        R"({"pattern":"x","limit":1.5})", R"({"pattern":"x","context":33})"}) {
    CHECK_FALSE(h.Call("grep", args).success);
  }
}

}  // namespace
