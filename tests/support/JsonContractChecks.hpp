#pragma once

#include "pike/support/Json.hpp"

#include <doctest/doctest.h>

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace pike::test {

inline bool IsSnakeCaseKey(std::string_view key) noexcept {
  if (key.empty() || key.front() < 'a' || key.front() > 'z') return false;
  for (char ch : key) {
    const auto c = static_cast<unsigned char>(ch);
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
      return false;
  }
  return true;
}

inline bool IsJsonSchemaKeyword(std::string_view k) noexcept {
  return k == "additionalProperties" || k == "anyOf" || k == "oneOf" ||
         k == "allOf" || k == "minItems" || k == "maxItems" ||
         k == "minLength" || k == "maxLength" || k == "uniqueItems" ||
         k == "$schema";
}

inline void CollectNonSnakeCaseKeys(const pike::json::Value& v,
                                    const std::string& path, bool allow_schema,
                                    bool in_props,
                                    std::vector<std::string>& bad) {
  if (const auto* obj = v.AsObject()) {
    for (const auto& [k, ch] : *obj) {
      const std::string cp = path.empty() ? k : (path + "." + k);
      if (!(IsSnakeCaseKey(k) ||
            (allow_schema && !in_props && IsJsonSchemaKeyword(k))))
        bad.push_back(cp);
      if (allow_schema && !in_props && k == "required") {
        if (const auto* arr = ch.AsArray()) {
          for (const auto& r : *arr)
            if (const auto* s = r.AsString(); s && !IsSnakeCaseKey(*s))
              bad.push_back(cp + "[" + *s + "]");
          continue;
        }
      }
      CollectNonSnakeCaseKeys(ch, cp, allow_schema,
                              allow_schema && !in_props && k == "properties",
                              bad);
    }
  } else if (const auto* arr = v.AsArray()) {
    for (std::size_t i = 0; i < arr->size(); ++i)
      CollectNonSnakeCaseKeys((*arr)[i], path + "[" + std::to_string(i) + "]",
                              allow_schema, false, bad);
  }
}

inline void CheckPersistedJson(std::string_view actual,
                               std::string_view expected) {
  const auto a = pike::json::Parse(actual), e = pike::json::Parse(expected);
  REQUIRE(a.has_value());
  REQUIRE(e.has_value());
  CHECK(pike::json::Write(*a) == pike::json::Write(*e));
}

inline void AssertJsonSnakeCase(std::string_view label, std::string_view json,
                                bool allow_schema = false) {
  const auto doc = pike::json::Parse(json);
  INFO("label=" << label << " json=" << json);
  REQUIRE(doc.has_value());
  std::vector<std::string> bad;
  CollectNonSnakeCaseKeys(*doc, "", allow_schema, false, bad);
  std::string joined;
  for (std::size_t i = 0; i < bad.size(); ++i)
    joined += (i > 0 ? ", " : "") + bad[i];
  INFO("non-snake_case keys in " << label << ": " << joined);
  CHECK(bad.empty());
}

}  // namespace pike::test
