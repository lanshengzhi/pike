#pragma once

#include "pike/support/Json.hpp"
#include "pike/tools/BashDetailsWire.hpp"
#include "pike/tools/CodemodeDetailsWire.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace pike::test {

inline pike::json::Value ParseJson(std::string_view raw) {
  INFO(raw);
  auto document = pike::json::Parse(raw);
  REQUIRE(document.has_value());
  return std::move(*document);
}

inline const pike::json::Value& RequireField(
    const pike::json::Value& obj PIKE_LIFETIMEBOUND, std::string_view key) {
  const auto* v = obj.Find(key);
  INFO("missing key: " << key);
  REQUIRE(v != nullptr);
  return *v;
}

inline const pike::json::Value& RequireAt(
    const pike::json::Value& arr PIKE_LIFETIMEBOUND, std::size_t index) {
  const auto* a = arr.AsArray();
  REQUIRE(a != nullptr);
  INFO("index=" << index << " size=" << a->size());
  REQUIRE(index < a->size());
  return (*a)[index];
}

namespace detail {

inline void CheckOnlyKnownKeys(const pike::json::Object& obj,
                               std::span<const std::string_view> allowed) {
  for (const auto& entry : obj) {
    INFO("unexpected wire key: " << entry.first);
    REQUIRE(std::ranges::find(allowed, std::string_view{entry.first}) !=
            allowed.end());
  }
}

inline void ReadJsonString(const pike::json::Value& obj, std::string_view key,
                           std::string& out) {
  if (const auto* v = obj.Find(key)) {
    const auto* s = v->AsString();
    INFO("field=" << key);
    REQUIRE(s != nullptr);
    out = *s;
  }
}

inline void ReadJsonOptString(const pike::json::Value& obj,
                              std::string_view key,
                              std::optional<std::string>& out) {
  if (const auto* v = obj.Find(key); v != nullptr && !v->IsNull()) {
    const auto* s = v->AsString();
    INFO("field=" << key);
    REQUIRE(s != nullptr);
    out = *s;
  }
}

inline void ReadJsonUint64(const pike::json::Value& obj, std::string_view key,
                           std::uint64_t& out) {
  if (const auto* v = obj.Find(key)) {
    const auto n = v->AsUint64();
    INFO("field=" << key);
    REQUIRE(n.has_value());
    out = *n;
  }
}

inline void ReadJsonOptUint64(const pike::json::Value& obj,
                              std::string_view key,
                              std::optional<std::uint64_t>& out) {
  if (const auto* v = obj.Find(key); v != nullptr && !v->IsNull()) {
    const auto n = v->AsUint64();
    INFO("field=" << key);
    REQUIRE(n.has_value());
    out = *n;
  }
}

inline void ReadJsonOptInt(const pike::json::Value& obj, std::string_view key,
                           std::optional<int>& out) {
  if (const auto* v = obj.Find(key); v != nullptr && !v->IsNull()) {
    const auto n = v->AsInt64();
    INFO("field=" << key);
    REQUIRE(n.has_value());
    REQUIRE(*n >= std::numeric_limits<int>::min());
    REQUIRE(*n <= std::numeric_limits<int>::max());
    out = static_cast<int>(*n);
  }
}

inline void ReadJsonBool(const pike::json::Value& obj, std::string_view key,
                         bool& out) {
  if (const auto* v = obj.Find(key)) {
    const auto b = v->AsBool();
    INFO("field=" << key);
    REQUIRE(b.has_value());
    out = *b;
  }
}

inline tools::bash_kernel::BudgetUsage ParseBudgetUsageValue(
    const pike::json::Value& obj) {
  const auto* map = obj.AsObject();
  REQUIRE(map != nullptr);
  constexpr std::array<std::string_view, 3> kAllowed = {"lines", "chars",
                                                        "est_tokens"};
  CheckOnlyKnownKeys(*map, kAllowed);
  tools::bash_kernel::BudgetUsage usage{};
  ReadJsonUint64(obj, "lines", usage.lines);
  ReadJsonUint64(obj, "chars", usage.chars);
  ReadJsonUint64(obj, "est_tokens", usage.est_tokens);
  return usage;
}

inline tools::codemode::CodemodeCallWire ParseCodemodeCallValue(
    const pike::json::Value& obj) {
  const auto* map = obj.AsObject();
  REQUIRE(map != nullptr);
  constexpr std::array<std::string_view, 6> kAllowed = {
      "id", "name", "args_preview", "status", "duration_ms", "error_preview"};
  CheckOnlyKnownKeys(*map, kAllowed);
  tools::codemode::CodemodeCallWire call{};
  ReadJsonUint64(obj, "id", call.id);
  ReadJsonString(obj, "name", call.name);
  ReadJsonString(obj, "args_preview", call.args_preview);
  ReadJsonString(obj, "status", call.status);
  ReadJsonOptUint64(obj, "duration_ms", call.duration_ms);
  ReadJsonOptString(obj, "error_preview", call.error_preview);
  return call;
}

}  // namespace detail

inline tools::bash_kernel::BashDetailsWire ParseBashDetailsValue(
    const pike::json::Value& doc) {
  const auto* map = doc.AsObject();
  REQUIRE(map != nullptr);
  CHECK_FALSE(doc.Contains("output"));
  constexpr std::array<std::string_view, 18> kAllowed = {
      "execution_stop",
      "job_id",
      "exit_code",
      "signal",
      "signal_name",
      "wall_time_ms",
      "foreground_timeout_ms",
      "requested_timeout_ms",
      "orphaned_processes_killed",
      "truncated",
      "binary",
      "lossy",
      "total_bytes",
      "total_lines",
      "spill_elided_bytes",
      "budget_used",
      "spill_path",
      "spill_error",
  };
  detail::CheckOnlyKnownKeys(*map, kAllowed);
  tools::bash_kernel::BashDetailsWire wire{};
  detail::ReadJsonString(doc, "execution_stop", wire.execution_stop);
  detail::ReadJsonOptString(doc, "job_id", wire.job_id);
  detail::ReadJsonOptInt(doc, "exit_code", wire.exit_code);
  detail::ReadJsonOptInt(doc, "signal", wire.signal);
  detail::ReadJsonOptString(doc, "signal_name", wire.signal_name);
  detail::ReadJsonUint64(doc, "wall_time_ms", wire.wall_time_ms);
  detail::ReadJsonOptUint64(doc, "foreground_timeout_ms",
                            wire.foreground_timeout_ms);
  detail::ReadJsonOptUint64(doc, "requested_timeout_ms",
                            wire.requested_timeout_ms);
  detail::ReadJsonBool(doc, "orphaned_processes_killed",
                       wire.orphaned_processes_killed);
  detail::ReadJsonBool(doc, "truncated", wire.truncated);
  detail::ReadJsonBool(doc, "binary", wire.binary);
  detail::ReadJsonBool(doc, "lossy", wire.lossy);
  detail::ReadJsonUint64(doc, "total_bytes", wire.total_bytes);
  detail::ReadJsonUint64(doc, "total_lines", wire.total_lines);
  detail::ReadJsonUint64(doc, "spill_elided_bytes", wire.spill_elided_bytes);
  if (const auto* b = doc.Find("budget_used")) {
    wire.budget_used = detail::ParseBudgetUsageValue(*b);
  }
  detail::ReadJsonOptString(doc, "spill_path", wire.spill_path);
  detail::ReadJsonOptString(doc, "spill_error", wire.spill_error);
  return wire;
}

inline tools::codemode::CodemodeProgressWire ParseCodemodeProgressValue(
    const pike::json::Value& doc) {
  const auto* map = doc.AsObject();
  REQUIRE(map != nullptr);
  constexpr std::array<std::string_view, 7> kAllowed = {
      "nested_calls_total",  "nested_calls_running",   "nested_calls_ok",
      "nested_calls_failed", "nested_calls_cancelled", "calls",
      "calls_truncated",
  };
  detail::CheckOnlyKnownKeys(*map, kAllowed);
  tools::codemode::CodemodeProgressWire wire{};
  detail::ReadJsonUint64(doc, "nested_calls_total", wire.nested_calls_total);
  detail::ReadJsonUint64(doc, "nested_calls_running",
                         wire.nested_calls_running);
  detail::ReadJsonUint64(doc, "nested_calls_ok", wire.nested_calls_ok);
  detail::ReadJsonUint64(doc, "nested_calls_failed", wire.nested_calls_failed);
  detail::ReadJsonUint64(doc, "nested_calls_cancelled",
                         wire.nested_calls_cancelled);
  if (const auto* calls = doc.Find("calls")) {
    const auto* arr = calls->AsArray();
    REQUIRE(arr != nullptr);
    wire.calls.reserve(arr->size());
    for (const auto& elem : *arr) {
      wire.calls.push_back(detail::ParseCodemodeCallValue(elem));
    }
  }
  detail::ReadJsonBool(doc, "calls_truncated", wire.calls_truncated);
  return wire;
}

inline tools::codemode::CodemodeProgressWire ParseCodemodeProgressJson(
    std::string_view raw) {
  return ParseCodemodeProgressValue(ParseJson(raw));
}

inline tools::codemode::CodemodeDetailsWire ParseCodemodeDetailsValue(
    const pike::json::Value& doc) {
  const auto* map = doc.AsObject();
  REQUIRE(map != nullptr);
  constexpr std::array<std::string_view, 19> kAllowed = {
      "script_stop",
      "wall_time_ms",
      "effective_timeout_ms",
      "requested_timeout_ms",
      "timeout_clamped",
      "exited_early",
      "worker_output_truncated",
      "truncated",
      "total_bytes",
      "total_lines",
      "budget_used",
      "spill_path",
      "spill_error",
      "nested_calls_total",
      "nested_calls_ok",
      "nested_calls_failed",
      "nested_calls_cancelled",
      "calls",
      "calls_truncated",
  };
  detail::CheckOnlyKnownKeys(*map, kAllowed);
  tools::codemode::CodemodeDetailsWire wire{};
  detail::ReadJsonString(doc, "script_stop", wire.script_stop);
  detail::ReadJsonUint64(doc, "wall_time_ms", wire.wall_time_ms);
  detail::ReadJsonUint64(doc, "effective_timeout_ms",
                         wire.effective_timeout_ms);
  detail::ReadJsonOptUint64(doc, "requested_timeout_ms",
                            wire.requested_timeout_ms);
  detail::ReadJsonBool(doc, "timeout_clamped", wire.timeout_clamped);
  detail::ReadJsonBool(doc, "exited_early", wire.exited_early);
  detail::ReadJsonBool(doc, "worker_output_truncated",
                       wire.worker_output_truncated);
  detail::ReadJsonBool(doc, "truncated", wire.truncated);
  detail::ReadJsonUint64(doc, "total_bytes", wire.total_bytes);
  detail::ReadJsonUint64(doc, "total_lines", wire.total_lines);
  if (const auto* b = doc.Find("budget_used")) {
    wire.budget_used = detail::ParseBudgetUsageValue(*b);
  }
  detail::ReadJsonOptString(doc, "spill_path", wire.spill_path);
  detail::ReadJsonOptString(doc, "spill_error", wire.spill_error);
  detail::ReadJsonUint64(doc, "nested_calls_total", wire.nested_calls_total);
  detail::ReadJsonUint64(doc, "nested_calls_ok", wire.nested_calls_ok);
  detail::ReadJsonUint64(doc, "nested_calls_failed", wire.nested_calls_failed);
  detail::ReadJsonUint64(doc, "nested_calls_cancelled",
                         wire.nested_calls_cancelled);
  if (const auto* calls = doc.Find("calls")) {
    const auto* arr = calls->AsArray();
    REQUIRE(arr != nullptr);
    wire.calls.reserve(arr->size());
    for (const auto& elem : *arr) {
      wire.calls.push_back(detail::ParseCodemodeCallValue(elem));
    }
  }
  detail::ReadJsonBool(doc, "calls_truncated", wire.calls_truncated);
  return wire;
}

inline tools::codemode::CodemodeDetailsWire ParseCodemodeDetailsJson(
    std::string_view raw) {
  return ParseCodemodeDetailsValue(ParseJson(raw));
}

}  // namespace pike::test
