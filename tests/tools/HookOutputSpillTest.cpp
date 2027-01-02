#include "TestUtils.hpp"
#include "pike/support/Utf8.hpp"
#include "pike/tools/HookOutputSpill.hpp"

#include <doctest/doctest.h>

#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace hook_spill_test {

using pike::test::TempDir;
using pike::tools::BudgetHookAdditionalContext;
using pike::tools::HookOutputSpillContext;
using pike::tools::WrapHookContextBlock;

bool IsValidUtf8(std::string_view text) {
  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t prev = pos;
    char32_t cp = 0;
    if (!pike::utf8::DecodeNext(text, pos, cp) || pos <= prev) return false;
    // Our inputs are valid UTF-8, so slicing must never manufacture U+FFFD.
    if (cp == 0xFFFDU) return false;
  }
  return true;
}

std::vector<std::string> RegularFilesIn(const std::string& dir) {
  std::vector<std::string> files;
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec) || ec) return files;
  std::filesystem::directory_iterator it(std::filesystem::path{dir}, ec);
  const std::filesystem::directory_iterator end;
  for (; !ec && it != end; it.increment(ec)) {
    std::error_code ftype_ec;
    if (it->is_regular_file(ftype_ec) && !ftype_ec) {
      files.push_back(it->path().generic_string());
    }
  }
  return files;
}

std::string MakeLargeContext() {
  std::string text = "HEAD_MARKER_BEGIN\n";
  for (int i = 0; i < 800; ++i) {
    text += "line ";
    text += std::to_string(i);
    text += ": diagnostic detail payload abcdefghijklmnopqrstuvwxyz\n";
  }
  text += "\nTAIL_MARKER_END";
  return text;
}

}  // namespace hook_spill_test

TEST_CASE(
    "HookOutputSpill: within-budget text and limit 0 pass through without "
    "writing spill files") {
  using namespace hook_spill_test;
  TempDir dir;
  HookOutputSpillContext ctx{};
  ctx.artifacts_dir = dir.Path() + "/artifacts";
  ctx.cwd = dir.Path();
  ctx.session_id = "sess-spill-passthrough";
  ctx.label = "guard-hook";

  const std::string small(200, 'x');
  CHECK(BudgetHookAdditionalContext(small, 2500, ctx) == small);

  const std::string large = MakeLargeContext();
  REQUIRE(large.size() > 20000U);
  CHECK(BudgetHookAdditionalContext(large, 0, ctx) == large);

  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(ctx.artifacts_dir, ec));
}

TEST_CASE(
    "HookOutputSpill: oversized context writes verbatim recovery file and "
    "budgeted head/tail preview") {
  using namespace hook_spill_test;
  TempDir dir;
  HookOutputSpillContext ctx{};
  ctx.artifacts_dir = dir.Path() + "/artifacts";
  ctx.cwd = dir.Path();
  ctx.session_id = "sess-spill-large";
  ctx.label = "bash/hook_7";

  const std::string text = MakeLargeContext();
  const std::uint64_t limit = 100;
  const std::string preview = BudgetHookAdditionalContext(text, limit, ctx);

  CAPTURE(preview);
  CHECK(preview != text);
  CHECK(preview.size() < text.size() / 4U);
  CHECK(preview.size() <= limit * 4U);
  CHECK((preview.size() + 3U) / 4U <= limit);
  CHECK(preview.find("HEAD_MARKER_BEGIN") != std::string::npos);
  CHECK(preview.find("TAIL_MARKER_END") != std::string::npos);
  CHECK(preview.find("truncated") != std::string::npos);
  CHECK(IsValidUtf8(preview));

  const std::string expected_dir = ctx.artifacts_dir + "/sess-spill-large";
  const auto files = RegularFilesIn(expected_dir);
  REQUIRE(files.size() == 1U);
  CHECK(preview.find(files[0]) != std::string::npos);
  CHECK(pike::test::ReadFile(files[0]) == text);

  // A second oversized context must get a distinct file and never overwrite
  // the first recovery file referenced earlier in the transcript.
  const std::string text2 = std::string{"SECOND_HEAD\n"} + MakeLargeContext();
  const std::string preview2 = BudgetHookAdditionalContext(text2, limit, ctx);
  const auto files_after = RegularFilesIn(expected_dir);
  REQUIRE(files_after.size() == 2U);
  CHECK(pike::test::ReadFile(files[0]) == text);
  bool found_second = false;
  for (const auto& f : files_after) {
    if (pike::test::ReadFileOrEmpty(f) == text2) {
      found_second = true;
      CHECK(preview2.find(f) != std::string::npos);
    }
  }
  CHECK(found_second);
}

TEST_CASE(
    "HookOutputSpill: multibyte UTF-8 stays codepoint-aligned and inside "
    "token budget") {
  using namespace hook_spill_test;
  TempDir dir;
  HookOutputSpillContext ctx{};
  ctx.artifacts_dir = dir.Path() + "/artifacts";
  ctx.cwd = dir.Path();
  ctx.session_id = "sess-utf8";
  ctx.label = "utf8-hook";

  std::string text = "HEAD_起点\n";
  for (int i = 0; i < 600; ++i) {
    text += "中文字符诊断输出🚀";
  }
  text += "\nTAIL_终点";

  const std::uint64_t limit = 80;
  const std::string preview = BudgetHookAdditionalContext(text, limit, ctx);
  CAPTURE(preview);
  CHECK(preview != text);
  CHECK(preview.size() <= limit * 4U);
  CHECK((preview.size() + 3U) / 4U <= limit);
  CHECK(IsValidUtf8(preview));
  CHECK(preview.find("HEAD_起点") != std::string::npos);
  CHECK(preview.find("TAIL_终点") != std::string::npos);

  const auto files = RegularFilesIn(ctx.artifacts_dir + "/sess-utf8");
  REQUIRE(files.size() == 1U);
  CHECK(pike::test::ReadFile(files[0]) == text);
}

TEST_CASE(
    "HookOutputSpill: tiny budgets and unwritable spill dirs stay bounded "
    "and never throw") {
  using namespace hook_spill_test;
  TempDir dir;
  HookOutputSpillContext ctx{};
  ctx.cwd = dir.Path();
  ctx.session_id = "sess-tiny";
  ctx.label = "tiny";

  const std::string text = MakeLargeContext();
  for (const std::uint64_t tiny : {std::uint64_t{1}, std::uint64_t{2},
                                   std::uint64_t{4}, std::uint64_t{8}}) {
    const std::string out = BudgetHookAdditionalContext(text, tiny, ctx);
    CHECK(out.size() <= tiny * 4U);
  }

  // Force IO failure: place a regular file where a parent directory is needed.
  const std::string blocking_file = dir.Path() + "/not_a_dir";
  pike::test::WriteFile(blocking_file, "plain file");
  ctx.artifacts_dir = blocking_file + "/nested/artifacts";
  const std::uint64_t limit = 100;
  const std::string fallback = BudgetHookAdditionalContext(text, limit, ctx);
  CAPTURE(fallback);
  CHECK(fallback != text);
  CHECK(fallback.size() <= limit * 4U);
  CHECK(fallback.find("could not be persisted") != std::string::npos);
}

TEST_CASE("HookOutputSpill: WrapHookContextBlock exact boundary tags") {
  using namespace hook_spill_test;
  CHECK(WrapHookContextBlock("line one\nline two") ==
        "<hook_context>\nline one\nline two\n</hook_context>");
  CHECK(WrapHookContextBlock("").empty());
}
