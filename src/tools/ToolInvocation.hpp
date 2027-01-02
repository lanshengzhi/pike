#pragma once

#include "ToolWireSchemas.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

// The life of one tool call, shared by every route: `Impl::PrepareCall` checks
// visibility and arguments (`Impl::PrepareCallWhenReady` first waits for a
// connecting MCP server), then `Impl::ExecuteCall` resolves targets, asks for
// approval, guards against external modification, runs, and normalizes. Batch
// and script schedulers decide only when to run a prepared call.
namespace pike::tools::detail {

// How a call names its tool.
enum class CallRoute : std::uint8_t { kDirect = 0, kToolCall, kScript };

// Who reads a call's result. This is the only choice routes make.
enum class ResultFor : std::uint8_t { kModel = 0, kScript };

struct PrepareFailure {
  ToolOutcome outcome{};
  // The tool is callable but its arguments do not match its parameters.
  bool invalid_arguments{false};
};

struct CallContext {
  ResultFor result_for{ResultFor::kModel};
  BashSessionEnv bash_env{};
  // Ignored for scripts, which always read text or structured content.
  ReadExecutionOptions read_options{};
  // The `codemode` call that issued a script's call.
  std::string parent_call_id{};
  // Told when the call starts and stops waiting for the operator, be it for an
  // approval or for the answer to an MCP server's question.
  std::function<void(bool waiting)> on_operator_wait{};
  const std::map<std::string, std::string>* codemode_store{nullptr};
  std::optional<std::string> worker_time_zone{};
  // Cancelled once another call in the batch was declined. A call that has not
  // begun to run is then skipped; one already running is left alone.
  pike::CancelToken skip_unstarted{};
};

struct CallResult {
  ToolOutcome outcome{};
  // The JSON value a script receives in place of `outcome`, when there is one.
  std::optional<std::string> script_json{};
  // Set when the operator declined the call; empty without feedback.
  std::optional<std::string> decline_feedback{};
};

// Identifies the file a `write` or `edit` changes, for conflict checks.
struct WriteTarget {
  std::string canonical_path{};
  std::optional<DeviceInode> identity{};
};

[[nodiscard]] std::optional<WriteTarget> ResolveWriteTarget(
    std::string_view raw_path, std::string_view workspace_root);

// True when two writes must not overlap: same file (also through a hard link),
// or one path is an ancestor directory of the other.
[[nodiscard]] bool WriteTargetsConflict(const WriteTarget& a,
                                        const WriteTarget& b) noexcept;

}  // namespace pike::tools::detail
