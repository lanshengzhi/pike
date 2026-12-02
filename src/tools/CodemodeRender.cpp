#include "CodemodeRender.hpp"

#include "pike/support/Result.hpp"

#include <glaze/glaze.hpp>

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools::codemode {

namespace {

pike::ErrorCode ErrorCodeForStop(ScriptStop stop) noexcept {
  switch (stop) {
    case ScriptStop::kCompleted:
      return pike::ErrorCode::kUnknown;
    case ScriptStop::kAborted:
      return pike::ErrorCode::kCancelled;
    case ScriptStop::kTimedOut:
      return pike::ErrorCode::kTimeout;
    case ScriptStop::kWorkerFailed:
      return pike::ErrorCode::kSubprocessFailed;
    case ScriptStop::kScriptError:
    case ScriptStop::kStalled:
    case ScriptStop::kMemoryLimit:
    case ScriptStop::kCallLimitExceeded:
      return pike::ErrorCode::kToolExecutionFailed;
  }
  return pike::ErrorCode::kToolExecutionFailed;
}

void AppendSection(std::string& out, std::string_view section) {
  if (section.empty()) {
    return;
  }
  if (!out.empty()) {
    if (out.back() != '\n') {
      out.push_back('\n');
    }
    out.push_back('\n');
  }
  out.append(section);
}

std::string FormatTextItems(const ScriptRunResult& result) {
  std::vector<std::string_view> items;
  items.reserve(result.text_items.size() +
                (result.return_value.has_value() ? 1U : 0U));
  for (const std::string& item : result.text_items) {
    items.emplace_back(item);
  }
  if (result.return_value.has_value()) {
    items.emplace_back(*result.return_value);
  }
  if (items.empty()) {
    return {};
  }
  if (items.size() == 1U) {
    return std::string{items.front()};
  }
  std::string out;
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (i != 0U) {
      if (!out.empty() && out.back() != '\n') {
        out.push_back('\n');
      }
      out.push_back('\n');
    }
    out += "==> text " + std::to_string(i + 1U) + "/" +
           std::to_string(items.size()) + " <==\n";
    out.append(items[i]);
  }
  return out;
}

std::string FormatConsoleBlock(
    const std::vector<ConsoleEntryWire>& console_entries) {
  if (console_entries.empty()) {
    return {};
  }
  std::string out = "<console_output>\n";
  for (const ConsoleEntryWire& entry : console_entries) {
    out.push_back('[');
    out.append(entry.level.empty() ? std::string_view{"log"}
                                   : std::string_view{entry.level});
    out.append("] ");
    out.append(entry.text);
    out.push_back('\n');
  }
  out.append("</console_output>");
  return out;
}

std::string BuildDetailsJson(const ScriptRunResult& result) {
  const CodemodeDetailsWire details{
      .script_stop = std::string{ScriptStopName(result.stop)},
      .wall_time_ms = result.wall_time_ms,
      .exited_early = result.exited_early,
      .worker_output_truncated = result.output_truncated_in_worker,
  };
  std::string json;
  constexpr glz::opts kOpts{.skip_null_members = true};
  if (glz::write<kOpts>(details, json)) {
    return "{}";
  }
  return json;
}

}  // namespace

ToolOutcome RenderScriptOutcome(const ToolCallRequest& request,
                                const ScriptRunResult& result) {
  const std::string details_json = BuildDetailsJson(result);
  const std::string text_body = FormatTextItems(result);
  const std::string console_block = FormatConsoleBlock(result.console_entries);

  if (result.stop == ScriptStop::kCompleted) {
    std::string body;
    AppendSection(body, text_body);
    AppendSection(body, console_block);
    if (body.empty()) {
      body = "Script completed (no output).";
    }
    return ToolOutcome{
        .tool_call_id = request.id,
        .name = request.name,
        .success = true,
        .content = std::move(body),
        .structured_json = details_json,
        .raw_byte_size = 0,
        .error = {},
        .error_presentation = ToolErrorPresentation::kToolRenderedBody,
    };
  }

  const std::string_view stop_name = ScriptStopName(result.stop);
  std::string body = "[codemode " + std::string{stop_name} + " after " +
                     std::to_string(result.wall_time_ms) + "ms]";

  std::string diag;
  if (result.error_message.has_value() && !result.error_message->empty()) {
    diag = *result.error_message;
  }
  if (result.error_stack.has_value() && !result.error_stack->empty()) {
    if (!diag.empty()) {
      diag.push_back('\n');
    }
    diag.append(*result.error_stack);
  }
  if (diag.empty() && !result.worker_stderr.empty()) {
    diag = result.worker_stderr;
  }
  if (diag.empty()) {
    diag =
        "Script execution ended with status '" + std::string{stop_name} + "'";
  }
  AppendSection(body, diag);
  AppendSection(body, text_body);
  AppendSection(body, console_block);

  const std::string err_summary =
      (result.error_message.has_value() && !result.error_message->empty())
          ? *result.error_message
          : ("codemode " + std::string{stop_name});

  return ToolOutcome{
      .tool_call_id = request.id,
      .name = request.name,
      .success = false,
      .content = std::move(body),
      .structured_json = details_json,
      .raw_byte_size = 0,
      .error = pike::MakeError(ErrorCodeForStop(result.stop), err_summary),
      .error_presentation = ToolErrorPresentation::kToolRenderedBody,
  };
}

}  // namespace pike::tools::codemode
