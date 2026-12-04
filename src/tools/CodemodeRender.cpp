#include "CodemodeRender.hpp"

#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/Result.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace pike::json {

template <>
struct JsonStruct<pike::tools::codemode::CodemodeCallWire> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::codemode::CodemodeCallWire;
    return std::tuple{
        Field("id", &T::id),
        Field("name", &T::name),
        Field("args_preview", &T::args_preview),
        Field("status", &T::status),
        Field("duration_ms", &T::duration_ms),
        Field("error_preview", &T::error_preview),
    };
  }
};

template <>
struct JsonStruct<pike::tools::codemode::CodemodeProgressWire> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::codemode::CodemodeProgressWire;
    return std::tuple{
        Field("nested_calls_total", &T::nested_calls_total),
        Field("nested_calls_running", &T::nested_calls_running),
        Field("nested_calls_ok", &T::nested_calls_ok),
        Field("nested_calls_failed", &T::nested_calls_failed),
        Field("nested_calls_cancelled", &T::nested_calls_cancelled),
        Field("calls", &T::calls),
        Field("calls_truncated", &T::calls_truncated),
    };
  }
};

}  // namespace pike::json

namespace pike::tools::codemode {

namespace {

static_assert(pike::json::IsValidWireStruct<CodemodeCallWire>());
static_assert(pike::json::IsValidWireStruct<CodemodeProgressWire>());

// UTF-8 encoding of U+2192 RIGHTWARDS ARROW ('→').
constexpr std::string_view kRightArrow = "\xE2\x86\x92";
constexpr std::size_t kMaxListedNestedCalls = 20U;

struct CallCounts {
  std::uint64_t total{0};
  std::uint64_t running{0};
  std::uint64_t ok{0};
  std::uint64_t failed{0};
  std::uint64_t cancelled{0};
};

CallCounts TallyNestedCalls(std::span<const NestedCallSummary> calls,
                            bool treat_running_as_cancelled) {
  CallCounts counts{};
  counts.total = calls.size();
  for (const NestedCallSummary& call : calls) {
    switch (call.status) {
      case NestedCallStatus::kRunning:
        if (treat_running_as_cancelled) {
          ++counts.cancelled;
        } else {
          ++counts.running;
        }
        break;
      case NestedCallStatus::kOk:
        ++counts.ok;
        break;
      case NestedCallStatus::kError:
        ++counts.failed;
        break;
      case NestedCallStatus::kCancelled:
        ++counts.cancelled;
        break;
    }
  }
  return counts;
}

std::vector<CodemodeCallWire> BuildBoundedCallWires(
    std::span<const NestedCallSummary> calls, std::size_t max_entries,
    bool& out_truncated) {
  out_truncated = calls.size() > max_entries;
  const std::size_t start = out_truncated ? (calls.size() - max_entries) : 0U;
  std::vector<CodemodeCallWire> out;
  out.reserve(calls.size() - start);
  for (std::size_t i = start; i < calls.size(); ++i) {
    const NestedCallSummary& call = calls[i];
    out.push_back(CodemodeCallWire{
        .id = call.call_id,
        .name = call.name,
        .args_preview = call.args_preview,
        .status = std::string{NestedCallStatusName(call.status)},
        .duration_ms = call.duration_ms,
        .error_preview = call.error,
    });
  }
  return out;
}

std::string FormatTimeoutClampNotice(const ScriptRunResult& result) {
  if (!result.timeout_clamped || !result.requested_timeout_ms.has_value()) {
    return {};
  }
  return "[timeout clamped: " + std::to_string(*result.requested_timeout_ms) +
         "ms " + std::string{kRightArrow} + " " +
         std::to_string(result.effective_timeout_ms) + "ms]";
}

std::string FormatExecutedCallsSummary(const ScriptRunResult& result,
                                       const CallCounts& counts) {
  if (result.calls.empty()) {
    if (result.stop != ScriptStop::kCompleted) {
      return "Executed nested tool calls: none (any completed side effects are "
             "not undone).";
    }
    return {};
  }
  std::string out =
      "Executed nested tool calls (completed side effects are not undone): " +
      std::to_string(counts.total) + " total (" + std::to_string(counts.ok) +
      " ok";
  if (counts.failed > 0U) {
    out += ", " + std::to_string(counts.failed) + " failed";
  }
  if (counts.cancelled > 0U) {
    out += ", " + std::to_string(counts.cancelled) + " cancelled";
  }
  out += ")";

  const std::size_t shown =
      std::min(result.calls.size(), kMaxListedNestedCalls);
  for (std::size_t i = 0; i < shown; ++i) {
    const NestedCallSummary& call = result.calls[i];
    out += "\n- #" + std::to_string(call.call_id) + " " + call.name + " [" +
           std::string{NestedCallStatusName(call.status)} + ", " +
           std::to_string(call.duration_ms.value_or(0U)) + "ms]";
    if (call.error.has_value() && !call.error->empty()) {
      out += ": " + *call.error;
    }
  }
  if (result.calls.size() > shown) {
    out += "\n- ... (" + std::to_string(result.calls.size() - shown) +
           " more calls omitted)";
  }
  return out;
}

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

std::string ReplaceNulBytes(std::string_view raw) {
  if (raw.find('\0') == std::string_view::npos) {
    return {};
  }
  std::string cleaned;
  cleaned.reserve(raw.size());
  for (const char ch : raw) {
    if (ch == '\0') {
      cleaned.append("\xEF\xBF\xBD");
    } else {
      cleaned.push_back(ch);
    }
  }
  return cleaned;
}

bash_kernel::BashOutputSummary ShapeScriptOutput(
    std::string_view raw_output, const CodemodeRenderOptions& options) {
  if (raw_output.empty()) {
    return {};
  }
  const std::string nul_cleaned = ReplaceNulBytes(raw_output);
  const std::string_view input =
      nul_cleaned.empty() ? raw_output : std::string_view{nul_cleaned};
  bash_kernel::OutputShaper shaper{options.output_budget, options.spill_config};
  (void)shaper.FeedRaw(input);
  return shaper.Finish();
}

std::string BuildDetailsJson(const ScriptRunResult& result,
                             const CallCounts& counts,
                             const bash_kernel::BashOutputSummary& shaped) {
  bool calls_truncated = false;
  std::vector<CodemodeCallWire> calls =
      BuildBoundedCallWires(result.calls, kMaxDetailsCalls, calls_truncated);
  const CodemodeDetailsWire details{
      .script_stop = std::string{ScriptStopName(result.stop)},
      .wall_time_ms = result.wall_time_ms,
      .effective_timeout_ms = result.effective_timeout_ms,
      .requested_timeout_ms = result.requested_timeout_ms,
      .timeout_clamped = result.timeout_clamped,
      .exited_early = result.exited_early,
      .worker_output_truncated = result.output_truncated_in_worker,
      .truncated = shaped.truncated,
      .total_bytes = shaped.total_bytes,
      .total_lines = shaped.total_lines,
      .budget_used = shaped.budget_used,
      .spill_path = shaped.spill_path,
      .spill_error = shaped.spill_error,
      .nested_calls_total = counts.total,
      .nested_calls_ok = counts.ok,
      .nested_calls_failed = counts.failed,
      .nested_calls_cancelled = counts.cancelled,
      .calls = std::move(calls),
      .calls_truncated = calls_truncated,
  };
  pike::json::Writer w;
  w.BeginObject();
  w.Field("script_stop", details.script_stop);
  w.Field("wall_time_ms", details.wall_time_ms);
  w.Field("effective_timeout_ms", details.effective_timeout_ms);
  w.OptField("requested_timeout_ms", details.requested_timeout_ms);
  w.Field("timeout_clamped", details.timeout_clamped);
  w.Field("exited_early", details.exited_early);
  w.Field("worker_output_truncated", details.worker_output_truncated);
  w.Field("truncated", details.truncated);
  w.Field("total_bytes", details.total_bytes);
  w.Field("total_lines", details.total_lines);
  w.BeginObject("budget_used");
  w.Field("lines", details.budget_used.lines);
  w.Field("chars", details.budget_used.chars);
  w.Field("est_tokens", details.budget_used.est_tokens);
  w.EndObject();
  w.OptField("spill_path", details.spill_path);
  w.OptField("spill_error", details.spill_error);
  w.Field("nested_calls_total", details.nested_calls_total);
  w.Field("nested_calls_ok", details.nested_calls_ok);
  w.Field("nested_calls_failed", details.nested_calls_failed);
  w.Field("nested_calls_cancelled", details.nested_calls_cancelled);
  pike::json::ToJsonField(w, "calls", details.calls);
  w.Field("calls_truncated", details.calls_truncated);
  w.EndObject();
  std::string json = w.Finish();
  return json.empty() ? std::string{"{}"} : json;
}

}  // namespace

std::string BuildProgressWireJson(std::span<const NestedCallSummary> calls) {
  const CallCounts counts =
      TallyNestedCalls(calls, /*treat_running_as_cancelled=*/false);
  bool calls_truncated = false;
  std::vector<CodemodeCallWire> wire_calls =
      BuildBoundedCallWires(calls, kMaxProgressCalls, calls_truncated);
  const CodemodeProgressWire progress{
      .nested_calls_total = counts.total,
      .nested_calls_running = counts.running,
      .nested_calls_ok = counts.ok,
      .nested_calls_failed = counts.failed,
      .nested_calls_cancelled = counts.cancelled,
      .calls = std::move(wire_calls),
      .calls_truncated = calls_truncated,
  };
  std::string json = pike::json::ToJsonString(progress);
  return json.empty() ? std::string{"{}"} : json;
}

ToolOutcome RenderScriptOutcome(const ToolCallRequest& request,
                                const ScriptRunResult& result,
                                const CodemodeRenderOptions& options) {
  const CallCounts counts =
      TallyNestedCalls(result.calls, /*treat_running_as_cancelled=*/true);
  const std::string text_body = FormatTextItems(result);
  const std::string console_block = FormatConsoleBlock(result.console_entries);
  std::string raw_output;
  AppendSection(raw_output, text_body);
  AppendSection(raw_output, console_block);

  const bash_kernel::BashOutputSummary shaped =
      ShapeScriptOutput(raw_output, options);
  const std::string details_json = BuildDetailsJson(result, counts, shaped);
  const std::string clamp_notice = FormatTimeoutClampNotice(result);
  const auto append_output_notices = [&](std::string& out) {
    AppendSection(out, shaped.truncation_note);
    if (shaped.spill_error.has_value() && !shaped.spill_error->empty()) {
      AppendSection(out, "[Note: full output could not be saved: " +
                             *shaped.spill_error + "]");
    }
    if (result.output_truncated_in_worker) {
      AppendSection(
          out,
          "[Note: output reached worker output cap; additional output was "
          "omitted.]");
    }
    AppendSection(out, clamp_notice);
  };

  if (result.stop == ScriptStop::kCompleted) {
    std::string body =
        "[codemode completed in " + std::to_string(result.wall_time_ms) + "ms]";
    if (shaped.body.empty()) {
      AppendSection(body, "(no output)");
    } else {
      AppendSection(body, shaped.body);
    }
    append_output_notices(body);
    return ToolOutcome{
        .tool_call_id = request.id,
        .name = request.name,
        .success = true,
        .content = std::move(body),
        .structured_json = details_json,
        .spilled_output_path = shaped.spill_path,
        .raw_byte_size = static_cast<std::size_t>(shaped.total_bytes),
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
  AppendSection(body, shaped.body);
  append_output_notices(body);
  AppendSection(body, FormatExecutedCallsSummary(result, counts));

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
      .spilled_output_path = shaped.spill_path,
      .raw_byte_size = static_cast<std::size_t>(shaped.total_bytes),
      .error = pike::MakeError(ErrorCodeForStop(result.stop), err_summary),
      .error_presentation = ToolErrorPresentation::kToolRenderedBody,
  };
}

}  // namespace pike::tools::codemode
