#include "CodemodeWorkerRules.hpp"

#include "pike/support/Utf8.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <system_error>

namespace pike::tools::codemode {
namespace {

// Compare the written decimal with the shortest round-trip representation.
// JSON syntax has already been checked, so only digits, sign, point and
// exponent can occur here. Normalize without rounding the significand.
std::string NormalizedDecimal(std::string_view token) {
  const auto exp = token.find_first_of("eE");
  int power = 0;
  if (exp != std::string_view::npos) {
    auto exponent = token.substr(exp + 1U);
    if (exponent.starts_with('+')) exponent.remove_prefix(1U);
    const auto parsed = std::from_chars(
        exponent.data(), exponent.data() + exponent.size(), power);
    if (parsed.ec != std::errc{} || power < -1000 || power > 1000) return {};
    token = token.substr(0, exp);
  }
  const bool negative = token.starts_with('-');
  if (negative) token.remove_prefix(1U);
  std::string digits{token};
  const auto point = digits.find('.');
  if (point != std::string::npos) {
    power -= static_cast<int>(digits.size() - point - 1U);
    digits.erase(point, 1U);
  }
  const auto first = digits.find_first_not_of('0');
  if (first == std::string::npos) return "0";
  const auto last = digits.find_last_not_of('0');
  power += static_cast<int>(digits.size() - last - 1U);
  return (negative ? "-" : "") + digits.substr(first, last - first + 1U) + "e" +
         std::to_string(power);
}

bool ValidNumberToken(std::string_view token) {
  if (token.size() > 128U) return false;
  double number = 0;
  const auto parsed =
      std::from_chars(token.data(), token.data() + token.size(), number);
  if (parsed.ec != std::errc{} || !std::isfinite(number) ||
      (std::trunc(number) == number && std::abs(number) > 9007199254740991.0))
    return false;
  std::array<char, 64> buffer{};
  const auto written =
      std::to_chars(buffer.data(), buffer.data() + buffer.size(), number,
                    std::chars_format::general);
  if (written.ec != std::errc{}) return false;
  const auto normalized = NormalizedDecimal(token);
  return !normalized.empty() &&
         normalized == NormalizedDecimal(std::string_view{
                           buffer.data(), static_cast<std::size_t>(
                                              written.ptr - buffer.data())});
}

bool ValidNumberTokens(std::string_view json) {
  // ParseDoc has already validated structure and string escapes. Skip strings
  // so digits in keys and text never enter the number checks.
  for (std::size_t i = 0; i < json.size();) {
    if (json[i] == '"') {
      ++i;
      while (json[i] != '"') i += json[i] == '\\' ? 2U : 1U;
      ++i;
    } else if (json[i] == '-' || (json[i] >= '0' && json[i] <= '9')) {
      const auto end = json.find_first_not_of("0123456789+-.eE", i);
      if (!ValidNumberToken(json.substr(i, end - i))) return false;
      i = end;
    } else {
      ++i;
    }
  }
  return true;
}

bool ValidStoreJson(pike::json::View value, std::size_t depth) {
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
  if (key.empty() || key.size() > 256U || key == kOverflowStoreKey)
    return false;
  std::size_t offset = 0;
  while (offset < key.size()) {
    char32_t cp = 0;
    if (!pike::utf8::DecodeNext(key, offset, cp) || cp < 0x20 ||
        (cp >= 0x7f && cp <= 0x9f))
      return false;
  }
  return true;
}

bool ValidStoreJson(pike::json::View value, std::string_view raw) {
  return ValidStoreJson(value, 0U) && ValidNumberTokens(raw);
}

bool ValidStoreValue(std::string_view value) {
  if (value.size() > kMaxStoreValueBytes) return false;
  const auto doc = pike::json::ParseDoc(value);
  return doc && ValidStoreJson(doc->Root(), value);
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

bool WorkerOutputBudget::TakeText(std::size_t size) noexcept {
  if (items == 0U || bytes == 0U || size > bytes) return false;
  --items;
  bytes -= size;
  return true;
}

bool WorkerOutputBudget::TakeImage(std::size_t size) noexcept {
  if (images == 0U || size == 0U || size > image_bytes) return false;
  --images;
  image_bytes -= size;
  return true;
}

bool WorkerOutputBudget::Accept(const WorkerOutputWire& output) {
  if (output.channel == "image") {
    return output.level.empty() && !output.truncated &&
           (output.mime_type == "image/png" ||
            output.mime_type == "image/jpeg" ||
            output.mime_type == "image/gif" ||
            output.mime_type == "image/webp") &&
           TakeImage(output.text.size());
  }
  if (!output.mime_type.empty()) return false;
  if (output.channel == "console") {
    return (output.level == "log" || output.level == "info" ||
            output.level == "warn" || output.level == "error" ||
            output.level == "debug") &&
           TakeText(output.text.size());
  }
  if (!output.level.empty()) return false;
  if (output.channel == "truncated") {
    return output.text.empty() && output.truncated &&
           (items == 0U || bytes == 0U);
  }
  return output.channel == "text" && TakeText(output.text.size());
}

bool AdvertisedTool(std::string_view name,
                    std::span<const CallableToolEntryWire> tools) {
  return std::ranges::any_of(
      tools, [name](const auto& tool) { return tool.raw_name == name; });
}

std::string_view PendingToolNamespace(std::string_view name,
                                      std::span<const std::string> pending) {
  if (!name.starts_with("mcp__")) return {};
  name.remove_prefix(5U);
  std::string_view match;
  std::size_t length = 0;
  for (std::string_view ns : pending) {
    const auto raw = ns;
    if (ns.starts_with("mcp__")) ns.remove_prefix(5U);
    if (ns.size() > length && name.starts_with(ns) &&
        name.substr(ns.size()).starts_with("__") &&
        name.size() > ns.size() + 2U) {
      length = ns.size();
      match = raw;
    }
  }
  return match;
}

std::optional<std::string> PendingDiscoveryNamespace(
    const WorkerDiscoverWire& request, std::span<const std::string> pending) {
  if (pending.empty()) return std::nullopt;
  const auto match = [&](std::string_view token) -> std::optional<std::string> {
    if (std::ranges::find(pending, token) != pending.end())
      return std::string{token};
    const auto ns = PendingToolNamespace(token, pending);
    if (!ns.empty()) return std::string{ns};
    return std::nullopt;
  };
  if (!request.name.empty()) return match(request.name);
  if (request.namespace_filter) return match(*request.namespace_filter);
  if (!request.args_json) return std::nullopt;
  const auto args = pike::json::ParseDoc(*request.args_json);
  if (!args) return std::nullopt;
  for (auto it = args->Root().ArrayIter(); it.Next();) {
    auto token = it.Value().AsString();
    if (!token) token = it.Value().GetString("namespace");
    if (token) {
      if (auto hit = match(*token)) return hit;
    }
  }
  return std::nullopt;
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
