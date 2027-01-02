#include "CodemodeWorkerRules.hpp"

#include "pike/support/Utf8.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>

namespace pike::tools::codemode {
namespace {

bool ValidStoreJson(pike::json::View value, std::size_t depth) {
  if (value.IsNumber()) {
    const auto number = value.AsDouble();
    return number && std::isfinite(*number) &&
           (std::trunc(*number) != *number ||
            std::abs(*number) <= 9007199254740991.0);
  }
  if (!value.IsObject() && !value.IsArray()) return true;
  if (depth >= 64U) return false;
  if (value.IsObject()) {
    if (!UniqueFields(value)) return false;
    for (auto it = value.ObjectIter(); it.Next();) {
      if (!ValidStoreJson(it.Value(), depth + 1U)) return false;
    }
  } else {
    for (auto it = value.ArrayIter(); it.Next();) {
      if (!ValidStoreJson(it.Value(), depth + 1U)) return false;
    }
  }
  return true;
}

}  // namespace

bool UniqueFields(pike::json::View object) {
  std::unordered_set<std::string_view> keys;
  for (auto it = object.ObjectIter(); it.Next();) {
    if (!keys.insert(it.Key()).second) return false;
  }
  return true;
}

bool ValidStoreKey(std::string_view key) {
  if (key.empty() || key.size() > 256U || key == "_overflow") return false;
  std::size_t offset = 0;
  while (offset < key.size()) {
    char32_t cp = 0;
    if (!pike::utf8::DecodeNext(key, offset, cp) || cp < 0x20 ||
        (cp >= 0x7f && cp <= 0x9f))
      return false;
  }
  return true;
}

bool ValidStoreValue(std::string_view value) {
  if (value.size() > kMaxStoreValueBytes) return false;
  const auto doc = pike::json::ParseDoc(value);
  return doc && ValidStoreJson(doc->Root(), 0U);
}

bool ValidStoreWrites(
    const std::map<std::string, std::string>& initial,
    const std::map<std::string, std::optional<std::string>>& writes) {
  if (writes.size() > kMaxTouchedStoreKeys) return false;
  std::size_t count = 0;
  std::size_t bytes = 0;
  for (const auto& [key, value] : initial) {
    if (writes.contains(key)) continue;
    ++count;
    bytes += key.size() + value.size();
  }
  for (const auto& [key, value] : writes) {
    if (!ValidStoreKey(key)) return false;
    if (!value) continue;
    if (!ValidStoreValue(*value)) return false;
    ++count;
    bytes += key.size() + value->size();
  }
  return count <= kMaxStoreKeys && bytes <= kMaxStoreTotalBytes;
}

bool ValidOutput(const WorkerOutputWire& output) {
  if (output.channel == "image") {
    return !output.text.empty() && output.level.empty() && !output.truncated &&
           (output.mime_type == "image/png" ||
            output.mime_type == "image/jpeg" ||
            output.mime_type == "image/gif" ||
            output.mime_type == "image/webp");
  }
  if (!output.mime_type.empty()) return false;
  if (output.channel == "console") {
    return output.level == "log" || output.level == "info" ||
           output.level == "warn" || output.level == "error" ||
           output.level == "debug";
  }
  return output.level.empty() && (output.channel == "text" ||
                                  (output.channel == "truncated" &&
                                   output.text.empty() && output.truncated));
}

bool ValidToolRequest(const WorkerToolCallWire& request,
                      std::span<const CallableToolEntryWire> tools,
                      std::span<const std::string> pending_namespaces) {
  if (request.name.empty() || !pike::json::ParseDoc(request.arguments_json))
    return false;
  if (std::ranges::any_of(tools, [&](const auto& tool) {
        return tool.raw_name == request.name;
      }))
    return true;
  // A connecting MCP server advertises its namespace before its tools.
  // The pipeline still resolves the exact name and checks current eligibility.
  std::string_view name = request.name;
  if (!name.starts_with("mcp__")) return false;
  name.remove_prefix(5U);
  return std::ranges::any_of(pending_namespaces, [name](std::string_view ns) {
    if (ns.starts_with("mcp__")) ns.remove_prefix(5U);
    return !ns.empty() && name.starts_with(ns) &&
           name.substr(ns.size()).starts_with("__") &&
           name.size() > ns.size() + 2U;
  });
}

bool ValidDiscovery(const WorkerDiscoverWire& request) {
  if (request.action == "search_tools") {
    return request.name.empty() && !request.args_json;
  }
  if (!request.query.empty() || request.namespace_filter || request.limit)
    return false;
  if (request.action == "api") {
    if (!request.args_json || !request.name.empty()) return false;
    const auto args = pike::json::ParseDoc(*request.args_json);
    return args && args->Root().IsArray();
  }
  return (request.action == "describe_tool" ||
          request.action == "describe_namespace") &&
         !request.name.empty() && !request.args_json;
}

bool ValidCompletion(const WorkerCompleteWire& completion,
                     const std::map<std::string, std::string>& initial) {
  const auto stop = ParseScriptStopName(completion.script_stop);
  if (!ValidWorkerStop(stop)) return false;
  if (stop != ScriptStop::kCompleted) {
    return completion.store_writes.empty() && !completion.exited_early &&
           !completion.return_value;
  }
  return !completion.error_message && !completion.error_stack &&
         ValidStoreWrites(initial, completion.store_writes);
}

bool ValidWorkerStop(ScriptStop stop) noexcept {
  return stop == ScriptStop::kCompleted || stop == ScriptStop::kScriptError ||
         stop == ScriptStop::kMemoryLimit || stop == ScriptStop::kCpuLimit;
}

}  // namespace pike::tools::codemode
