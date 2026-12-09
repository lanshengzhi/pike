#include "pike/cli/AgentsMode.hpp"

#include "CliUtils.hpp"
#include "JsonEventStream.hpp"
#include "pike/agents/AgentPool.hpp"
#include "pike/cli/PrintMode.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/StringUtils.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::json {

template <>
struct JsonStruct<pike::agents::AgentTask> {
  static constexpr auto Fields() noexcept {
    using T = pike::agents::AgentTask;
    return std::make_tuple(Field("id", &T::id, {.required = true}),
                           Field("prompt", &T::prompt, {.required = true}),
                           Field("cwd", &T::cwd), Field("model", &T::model));
  }
};

}  // namespace pike::json

namespace pike::cli {
namespace {

std::string_view AgentStatusName(pike::agents::AgentStatus status) {
  switch (status) {
    case pike::agents::AgentStatus::kCompleted:
      return "completed";
    case pike::agents::AgentStatus::kError:
      return "error";
    case pike::agents::AgentStatus::kAborted:
      return "aborted";
  }
  return "error";
}

void WriteAgentResult(const pike::agents::AgentResult& result) {
  pike::json::Writer writer;
  writer.BeginObject();
  writer.Field("type", "agent_result");
  writer.Field("id", result.id);
  writer.Field("status", AgentStatusName(result.status));
  writer.Field("turns", result.turns);
  writer.Key("usage");
  detail::WriteWireTokenUsageJson(writer, result.usage, true);
  writer.Field("text", result.text);
  if (!result.error.empty()) writer.Field("error", result.error);
  writer.EndObject();
  detail::EmitOut(writer.Finish());
}

}  // namespace

int RunAgentsMode(const AgentsOptions& options) {
  auto input = ReadPipedStdin();
  if (!input) {
    detail::EmitErr(input.error().Format());
    return 2;
  }

  pike::EventLoop loop;
  pike::agents::AgentPool pool{
      loop,
      {.runtime = options.runtime, .max_concurrency = options.max_concurrency}};
  constexpr pike::json::DecodePolicy kDecodePolicy{
      .unknown_keys = pike::json::UnknownKeyPolicy::kIgnore,
      .invalid_fields = pike::json::InvalidFieldPolicy::kFail,
  };
  auto fail_task = [&](std::size_t line, std::string_view message) -> int {
    pool.CancelAll();
    detail::EmitErr("Error: invalid agent task on line " +
                    std::to_string(line) + ": " + std::string{message});
    return 2;
  };

  std::string_view remaining{*input};
  std::size_t line_number = 0;
  while (!remaining.empty()) {
    ++line_number;
    const std::size_t newline = remaining.find('\n');
    std::string_view line = remaining.substr(0, newline);
    remaining = newline == std::string_view::npos
                    ? std::string_view{}
                    : remaining.substr(newline + 1);
    line = pike::TrimAscii(line);
    if (line.empty()) continue;

    pike::agents::AgentTask task;
    if (const auto decoded =
            pike::json::FromJsonString(line, task, kDecodePolicy);
        !decoded) {
      return fail_task(line_number, decoded.error().message);
    }
    if (const auto submitted = pool.Submit(std::move(task)); !submitted) {
      return fail_task(line_number, submitted.error().message);
    }
  }

  auto results = pool.Drain();
  if (!results) {
    detail::EmitErr(results.error().Format());
    return 1;
  }
  bool all_completed = true;
  for (const auto& result : *results) {
    WriteAgentResult(result);
    all_completed &= result.status == pike::agents::AgentStatus::kCompleted;
  }
  return all_completed ? 0 : 1;
}

}  // namespace pike::cli
