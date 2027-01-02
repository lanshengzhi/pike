#include "TestDsl.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace {

using namespace pike;
using namespace pike::test;
using namespace pike::tools;

std::string ExtractSpillPath(std::string_view text) {
  constexpr std::string_view kAnchor = "bytes omitted; full output in ";
  const std::size_t at = text.find(kAnchor);
  if (at == std::string_view::npos) return {};
  const std::size_t start = at + kAnchor.size();
  const std::size_t end = text.find(']', start);
  if (end == std::string_view::npos || end == start) return {};
  return std::string{text.substr(start, end - start)};
}

constexpr std::size_t kBigReplyBytes = 1'040'000U;

std::string MakeBigReply(std::string_view tag) {
  std::string out{"HEAD_"};
  out += tag;
  out += "_";
  out.append(kBigReplyBytes - out.size() - std::string_view{"_TAIL"}.size(),
             'x');
  out += "_TAIL";
  return out;
}

}  // namespace

TEST_CASE(
    "Codemode batch result budget spills overflow result and bounds cumulative "
    "delivery") {
  ToolHarness h{
      ToolPipeline::Config{.selection = {.implicit_activate_codemode = true}},
      true};
  const std::string reply = MakeBigReply("BIG");
  REQUIRE(reply.size() == kBigReplyBytes);
  h.Register(
      MakeStaticDynamicTool("big_ro", reply, ToolExposure::kCodemode, true));
  const auto out = h.CodeJson(R"JS(
    let fullBytes = 0;
    let omittedSummary = "";
    for (let i = 0; i < 65; ++i) {
      const r = await tools.big_ro({});
      if (typeof r === "string" && r.includes("bytes omitted; full output in ")) {
        omittedSummary = r;
      } else {
        fullBytes += r.length;
      }
    }
    return { fullBytes, omittedSummary };
  )JS");
  const std::uint64_t full_bytes = out.GetUint64("fullBytes").value_or(0U);
  const std::string summary{
      out.GetString("omittedSummary").value_or(std::string_view{})};
  CAPTURE(full_bytes);
  CAPTURE(summary);
  CHECK(full_bytes == 64U * kBigReplyBytes);
  CHECK(full_bytes <= std::uint64_t{64} * 1024U * 1024U);
  CHECK_FALSE(summary.empty());
  const std::string spill_path = ExtractSpillPath(summary);
  REQUIRE(!spill_path.empty());
  CHECK(std::filesystem::exists(spill_path));
  const std::string spilled = ReadFileOrEmpty(spill_path);
  CHECK(spilled.size() == kBigReplyBytes);
  CHECK(spilled.find("HEAD_BIG_") == 0U);
  CHECK(spilled.ends_with("_TAIL"));
}

TEST_CASE("Codemode batch result budget keeps small batches unchanged") {
  ToolHarness h{
      ToolPipeline::Config{.selection = {.implicit_activate_codemode = true}},
      true};
  h.Register(MakeStaticDynamicTool("small_ro", "SMALL_RESULT_OK",
                                   ToolExposure::kCodemode, true));
  const auto out = h.CodeJson(R"JS(
    const a = await tools.small_ro({});
    const b = await tools.small_ro({});
    return { a, b };
  )JS");
  CHECK(out.GetString("a") ==
        std::optional<std::string_view>{"SMALL_RESULT_OK"});
  CHECK(out.GetString("b") ==
        std::optional<std::string_view>{"SMALL_RESULT_OK"});
}

TEST_CASE(
    "Codemode batch result budget reports effects independently of structured "
    "delivery failure") {
  ToolHarness h{
      ToolPipeline::Config{.selection = {.implicit_activate_codemode = true}},
      true};
  const std::string reply = MakeBigReply("FILL");
  h.Register(
      MakeStaticDynamicTool("fill_ro", reply, ToolExposure::kCodemode, true));
  const auto out = h.CodeJson(R"JS(
    for (let i = 0; i < 64; ++i) {
      await tools.fill_ro({});
    }
    let caught = "";
    try {
      await tools.bash({
        command: "python3 -c \"open('effect_kept.txt','w').write('yes'); print('B' * 600000)\""
      });
    } catch (e) {
      caught = String(e && e.message ? e.message : e);
    }
    return { caught };
  )JS");
  const std::string caught{
      out.GetString("caught").value_or(std::string_view{})};
  CAPTURE(caught);
  CHECK(caught.find("bytes omitted; full output in ") != std::string::npos);
  const std::string spill_path = ExtractSpillPath(caught);
  REQUIRE(!spill_path.empty());
  CHECK(std::filesystem::exists(spill_path));
  const std::string spilled = ReadFileOrEmpty(spill_path);
  CHECK(spilled.find("\"output\"") != std::string::npos);
  CHECK(spilled.find("BBBB") != std::string::npos);
  CHECK(h.ReadDisk("effect_kept.txt") == "yes");
}
