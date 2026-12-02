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
inline constexpr std::size_t kMaxIpcFrameBytes =
    std::size_t{32} * 1024U * 1024U;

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

struct HostStartScriptWire {
  std::string type{"start"};
  std::string code{};
  std::uint64_t timeout_ms{kDefaultTimeoutMs};
  std::uint64_t memory_limit_bytes{kDefaultMemoryLimitBytes};
  std::uint64_t max_stack_bytes{kDefaultMaxStackBytes};
  std::uint64_t max_output_chars{kDefaultWorkerMaxOutputChars};
  std::uint64_t max_output_items{kDefaultWorkerMaxOutputItems};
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

// Body-free structured terminal metadata persisted in
// ToolOutcome::structured_json (extended by #68 and #70 with call summaries,
// budget flags, and spill_path).
struct CodemodeDetailsWire {
  std::string script_stop{"completed"};
  std::uint64_t wall_time_ms{0};
  bool exited_early{false};
  bool worker_output_truncated{false};
};

// Host-side normalized result of a single Script Execution before rendering.
struct ScriptRunResult {
  ScriptStop stop{ScriptStop::kCompleted};
  std::uint64_t wall_time_ms{0};
  std::vector<std::string> text_items{};
  std::vector<ConsoleEntryWire> console_entries{};
  std::optional<std::string> return_value{};
  bool exited_early{false};
  std::optional<std::string> error_message{};
  std::optional<std::string> error_stack{};
  bool output_truncated_in_worker{false};
  std::string worker_stderr{};
};

}  // namespace pike::tools::codemode
