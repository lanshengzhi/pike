#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tools::tool_wire {

// Single authoritative Wire Struct for the `codemode` tool contract: drives
// JSON Schema derivation and argument parsing (`ToolWireSchemas.cpp`) with no
// mirror structs or provider-specific grammar channels (ADR-0005, ADR-0012).
struct CodemodeWire {
  std::optional<std::string> code{};
  std::optional<std::uint64_t> timeout_ms{};
  std::optional<std::uint64_t> max_output_tokens{};
};

}  // namespace pike::tools::tool_wire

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

[[nodiscard]] constexpr std::string_view ScriptStopName(
    ScriptStop stop) noexcept {
  switch (stop) {
    case ScriptStop::kCompleted:
      return "completed";
    case ScriptStop::kScriptError:
      return "script_error";
    case ScriptStop::kStalled:
      return "stalled";
    case ScriptStop::kMemoryLimit:
      return "memory_limit";
    case ScriptStop::kCallLimitExceeded:
      return "call_limit_exceeded";
    case ScriptStop::kTimedOut:
      return "timed_out";
    case ScriptStop::kAborted:
      return "aborted";
    case ScriptStop::kWorkerFailed:
      return "worker_failed";
  }
  return "worker_failed";
}

[[nodiscard]] constexpr ScriptStop ParseScriptStopName(
    std::string_view name) noexcept {
  if (name == "completed") {
    return ScriptStop::kCompleted;
  }
  if (name == "script_error") {
    return ScriptStop::kScriptError;
  }
  if (name == "stalled") {
    return ScriptStop::kStalled;
  }
  if (name == "memory_limit") {
    return ScriptStop::kMemoryLimit;
  }
  if (name == "call_limit_exceeded") {
    return ScriptStop::kCallLimitExceeded;
  }
  if (name == "timed_out") {
    return ScriptStop::kTimedOut;
  }
  if (name == "aborted") {
    return ScriptStop::kAborted;
  }
  return ScriptStop::kWorkerFailed;
}

// ---- Framed NDJSON Host <-> Worker Wire Structs (snake_case SSOT) ----------
// Each message carries a `type` discriminator so downstream tickets (#67-#69)
// add `tool_call`, `tool_result`, and `discover` messages without changing the
// framing or transport layer.

struct IpcEnvelopeHeaderWire {
  std::string type{};
};

struct ConsoleEntryWire {
  std::string level{};
  std::string text{};
};

struct CallableToolEntryWire {
  std::string raw_name{};
  std::string js_name{};
  std::string namespace_name{};
  std::string description{};
  std::string exposure{"direct"};
  bool read_only{false};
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
};

struct WorkerToolCallWire {
  std::string type{"tool_call"};
  std::uint64_t call_id{0};
  std::string name{};
  std::string arguments_json{"{}"};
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
};

struct HostToolResultWire {
  std::string type{"tool_result"};
  std::uint64_t call_id{0};
  bool ok{false};
  bool is_json{false};
  std::string value{};
};

// ---- Discovery IPC frames (#69) --------------------------------------------

struct WorkerDiscoverWire {
  std::string type{"discover"};
  std::uint64_t request_id{0};
  // "search_tools" | "describe_tool" | "describe_namespace"
  std::string action{};
  std::string query{};
  std::optional<std::uint64_t> limit{};
  std::optional<std::string> namespace_filter{};
  std::string name{};
};

struct HostDiscoverResultWire {
  std::string type{"discover_result"};
  std::uint64_t request_id{0};
  bool ok{false};
  bool is_json{false};
  std::string value{};
};

struct SearchToolHitWire {
  std::string name{};
  std::string js_name{};
  std::string namespace_name{};
  std::string description{};
  std::string exposure{"direct"};
  bool read_only{false};
  double score{0.0};
};

// Programmatic return object for nested `bash` inside `codemode` (ADR-0012).
struct NestedBashResultWire {
  std::string output{};
  int exit_code{0};
  std::string execution_stop{};
  bool truncated{false};
  std::optional<std::string> spill_path{};
  std::uint64_t wall_time_ms{0};
};

struct HostCancelScriptWire {
  std::string type{"cancel"};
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
};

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
  bool read_only{false};
  NestedCallStatus status{NestedCallStatus::kRunning};
  std::uint64_t duration_ms{0};
  std::optional<std::string> error{};
};

// Body-free structured terminal metadata persisted in
// ToolOutcome::structured_json (extended by #70 if additional UI metadata is
// required).
struct CodemodeDetailsWire {
  std::string script_stop{"completed"};
  std::uint64_t wall_time_ms{0};
  std::uint64_t effective_timeout_ms{0};
  std::optional<std::uint64_t> requested_timeout_ms{};
  bool timeout_clamped{false};
  bool exited_early{false};
  bool worker_output_truncated{false};
  bool truncated{false};
  std::uint64_t total_bytes{0};
  std::uint64_t total_lines{0};
  std::optional<std::string> spill_path{};
  std::optional<std::string> spill_error{};
  std::uint64_t nested_calls_total{0};
  std::uint64_t nested_calls_ok{0};
  std::uint64_t nested_calls_failed{0};
  std::uint64_t nested_calls_cancelled{0};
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
