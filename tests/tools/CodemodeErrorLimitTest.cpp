#include "CodemodeErrorTestSupport.hpp"
#include "TestDsl.hpp"

#include "pike/ai/ToolEffect.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace codemode_error_limit_test {

using namespace pike;
using namespace pike::test;
using namespace pike::tools;
using TEP = ToolErrorPresentation;

void CheckErrorCauseAndPosition(std::string_view content) {
  const std::string_view diag = ExtractScriptErrorDiagnostic(content);
  CHECK(diag.find("Error:") != std::string_view::npos);
  CHECK(diag.find("codemode.js:") != std::string_view::npos);
}

void CheckShortErrorPosition(std::string_view content,
                             std::string_view expected_pos) {
  CHECK(content.find("Error:") != std::string_view::npos);
  CHECK(content.find(expected_pos) != std::string_view::npos);
  CHECK(ExtractScriptErrorDiagnostic(content).find("cut") ==
        std::string_view::npos);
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
    CheckBoundedCutDiagnostic(r.content);
    CheckErrorCauseAndPosition(r.content);
    // Public error summary field is also bounded and never silently cut.
    CAPTURE(r.error.message.size());
    CHECK(r.error.message.size() <= kSpecScriptErrorSummaryBytes);
    CHECK(IsStrictUtf8(r.error.message));
    CHECK(r.error.message.find("cut") != std::string::npos);
    // Completed nested effects stay visible and on disk independent of error
    // omission.
    CHECK(h.ReadDisk("effect-before-throw.txt") == "side-effect-kept");
    CHECK(r.effect == ai::ToolEffect::kTookEffect);
    CHECK(ToolDetails(r).GetUint64("nested_calls_ok") == 1U);
    CHECK(r.content.find("Executed nested tool calls") != std::string::npos);
  }

  SUBCASE("16 MiB multibyte message cuts on a UTF-8 character boundary") {
    ToolHarness h;
    // Each character is U+1F680 (4 bytes), U+6587 (3 bytes), or U+00E9 (2
    // bytes); 9 bytes per repeating group of three code points.
    const std::string code =
        "throw new Error('\xF0\x9F\x9A\x80\xE6\x96\x87\xC3\xA9"
        "'.repeat(2 * 1024 * 1024));";
    const ToolOutcome r = h.Code(code, "cm_huge_utf8");
    CHECK_FALSE(r.success);
    CheckBoundedCutDiagnostic(r.content);
    CheckErrorCauseAndPosition(r.content);
    const std::string_view diag = ExtractScriptErrorDiagnostic(r.content);
    const std::size_t msg_pos = diag.find("Error: ");
    REQUIRE(msg_pos != std::string_view::npos);
    const std::size_t after_prefix = msg_pos + 7U;
    const std::size_t stack_pos = diag.find("\n    at ", after_prefix);
    REQUIRE(stack_pos != std::string_view::npos);
    const std::string_view msg_slice =
        diag.substr(after_prefix, stack_pos - after_prefix);
    CAPTURE(msg_slice.size());
    CHECK(msg_slice.size() > 64U);
    // Every cut character is one of the three whole code points (cutting after
    // any complete code point is valid even mid-group).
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
    CheckBoundedCutDiagnostic(raw_throw.content);
    CHECK(ExtractScriptErrorDiagnostic(raw_throw.content).find("ZZZZZZZZZZ") !=
          std::string_view::npos);

    const std::string huge_stack_code =
        "const e = new Error('small-stack-cause');\n"
        "e.stack = 'frame-x'.repeat(1024 * 1024);\n"
        "throw e;";
    const ToolOutcome huge_stack = h.Code(huge_stack_code, "cm_huge_stack");
    CHECK_FALSE(huge_stack.success);
    CheckBoundedCutDiagnostic(huge_stack.content);
    CHECK(ExtractScriptErrorDiagnostic(huge_stack.content)
              .find("small-stack-cause") != std::string_view::npos);
  }

  SUBCASE("stack-only error uses remaining shared budget and says cut") {
    ToolHarness h;
    const std::string code =
        "throw { toString() { return ''; }, "
        "stack: 'stack-frame-line\\n'.repeat(1000) };";
    const ToolOutcome r = h.Code(code, "cm_stack_only");
    CHECK_FALSE(r.success);
    CheckBoundedCutDiagnostic(r.content);
    // Without a message competing for budget, stack gets more than 1 KiB.
    CHECK(ExtractScriptErrorDiagnostic(r.content).size() > 1500U);
  }

  SUBCASE("long fileName fallback keeps source line number") {
    ToolHarness h;
    const std::string code =
        "const e = new Error('fallback-position-cause');\n"
        "e.stack = '';\n"
        "e.fileName = '" +
        std::string(5000U, 'f') +
        "';\n"
        "e.lineNumber = 42;\n"
        "throw e;";
    const ToolOutcome r = h.Code(code, "cm_fallback_file");
    CHECK_FALSE(r.success);
    CheckBoundedCutDiagnostic(r.content);
    const std::string_view diag = ExtractScriptErrorDiagnostic(r.content);
    CHECK(diag.find("fallback-position-cause") != std::string_view::npos);
    CHECK(diag.find(":42\n") != std::string_view::npos);
  }

  SUBCASE("lone JS surrogates still yield valid UTF-8 cut diagnostic") {
    ToolHarness h;
    // Each lone high surrogate U+D800 becomes 3 CESU-8 bytes from QuickJS.
    const ToolOutcome r = h.Code(
        R"JS(throw new Error('\uD800'.repeat(8000));)JS", "cm_surrogates");
    CHECK_FALSE(r.success);
    CheckBoundedCutDiagnostic(r.content);
  }

  SUBCASE(
      "custom toString with 16 MiB result withholds raw object and bounds "
      "text") {
    ToolHarness h;
    const std::string code =
        "throw { toString() { return 'Q'.repeat(16 * 1024 * 1024); } };";
    const ToolOutcome r = h.Code(code, "cm_custom_tostring");
    CHECK_FALSE(r.success);
    CheckBoundedCutDiagnostic(r.content);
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
    CHECK(ExtractScriptErrorDiagnostic(r.content).find("cut") ==
          std::string_view::npos);
  }
}
