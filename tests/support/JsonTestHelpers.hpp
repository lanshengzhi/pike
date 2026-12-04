#pragma once

#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/tools/BashDetailsWire.hpp"
#include "pike/tools/CodemodeDetailsWire.hpp"

#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace pike::test {

inline pike::json::Value ParseJson(std::string_view raw) {
  INFO(raw);
  auto doc = pike::json::Parse(raw);
  REQUIRE(doc.has_value());
  return std::move(*doc);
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

inline const pike::json::Value& JsonStep(
    const pike::json::Value& v PIKE_LIFETIMEBOUND, std::string_view key) {
  return RequireField(v, key);
}
inline const pike::json::Value& JsonStep(
    const pike::json::Value& v PIKE_LIFETIMEBOUND, std::size_t idx) {
  return RequireAt(v, idx);
}
template <typename First, typename... Rest>
inline const pike::json::Value& JsonPath(const pike::json::Value& v
                                             PIKE_LIFETIMEBOUND,
                                         First&& first, Rest&&... rest) {
  const auto& next = JsonStep(v, std::forward<First>(first));
  if constexpr (sizeof...(rest) == 0)
    return next;
  else
    return JsonPath(next, std::forward<Rest>(rest)...);
}

inline const pike::json::Array& RequireArray(
    const pike::json::Value& obj PIKE_LIFETIMEBOUND, std::string_view key,
    std::optional<std::size_t> expected_size = std::nullopt) {
  const auto* a = obj.GetArray(key);
  INFO("key=" << key);
  REQUIRE(a != nullptr);
  if (expected_size) REQUIRE(a->size() == *expected_size);
  return *a;
}

template <typename ResultT>
inline void CheckErr(const ResultT& res, pike::ErrorCode code) {
  REQUIRE_FALSE(res.has_value());
  CHECK(res.error().code == code);
}

inline void CheckHas(std::string_view haystack, std::string_view needle) {
  INFO("missing: " << needle << " in: " << haystack);
  CHECK(haystack.find(needle) != std::string_view::npos);
}
inline void CheckLacks(std::string_view haystack, std::string_view needle) {
  INFO("unexpected: " << needle << " in: " << haystack);
  CHECK(haystack.find(needle) == std::string_view::npos);
}
inline void CheckStrFields(
    const pike::json::Value& obj,
    std::initializer_list<std::pair<std::string_view, std::string_view>> fs) {
  for (const auto& [k, v] : fs) {
    CAPTURE(k);
    CHECK(obj.GetString(k) == v);
  }
}
inline void CheckIntFields(
    const pike::json::Value& obj,
    std::initializer_list<std::pair<std::string_view, std::int64_t>> fs) {
  for (const auto& [k, v] : fs) {
    CAPTURE(k);
    CHECK(obj.GetInt64(k) == v);
  }
}
inline void CheckUintFields(
    const pike::json::Value& obj,
    std::initializer_list<std::pair<std::string_view, std::uint64_t>> fs) {
  for (const auto& [k, v] : fs) {
    CAPTURE(k);
    CHECK(obj.GetUint64(k) == v);
  }
}

inline void CheckWireKeysSnakeCase(const pike::json::Value& v) {
  if (const auto* o = v.AsObject()) {
    for (const auto& [k, ch] : *o) {
      CAPTURE(k);
      CHECK((!k.empty() && k.front() >= 'a' && k.front() <= 'z' &&
             k.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") ==
                 std::string::npos));
      CheckWireKeysSnakeCase(ch);
    }
  } else if (const auto* a = v.AsArray()) {
    for (const auto& el : *a) CheckWireKeysSnakeCase(el);
  }
}

template <typename WireT>
inline WireT ParseStrictWireValue(const pike::json::Value& doc) {
  CheckWireKeysSnakeCase(doc);
  auto parsed = pike::json::FromJsonString<WireT>(
      pike::json::Write(doc),
      {.unknown_keys = pike::json::UnknownKeyPolicy::kReject});
  if (!parsed.has_value()) INFO(parsed.error().message);
  REQUIRE(parsed.has_value());
  return std::move(*parsed);
}

inline tools::bash_kernel::BashDetailsWire ParseBashDetailsValue(
    const pike::json::Value& doc) {
  CHECK_FALSE(doc.Contains("output"));
  return ParseStrictWireValue<tools::bash_kernel::BashDetailsWire>(doc);
}
inline tools::codemode::CodemodeProgressWire ParseCodemodeProgressValue(
    const pike::json::Value& doc) {
  return ParseStrictWireValue<tools::codemode::CodemodeProgressWire>(doc);
}
inline tools::codemode::CodemodeProgressWire ParseCodemodeProgressJson(
    std::string_view raw) {
  return ParseCodemodeProgressValue(ParseJson(raw));
}
inline tools::codemode::CodemodeDetailsWire ParseCodemodeDetailsValue(
    const pike::json::Value& doc) {
  return ParseStrictWireValue<tools::codemode::CodemodeDetailsWire>(doc);
}
inline tools::codemode::CodemodeDetailsWire ParseCodemodeDetailsJson(
    std::string_view raw) {
  return ParseCodemodeDetailsValue(ParseJson(raw));
}

}  // namespace pike::test
