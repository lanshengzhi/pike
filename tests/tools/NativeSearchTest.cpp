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
  constexpr std::size_t kBoundary =
      std::size_t{4} * 1024U * 1024U + std::size_t{256} * 1024U;
  h.Write("long.txt", std::string(kBoundary - 3U, 'x') + "needle\n");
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

std::string ExpectedLines(const std::vector<std::string>& lines,
                          std::string_view path, unsigned& hits) {
  std::string expected;
  std::vector<bool> visible(lines.size());
  std::vector<bool> matching(lines.size());
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (lines[i].find("hit") == std::string::npos || ++hits > 4U) continue;
    matching[i] = true;
    visible[i] = true;
    if (i > 0U) visible[i - 1U] = true;
    if (i + 1U < lines.size()) visible[i + 1U] = true;
  }
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (!visible[i] || (!matching[i] && lines[i] == "hit hit")) continue;
    const char sep = matching[i] ? ':' : '-';
    expected += std::string{path} + sep + std::to_string(i + 1U) + sep + " " +
                lines[i] + "\n";
  }
  return expected;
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
          expected += ExpectedLines(lines, path, hits);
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
        if (!expected.empty()) expected.pop_back();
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
}

TEST_CASE("Native search rejects more than four brace expansion levels") {
  ToolHarness h;
  const auto nested =
      h.Call("grep", R"({"pattern":"hit","glob":"{a,b}{c,d}{e,f}{g,h}{i,j}"})");
  CHECK_FALSE(nested.success);
  CHECK(nested.error.code == pike::ErrorCode::kToolValidationFailed);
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
  h.Write(".gitignore", "#" + std::string(std::size_t{256} * 1024U, 'x'));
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
}

TEST_CASE("Native search reports too many ignore rules") {
  ToolHarness h;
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
  const auto seed = h.Path("seed");
  for (unsigned i = 1; i < 65536U; ++i) {
    if (i == 32768U) {
      h.Write("second", "");
      continue;
    }
    const auto& source = i < 32768U ? seed : h.Path("second");
    REQUIRE(::link(source.c_str(), h.Path(std::to_string(i)).c_str()) == 0);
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

TEST_CASE("Native search retains matching symlink names") {
  ToolHarness h;
  h.Write("real.txt", "hit\n");
  std::filesystem::create_symlink("real.txt", h.Path("alias.txt"));
  const auto find = h.Call("find", R"({"pattern":"alias.txt"})");
  REQUIRE(find.success);
  CHECK(find.content == "alias.txt");
  const auto grep = h.Call("grep", R"({"path":"alias.txt","pattern":"hit"})");
  REQUIRE(grep.success);
  CHECK(grep.content.find("hit") != std::string::npos);
}

TEST_CASE("Native search reports a broken ancestor ignore file") {
  ToolHarness h;
  h.Write("sub/file", "hit\n");
  std::filesystem::create_symlink("missing", h.Path(".gitignore"));
  const auto result = h.Call("grep", R"({"pattern":"absent","path":"sub"})");
  CHECK_FALSE(result.success);
  CHECK(result.error.message.find(".gitignore") != std::string::npos);
}

TEST_CASE("Native search counts scanned bytes for binary probes") {
  ToolHarness h;
  h.Write("a.bin", std::string(1U, '\0'));
  std::filesystem::resize_file(h.Path("a.bin"),
                               std::size_t{256} * 1024U * 1024U);
  h.Write("z.txt", "hit\n");
  const auto result = h.Call("grep", R"({"pattern":"hit"})");
  REQUIRE(result.success);
  CHECK(result.content == "z.txt:1: hit");
}

TEST_CASE("Native search rejects a cross-line pattern") {
  ToolHarness h;
  h.Write("a", "foo\nbar\n");
  const auto result = h.Call("grep", R"({"pattern":"foo\\nbar"})");
  CHECK_FALSE(result.success);
  CHECK(result.error.message.find("bash") != std::string::npos);
}

TEST_CASE("Native search preserves requested context after a hidden probe") {
  ToolHarness h;
  h.Write("a", "hit\nhit\ntail\n");
  const auto result =
      h.Call("grep", R"({"pattern":"hit","limit":1,"context":2})");
  REQUIRE(result.success);
  CHECK(result.content.starts_with("a:1: hit\na-3- tail\n"));
}

TEST_CASE("Native search counts a CRLF terminator outside the payload limit") {
  ToolHarness h;
  h.Write("a", std::string(8U * 1024U * 1024U - 3U, 'x') + "hit\r\n");
  const auto result = h.Call("grep", R"({"pattern":"hit"})");
  REQUIRE(result.success);
  CHECK(result.content.find("hit") != std::string::npos);
}

TEST_CASE("Native search distinguishes regex exhaustion from absence") {
  ToolHarness h;
  h.Write("a", std::string(64U, 'a') + "!\n");
  const auto result = h.Call("grep", R"json({"pattern":"^(a+)+$"})json");
  CHECK_FALSE(result.success);
  CHECK(result.error.message.find("regex") != std::string::npos);
}

TEST_CASE("Native search reports inspection limits separately from absence") {
  ToolHarness h;
  h.Write("line", std::string(std::size_t{8} * 1024U * 1024U, 'x'));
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

TEST_CASE("Native search reports incomplete file and aggregate scans") {
  ToolHarness h;
  const std::string line = std::string(4U * 1024U * 1024U - 1U, 'x') + "\n";
  std::string file;
  for (int i = 0; i < 16; ++i) file += line;
  SUBCASE("file above 64 MiB") {
    h.Write("a", file + "x");
    const auto result = h.Call("grep", R"({"pattern":"absent"})");
    CHECK_FALSE(result.success);
    CHECK(result.error.message.find("64 MiB") != std::string::npos);
  }
  SUBCASE("search above 256 MiB") {
    h.Write("a", file);
    for (const char* path : {"b", "c", "d"}) {
      std::filesystem::create_hard_link(h.Path("a"), h.Path(path));
    }
    h.Write("e", "x");
    const auto result = h.Call("grep", R"({"pattern":"absent"})");
    CHECK_FALSE(result.success);
    CHECK(result.error.message.find("256 MiB") != std::string::npos);
  }
}

TEST_CASE("Native search reports the aggregate ignore source limit") {
  ToolHarness h;
  const std::string source = "#" + std::string(256U * 1024U - 1U, 'x');
  for (unsigned i = 0; i < 17U; ++i) {
    h.Write(std::to_string(i) + "/.ignore", source);
  }
  const auto result = h.Call("find", R"({"pattern":"*.txt"})");
  CHECK_FALSE(result.success);
  CHECK(result.error.message.find("4 MiB") != std::string::npos);
}

TEST_CASE("Native search reports an incomplete tree at excessive depth") {
  ToolHarness h;
  std::string path;
  for (int i = 0; i < 129; ++i) path += "d/";
  h.Write(path + "leaf", "hit\n");
  const auto result = h.Call("grep", R"({"pattern":"hit"})");
  CHECK_FALSE(result.success);
  CHECK(result.error.message.find("128") != std::string::npos);
}

TEST_CASE("Native search reports incomplete traversal state") {
  ToolHarness h;
  const std::string parent(230U, 'p');
  h.Write(parent + "/seed", "");
  const auto seed = h.Path(parent + "/seed");
  for (unsigned i = 0; i < 35000U; ++i) {
    const auto name = parent + "/" + std::string(230U, 'x') + std::to_string(i);
    REQUIRE(::link(seed.c_str(), h.Path(name).c_str()) == 0);
  }
  const auto result = h.Call("find", R"({"pattern":"*.txt"})");
  CHECK_FALSE(result.success);
  CHECK(result.error.message.find("16 MiB") != std::string::npos);
}

TEST_CASE(
    "Native search reports excess tree entries across complete directories") {
  ToolHarness h;
  for (const char* dir : {"a", "b"}) {
    const auto prefix = h.Path(dir) + "/";
    h.Write(std::string{dir} + "/seed", "");
    h.Write(std::string{dir} + "/second", "");
    for (unsigned i = 0; i < 65533U; ++i) {
      const auto source = prefix + (i < 32768U ? "seed" : "second");
      REQUIRE(::link(source.c_str(), (prefix + std::to_string(i)).c_str()) ==
              0);
    }
  }
  h.Write("extra", "");
  const auto result = h.Call("find", R"({"pattern":"*.txt"})");
  CHECK_FALSE(result.success);
  CHECK(result.error.message.find("131072") != std::string::npos);
}

TEST_CASE("Native search caps limit suggestions at the accepted maximum") {
  ToolHarness h;
  std::string file;
  for (unsigned i = 0; i < 1001U; ++i) file += "hit\n";
  h.Write("a", file);
  const auto result = h.Call("grep", R"({"pattern":"hit","limit":1000})");
  REQUIRE(result.success);
  CHECK(result.content.find("1000 matches limit reached") != std::string::npos);
  CHECK(result.content.find("limit=2000") == std::string::npos);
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
