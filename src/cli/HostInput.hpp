#pragma once

#include "pike/support/JsonCodec.hpp"

#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace pike::cli::host_wire {

inline constexpr std::string_view kIncompleteFrame =
    "incomplete Host Protocol frame at EOF (missing newline)";

struct EnvelopeWire {
  std::string type{};
  std::optional<std::string> id{};
  std::string command{};
  std::optional<json::RawJson> params{};

  static constexpr auto JsonFields() noexcept {
    using json::Field;
    using T = EnvelopeWire;
    return std::tuple{
        Field("type", &T::type, {.required = true, .non_empty = true}),
        Field("id", &T::id),
        Field("command", &T::command, {.required = true, .non_empty = true}),
        Field("params", &T::params),
    };
  }

  [[nodiscard]] std::string_view Params() const noexcept {
    return params ? std::string_view{params->str} : "{}";
  }
};

struct ResponseWire {
  std::string type{};
  std::optional<std::string> id{};
  bool ok{true};
  std::optional<pike::json::RawJson> result{};
  std::string error{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = ResponseWire;
    return std::tuple{Field("type", &T::type), Field("id", &T::id),
                      Field("ok", &T::ok), Field("result", &T::result),
                      Field("error", &T::error)};
  }
};

// Check before looking up fields or extracting raw JSON. A second member can
// otherwise hide an entire object from the typed decoder.
inline Status CheckUniqueKeys(json::View root) {
  std::vector<json::View> pending{root};
  while (!pending.empty()) {
    const auto value = pending.back();
    pending.pop_back();
    if (value.IsObject()) {
      std::set<std::string_view> keys;
      for (auto it = value.ObjectIter(); it.Next();) {
        if (!keys.insert(it.Key()).second) {
          return Fail(ErrorCode::kInvalidArgument,
                      "duplicate JSON key '" + std::string{it.Key()} + "'");
        }
        if (it.Value().IsObject() || it.Value().IsArray()) {
          pending.push_back(it.Value());
        }
      }
    } else if (value.IsArray()) {
      for (auto it = value.ArrayIter(); it.Next();) {
        if (it.Value().IsObject() || it.Value().IsArray()) {
          pending.push_back(it.Value());
        }
      }
    }
  }
  return Ok();
}

}  // namespace pike::cli::host_wire
