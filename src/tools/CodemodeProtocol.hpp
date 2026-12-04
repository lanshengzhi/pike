#pragma once

#include "pike/support/JsonCodec.hpp"
#include "pike/tools/CodemodeDetailsWire.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace pike::tools::codemode {

inline constexpr std::uint64_t kDefaultTimeoutMs = 120'000U;
inline constexpr std::uint64_t kMaxTimeoutMs = 600'000U;
inline constexpr std::uint64_t kDefaultMaxOutputTokens = 12'500U;
inline constexpr std::uint64_t kDefaultMemoryLimitBytes =
    std::uint64_t{128} * 1024U * 1024U;
inline constexpr std::uint64_t kDefaultMaxStackBytes =
    std::uint64_t{512} * 1024U;
inline constexpr std::uint64_t kDefaultWorkerMaxOutputChars =
    std::uint64_t{16} * 1024U * 1024U;
inline constexpr std::uint64_t kDefaultWorkerMaxOutputItems = 100'000U;
inline constexpr std::size_t kDefaultMaxConcurrentNestedCalls = 8U;
inline constexpr std::size_t kDefaultMaxToolCalls = 200U;
inline constexpr std::uint64_t kNestedBashMaxOutputBytes =
    std::uint64_t{1024} * 1024U;
inline constexpr std::size_t kMaxIpcFrameBytes =
    std::size_t{32} * 1024U * 1024U;

// Normalizes a tool name into a valid JavaScript identifier (`[A-Za-z0-9_$]`,
// non-identifier characters replaced with `_`, leading digit prefixed with
// `_`).
[[nodiscard]] inline std::string NormalizeCodemodeIdentifier(
    std::string_view raw_name) {
  if (raw_name.empty()) {
    return "_tool";
  }
  std::string out;
  out.reserve(raw_name.size() + 1U);
  for (const char ch : raw_name) {
    const auto c = static_cast<unsigned char>(ch);
    const bool is_ident = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') || c == '_' || c == '$';
    out.push_back(is_ident ? ch : '_');
  }
  if (out.front() >= '0' && out.front() <= '9') {
    out.insert(out.begin(), '_');
  }
  return out;
}

// Closed terminal outcome of a single Script Execution (ADR-0012, GLOSSARY.md).
enum class ScriptStop : std::uint8_t {
  kCompleted = 0,
  kScriptError,
  kStalled,
  kMemoryLimit,
  kCallLimitExceeded,
  kTimedOut,
  kAborted,
  kWorkerFailed,
};

inline constexpr std::array<std::pair<ScriptStop, std::string_view>, 8>
    kScriptStopNames{{
        {ScriptStop::kCompleted, "completed"},
        {ScriptStop::kScriptError, "script_error"},
        {ScriptStop::kStalled, "stalled"},
        {ScriptStop::kMemoryLimit, "memory_limit"},
        {ScriptStop::kCallLimitExceeded, "call_limit_exceeded"},
        {ScriptStop::kTimedOut, "timed_out"},
        {ScriptStop::kAborted, "aborted"},
        {ScriptStop::kWorkerFailed, "worker_failed"},
    }};

[[nodiscard]] constexpr std::string_view ScriptStopName(
    ScriptStop stop) noexcept {
  for (const auto& [code, name] : kScriptStopNames) {
    if (code == stop) {
      return name;
    }
  }
  return "worker_failed";
}

[[nodiscard]] constexpr ScriptStop ParseScriptStopName(
    std::string_view name) noexcept {
  for (const auto& [code, wire_name] : kScriptStopNames) {
    if (wire_name == name) {
      return code;
    }
  }
  return ScriptStop::kWorkerFailed;
}

// ---- Framed NDJSON Host <-> Worker Wire Structs (snake_case SSOT) ----------

struct ConsoleEntryWire {
  std::string level{};
  std::string text{};

  static constexpr auto JsonFields() noexcept {
    using T = ConsoleEntryWire;
    return std::tuple{
        pike::json::Field("level", &T::level),
        pike::json::Field("text", &T::text),
    };
  }
};

struct CallableToolEntryWire {
  std::string raw_name{};
  std::string js_name{};
  std::string namespace_name{};
  std::string description{};
  std::string exposure{"direct"};
  bool read_only{false};

  static constexpr auto JsonFields() noexcept {
    using T = CallableToolEntryWire;
    return std::tuple{
        pike::json::Field("raw_name", &T::raw_name),
        pike::json::Field("js_name", &T::js_name),
        pike::json::Field("namespace_name", &T::namespace_name),
        pike::json::Field("description", &T::description),
        pike::json::Field("exposure", &T::exposure),
        pike::json::Field("read_only", &T::read_only),
    };
  }
};

struct HostStartScriptWire {
  std::string type{"start"};
  std::string code{};
  std::uint64_t timeout_ms{kDefaultTimeoutMs};
  std::uint64_t memory_limit_bytes{kDefaultMemoryLimitBytes};
  std::uint64_t max_stack_bytes{kDefaultMaxStackBytes};
  std::uint64_t max_output_chars{kDefaultWorkerMaxOutputChars};
  std::uint64_t max_output_items{kDefaultWorkerMaxOutputItems};
  std::uint64_t max_tool_calls{kDefaultMaxToolCalls};
  std::vector<CallableToolEntryWire> callable_tools{};

  static constexpr auto JsonFields() noexcept {
    using T = HostStartScriptWire;
    return std::tuple{
        pike::json::Field("type", &T::type),
        pike::json::Field("code", &T::code),
        pike::json::Field("timeout_ms", &T::timeout_ms),
        pike::json::Field("memory_limit_bytes", &T::memory_limit_bytes),
        pike::json::Field("max_stack_bytes", &T::max_stack_bytes),
        pike::json::Field("max_output_chars", &T::max_output_chars),
        pike::json::Field("max_output_items", &T::max_output_items),
        pike::json::Field("max_tool_calls", &T::max_tool_calls),
        pike::json::Field("callable_tools", &T::callable_tools),
    };
  }
};

struct WorkerToolCallWire {
  std::string type{"tool_call"};
  std::uint64_t call_id{0};
  std::string name{};
  std::string arguments_json{"{}"};

  static constexpr auto JsonFields() noexcept {
    using T = WorkerToolCallWire;
    return std::tuple{
        pike::json::Field("type", &T::type),
        pike::json::Field("call_id", &T::call_id),
        pike::json::Field("name", &T::name),
        pike::json::Field("arguments_json", &T::arguments_json),
    };
  }
};

// Incremental output frame streamed from worker to host as `text()` or
// `console.*()` executes so partial output survives hard kills (`TimedOut`,
// `Aborted`, `WorkerFailed`).
struct WorkerOutputWire {
  std::string type{"output"};
  std::string channel{};  // "text", "console", or "truncated"
  std::string level{};    // populated when channel == "console"
  std::string text{};
  bool truncated{false};

  static constexpr auto JsonFields() noexcept {
    using T = WorkerOutputWire;
    return std::tuple{
        pike::json::Field("type", &T::type),
        pike::json::Field("channel", &T::channel),
        pike::json::Field("level", &T::level),
        pike::json::Field("text", &T::text),
        pike::json::Field("truncated", &T::truncated),
    };
  }
};

struct HostToolResultWire {
  std::string type{"tool_result"};
  std::uint64_t call_id{0};
  bool ok{false};
  bool is_json{false};
  std::string value{};

  static constexpr auto JsonFields() noexcept {
    using T = HostToolResultWire;
    return std::tuple{
        pike::json::Field("type", &T::type),
        pike::json::Field("call_id", &T::call_id),
        pike::json::Field("ok", &T::ok),
        pike::json::Field("is_json", &T::is_json),
        pike::json::Field("value", &T::value),
    };
  }
};

// ---- Discovery IPC frames --------------------------------------------------

struct WorkerDiscoverWire {
  std::string type{"discover"};
  std::uint64_t request_id{0};
  // "search_tools" | "describe_tool" | "describe_namespace"
  std::string action{};
  std::string query{};
  std::optional<std::uint64_t> limit{};
  std::optional<std::string> namespace_filter{};
  std::string name{};

  static constexpr auto JsonFields() noexcept {
    using T = WorkerDiscoverWire;
    return std::tuple{
        pike::json::Field("type", &T::type),
        pike::json::Field("request_id", &T::request_id),
        pike::json::Field("action", &T::action),
        pike::json::Field("query", &T::query),
        pike::json::Field("limit", &T::limit),
        pike::json::Field("namespace_filter", &T::namespace_filter),
        pike::json::Field("name", &T::name),
    };
  }
};

struct HostDiscoverResultWire {
  std::string type{"discover_result"};
  std::uint64_t request_id{0};
  bool ok{false};
  bool is_json{false};
  std::string value{};

  static constexpr auto JsonFields() noexcept {
    using T = HostDiscoverResultWire;
    return std::tuple{
        pike::json::Field("type", &T::type),
        pike::json::Field("request_id", &T::request_id),
        pike::json::Field("ok", &T::ok),
        pike::json::Field("is_json", &T::is_json),
        pike::json::Field("value", &T::value),
    };
  }
};

struct SearchToolHitWire {
  std::string name{};
  std::string js_name{};
  std::string namespace_name{};
  std::string description{};
  std::string exposure{"direct"};
  bool read_only{false};
  double score{0.0};

  static constexpr auto JsonFields() noexcept {
    using T = SearchToolHitWire;
    return std::tuple{
        pike::json::Field("name", &T::name),
        pike::json::Field("js_name", &T::js_name),
        pike::json::Field("namespace", &T::namespace_name),
        pike::json::Field("description", &T::description),
        pike::json::Field("exposure", &T::exposure),
        pike::json::Field("read_only", &T::read_only),
        pike::json::Field("score", &T::score),
    };
  }
};

// Programmatic return object for nested `bash` inside `codemode` (ADR-0012).
struct NestedBashResultWire {
  std::string output{};
  int exit_code{0};
  std::string execution_stop{};
  bool truncated{false};
  std::optional<std::string> spill_path{};
  std::uint64_t wall_time_ms{0};

  static constexpr auto JsonFields() noexcept {
    using T = NestedBashResultWire;
    return std::tuple{
        pike::json::Field("output", &T::output),
        pike::json::Field("exit_code", &T::exit_code),
        pike::json::Field("execution_stop", &T::execution_stop),
        pike::json::Field("truncated", &T::truncated),
        pike::json::Field("spill_path", &T::spill_path),
        pike::json::Field("wall_time_ms", &T::wall_time_ms),
    };
  }
};

struct HostCancelScriptWire {
  std::string type{"cancel"};

  static constexpr auto JsonFields() noexcept {
    return std::tuple{pike::json::Field("type", &HostCancelScriptWire::type)};
  }
};

struct WorkerCompleteWire {
  std::string type{"complete"};
  std::string script_stop{"completed"};
  std::vector<std::string> text_items{};
  std::vector<ConsoleEntryWire> console_entries{};
  std::optional<std::string> return_value{};
  bool exited_early{false};
  std::optional<std::string> error_message{};
  std::optional<std::string> error_stack{};
  bool output_truncated_in_worker{false};

  static constexpr auto JsonFields() noexcept {
    using T = WorkerCompleteWire;
    return std::tuple{
        pike::json::Field("type", &T::type),
        pike::json::Field("script_stop", &T::script_stop),
        pike::json::Field("text_items", &T::text_items),
        pike::json::Field("console_entries", &T::console_entries),
        pike::json::Field("return_value", &T::return_value),
        pike::json::Field("exited_early", &T::exited_early),
        pike::json::Field("error_message", &T::error_message),
        pike::json::Field("error_stack", &T::error_stack),
        pike::json::Field("output_truncated_in_worker",
                          &T::output_truncated_in_worker),
    };
  }
};

static_assert(pike::json::IsValidWireStruct<ConsoleEntryWire>());
static_assert(pike::json::IsValidWireStruct<CallableToolEntryWire>());
static_assert(pike::json::IsValidWireStruct<HostStartScriptWire>());
static_assert(pike::json::IsValidWireStruct<WorkerToolCallWire>());
static_assert(pike::json::IsValidWireStruct<WorkerOutputWire>());
static_assert(pike::json::IsValidWireStruct<HostToolResultWire>());
static_assert(pike::json::IsValidWireStruct<WorkerDiscoverWire>());
static_assert(pike::json::IsValidWireStruct<HostDiscoverResultWire>());
static_assert(pike::json::IsValidWireStruct<SearchToolHitWire>());
static_assert(pike::json::IsValidWireStruct<NestedBashResultWire>());
static_assert(pike::json::IsValidWireStruct<HostCancelScriptWire>());
static_assert(pike::json::IsValidWireStruct<WorkerCompleteWire>());

enum class NestedCallStatus : std::uint8_t {
  kRunning = 0,
  kOk,
  kError,
  kCancelled,
};

[[nodiscard]] constexpr std::string_view NestedCallStatusName(
    NestedCallStatus status) noexcept {
  switch (status) {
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

struct NestedCallSummary {
  std::uint64_t call_id{0};
  std::string name{};
  std::string args_preview{};
  bool read_only{false};
  NestedCallStatus status{NestedCallStatus::kRunning};
  std::optional<std::uint64_t> duration_ms{};
  std::optional<std::string> error{};
};

// Host-side normalized result of a single Script Execution before rendering.
struct ScriptRunResult {
  ScriptStop stop{ScriptStop::kCompleted};
  std::uint64_t wall_time_ms{0};
  std::uint64_t effective_timeout_ms{0};
  std::optional<std::uint64_t> requested_timeout_ms{};
  bool timeout_clamped{false};
  std::vector<std::string> text_items{};
  std::vector<ConsoleEntryWire> console_entries{};
  std::optional<std::string> return_value{};
  bool exited_early{false};
  std::optional<std::string> error_message{};
  std::optional<std::string> error_stack{};
  bool output_truncated_in_worker{false};
  std::string worker_stderr{};
  std::vector<NestedCallSummary> calls{};
};

}  // namespace pike::tools::codemode
