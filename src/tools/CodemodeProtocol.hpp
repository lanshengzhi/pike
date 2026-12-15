#pragma once

#include "pike/support/JsonCodec.hpp"
#include "pike/tools/CodemodeDetailsWire.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace pike::tools::codemode {

inline constexpr std::uint64_t kDefaultTimeoutMs = 0U;
inline constexpr std::uint64_t kMaxTimeoutMs = 2'147'483'647U;
inline constexpr std::uint64_t kDefaultMaxOutputTokens = 10'000U;
inline constexpr std::uint64_t kDefaultMemoryLimitBytes =
    std::uint64_t{256} * 1024U * 1024U;
inline constexpr std::uint64_t kDefaultMaxStackBytes =
    std::uint64_t{512} * 1024U;
inline constexpr std::uint64_t kDefaultWorkerMaxOutputChars =
    std::uint64_t{16} * 1024U * 1024U;
inline constexpr std::uint64_t kDefaultWorkerMaxOutputItems = 100'000U;
inline constexpr std::size_t kDefaultMaxConcurrentNestedCalls = 0U;
inline constexpr std::size_t kDefaultMaxToolCalls = 0U;
inline constexpr std::uint64_t kNestedBashMaxOutputBytes =
    std::uint64_t{1024} * 1024U;
inline constexpr std::size_t kMaxIpcFrameBytes =
    std::size_t{32} * 1024U * 1024U;
inline constexpr std::size_t kMaxStoreValueBytes = std::size_t{256} * 1024U;
inline constexpr std::size_t kMaxStoreTotalBytes = std::size_t{1024} * 1024U;

[[nodiscard]] constexpr std::uint64_t OrDefault(
    std::uint64_t value, std::uint64_t fallback) noexcept {
  return value > 0U ? value : fallback;
}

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

// ---- Framed NDJSON Host <-> Worker Wire Structs ----------------------------

struct CallableToolEntryWire {
  std::string raw_name{};
  std::string js_name{};
  std::string namespace_name{};
  std::string description{};
  std::string exposure{"direct"};
  bool read_only{false};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = CallableToolEntryWire;
    return std::tuple{
        Field("raw_name", &T::raw_name),
        Field("js_name", &T::js_name),
        Field("namespace_name", &T::namespace_name),
        Field("description", &T::description),
        Field("exposure", &T::exposure),
        Field("read_only", &T::read_only),
    };
  }
};

struct WorkspaceEnvWire {
  std::string cwd{};
  bool is_git_repo{false};
  std::vector<std::string> top_entries{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = WorkspaceEnvWire;
    return std::tuple{
        Field("cwd", &T::cwd),
        Field("is_git_repo", &T::is_git_repo),
        Field("top_entries", &T::top_entries),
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
  bool persistent{false};
  std::vector<CallableToolEntryWire> callable_tools{};
  std::map<std::string, std::string> initial_store{};
  std::optional<WorkspaceEnvWire> workspace_env{};
  std::vector<std::string> pending_namespaces{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = HostStartScriptWire;
    return std::tuple{
        Field("type", &T::type),
        Field("code", &T::code),
        Field("timeout_ms", &T::timeout_ms),
        Field("memory_limit_bytes", &T::memory_limit_bytes),
        Field("max_stack_bytes", &T::max_stack_bytes),
        Field("max_output_chars", &T::max_output_chars),
        Field("max_output_items", &T::max_output_items),
        Field("max_tool_calls", &T::max_tool_calls),
        Field("persistent", &T::persistent),
        Field("callable_tools", &T::callable_tools),
        Field("initial_store", &T::initial_store, {.omit_empty = true}),
        Field("workspace_env", &T::workspace_env),
        Field("pending_namespaces", &T::pending_namespaces,
              {.omit_empty = true}),
    };
  }
};

struct WorkerToolCallWire {
  std::string type{"tool_call"};
  std::uint64_t call_id{0};
  std::string name{};
  std::string arguments_json{"{}"};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = WorkerToolCallWire;
    return std::tuple{
        Field("type", &T::type),
        Field("call_id", &T::call_id),
        Field("name", &T::name),
        Field("arguments_json", &T::arguments_json),
    };
  }
};

struct WorkerOutputWire {
  std::string type{"output"};
  std::string channel{};  // "text", "console", "image", or "truncated"
  std::string level{};
  std::string text{};
  std::string mime_type{};
  bool truncated{false};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = WorkerOutputWire;
    return std::tuple{
        Field("type", &T::type),
        Field("channel", &T::channel),
        Field("level", &T::level),
        Field("text", &T::text),
        Field("mime_type", &T::mime_type, {.omit_empty = true}),
        Field("truncated", &T::truncated),
    };
  }
};

// Unified host -> worker response frame for both `tool_result` and
// `discover_result`.
struct HostResultWire {
  std::string type{};
  std::uint64_t id{0};
  bool ok{false};
  bool is_json{false};
  std::string value{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = HostResultWire;
    return std::tuple{
        Field("type", &T::type),   Field("id", &T::id),
        Field("ok", &T::ok),       Field("is_json", &T::is_json),
        Field("value", &T::value),
    };
  }
};

struct WorkerDiscoverWire {
  std::string type{"discover"};
  std::uint64_t request_id{0};
  std::string
      action{};  // "api"|"search_tools"|"describe_tool"|"describe_namespace"
  std::string query{};
  std::optional<std::uint64_t> limit{};
  std::optional<std::string> namespace_filter{};
  std::string name{};
  std::optional<std::string> args_json{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = WorkerDiscoverWire;
    return std::tuple{
        Field("type", &T::type),
        Field("request_id", &T::request_id),
        Field("action", &T::action),
        Field("query", &T::query),
        Field("limit", &T::limit),
        Field("namespace_filter", &T::namespace_filter),
        Field("name", &T::name),
        Field("args_json", &T::args_json),
    };
  }
};

struct HostCancelScriptWire {
  std::string type{"cancel"};

  static constexpr auto JsonFields() noexcept {
    return std::tuple{pike::json::Field("type", &HostCancelScriptWire::type)};
  }
};

struct HostTimerControlWire {
  std::string type{};  // "pause_timer" | "resume_timer"

  static constexpr auto JsonFields() noexcept {
    return std::tuple{pike::json::Field("type", &HostTimerControlWire::type)};
  }
};

struct WorkerCompleteWire {
  std::string type{"complete"};
  std::string script_stop{"completed"};
  std::optional<std::string> return_value{};
  bool exited_early{false};
  std::optional<std::string> error_message{};
  std::optional<std::string> error_stack{};
  bool output_truncated_in_worker{false};
  bool keep_alive{false};
  std::map<std::string, std::optional<std::string>> store_writes{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = WorkerCompleteWire;
    return std::tuple{
        Field("type", &T::type),
        Field("script_stop", &T::script_stop),
        Field("return_value", &T::return_value),
        Field("exited_early", &T::exited_early),
        Field("error_message", &T::error_message),
        Field("error_stack", &T::error_stack),
        Field("output_truncated_in_worker", &T::output_truncated_in_worker),
        Field("keep_alive", &T::keep_alive),
        Field("store_writes", &T::store_writes, {.omit_empty = true}),
    };
  }
};

static_assert([]() consteval {
  for (const auto& [code, name] : kScriptStopNames) {
    if (!IsKnownCodemodeScriptStop(name) || ParseScriptStopName(name) != code ||
        ScriptStopName(code) != name) {
      return false;
    }
  }
  return true;
}());

static_assert(pike::json::IsValidWireStruct<CallableToolEntryWire>());
static_assert(pike::json::IsValidWireStruct<HostStartScriptWire>());
static_assert(pike::json::IsValidWireStruct<WorkerToolCallWire>());
static_assert(pike::json::IsValidWireStruct<WorkerOutputWire>());
static_assert(pike::json::IsValidWireStruct<HostResultWire>());
static_assert(pike::json::IsValidWireStruct<WorkerDiscoverWire>());
static_assert(pike::json::IsValidWireStruct<HostCancelScriptWire>());
static_assert(pike::json::IsValidWireStruct<HostTimerControlWire>());
static_assert(pike::json::IsValidWireStruct<WorkerCompleteWire>());

}  // namespace pike::tools::codemode
