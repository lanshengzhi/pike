#include "CodemodeExecutor.hpp"

#include "BashSpill.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/PipeFramer.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/tools/CodemodeWorker.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::tools::codemode {
namespace {

static_assert(pike::json::IsValidWireStruct<CodemodeCallWire>());
static_assert(pike::json::IsValidWireStruct<CodemodeProgressWire>());
static_assert(pike::json::IsValidWireStruct<CodemodeDetailsWire>());

constexpr std::size_t kMaxWorkerStderrBytes = std::size_t{16} * 1024U;
constexpr std::chrono::milliseconds kProgressThrottle{100};
constexpr std::string_view kRightArrow = "\xE2\x86\x92";
constexpr std::size_t kMaxListedNestedCalls = 20U;

enum class NestedCallStatus : std::uint8_t {
  kRunning = 0,
  kOk,
  kError,
  kCancelled,
};

constexpr std::string_view NestedCallStatusName(NestedCallStatus s) noexcept {
  switch (s) {
    case NestedCallStatus::kRunning:
      return "running";
    case NestedCallStatus::kOk:
      return "ok";
    case NestedCallStatus::kError:
      return "error";
    case NestedCallStatus::kCancelled:
      return "cancelled";
  }
  return "error";
}

struct ConsoleEntry {
  std::string level{};
  std::string text{};
};

struct NestedCallSummary {
  std::uint64_t call_id{0};
  std::string name{};
  std::string args_preview{};
  bool read_only{false};
  NestedCallStatus status{NestedCallStatus::kRunning};
  pike::ai::ToolEffect effect{pike::ai::ToolEffect::kUnknown};
  std::optional<std::uint64_t> duration_ms{};
  std::optional<std::string> error{};
};

struct ScriptRunResult {
  ScriptStop stop{ScriptStop::kCompleted};
  std::uint64_t wall_time_ms{0};
  std::uint64_t effective_timeout_ms{0};
  std::optional<std::uint64_t> requested_timeout_ms{};
  bool timeout_clamped{false};
  std::vector<std::string> text_items{};
  std::vector<ConsoleEntry> console_entries{};
  std::vector<pike::ai::ImageBlock> emitted_images{};
  std::optional<std::string> return_value{};
  bool exited_early{false};
  std::optional<std::string> error_message{};
  std::optional<std::string> error_stack{};
  bool output_truncated_in_worker{false};
  std::string worker_stderr{};
  std::vector<NestedCallSummary> calls{};
  std::map<std::string, std::optional<std::string>> store_writes{};
  bool declined_by_user{false};
  bool spawn_failed{false};
};

struct RenderOptions {
  bash_kernel::BashBudget output_budget{};
  bash_kernel::RollingSpillConfig spill_config{};
  std::map<std::string, std::string> initial_store{};
  std::vector<std::string> available_tool_names{};
};

constexpr std::size_t kMaxFailureHintChars = 240U;

std::string FormatSingleLinePreview(std::string_view raw,
                                    std::size_t max_bytes);

std::string FormatAvailableToolsList(std::span<const std::string> names,
                                     std::string_view prefix,
                                     std::size_t max_chars) {
  if (names.empty()) {
    return FormatSingleLinePreview(
        std::string{prefix} + "none available in this session.", max_chars);
  }
  std::string out{prefix};
  for (std::size_t i = 0U; i < names.size(); ++i) {
    const std::string_view sep = i == 0U ? std::string_view{} : ", ";
    const std::size_t remaining_after = names.size() - (i + 1U);
    const std::string tail =
        remaining_after > 0U
            ? (", ... (+" + std::to_string(remaining_after) + " more)")
            : std::string{};
    if (out.size() + sep.size() + names[i].size() + tail.size() <= max_chars) {
      out.append(sep);
      out.append(names[i]);
      continue;
    }
    if (i == 0U) {
      return FormatSingleLinePreview(std::string{prefix} + names[0], max_chars);
    }
    out += ", ... (+" + std::to_string(names.size() - i) + " more)";
    break;
  }
  return FormatSingleLinePreview(out, max_chars);
}

std::string FormatAvailableToolsHint(std::span<const std::string> names) {
  if (names.empty()) {
    return "Hint: No tools.* methods are available in this session.";
  }
  return FormatAvailableToolsList(
      names, "Hint: Available tools.*: ", kMaxFailureHintChars);
}

std::optional<std::string_view> ExtractMissingReferenceIdent(
    std::string_view err) noexcept {
  constexpr std::string_view kRefPrefix = "ReferenceError: ";
  constexpr std::string_view kSuffix = " is not defined";
  if (!err.starts_with(kRefPrefix)) {
    return std::nullopt;
  }
  const std::size_t pos = err.find(kSuffix, kRefPrefix.size());
  if (pos == std::string_view::npos) {
    return std::nullopt;
  }
  std::string_view ident =
      err.substr(kRefPrefix.size(), pos - kRefPrefix.size());
  if (ident.size() >= 2U && ident.front() == '\'' && ident.back() == '\'') {
    ident = ident.substr(1U, ident.size() - 2U);
  }
  if (ident.empty() || ident.find(' ') != std::string_view::npos) {
    return std::nullopt;
  }
  return ident;
}

bool IsUnavailableRuntimeGlobal(std::string_view ident) noexcept {
  static constexpr std::array<std::string_view, 14> kHostGlobals{{
      "fs",
      "path",
      "process",
      "require",
      "fetch",
      "Buffer",
      "__dirname",
      "__filename",
      "setTimeout",
      "setInterval",
      "window",
      "document",
      "Deno",
      "Bun",
  }};
  return std::ranges::find(kHostGlobals, ident) != kHostGlobals.end();
}

std::string BuildCodemodeFailureHint(const ScriptRunResult& result,
                                     const RenderOptions& options) {
  if (result.declined_by_user || result.stop == ScriptStop::kAborted ||
      result.stop == ScriptStop::kWorkerFailed ||
      result.stop == ScriptStop::kCompleted) {
    return {};
  }
  switch (result.stop) {
    case ScriptStop::kTimedOut:
      return FormatSingleLinePreview(
          "Hint: Narrow the work or set // @options: {\"timeout_ms\": 60000} "
          "on line 1.",
          kMaxFailureHintChars);
    case ScriptStop::kStalled:
      return FormatSingleLinePreview(
          "Hint: Ensure every awaited Promise settles; avoid unresolved new "
          "Promise(() => {}).",
          kMaxFailureHintChars);
    case ScriptStop::kMemoryLimit:
      return FormatSingleLinePreview(
          "Hint: Process results incrementally and avoid retaining large "
          "buffers in memory.",
          kMaxFailureHintChars);
    case ScriptStop::kCallLimitExceeded:
      return FormatSingleLinePreview(
          "Hint: Batch calls with tools.read_many / tools.edit_many or "
          "structured grep/find to stay under the call limit.",
          kMaxFailureHintChars);
    case ScriptStop::kCompleted:
    case ScriptStop::kAborted:
    case ScriptStop::kWorkerFailed:
      return {};
    case ScriptStop::kScriptError:
      break;
  }

  const std::string_view err = result.error_message.has_value()
                                   ? std::string_view{*result.error_message}
                                   : std::string_view{};
  if (err.find("Unknown tool '") != std::string_view::npos ||
      err.find("unknown tool '") != std::string_view::npos ||
      err.find("is a namespace, not a tool") != std::string_view::npos ||
      err.find("not a function") != std::string_view::npos) {
    return FormatAvailableToolsHint(options.available_tool_names);
  }
  if (err.starts_with("ReferenceError:")) {
    if (err.find("is not initialized") != std::string_view::npos) {
      return FormatSingleLinePreview(
          "Hint: Rename your local variable so it does not shadow the global "
          "with the same name.",
          kMaxFailureHintChars);
    }
    if (const auto ident = ExtractMissingReferenceIdent(err);
        ident.has_value()) {
      if (std::ranges::find(options.available_tool_names, *ident) !=
          options.available_tool_names.end()) {
        return FormatSingleLinePreview(
            "Hint: '" + std::string{*ident} +
                "' is a tool on tools; call await tools." +
                std::string{*ident} + "(args).",
            kMaxFailureHintChars);
      }
      if (IsUnavailableRuntimeGlobal(*ident)) {
        return FormatAvailableToolsList(
            options.available_tool_names,
            "Hint: No Node/browser globals in sandbox; use ENV and tools.*: ",
            kMaxFailureHintChars);
      }
      return FormatSingleLinePreview(
          "Hint: '" + std::string{*ident} +
              "' is not defined; check spelling or use globals (tools, api, "
              "searchTools, describeTool, batch, parallel, store, load, ENV, "
              "text).",
          kMaxFailureHintChars);
    }
  }
  if (err.starts_with("SyntaxError:")) {
    if (err.find('`') != std::string_view::npos) {
      return FormatSingleLinePreview(
          "Hint: Pass raw JavaScript only (no markdown ``` code fences); "
          "top-level await and return are supported.",
          kMaxFailureHintChars);
    }
    if (err.find("import") != std::string_view::npos ||
        err.find("export") != std::string_view::npos) {
      return FormatSingleLinePreview(
          "Hint: ES module import/export is unsupported; write an async "
          "function body using tools.<name>(args).",
          kMaxFailureHintChars);
    }
    return FormatSingleLinePreview(
        "Hint: Code runs inside an async function body (no code fences or "
        "import/export); check JS syntax and async callbacks.",
        kMaxFailureHintChars);
  }
  if (err.find("Expected signature: tools.") != std::string_view::npos ||
      err.find("arguments are not valid JSON") != std::string_view::npos) {
    return FormatSingleLinePreview(
        "Hint: Pass a single JSON object matching the expected signature; use "
        "await api(\"<name>\") for full docs.",
        kMaxFailureHintChars);
  }
  if (err.starts_with("TypeError:")) {
    if (err.find("of undefined") != std::string_view::npos ||
        err.find("of null") != std::string_view::npos ||
        err.find("undefined or null") != std::string_view::npos) {
      return FormatSingleLinePreview(
          "Hint: read/grep/find return plain text unless { structured: true } "
          "is passed, and tools.* calls are async (use await).",
          kMaxFailureHintChars);
    }
    return FormatSingleLinePreview(
        "Hint: Check argument/return types and await all tools.<name>(args) "
        "calls; use await api(\"<name>\") to inspect schemas.",
        kMaxFailureHintChars);
  }
  return FormatSingleLinePreview(
      "Hint: Handle recoverable tool errors with try/catch or verify paths and "
      "arguments before calling tools.*.",
      kMaxFailureHintChars);
}

struct CallCounts {
  std::uint64_t total{0};
  std::uint64_t running{0};
  std::uint64_t ok{0};
  std::uint64_t failed{0};
  std::uint64_t cancelled{0};
};

CallCounts TallyNestedCalls(std::span<const NestedCallSummary> calls,
                            bool treat_running_as_cancelled) noexcept {
  CallCounts c{.total = calls.size()};
  for (const NestedCallSummary& call : calls) {
    switch (call.status) {
      case NestedCallStatus::kRunning:
        ++(treat_running_as_cancelled ? c.cancelled : c.running);
        break;
      case NestedCallStatus::kOk:
        ++c.ok;
        break;
      case NestedCallStatus::kError:
        ++c.failed;
        break;
      case NestedCallStatus::kCancelled:
        ++c.cancelled;
        break;
    }
  }
  return c;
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

std::string BuildProgressWireJson(std::span<const NestedCallSummary> calls) {
  const CallCounts counts = TallyNestedCalls(calls, false);
  bool calls_truncated = false;
  const CodemodeProgressWire progress{
      .nested_calls_total = counts.total,
      .nested_calls_running = counts.running,
      .nested_calls_ok = counts.ok,
      .nested_calls_failed = counts.failed,
      .nested_calls_cancelled = counts.cancelled,
      .calls = BuildBoundedCallWires(calls, kMaxProgressCalls, calls_truncated),
      .calls_truncated = calls_truncated,
  };
  std::string json = pike::json::ToJsonString(progress);
  return json.empty() ? std::string{"{}"} : json;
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

std::string NormalizeErrorBucket(std::string_view err) {
  constexpr std::size_t kMaxBucketLen = 96U;
  std::string out;
  out.reserve(std::min<std::size_t>(err.size(), kMaxBucketLen));
  const auto is_space = [](char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
  };
  const auto ends_with_path_prefix = [](std::string_view prefix) noexcept {
    return prefix.ends_with("Path not found: ") ||
           prefix.ends_with("path not found: ");
  };

  std::size_t i = 0U;
  while (i < err.size() && out.size() < kMaxBucketLen) {
    const char ch = err[i];
    if (ch == '\'' || ch == '"') {
      const char quote = ch;
      out.push_back(quote);
      out.append("...");
      out.push_back(quote);
      ++i;
      while (i < err.size() && err[i] != quote) {
        ++i;
      }
      if (i < err.size()) {
        ++i;
      }
      continue;
    }
    if (is_space(ch)) {
      out.push_back(ch);
      ++i;
      continue;
    }
    if (ends_with_path_prefix(out)) {
      out.append("<path>");
      while (i < err.size() && err[i] != '\n' && err[i] != '\r') {
        ++i;
      }
      continue;
    }
    const std::size_t tok_start = i;
    while (i < err.size() && !is_space(err[i]) && err[i] != '\'' &&
           err[i] != '"') {
      ++i;
    }
    std::string_view tok = err.substr(tok_start, i - tok_start);
    std::string_view trailing;
    while (!tok.empty() && (tok.back() == ':' || tok.back() == ',' ||
                            tok.back() == ')' || tok.back() == ';')) {
      trailing = err.substr(tok_start + tok.size() - 1U, trailing.size() + 1U);
      tok.remove_suffix(1U);
    }
    if (tok.find('/') != std::string_view::npos) {
      out.append("<path>");
      out.append(trailing);
    } else {
      out.append(err.substr(tok_start, i - tok_start));
    }
  }
  if (out.size() > kMaxBucketLen) {
    out.resize(kMaxBucketLen);
  }
  return out;
}

void AppendJsonSchemaSummary(pike::json::View v, std::size_t depth,
                             std::string& out, std::size_t max_chars) {
  if (out.size() >= max_chars) {
    return;
  }
  if (!v || v.IsNull()) {
    out.append("null");
    return;
  }
  if (v.IsBool()) {
    out.append("boolean");
    return;
  }
  if (v.IsNumber()) {
    out.append("number");
    return;
  }
  if (v.IsString()) {
    out.append("string");
    return;
  }
  if (v.IsArray()) {
    const std::size_t n = v.Size();
    out.append("Array<");
    out.append(std::to_string(n));
    out.push_back('>');
    if (n > 0U && depth < 2U && out.size() < max_chars) {
      out.append(" of ");
      AppendJsonSchemaSummary(v.At(0U), depth + 1U, out, max_chars);
    }
    return;
  }
  if (v.IsObject()) {
    constexpr std::size_t kMaxSummaryKeys = 8U;
    out.push_back('{');
    std::size_t shown = 0U;
    std::size_t total = 0U;
    for (auto it = v.ObjectIter(); it.Next();) {
      ++total;
      if (shown >= kMaxSummaryKeys || out.size() >= max_chars) {
        continue;
      }
      if (shown > 0U) {
        out.append(", ");
      }
      out.append(it.Key());
      if (depth < 2U) {
        out.append(": ");
        AppendJsonSchemaSummary(it.Value(), depth + 1U, out, max_chars);
      }
      ++shown;
    }
    if (total > shown) {
      if (shown > 0U) {
        out.append(", ");
      }
      out.append("+");
      out.append(std::to_string(total - shown));
      out.append(" more");
    }
    out.push_back('}');
  }
}

std::string SummarizeJsonSchema(pike::json::View root) {
  constexpr std::size_t kMaxSchemaSummaryChars = 320U;
  std::string out;
  out.reserve(128U);
  AppendJsonSchemaSummary(root, 0U, out, kMaxSchemaSummaryChars);
  if (out.size() > kMaxSchemaSummaryChars) {
    out.resize(kMaxSchemaSummaryChars - 3U);
    out.append("...");
  }
  return out;
}

std::string FormatExecutedCallsSummary(const ScriptRunResult& result,
                                       const CallCounts& counts) {
  if (result.calls.empty()) {
    return result.stop != ScriptStop::kCompleted
               ? "Executed nested tool calls: none (any completed side effects "
                 "are not undone)."
               : std::string{};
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

  // Group repeated failed/cancelled calls with the same (name, status, error
  // pattern) so high-fan-out error bursts stay compact in history, while
  // keeping successful (`ok`) calls ungrouped with their individual timings.
  struct CallGroup {
    std::string name{};
    NestedCallStatus status{NestedCallStatus::kOk};
    std::uint64_t first_id{0};
    std::uint64_t first_ms{0};
    std::string first_error{};
    std::size_t count{0};
  };
  std::vector<CallGroup> groups;
  std::unordered_map<std::string, std::size_t> group_idx;
  for (const NestedCallSummary& call : result.calls) {
    if (call.status == NestedCallStatus::kOk) {
      groups.push_back(CallGroup{
          .name = call.name,
          .status = call.status,
          .first_id = call.call_id,
          .first_ms = call.duration_ms.value_or(0U),
          .first_error = {},
          .count = 1U,
      });
      continue;
    }
    std::string key = call.name;
    key.push_back('\x1f');
    key.append(NestedCallStatusName(call.status));
    if (call.error.has_value() && !call.error->empty()) {
      key.push_back('\x1f');
      key.append(NormalizeErrorBucket(*call.error));
    }
    if (auto it = group_idx.find(key); it != group_idx.end()) {
      ++groups[it->second].count;
    } else {
      group_idx.emplace(std::move(key), groups.size());
      groups.push_back(CallGroup{
          .name = call.name,
          .status = call.status,
          .first_id = call.call_id,
          .first_ms = call.duration_ms.value_or(0U),
          .first_error = call.error.value_or(std::string{}),
          .count = 1U,
      });
    }
  }

  const std::size_t shown = std::min(groups.size(), kMaxListedNestedCalls);
  for (std::size_t i = 0U; i < shown; ++i) {
    const CallGroup& g = groups[i];
    if (g.count == 1U) {
      out += "\n- #" + std::to_string(g.first_id) + " " + g.name + " [" +
             std::string{NestedCallStatusName(g.status)} + ", " +
             std::to_string(g.first_ms) + "ms]";
    } else {
      out += "\n- " + std::to_string(g.count) + "x " + g.name + " [" +
             std::string{NestedCallStatusName(g.status)} + ", first #" +
             std::to_string(g.first_id) + "]";
    }
    if (!g.first_error.empty()) {
      out += ": " + g.first_error;
    }
  }
  if (groups.size() > shown) {
    out += "\n- ... (" + std::to_string(groups.size() - shown) +
           " more call groups omitted)";
  }
  return out;
}

std::string FormatRawScriptOutput(const ScriptRunResult& result) {
  std::vector<std::string_view> items;
  items.reserve(result.text_items.size() +
                (result.return_value.has_value() ? 1U : 0U));
  for (const std::string& item : result.text_items) {
    items.emplace_back(item);
  }
  if (result.return_value.has_value()) {
    items.emplace_back(*result.return_value);
  }

  std::string out;
  if (items.size() == 1U) {
    out.assign(items.front());
  } else if (items.size() > 1U) {
    for (std::size_t i = 0U; i < items.size(); ++i) {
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
  }

  if (!result.console_entries.empty()) {
    std::string console_block = "<console_output>\n";
    for (const ConsoleEntry& entry : result.console_entries) {
      console_block.push_back('[');
      console_block.append(entry.level.empty() ? std::string_view{"log"}
                                               : std::string_view{entry.level});
      console_block.append("] ");
      console_block.append(entry.text);
      console_block.push_back('\n');
    }
    console_block.append("</console_output>");
    AppendSection(out, console_block);
  }
  return out;
}

bash_kernel::BashOutputSummary ShapeScriptOutput(std::string_view raw_output,
                                                 const RenderOptions& options) {
  if (raw_output.empty()) {
    return {};
  }
  std::string cleaned;
  if (raw_output.find('\0') != std::string_view::npos) {
    cleaned.reserve(raw_output.size());
    for (const char ch : raw_output) {
      if (ch == '\0') {
        cleaned.append("\xEF\xBF\xBD");
      } else {
        cleaned.push_back(ch);
      }
    }
  }
  bash_kernel::OutputShaper shaper{options.output_budget, options.spill_config};
  (void)shaper.FeedRaw(cleaned.empty() ? raw_output
                                       : std::string_view{cleaned});
  return shaper.Finish();
}

std::string MaybeStoreOverflowReturn(
    const ScriptRunResult& result, const bash_kernel::BashOutputSummary& shaped,
    const RenderOptions& options,
    std::map<std::string, std::optional<std::string>>& committed_store_writes) {
  if (!shaped.truncated) {
    return {};
  }
  constexpr std::size_t kMaxOverflowParseBytes = std::size_t{2} * 1024U * 1024U;
  if (result.return_value.has_value() && !result.return_value->empty() &&
      (result.return_value->front() == '{' ||
       result.return_value->front() == '[')) {
    const std::size_t sz = result.return_value->size();
    if (sz <= kMaxStoreValueBytes) {
      auto parsed_overflow = pike::json::ParseDoc(*result.return_value);
      if (parsed_overflow.has_value()) {
        const std::string summary =
            SummarizeJsonSchema(parsed_overflow->Root());
        constexpr std::string_view kOverflowKey = "_overflow";
        std::map<std::string, std::string> projected_store =
            options.initial_store;
        for (const auto& [k, v] : committed_store_writes) {
          if (v.has_value()) {
            projected_store[k] = *v;
          } else {
            projected_store.erase(k);
          }
        }
        projected_store[std::string{kOverflowKey}] = *result.return_value;
        std::size_t total_store_bytes = 0U;
        for (const auto& [k, v] : projected_store) {
          total_store_bytes += k.size() + v.size();
        }
        if (total_store_bytes <= kMaxStoreTotalBytes) {
          committed_store_writes[std::string{kOverflowKey}] =
              *result.return_value;
          return "[Full JSON return (" + std::to_string(sz) +
                 " bytes) saved to Script Store: load(\"_overflow\") | "
                 "schema: " +
                 summary + "]";
        }
        return "[Oversized JSON return (" + std::to_string(sz) +
               " bytes) exceeded Script Store cap | schema: " + summary +
               " \xE2\x80\x94 filter/map/slice inside script before returning]";
      }
    } else if (sz <= kMaxOverflowParseBytes) {
      auto parsed_overflow = pike::json::ParseDoc(*result.return_value);
      if (parsed_overflow.has_value()) {
        return "[Oversized JSON return (" + std::to_string(sz) +
               " bytes) exceeded Script Store cap | schema: " +
               SummarizeJsonSchema(parsed_overflow->Root()) +
               " \xE2\x80\x94 filter/map/slice inside script before returning]";
      }
    } else {
      const std::string_view kind_summary = result.return_value->front() == '['
                                                ? "Array (unparsed, >2 MiB)"
                                                : "Object (unparsed, >2 MiB)";
      return "[Oversized JSON return (" + std::to_string(sz) +
             " bytes) exceeded Script Store cap | schema: " +
             std::string{kind_summary} +
             " \xE2\x80\x94 filter/map/slice inside script before returning]";
    }
  }
  return "[Oversized script output (" + std::to_string(shaped.total_bytes) +
         " bytes, " + std::to_string(shaped.total_lines) +
         " lines) truncated \xE2\x80\x94 filter/slice inside script before "
         "returning]";
}

std::string_view ImageExtensionForMime(std::string_view mime) noexcept {
  if (mime == "image/png") return ".png";
  if (mime == "image/jpeg" || mime == "image/jpg") return ".jpg";
  if (mime == "image/gif") return ".gif";
  if (mime == "image/webp") return ".webp";
  return ".bin";
}

std::optional<std::string> SaveEmittedImage(
    const pike::ai::ImageBlock& img, std::size_t index,
    const bash_kernel::RollingSpillConfig& spill_config) {
  if (spill_config.spill_dir.empty() || img.data.empty()) {
    return std::nullopt;
  }
  const auto decoded = pike::Base64Decode(img.data);
  if (!decoded.has_value()) {
    return std::nullopt;
  }
  std::error_code ec;
  std::filesystem::create_directories(spill_config.spill_dir, ec);
  if (ec) {
    return std::nullopt;
  }
  const std::string stem = spill_config.file_stem.empty()
                               ? std::string{"codemode"}
                               : spill_config.file_stem;
  const std::filesystem::path target =
      std::filesystem::path{spill_config.spill_dir} /
      (stem + "-image-" + std::to_string(index + 1U) +
       std::string{ImageExtensionForMime(img.mime_type)});
  if (!pike::WriteFileAtomically(target.string(), *decoded).has_value()) {
    return std::nullopt;
  }
  return target.string();
}

ToolOutcome RenderScriptOutcome(const ToolCallRequest& request,
                                const ScriptRunResult& result,
                                const RenderOptions& options) {
  const CallCounts counts = TallyNestedCalls(result.calls, true);
  const bash_kernel::BashOutputSummary shaped =
      ShapeScriptOutput(FormatRawScriptOutput(result), options);

  bool calls_truncated = false;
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
      .calls = BuildBoundedCallWires(result.calls, kMaxDetailsCalls,
                                     calls_truncated),
      .calls_truncated = calls_truncated,
  };
  std::string details_json = pike::json::ToJsonString(details);
  if (details_json.empty()) {
    details_json = "{}";
  }

  std::string clamp_notice;
  if (result.timeout_clamped && result.requested_timeout_ms.has_value()) {
    clamp_notice =
        "[timeout clamped: " + std::to_string(*result.requested_timeout_ms) +
        "ms " + std::string{kRightArrow} + " " +
        std::to_string(result.effective_timeout_ms) + "ms]";
  }
  const auto append_notices = [&](std::string& out) {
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

  const bool ok = result.stop == ScriptStop::kCompleted;
  std::map<std::string, std::optional<std::string>> committed_store_writes =
      ok ? result.store_writes
         : std::map<std::string, std::optional<std::string>>{};
  const std::string overflow_store_notice =
      ok ? MaybeStoreOverflowReturn(result, shaped, options,
                                    committed_store_writes)
         : std::string{};
  const std::string_view stop_name = ScriptStopName(result.stop);
  std::string body = ok ? ("[codemode completed in " +
                           std::to_string(result.wall_time_ms) + "ms]")
                        : ("[codemode " + std::string{stop_name} + " after " +
                           std::to_string(result.wall_time_ms) + "ms]");
  pike::Error err{};
  if (ok) {
    if (!shaped.body.empty()) {
      AppendSection(body, shaped.body);
    } else if (!result.emitted_images.empty()) {
      const std::size_t n = result.emitted_images.size();
      AppendSection(body, "[attached " + std::to_string(n) +
                              (n == 1U ? " image]" : " images]"));
    } else {
      AppendSection(body, "(no output)");
    }
    append_notices(body);
    AppendSection(body, overflow_store_notice);
  } else {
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
    if (diag.empty()) {
      diag = !result.worker_stderr.empty()
                 ? result.worker_stderr
                 : ("Script execution ended with status '" +
                    std::string{stop_name} + "'");
    }
    AppendSection(body, diag);
    AppendSection(body, shaped.body);
    append_notices(body);
    AppendSection(body, FormatExecutedCallsSummary(result, counts));
    if (const std::string hint = BuildCodemodeFailureHint(result, options);
        !hint.empty()) {
      AppendSection(body, hint);
    }
    const std::string err_summary =
        (result.error_message.has_value() && !result.error_message->empty())
            ? *result.error_message
            : ("codemode " + std::string{stop_name});
    err = pike::MakeError(result.declined_by_user
                              ? pike::ErrorCode::kPermissionDenied
                              : ErrorCodeForStop(result.stop),
                          err_summary);
  }

  std::vector<std::optional<std::string>> saved_image_paths;
  if (!result.emitted_images.empty()) {
    saved_image_paths.reserve(result.emitted_images.size());
    for (std::size_t i = 0U; i < result.emitted_images.size(); ++i) {
      saved_image_paths.push_back(
          SaveEmittedImage(result.emitted_images[i], i, options.spill_config));
    }
    if (const auto& saved0 = saved_image_paths[0]; saved0.has_value()) {
      AppendSection(body, "[image saved to " + *saved0 + "]");
    }
  }

  std::vector<pike::ai::ContentBlock> content_blocks;
  if (!result.emitted_images.empty()) {
    content_blocks.reserve(result.emitted_images.size() * 2U);
    content_blocks.push_back(pike::ai::TextBlock{.text = body});
    content_blocks.push_back(result.emitted_images[0]);
    for (std::size_t i = 1U; i < result.emitted_images.size(); ++i) {
      if (const auto& saved = saved_image_paths[i]; saved.has_value()) {
        const std::string note = "[image saved to " + *saved + "]";
        AppendSection(body, note);
        content_blocks.push_back(pike::ai::TextBlock{.text = note});
      }
      content_blocks.push_back(result.emitted_images[i]);
    }
  }

  using pike::ai::ToolEffect;
  ToolEffect script_effect =
      result.spawn_failed
          ? ToolEffect::kNotStarted
          : (committed_store_writes.empty() ? ToolEffect::kDefinitelyNoEffect
                                            : ToolEffect::kTookEffect);
  for (const NestedCallSummary& c : result.calls) {
    if (c.effect == ToolEffect::kUnknown) {
      script_effect = c.effect;
      break;
    }
    if (c.effect == ToolEffect::kTookEffect) script_effect = c.effect;
  }

  return ToolOutcome{
      .tool_call_id = request.id,
      .name = request.name,
      .success = ok,
      .effect = script_effect,
      .content = std::move(body),
      .content_blocks = std::move(content_blocks),
      .structured_json = std::move(details_json),
      .spilled_output_path = shaped.spill_path,
      .raw_byte_size = static_cast<std::size_t>(shaped.total_bytes),
      .error = std::move(err),
      .error_presentation = ToolErrorPresentation::kToolRenderedBody,
      .codemode_store_writes = std::move(committed_store_writes),
  };
}

std::string FormatSingleLinePreview(std::string_view raw,
                                    std::size_t max_bytes) {
  std::string out;
  out.reserve(std::min(raw.size(), max_bytes + 4U));
  bool prev_space = true;
  bool truncated = false;
  for (const char ch : raw) {
    const bool is_ws = ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' ||
                       static_cast<unsigned char>(ch) < 0x20U;
    if (is_ws) {
      if (!prev_space) {
        if (out.size() >= max_bytes) {
          truncated = true;
          break;
        }
        out.push_back(' ');
        prev_space = true;
      }
      continue;
    }
    if (out.size() >= max_bytes) {
      truncated = true;
      break;
    }
    out.push_back(ch);
    prev_space = false;
  }
  while (!out.empty() && out.back() == ' ') {
    out.pop_back();
  }
  if (!truncated && out.size() <= max_bytes) {
    return out;
  }
  std::size_t len = max_bytes >= 3U ? (max_bytes - 3U) : max_bytes;
  if (len < out.size()) {
    while (len > 0U &&
           (static_cast<unsigned char>(out[len]) & 0xC0U) == 0x80U) {
      --len;
    }
    out.resize(len);
  }
  while (!out.empty() && out.back() == ' ') {
    out.pop_back();
  }
  if (max_bytes >= 3U) {
    out.append("...");
  }
  return out;
}

std::uint64_t ElapsedMs(pike::EventLoop::Deadline start,
                        pike::EventLoop::Deadline end) noexcept {
  return end <= start
             ? 0U
             : static_cast<std::uint64_t>(
                   std::chrono::duration_cast<std::chrono::milliseconds>(end -
                                                                         start)
                       .count());
}

struct QueuedCall {
  std::uint64_t call_id{0};
  std::string name{};
  std::string arguments_json{};
  bool read_only{false};
  std::optional<detail::WriteTarget> write_target{};
};

}  // namespace

struct CodemodeExecutor::WorkerPipe {
  pike::OpId op{0};
  bool alive{true};
  std::weak_ptr<CodemodeExecutor::RunSession> active{};
};

struct CodemodeExecutor::RunSession
    : std::enable_shared_from_this<CodemodeExecutor::RunSession> {
  RunSession(pike::WeakHandle<CodemodeExecutor> exec_owner, ToolCallRequest req,
             std::uint64_t eff_timeout_ms,
             std::optional<std::uint64_t> req_timeout_ms, bool clamped_timeout,
             pike::EventLoop::Deadline start_time, RenderOptions render_opts,
             NestedCallHost call_host, CodemodeExecutor::CompletionCallback cb)
      : owner(std::move(exec_owner)),
        request(std::move(req)),
        started_at(start_time),
        remaining_timeout(eff_timeout_ms),
        timeout_resumed_at(start_time),
        render_options(std::move(render_opts)),
        host(std::move(call_host)),
        max_concurrent(host.max_concurrent_nested_calls),
        max_total_calls(host.max_tool_calls),
        on_complete(std::move(cb)) {
    result.effective_timeout_ms = eff_timeout_ms;
    result.requested_timeout_ms = req_timeout_ms;
    result.timeout_clamped = clamped_timeout;
  }

  void EmitProgressNow(pike::EventLoop::Deadline now) {
    progress_dirty = false;
    progress_emitted_any = true;
    last_progress_emit = now;
    if (CodemodeExecutor* exec = owner.Get();
        exec != nullptr && exec->HasProgressObserver()) {
      exec->EmitProgress(request.id, request.name,
                         BuildProgressWireJson(result.calls));
    }
  }

  void MarkProgressDirty() {
    if (finished) return;
    progress_dirty = true;
    CodemodeExecutor* exec = owner.Get();
    if (exec == nullptr || !exec->HasProgressObserver()) return;
    const auto now = pike::EventLoop::Now();
    if (!progress_emitted_any ||
        (now >= last_progress_emit &&
         (now - last_progress_emit) >= kProgressThrottle)) {
      progress_timer.Cancel();
      EmitProgressNow(now);
      return;
    }
    if (!progress_timer.Active()) {
      const auto elapsed =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              now - last_progress_emit);
      const auto remaining = elapsed >= kProgressThrottle
                                 ? std::chrono::milliseconds{0}
                                 : (kProgressThrottle - elapsed);
      auto self = shared_from_this();
      progress_timer.ScheduleAfter(exec->Loop(), remaining, [self]() {
        if (!self->finished && self->progress_dirty) {
          self->EmitProgressNow(pike::EventLoop::Now());
        }
      });
    }
  }

  void Finish(std::optional<ScriptStop> override_stop = std::nullopt,
              std::optional<std::string> override_error = std::nullopt) {
    if (finished) return;
    finished = true;
    script_settled = true;
    progress_timer.Cancel();
    timeout_timer.Cancel();
    AbortNestedCalls();
    active_nested_ops.clear();

    if (override_stop.has_value()) {
      result.stop = *override_stop;
      result.error_message = std::move(override_error);
      result.error_stack.reset();
    }
    if (result.stop != ScriptStop::kCompleted) {
      result.store_writes.clear();
    }
    const auto now = pike::EventLoop::Now();
    if (timer_paused_at.has_value()) {
      if (now > *timer_paused_at) {
        total_paused += std::chrono::duration_cast<std::chrono::milliseconds>(
            now - *timer_paused_at);
      }
      timer_paused_at.reset();
    }
    const std::uint64_t raw_wall_ms = ElapsedMs(started_at, now);
    const auto paused_ms = static_cast<std::uint64_t>(
        std::max<std::int64_t>(0, total_paused.count()));
    result.wall_time_ms =
        raw_wall_ms > paused_ms ? (raw_wall_ms - paused_ms) : 0U;
    result.declined_by_user = declined_by_user;

    for (NestedCallSummary& call : result.calls) {
      if (call.status == NestedCallStatus::kRunning) {
        call.status = NestedCallStatus::kCancelled;
        if (!call.duration_ms.has_value()) {
          if (const auto it = call_started_at.find(call.call_id);
              it != call_started_at.end()) {
            call.duration_ms = ElapsedMs(it->second, now);
            call_started_at.erase(it);
          } else {
            call.duration_ms = 0U;
          }
        }
        progress_dirty = true;
      }
    }
    if (progress_dirty && !result.calls.empty()) EmitProgressNow(now);
    auto keep_alive = shared_from_this();
    if (CodemodeExecutor* exec = owner.Get(); exec != nullptr) {
      exec->ReleaseSession(keep_alive);
    }
    if (auto cb = std::move(on_complete)) {
      cb(RenderScriptOutcome(request, result, render_options));
    }
  }

  void AbortNestedCalls() {
    abort_nested_requested = true;
    bool changed = false;
    for (const QueuedCall& queued : pending_queue) {
      if (const auto it = call_index_by_id.find(queued.call_id);
          it != call_index_by_id.end() && it->second < result.calls.size()) {
        NestedCallSummary& s = result.calls[it->second];
        if (s.status != NestedCallStatus::kCancelled) {
          s.status = NestedCallStatus::kCancelled;
          s.effect = pike::ai::ToolEffect::kNotStarted;
          if (!s.duration_ms.has_value()) s.duration_ms = 0U;
          changed = true;
        }
      }
    }
    pending_queue.clear();
    if (changed && !finished) MarkProgressDirty();
    nested_cancel.Cancel();
  }

  void ForceTeardown(pike::ProcDriver& procs) {
    progress_timer.Cancel();
    timeout_timer.Cancel();
    if (finished) return;
    cancelled = true;
    script_settled = true;
    pending_queue.clear();
    nested_cancel.Cancel();
    auto ops = std::move(active_nested_ops);
    active_nested_ops.clear();
    for (auto& [cid, nested_op] : ops) {
      (void)cid;
      nested_op.Cancel();
    }
    auto dops = std::move(active_discover_ops);
    active_discover_ops.clear();
    for (auto& [rid, dop] : dops) {
      (void)rid;
      dop.Cancel();
    }
    if (worker_pipe) {
      worker_pipe->active.reset();
      worker_pipe.reset();
    }
    if (op != 0 && !exited) {
      stdin_closed = true;
      (void)procs.CloseStdin(op);
      (void)procs.Cancel(op);
    }
    Finish(ScriptStop::kAborted, "Script execution was interrupted");
  }

  void PauseTimer() {
    ++timer_pause_depth;
    if (timer_pause_depth != 1U || finished || script_settled || cancelled ||
        host_timed_out || declined_by_user) {
      return;
    }
    const auto now = pike::EventLoop::Now();
    timer_paused_at = now;
    if (result.effective_timeout_ms > 0U && timeout_timer.Active()) {
      timeout_timer.Cancel();
      const auto elapsed =
          now > timeout_resumed_at
              ? std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - timeout_resumed_at)
              : std::chrono::milliseconds{0};
      remaining_timeout = elapsed >= remaining_timeout
                              ? std::chrono::milliseconds{1}
                              : (remaining_timeout - elapsed);
    }
    SendWire(HostTimerControlWire{.type = "pause_timer"}, "");
  }

  void ResumeTimer() {
    if (timer_pause_depth == 0U) {
      return;
    }
    --timer_pause_depth;
    if (timer_pause_depth != 0U) {
      return;
    }
    const auto now = pike::EventLoop::Now();
    if (timer_paused_at.has_value()) {
      if (now > *timer_paused_at) {
        total_paused += std::chrono::duration_cast<std::chrono::milliseconds>(
            now - *timer_paused_at);
      }
      timer_paused_at.reset();
    }
    if (finished || script_settled || cancelled || host_timed_out ||
        declined_by_user) {
      return;
    }
    SendWire(HostTimerControlWire{.type = "resume_timer"}, "");
    if (result.effective_timeout_ms > 0U) {
      timeout_resumed_at = now;
      if (CodemodeExecutor* exec = owner.Get(); exec != nullptr) {
        timeout_timer.ScheduleAfter(
            exec->Loop(), remaining_timeout,
            [weak_session = std::weak_ptr<RunSession>{shared_from_this()}]() {
              if (auto s = weak_session.lock()) {
                s->OnTimeout();
              }
            });
      }
    }
  }

  void MaybeFinalize() {
    if (finished || !exited || in_flight_calls > 0U) return;
    if (declined_by_user) {
      Finish(ScriptStop::kScriptError, declined_error);
      return;
    }
    if (cancelled) {
      Finish(ScriptStop::kAborted, "Script execution was interrupted");
      return;
    }
    if (host_timed_out && !has_complete) {
      Finish(ScriptStop::kTimedOut,
             "Script execution timed out after " +
                 std::to_string(result.effective_timeout_ms) + "ms");
      return;
    }
    if (call_limit_exceeded && !has_complete) {
      Finish(ScriptStop::kCallLimitExceeded,
             "Script exceeded maximum nested tool call limit (" +
                 std::to_string(max_total_calls) + ")");
      return;
    }
    if (has_complete) {
      Finish();
      return;
    }
    const pike::ProcDriver::Outcome outcome =
        exit_outcome.value_or(pike::ProcDriver::Outcome{});
    if (!transport_error.empty()) {
      Finish(ScriptStop::kWorkerFailed, transport_error);
    } else if (outcome.reason == pike::ProcDriver::ExitReason::kCancelled) {
      Finish(ScriptStop::kAborted, "Script execution was interrupted");
    } else if (outcome.reason == pike::ProcDriver::ExitReason::kTimeout) {
      Finish(ScriptStop::kTimedOut,
             "Script execution timed out after " +
                 std::to_string(result.effective_timeout_ms) + "ms");
    } else if (outcome.reason == pike::ProcDriver::ExitReason::kSpawnFailed) {
      result.spawn_failed = true;
      Finish(ScriptStop::kWorkerFailed,
             outcome.SpawnError("failed to spawn codemode worker").message);
    } else {
      Finish(ScriptStop::kWorkerFailed,
             outcome.reason == pike::ProcDriver::ExitReason::kSignaled
                 ? ("codemode worker terminated by signal " +
                    std::to_string(outcome.term_signal))
                 : ("codemode worker exited unexpectedly (code " +
                    std::to_string(outcome.exit_code) + ")"));
    }
  }

  template <typename WireT>
  void SendWire(const WireT& msg, std::string_view fail_msg) {
    if (finished || op == 0 || stdin_closed) {
      return;
    }
    const std::string payload = pike::json::ToJsonString(msg);
    if (payload.empty()) {
      FailTransport(std::string{fail_msg});
      return;
    }
    if (!framer.EnqueueLine(payload).has_value()) {
      FailTransport("codemode IPC outbound frame exceeded buffer limit");
      return;
    }
    FlushOutbound();
  }

  void SendCancelAndStopWorker(CodemodeExecutor& exec) {
    if (!stdin_closed) {
      SendWire(HostCancelScriptWire{}, "");
      stdin_closed = true;
      (void)exec.Procs().CloseStdin(op);
    }
    (void)exec.Procs().Cancel(op);
  }

  void FlushOutbound() {
    CodemodeExecutor* exec = owner.Get();
    if (finished || op == 0 || stdin_closed || !framer.HasPendingWrite() ||
        exec == nullptr) {
      return;
    }
    const auto flushed =
        framer.Flush([exec, op_id = op](std::string_view data) {
          return exec->Procs().WriteStdin(op_id, data);
        });
    if (!flushed.has_value()) {
      if (flushed.error().code == pike::ErrorCode::kCancelled) {
        stdin_closed = true;
        framer.ClearOutbound();
        return;
      }
      FailTransport("failed to write to codemode worker stdin: " +
                    flushed.error().message);
    }
  }

  void FailTransport(std::string message) {
    if (transport_error.empty()) {
      transport_error = std::move(message);
    }
    script_settled = true;
    AbortNestedCalls();
    if (CodemodeExecutor* exec = owner.Get();
        exec != nullptr && op != 0 && !exited) {
      (void)exec->Procs().Cancel(op);
    }
  }

  void HandleToolCallFrame(pike::json::View root) {
    auto parsed = pike::json::FromJson<WorkerToolCallWire>(root);
    if (!parsed.has_value()) {
      FailTransport("codemode worker sent malformed tool_call frame");
      return;
    }
    if (finished || script_settled || cancelled || call_limit_exceeded) {
      return;
    }
    if (max_total_calls > 0U && total_calls_seen >= max_total_calls) {
      call_limit_exceeded = true;
      script_settled = true;
      AbortNestedCalls();
      if (CodemodeExecutor* exec = owner.Get();
          exec != nullptr && op != 0 && !exited) {
        SendCancelAndStopWorker(*exec);
      }
      return;
    }
    ++total_calls_seen;
    const bool read_only = host.is_read_only && host.is_read_only(parsed->name);
    std::optional<detail::WriteTarget> write_target;
    if (!read_only && host.write_target) {
      write_target = host.write_target(parsed->name, parsed->arguments_json);
    }
    call_index_by_id.emplace(parsed->call_id, result.calls.size());
    result.calls.push_back(NestedCallSummary{
        .call_id = parsed->call_id,
        .name = parsed->name,
        .args_preview = FormatSingleLinePreview(parsed->arguments_json,
                                                kMaxCallArgsPreviewChars),
        .read_only = read_only,
    });
    pending_queue.push_back(QueuedCall{
        .call_id = parsed->call_id,
        .name = std::move(parsed->name),
        .arguments_json = std::move(parsed->arguments_json),
        .read_only = read_only,
        .write_target = std::move(write_target),
    });
    MarkProgressDirty();
    if (!finished) {
      DrainQueue();
    }
  }

  [[nodiscard]] bool CanStartQueuedCall(const QueuedCall& next) const noexcept {
    if (global_barrier_in_flight) return false;
    if (max_concurrent > 0U && in_flight_calls >= max_concurrent) return false;
    if (next.read_only) {
      return active_write_targets.empty();
    }
    if (next.write_target.has_value()) {
      return in_flight_read_only == 0U &&
             std::ranges::none_of(active_write_targets,
                                  [&](const auto& active) {
                                    return detail::WriteTargetsConflict(
                                        active.second, *next.write_target);
                                  });
    }
    return in_flight_calls == 0U;
  }

  void DrainQueue() {
    if (draining_queue) {
      return;
    }
    draining_queue = true;
    while (!pending_queue.empty() && !finished && !script_settled &&
           !cancelled && !call_limit_exceeded) {
      if (!CanStartQueuedCall(pending_queue.front())) {
        break;
      }
      QueuedCall call = std::move(pending_queue.front());
      pending_queue.pop_front();
      StartQueuedCall(std::move(call));
    }
    draining_queue = false;
  }

  void StartQueuedCall(QueuedCall call) {
    if (!host.start_call) {
      SendResult("tool_result", call.call_id,
                 {.ok = false, .value = "nested tool dispatch is unavailable"});
      return;
    }
    ++in_flight_calls;
    if (call.read_only) {
      ++in_flight_read_only;
    } else if (call.write_target.has_value()) {
      active_write_targets.emplace(call.call_id, std::move(*call.write_target));
    } else {
      global_barrier_in_flight = true;
    }
    const std::uint64_t cid = call.call_id;
    const bool was_read_only = call.read_only;
    call_started_at.emplace(cid, pike::EventLoop::Now());
    auto completed_sync = std::make_shared<bool>(false);
    auto self = shared_from_this();
    std::weak_ptr<RunSession> weak_self{self};
    pike::AsyncOp nested_op = host.start_call(
        cid, std::move(call.name), std::move(call.arguments_json),
        nested_cancel.Token(),
        [weak_self](bool waiting) {
          if (auto s = weak_self.lock()) {
            if (waiting) {
              s->PauseTimer();
            } else {
              s->ResumeTimer();
            }
          }
        },
        [self, cid, was_read_only, completed_sync](HostReply res) mutable {
          *completed_sync = true;
          self->OnNestedCallFinished(cid, was_read_only, std::move(res));
        });
    if (!*completed_sync && nested_op.cancel) {
      active_nested_ops.emplace(cid, std::move(nested_op));
    }
  }

  void SendResult(std::string_view type, std::uint64_t id, HostReply res) {
    if (finished || script_settled || cancelled || call_limit_exceeded ||
        stdin_closed) {
      return;
    }
    SendWire(HostResultWire{.type = std::string{type},
                            .id = id,
                            .ok = res.ok,
                            .is_json = res.is_json,
                            .value = std::move(res.value)},
             "failed to serialize codemode result frame");
  }

  void OnNestedCallFinished(std::uint64_t call_id, bool was_read_only,
                            HostReply res) {
    auto keep_alive = shared_from_this();
    active_nested_ops.erase(call_id);
    if (in_flight_calls > 0U) {
      --in_flight_calls;
    }
    if (was_read_only) {
      if (in_flight_read_only > 0U) --in_flight_read_only;
    } else if (active_write_targets.erase(call_id) == 0U) {
      global_barrier_in_flight = false;
    }
    if (const auto idx_it = call_index_by_id.find(call_id);
        idx_it != call_index_by_id.end() &&
        idx_it->second < result.calls.size()) {
      NestedCallSummary& s = result.calls[idx_it->second];
      if (const auto st = call_started_at.find(call_id);
          st != call_started_at.end()) {
        s.duration_ms = ElapsedMs(st->second, pike::EventLoop::Now());
        call_started_at.erase(st);
      } else if (!s.duration_ms.has_value()) {
        s.duration_ms = 0U;
      }
      s.effect = res.effect;
      if (res.ok) {
        s.status = NestedCallStatus::kOk;
      } else if (abort_nested_requested && (res.value == "Operation aborted" ||
                                            res.value == "Command aborted")) {
        s.status = NestedCallStatus::kCancelled;
      } else {
        s.status = NestedCallStatus::kError;
        if (!res.value.empty()) {
          s.error =
              FormatSingleLinePreview(res.value, kMaxCallErrorPreviewChars);
        }
      }
    }
    if (finished) {
      return;
    }
    MarkProgressDirty();
    if (finished) {
      return;
    }
    if (res.terminate_script_declined && !script_settled && !cancelled) {
      declined_by_user = true;
      declined_error = res.value;
      script_settled = true;
      timeout_timer.Cancel();
      AbortNestedCalls();
      if (CodemodeExecutor* exec = owner.Get();
          exec != nullptr && op != 0 && !exited) {
        SendCancelAndStopWorker(*exec);
      }
      MaybeFinalize();
      return;
    }
    if (!script_settled && !cancelled && !call_limit_exceeded) {
      SendResult("tool_result", call_id, std::move(res));
      DrainQueue();
    }
    MaybeFinalize();
  }

  void OnStdout(std::string_view chunk) {
    auto keep_alive = shared_from_this();
    if (finished || chunk.empty()) {
      return;
    }
    const pike::Status st =
        framer.Feed(chunk, [this](std::string_view line) -> pike::Status {
          HandleWorkerFrame(line);
          return (finished || !transport_error.empty())
                     ? pike::Fail(pike::ErrorCode::kCancelled,
                                  "session stopped")
                     : pike::Ok();
        });
    if (!st.has_value() && !finished &&
        st.error().code == pike::ErrorCode::kProtocolError) {
      FailTransport("codemode worker emitted an oversized IPC frame");
    }
  }

  void OnStderr(std::string_view chunk) {
    if (!chunk.empty() && result.worker_stderr.size() < kMaxWorkerStderrBytes) {
      result.worker_stderr.append(
          chunk.substr(0, kMaxWorkerStderrBytes - result.worker_stderr.size()));
    }
  }

  void HandleWorkerFrame(std::string_view line) {
    const auto doc = pike::json::ParseDoc(line);
    const std::optional<std::string_view> frame_type =
        (doc.has_value() && doc->Root().IsObject())
            ? doc->Root().GetString("type")
            : std::nullopt;
    if (!frame_type.has_value()) {
      FailTransport("codemode worker sent malformed IPC JSON frame");
      return;
    }
    const pike::json::View root = doc->Root();
    if (*frame_type == "output") {
      auto parsed = pike::json::FromJson<WorkerOutputWire>(root);
      if (!parsed.has_value()) {
        FailTransport("codemode worker sent malformed output frame");
        return;
      }
      result.output_truncated_in_worker =
          result.output_truncated_in_worker || parsed->truncated;
      if (parsed->channel == "text") {
        result.text_items.push_back(std::move(parsed->text));
      } else if (parsed->channel == "console") {
        result.console_entries.push_back({.level = std::move(parsed->level),
                                          .text = std::move(parsed->text)});
      } else if (parsed->channel == "image" && !parsed->text.empty() &&
                 !parsed->mime_type.empty()) {
        result.emitted_images.push_back(pike::ai::ImageBlock{
            .data = std::move(parsed->text),
            .mime_type = std::move(parsed->mime_type),
        });
      }
      return;
    }
    if (*frame_type == "tool_call") {
      HandleToolCallFrame(root);
      return;
    }
    if (*frame_type == "discover") {
      auto parsed = pike::json::FromJson<WorkerDiscoverWire>(root);
      if (!parsed.has_value()) {
        FailTransport("codemode worker sent malformed discover frame");
        return;
      }
      if (const auto wait_ns = FindPendingDiscoverNamespace(*parsed);
          wait_ns.has_value() && host.wait_pending_namespace) {
        const std::uint64_t rid = parsed->request_id;
        auto req_copy = std::move(*parsed);
        auto self = shared_from_this();
        auto completed_sync = std::make_shared<bool>(false);
        pike::AsyncOp wait_op = host.wait_pending_namespace(
            *wait_ns, [self, rid, req_copy = std::move(req_copy),
                       completed_sync](bool) mutable {
              *completed_sync = true;
              self->active_discover_ops.erase(rid);
              if (self->finished || self->script_settled || self->cancelled) {
                return;
              }
              HostReply res =
                  self->host.handle_discover
                      ? self->host.handle_discover(req_copy)
                      : HostReply{.ok = false,
                                  .value = "tool discovery is unavailable"};
              self->SendResult("discover_result", rid, std::move(res));
            });
        if (!*completed_sync && wait_op.cancel) {
          active_discover_ops.emplace(rid, std::move(wait_op));
        }
        return;
      }
      HostReply res = host.handle_discover
                          ? host.handle_discover(*parsed)
                          : HostReply{.ok = false,
                                      .value = "tool discovery is unavailable"};
      SendResult("discover_result", parsed->request_id, std::move(res));
      return;
    }
    if (*frame_type == "complete") {
      if (has_complete) {
        return;
      }
      auto parsed = pike::json::FromJson<WorkerCompleteWire>(root);
      if (!parsed.has_value()) {
        FailTransport("codemode worker sent malformed completion frame");
        return;
      }
      timeout_timer.Cancel();
      script_settled = true;
      has_complete = true;
      result.stop = ParseScriptStopName(parsed->script_stop);
      result.return_value = std::move(parsed->return_value);
      result.exited_early = parsed->exited_early;
      result.error_message = std::move(parsed->error_message);
      result.error_stack = std::move(parsed->error_stack);
      result.output_truncated_in_worker = result.output_truncated_in_worker ||
                                          parsed->output_truncated_in_worker;
      if (result.stop == ScriptStop::kCompleted) {
        result.store_writes = std::move(parsed->store_writes);
      } else {
        result.store_writes.clear();
      }
      AbortNestedCalls();
      const bool can_reuse =
          parsed->keep_alive && worker_pipe != nullptr && worker_pipe->alive &&
          !cancelled && !host_timed_out && !call_limit_exceeded &&
          transport_error.empty() && !stdin_closed && in_flight_calls == 0U &&
          !framer.HasPendingWrite() &&
          (result.stop == ScriptStop::kCompleted ||
           result.stop == ScriptStop::kScriptError);
      if (can_reuse) {
        auto pipe = std::move(worker_pipe);
        op = 0;
        exited = true;
        if (CodemodeExecutor* exec = owner.Get(); exec != nullptr) {
          exec->ReturnWarmWorker(std::move(pipe));
        }
        MaybeFinalize();
        return;
      }
      if (CodemodeExecutor* exec = owner.Get();
          exec != nullptr && !stdin_closed && op != 0) {
        stdin_closed = true;
        (void)exec->Procs().CloseStdin(op);
      }
      return;
    }
    FailTransport("codemode worker sent unsupported IPC frame type '" +
                  std::string{*frame_type} + "'");
  }

  void OnExit(const pike::ProcDriver::Outcome& outcome) {
    auto keep_alive = shared_from_this();
    exited = true;
    exit_outcome = outcome;
    script_settled = true;
    AbortNestedCalls();
    MaybeFinalize();
  }

  void OnTimeout() {
    auto keep_alive = shared_from_this();
    if (finished || script_settled || cancelled || host_timed_out) {
      return;
    }
    host_timed_out = true;
    script_settled = true;
    AbortNestedCalls();
    CodemodeExecutor* exec = owner.Get();
    if (exec == nullptr || op == 0 || exited) {
      exited = true;
      MaybeFinalize();
      return;
    }
    SendCancelAndStopWorker(*exec);
  }

  void Cancel() {
    auto keep_alive = shared_from_this();
    if (finished || cancelled) {
      return;
    }
    timeout_timer.Cancel();
    cancelled = true;
    script_settled = true;
    AbortNestedCalls();
    CodemodeExecutor* exec = owner.Get();
    if (exec == nullptr || op == 0 || exited) {
      exited = true;
      MaybeFinalize();
      return;
    }
    SendCancelAndStopWorker(*exec);
  }

  pike::WeakHandle<CodemodeExecutor> owner{};
  ToolCallRequest request{};
  pike::EventLoop::Deadline started_at{};
  std::chrono::milliseconds remaining_timeout{0};
  pike::EventLoop::Deadline timeout_resumed_at{};
  std::size_t timer_pause_depth{0};
  std::optional<pike::EventLoop::Deadline> timer_paused_at{};
  std::chrono::milliseconds total_paused{0};
  RenderOptions render_options{};
  NestedCallHost host{};
  std::size_t max_concurrent{kDefaultMaxConcurrentNestedCalls};
  std::size_t max_total_calls{kDefaultMaxToolCalls};
  CodemodeExecutor::CompletionCallback on_complete{};
  ScriptRunResult result{};
  pike::CancelSource nested_cancel{};
  std::shared_ptr<WorkerPipe> worker_pipe{};
  pike::OpId op{0};
  pike::PipeFramer framer{pike::PipeFramerLimits{
      .max_inbound_line_bytes = kMaxIpcFrameBytes,
      .max_outbound_bytes = kMaxIpcFrameBytes,
      .skip_empty_lines = true,
  }};
  std::string transport_error{};
  std::unordered_map<std::uint64_t, std::size_t> call_index_by_id{};
  std::unordered_map<std::uint64_t, pike::EventLoop::Deadline>
      call_started_at{};
  std::deque<QueuedCall> pending_queue{};
  std::optional<std::string> FindPendingDiscoverNamespace(
      const WorkerDiscoverWire& req) const {
    if (host.pending_namespaces.empty()) return std::nullopt;
    auto is_pending = [&](std::string_view ns) -> bool {
      return std::find(host.pending_namespaces.begin(),
                       host.pending_namespaces.end(),
                       ns) != host.pending_namespaces.end();
    };
    auto match_token =
        [&](std::string_view token) -> std::optional<std::string> {
      if (is_pending(token)) return std::string{token};
      if (token.starts_with("mcp__")) {
        const std::size_t sep = token.find("__", 5U);
        if (sep != std::string_view::npos && sep > 5U) {
          const std::string_view ns = token.substr(5U, sep - 5U);
          if (is_pending(ns)) return std::string{ns};
        }
      }
      return std::nullopt;
    };
    if (!req.name.empty()) {
      if (auto hit = match_token(req.name)) return hit;
    }
    if (req.namespace_filter.has_value()) {
      if (auto hit = match_token(*req.namespace_filter)) return hit;
    }
    if (req.action == "api" && req.args_json.has_value()) {
      if (auto doc = pike::json::ParseDoc(*req.args_json);
          doc.has_value() && doc->Root().IsArray()) {
        for (auto it = doc->Root().ArrayIter(); it.Next();) {
          if (const auto s = it.Value().AsString()) {
            if (auto hit = match_token(*s)) return hit;
          } else if (it.Value().IsObject()) {
            if (const auto ns = it.Value().GetString("namespace")) {
              if (auto hit = match_token(*ns)) return hit;
            }
          }
        }
      }
    }
    return std::nullopt;
  }

  std::unordered_map<std::uint64_t, pike::AsyncOp> active_nested_ops{};
  std::unordered_map<std::uint64_t, pike::AsyncOp> active_discover_ops{};
  std::size_t in_flight_calls{0};
  std::size_t in_flight_read_only{0};
  std::size_t total_calls_seen{0};
  bool global_barrier_in_flight{false};
  std::unordered_map<std::uint64_t, detail::WriteTarget> active_write_targets{};
  bool draining_queue{false};
  bool abort_nested_requested{false};
  bool has_complete{false};
  std::optional<pike::ProcDriver::Outcome> exit_outcome{};
  bool stdin_closed{false};
  bool script_settled{false};
  bool call_limit_exceeded{false};
  bool declined_by_user{false};
  std::string declined_error{};
  bool host_timed_out{false};
  bool cancelled{false};
  bool exited{false};
  bool finished{false};
  bool progress_dirty{false};
  bool progress_emitted_any{false};
  pike::EventLoop::Deadline last_progress_emit{};
  pike::ScopedLoopTimer progress_timer{};
  pike::ScopedLoopTimer timeout_timer{};
};

CodemodeExecutor::CodemodeExecutor(
    pike::EventLoop& loop, pike::ProcDriver& procs, CodemodeConfig config,
    std::string workspace_root, std::string artifacts_dir,
    ToolPipeline::ProgressObserver progress_observer)
    : loop_(loop),
      procs_(procs),
      config_(std::move(config)),
      workspace_root_(std::move(workspace_root)),
      artifacts_dir_(std::move(artifacts_dir)),
      progress_observer_(std::move(progress_observer)) {}

CodemodeExecutor::~CodemodeExecutor() {
  lifetime_.Invalidate();
  idle_worker_timer_.Cancel();
  auto idle = std::move(idle_workers_);
  idle_workers_.clear();
  for (auto& pipe : idle) {
    if (!pipe) continue;
    pipe->active.reset();
    if (pipe->alive && pipe->op != 0) {
      (void)procs_.CloseStdin(pipe->op);
      (void)procs_.Cancel(pipe->op);
    }
  }
  auto sessions = std::move(active_sessions_);
  active_sessions_.clear();
  for (const std::shared_ptr<RunSession>& session : sessions) {
    if (session) {
      session->ForceTeardown(procs_);
    }
  }
  if (!fallback_spill_dir_.empty()) {
    std::error_code ec;
    (void)std::filesystem::remove_all(fallback_spill_dir_, ec);
    fallback_spill_dir_.clear();
  }
}

void CodemodeExecutor::ReleaseSession(
    const std::shared_ptr<RunSession>& session) {
  active_sessions_.erase(session);
}

void CodemodeExecutor::ReturnWarmWorker(std::shared_ptr<WorkerPipe> pipe) {
  if (!pipe || !pipe->alive || pipe->op == 0) {
    return;
  }
  pipe->active.reset();
  std::erase_if(idle_workers_, [](const std::shared_ptr<WorkerPipe>& p) {
    return !p || !p->alive || p->op == 0;
  });
  if (idle_workers_.size() < kMaxWarmWorkers) {
    idle_workers_.push_back(std::move(pipe));
    const auto weak = lifetime_.Weak();
    idle_worker_timer_.ScheduleAfter(loop_, std::chrono::seconds{30}, [weak]() {
      if (CodemodeExecutor* exec = weak.Get(); exec != nullptr) {
        exec->ReapIdleWorkers();
      }
    });
    return;
  }
  (void)procs_.CloseStdin(pipe->op);
}

void CodemodeExecutor::ReapIdleWorkers() {
  idle_worker_timer_.Cancel();
  auto idle = std::move(idle_workers_);
  idle_workers_.clear();
  for (auto& pipe : idle) {
    if (!pipe) continue;
    pipe->active.reset();
    if (pipe->alive && pipe->op != 0) {
      (void)procs_.CloseStdin(pipe->op);
    }
  }
}

void CodemodeExecutor::UpdateWorkspaceRoot(std::string workspace_root) {
  workspace_root_ = std::move(workspace_root);
}

void CodemodeExecutor::SetProgressObserver(
    ToolPipeline::ProgressObserver observer) {
  progress_observer_ = std::move(observer);
}

void CodemodeExecutor::EmitProgress(std::string tool_call_id,
                                    std::string tool_name,
                                    std::string progress_json) {
  if (auto observer = progress_observer_) {
    observer(ToolProgressUpdate{
        .tool_call_id = std::move(tool_call_id),
        .tool_name = std::move(tool_name),
        .progress_json = std::move(progress_json),
    });
  }
}

pike::AsyncOp CodemodeExecutor::StartScript(const ToolCallRequest& request,
                                            const detail::CodemodeArgs& args,
                                            std::string session_id,
                                            NestedCallHost host,
                                            CompletionCallback on_complete) {
  const std::uint64_t default_timeout_ms = config_.default_timeout_ms;
  const std::uint64_t max_timeout_ms =
      OrDefault(config_.max_timeout_ms, kMaxTimeoutMs);
  const std::uint64_t requested_or_default =
      args.timeout_ms.value_or(default_timeout_ms);
  const std::uint64_t effective_timeout_ms =
      requested_or_default > 0U ? std::min(requested_or_default, max_timeout_ms)
                                : 0U;
  const bool timeout_clamped =
      args.timeout_ms.has_value() && *args.timeout_ms > max_timeout_ms;

  static_assert(kDefaultMaxOutputTokens ==
                CodemodeConfig::kDefaultMaxOutputTokens);
  constexpr std::uint64_t kDefaultScriptMaxLines = 2'000U;
  const std::uint64_t default_lines =
      OrDefault(config_.max_output_lines, kDefaultScriptMaxLines);
  const std::uint64_t default_tokens =
      OrDefault(config_.max_output_est_tokens, kDefaultMaxOutputTokens);
  const std::uint64_t default_max_chars =
      OrDefault(config_.max_output_chars, kDefaultMaxOutputTokens * 4U);
  bash_kernel::BashBudget output_budget{
      .max_lines = default_lines,
      .max_chars = default_max_chars,
      .max_est_tokens = default_tokens,
      .per_line_cap = default_max_chars,
  };
  if (args.max_output_tokens.has_value()) {
    const std::uint64_t tok =
        std::max<std::uint64_t>(1U, *args.max_output_tokens);
    output_budget.max_est_tokens = tok;
    output_budget.max_chars = tok > (kDefaultWorkerMaxOutputChars / 4U)
                                  ? kDefaultWorkerMaxOutputChars
                                  : (tok * 4U);
    output_budget.per_line_cap = output_budget.max_chars;
    if (tok > default_tokens) {
      output_budget.max_lines =
          std::max(default_lines, (default_lines * tok + default_tokens - 1U) /
                                      default_tokens);
    }
  }
  std::vector<std::string> available_tool_names;
  available_tool_names.reserve(host.callable_tools.size());
  {
    std::unordered_set<std::string> seen_names;
    for (const CallableToolEntryWire& entry : host.callable_tools) {
      const std::string& name =
          !entry.js_name.empty() ? entry.js_name : entry.raw_name;
      if (!name.empty() && seen_names.insert(name).second) {
        available_tool_names.push_back(name);
      }
    }
  }
  RenderOptions render_opts{
      .output_budget = output_budget,
      .spill_config =
          bash_kernel::RollingSpillConfig{
              .spill_dir = bash_kernel::ResolveSessionSpillDir(
                  artifacts_dir_, workspace_root_, session_id,
                  "pike-codemode-spill", fallback_spill_dir_),
              .file_stem =
                  bash_kernel::SanitizeSpillSegment(request.id, "codemode"),
          },
      .initial_store = host.initial_store,
      .available_tool_names = std::move(available_tool_names),
  };

  const auto started_at = pike::EventLoop::Now();
  const std::uint64_t effective_max_calls = host.max_tool_calls;
  std::vector<CallableToolEntryWire> callable_tools = host.callable_tools;
  std::map<std::string, std::string> initial_store =
      std::move(host.initial_store);
  std::optional<WorkspaceEnvWire> workspace_env = std::move(host.workspace_env);
  std::vector<std::string> pending_namespaces = host.pending_namespaces;

  auto session = std::make_shared<RunSession>(
      lifetime_.Weak(), request, effective_timeout_ms, args.timeout_ms,
      timeout_clamped, started_at, std::move(render_opts), std::move(host),
      std::move(on_complete));
  active_sessions_.insert(session);

  std::shared_ptr<WorkerPipe> pipe;
  while (!idle_workers_.empty()) {
    auto cand = std::move(idle_workers_.back());
    idle_workers_.pop_back();
    if (cand && cand->alive && cand->op != 0) {
      pipe = std::move(cand);
      break;
    }
  }
  if (idle_workers_.empty()) {
    idle_worker_timer_.Cancel();
  }
  if (pipe) {
    pipe->active = session;
    ++warm_worker_reuses_;
  } else {
    pipe = std::make_shared<WorkerPipe>();
    pipe->active = session;

    pike::ProcDriver::SpawnConfig spawn_cfg{};
    spawn_cfg.retain_output = false;
    spawn_cfg.stdin_pipe = true;
    spawn_cfg.merge_stderr = false;
    spawn_cfg.termination_grace = std::chrono::milliseconds{200};

    auto weak_exec = lifetime_.Weak();
    auto spawned = procs_.Spawn(
        {"/proc/self/exe", std::string{kInternalCodemodeWorkerFlag}},
        std::move(spawn_cfg),
        [pipe](pike::ProcDriver::Stream stream, std::string_view data) {
          if (auto active = pipe->active.lock()) {
            if (stream == pike::ProcDriver::Stream::kStdout) {
              active->OnStdout(data);
            } else {
              active->OnStderr(data);
            }
          }
        },
        [pipe, weak_exec](pike::OpId /*op*/,
                          const pike::ProcDriver::Outcome& outcome) {
          pipe->alive = false;
          if (auto active = pipe->active.lock()) {
            active->OnExit(outcome);
          } else if (CodemodeExecutor* exec = weak_exec.Get();
                     exec != nullptr) {
            std::erase(exec->idle_workers_, pipe);
            if (exec->idle_workers_.empty()) {
              exec->idle_worker_timer_.Cancel();
            }
          }
        });

    if (!spawned.has_value()) {
      session->result.spawn_failed = true;
      session->Finish(
          ScriptStop::kWorkerFailed,
          "failed to spawn codemode worker: " + spawned.error().message);
      return {};
    }
    pipe->op = *spawned;
    if (const pike::Status reg = procs_.SetStdinWritableCallback(
            pipe->op,
            [pipe](pike::OpId) {
              if (auto active = pipe->active.lock()) {
                active->FlushOutbound();
              }
            });
        !reg.has_value()) {
      session->worker_pipe = pipe;
      session->op = pipe->op;
      session->FailTransport("failed to register codemode stdin callback: " +
                             reg.error().message);
      return pike::AsyncOp{
          .op = session->op,
          .cancel = [session]() { session->Cancel(); },
      };
    }
  }

  session->worker_pipe = pipe;
  session->op = pipe->op;
  if (effective_timeout_ms > 0U) {
    session->timeout_timer.ScheduleAfter(
        loop_, std::chrono::milliseconds{effective_timeout_ms},
        [weak_session = std::weak_ptr<RunSession>{session}]() {
          if (auto s = weak_session.lock()) {
            s->OnTimeout();
          }
        });
  }

  session->SendWire(
      HostStartScriptWire{
          .type = "start",
          .code = args.code,
          .timeout_ms = effective_timeout_ms,
          .memory_limit_bytes =
              OrDefault(config_.memory_limit_bytes, kDefaultMemoryLimitBytes),
          .max_stack_bytes =
              OrDefault(config_.max_stack_bytes, kDefaultMaxStackBytes),
          .max_output_chars = OrDefault(config_.worker_max_output_chars,
                                        kDefaultWorkerMaxOutputChars),
          .max_output_items = OrDefault(config_.worker_max_output_items,
                                        kDefaultWorkerMaxOutputItems),
          .max_tool_calls = effective_max_calls,
          .persistent = true,
          .callable_tools = std::move(callable_tools),
          .initial_store = std::move(initial_store),
          .workspace_env = std::move(workspace_env),
          .pending_namespaces = std::move(pending_namespaces),
      },
      "failed to serialize codemode start message");

  return pike::AsyncOp{
      .op = session->op,
      .cancel = [session]() { session->Cancel(); },
  };
}

}  // namespace pike::tools::codemode
