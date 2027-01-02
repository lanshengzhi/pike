#include "TestDsl.hpp"

#include "pike/ai/ToolEffect.hpp"
#include "pike/support/Utf8.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace codemode_error_limit_test {

using namespace pike;
using namespace pike::test;
using namespace pike::tools;
using TEP = ToolErrorPresentation;

constexpr std::size_t kSpecErrorDiagnosticLimitBytes = 4U * 1024U;
constexpr std::string_view kCutNoticeMarker = "cut to fit";

bool IsStrictUtf8(std::string_view text) {
  for (std::size_t i = 0U; i < text.size();) {
    const auto b0 = static_cast<unsigned char>(text[i]);
    if (b0 < 0x80U) {
      ++i;
      continue;
    }
    const std::size_t len = pike::utf8::SequenceLength(b0);
    if (len < 2U || len > 4U || i + len > text.size()) {
      return false;
    }
    const auto* bytes = reinterpret_cast<const unsigned char*>(text.data() + i);
    if (!pike::utf8::IsValidSequence(bytes, len)) {
      return false;
    }
    i += len;
  }
  return true;
}

// Returns the rendered error diagnostic (message + stack + omission notices)
// between the "[codemode <stop> ...]" header and the following output/call
// sections, as a non-owning view so an oversized error is never copied.
std::string_view ExtractScriptDiagnostic(std::string_view content) {
  const std::size_t header_end = content.find("\n\n");
  CHECK(header_end != std::string_view::npos);
  if (header_end == std::string_view::npos) {
    return {};
  }
  const std::size_t start = header_end + 2U;
  const std::size_t exec_pos =
      content.find("\n\nExecuted nested tool calls", start);
  CHECK(exec_pos != std::string_view::npos);
  if (exec_pos == std::string_view::npos) {
    return content.substr(start);
  }
  return content.substr(start, exec_pos - start);
}

void CheckBoundedCutNotice(std::string_view content) {
  const std::string preview{content.substr(0U, 160U)};
  CAPTURE(preview);
  const std::string_view diag = ExtractScriptDiagnostic(content);
  const std::size_t diag_bytes = diag.size();
  CAPTURE(diag_bytes);
  CHECK(diag_bytes > 8U);
  CHECK(diag_bytes <= kSpecErrorDiagnosticLimitBytes);
  CHECK(IsStrictUtf8(diag));
  CHECK(diag.find(kCutNoticeMarker) != std::string_view::npos);
  CHECK(diag.find("truncated") != std::string_view::npos);
}

void CheckErrorCauseAndPosition(std::string_view content) {
  const std::string_view diag = ExtractScriptDiagnostic(content);
  CHECK(diag.find("Error:") != std::string_view::npos);
  CHECK(diag.find("codemode.js:") != std::string_view::npos);
}

void CheckShortErrorPosition(std::string_view content,
                             std::string_view expected_pos) {
  CHECK(content.find("Error:") != std::string_view::npos);
  CHECK(content.find(expected_pos) != std::string_view::npos);
  CHECK(content.find(kCutNoticeMarker) == std::string_view::npos);
  std::size_t frames = 0U;
  for (std::size_t pos = 0U; pos < content.size();) {
    const std::size_t nl = content.find('\n', pos);
    std::string_view line = nl == std::string_view::npos
                                ? content.substr(pos)
                                : content.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? content.size() : nl + 1U;
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
      line.remove_prefix(1U);
    }
    if (line.starts_with("at ")) {
      ++frames;
      CHECK(line.find("codemode.js:") != std::string_view::npos);
    }
  }
  CHECK(frames >= 1U);
}

}  // namespace codemode_error_limit_test

TEST_CASE(
    "Script Execution bounds an oversized error diagnostic to 4 KiB with cut "
    "notice") {
  using namespace codemode_error_limit_test;

  SUBCASE("16 MiB ASCII Error message bounds diagnostic and keeps effect") {
    ToolHarness h;
    const std::string code =
        "await tools.write({path: 'effect-before-throw.txt', content: "
        "'side-effect-kept'});\n"
        "throw new Error('A'.repeat(16 * 1024 * 1024));";
    const ToolOutcome r = h.Code(code, "cm_huge_ascii");
    CAPTURE(r.content.size());
    CHECK_FALSE(r.success);
    CHECK(r.error.code == ErrorCode::kToolExecutionFailed);
    CHECK(r.error_presentation == TEP::kToolRenderedBody);
    CHECK(ToolDetails(r).GetString("script_stop") ==
          std::optional<std::string_view>{"script_error"});
    CheckBoundedCutNotice(r.content);
    CheckErrorCauseAndPosition(r.content);
    CHECK(r.error.message.size() <= kSpecErrorDiagnosticLimitBytes);
    // Completed nested effects stay visible and on disk independent of error
    // omission.
    CHECK(h.ReadDisk("effect-before-throw.txt") == "side-effect-kept");
    CHECK(r.effect == ai::ToolEffect::kTookEffect);
    CHECK(ToolDetails(r).GetUint64("nested_calls_ok") == 1U);
    CHECK(r.content.find("Executed nested tool calls") != std::string::npos);
  }

  SUBCASE("16 MiB multibyte message cuts on a UTF-8 character boundary") {
    ToolHarness h;
    // Each unit is 9 UTF-8 bytes: U+1F680 (4), U+6587 (3), U+00E9 (2).
    const std::string code =
        "throw new Error('\xF0\x9F\x9A\x80\xE6\x96\x87\xC3\xA9"
        "'.repeat(2 * 1024 * 1024));";
    const ToolOutcome r = h.Code(code, "cm_huge_utf8");
    CHECK_FALSE(r.success);
    CheckBoundedCutNotice(r.content);
    CheckErrorCauseAndPosition(r.content);
    const std::string_view diag = ExtractScriptDiagnostic(r.content);
    const std::size_t msg_pos = diag.find("Error: ");
    REQUIRE(msg_pos != std::string_view::npos);
    const std::size_t after_prefix = msg_pos + 7U;
    const std::size_t stack_pos = diag.find("\n    at ", after_prefix);
    REQUIRE(stack_pos != std::string_view::npos);
    const std::string_view msg_slice =
        diag.substr(after_prefix, stack_pos - after_prefix);
    CAPTURE(msg_slice.size());
    CHECK(msg_slice.size() > 64U);
    // Only complete code points from the script's alphabet survive the cut
    // (each of U+1F680, U+6587, U+00E9 is its own character boundary).
    constexpr std::string_view kUnits[] = {"\xF0\x9F\x9A\x80", "\xE6\x96\x87",
                                           "\xC3\xA9"};
    std::size_t pos = 0U;
    while (pos < msg_slice.size()) {
      bool matched = false;
      for (const std::string_view u : kUnits) {
        if (msg_slice.substr(pos).starts_with(u)) {
          pos += u.size();
          matched = true;
          break;
        }
      }
      if (!matched) break;
    }
    CHECK(pos == msg_slice.size());
  }

  SUBCASE("huge thrown string and custom huge stack stay inside budget") {
    ToolHarness h;
    const ToolOutcome raw_throw =
        h.Code("throw 'Z'.repeat(16 * 1024 * 1024);", "cm_throw_str");
    CHECK_FALSE(raw_throw.success);
    const std::string_view raw_diag =
        ExtractScriptDiagnostic(raw_throw.content);
    CAPTURE(raw_diag.size());
    CHECK(raw_diag.size() <= kSpecErrorDiagnosticLimitBytes);
    CHECK(IsStrictUtf8(raw_diag));
    CHECK(raw_diag.find(kCutNoticeMarker) != std::string_view::npos);

    const std::string huge_stack_code =
        "const e = new Error('small-stack-cause');\n"
        "e.stack = 'frame-x'.repeat(1024 * 1024);\n"
        "throw e;";
    const ToolOutcome huge_stack = h.Code(huge_stack_code, "cm_huge_stack");
    CHECK_FALSE(huge_stack.success);
    const std::string_view hs_diag =
        ExtractScriptDiagnostic(huge_stack.content);
    CAPTURE(hs_diag.size());
    CHECK(hs_diag.size() <= kSpecErrorDiagnosticLimitBytes);
    CHECK(IsStrictUtf8(hs_diag));
    CHECK(hs_diag.find("small-stack-cause") != std::string_view::npos);
    CHECK(hs_diag.find(kCutNoticeMarker) != std::string_view::npos);
  }

  SUBCASE("lone JS surrogates still yield valid UTF-8 cut diagnostic") {
    ToolHarness h;
    // Each lone high surrogate U+D800 becomes 3 CESU-8 bytes from QuickJS.
    const ToolOutcome r = h.Code(
        R"JS(throw new Error('\uD800'.repeat(8000));)JS", "cm_surrogates");
    CHECK_FALSE(r.success);
    CheckBoundedCutNotice(r.content);
  }

  SUBCASE(
      "custom toString with 16 MiB result withholds raw object and bounds "
      "text") {
    ToolHarness h;
    const std::string code =
        "throw { toString() { return 'Q'.repeat(16 * 1024 * 1024); } };";
    const ToolOutcome r = h.Code(code, "cm_custom_tostring");
    CHECK_FALSE(r.success);
    CheckBoundedCutNotice(r.content);
  }
}

TEST_CASE(
    "Script Execution keeps short error messages and source positions "
    "unchanged") {
  using namespace codemode_error_limit_test;

  SUBCASE("short Error on line 2 keeps message, position, and clean frames") {
    ToolHarness h;
    const ToolOutcome r = h.Code(
        "const a = 1;\nthrow new Error('short-position-boom');", "cm_short1");
    CHECK_FALSE(r.success);
    CHECK(r.error.code == ErrorCode::kToolExecutionFailed);
    CHECK(r.error.message == "Error: short-position-boom");
    CHECK(r.content.find("Error: short-position-boom") != std::string::npos);
    CheckShortErrorPosition(r.content, "codemode.js:2");
  }

  SUBCASE("short async helper throw keeps throw-site position") {
    ToolHarness h;
    const ToolOutcome r = h.Code(
        "function helper(){\n  throw new Error('async-short-boom');\n}\n"
        "await Promise.resolve();\nhelper();\n",
        "cm_short2");
    CHECK_FALSE(r.success);
    CHECK(r.content.find("async-short-boom") != std::string::npos);
    CheckShortErrorPosition(r.content, "codemode.js:2");
    CHECK(r.content.find("codemode.js:5") != std::string_view::npos);
  }

  SUBCASE("short multibyte message below budget has no cut notice") {
    ToolHarness h;
    const std::string unit = "\xE6\x96\x87";
    std::string msg;
    for (int i = 0; i < 100; ++i) msg += unit;
    const ToolOutcome r =
        h.Code("throw new Error('" + msg + "');", "cm_short_utf8");
    CHECK_FALSE(r.success);
    CHECK(r.error.message == "Error: " + msg);
    CHECK(r.content.find(msg) != std::string::npos);
    CHECK(r.content.find(kCutNoticeMarker) == std::string::npos);
  }
}
