#pragma once

#include "pike/support/Json.hpp"

#include <doctest/doctest.h>

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace pike::test {

inline bool IsSnakeCaseKey(std::string_view key) noexcept {
  if (key.empty()) {
    return false;
  }
  const auto first = static_cast<unsigned char>(key.front());
  if (first < 'a' || first > 'z') {
    return false;
  }
  for (char ch : key) {
    const auto c = static_cast<unsigned char>(ch);
    const bool ok =
        (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    if (!ok) {
      return false;
    }
  }
  return true;
}

inline bool IsJsonSchemaKeyword(std::string_view key) noexcept {
  return key == "additionalProperties" || key == "anyOf" || key == "oneOf" ||
         key == "allOf" || key == "minItems" || key == "maxItems" ||
         key == "minLength" || key == "maxLength" || key == "uniqueItems" ||
         key == "$schema";
}

// Walks a parsed JSON value and collects every non-snake_case object key.
// When `allow_json_schema_keywords` is true, standard JSON Schema vocabulary
// keys (e.g. `additionalProperties`, `anyOf`) are permitted while all keys
// inside `"properties"` objects and `"required"` arrays must still be strict
// `snake_case`.
inline void CollectNonSnakeCaseKeys(const pike::json::Value& value,
                                    const std::string& path,
                                    bool allow_json_schema_keywords,
                                    bool inside_schema_properties,
                                    std::vector<std::string>& violations) {
  if (const auto* obj = value.AsObject()) {
    for (const auto& [key, child] : *obj) {
      const std::string child_path = path.empty() ? key : (path + "." + key);
      const bool key_allowed =
          IsSnakeCaseKey(key) ||
          (allow_json_schema_keywords && !inside_schema_properties &&
           IsJsonSchemaKeyword(key));
      if (!key_allowed) {
        violations.push_back(child_path);
      }

      if (allow_json_schema_keywords && !inside_schema_properties &&
          key == "required") {
        if (const auto* arr = child.AsArray()) {
          for (const auto& req : *arr) {
            if (const auto* s = req.AsString();
                s != nullptr && !IsSnakeCaseKey(*s)) {
              violations.push_back(child_path + "[" + *s + "]");
            }
          }
          continue;
        }
      }

      const bool child_is_props = allow_json_schema_keywords &&
                                  !inside_schema_properties &&
                                  key == "properties";
      CollectNonSnakeCaseKeys(child, child_path, allow_json_schema_keywords,
                              child_is_props, violations);
    }
    return;
  }

  if (const auto* arr = value.AsArray()) {
    for (std::size_t i = 0; i < arr->size(); ++i) {
      CollectNonSnakeCaseKeys((*arr)[i], path + "[" + std::to_string(i) + "]",
                              allow_json_schema_keywords, false, violations);
    }
  }
}

// Compare the full JSON documents independently of formatting and key order.
inline void CheckPersistedJson(std::string_view actual,
                               std::string_view expected) {
  const auto actual_doc = pike::json::Parse(actual);
  const auto expected_doc = pike::json::Parse(expected);
  REQUIRE(actual_doc.has_value());
  REQUIRE(expected_doc.has_value());
  CHECK(pike::json::Write(*actual_doc) == pike::json::Write(*expected_doc));
}

inline void AssertJsonSnakeCase(std::string_view label, std::string_view json,
                                bool allow_json_schema_keywords = false) {
  const auto doc = pike::json::Parse(json);
  INFO("label=" << label << " json=" << json);
  REQUIRE(doc.has_value());

  std::vector<std::string> violations;
  CollectNonSnakeCaseKeys(*doc, "", allow_json_schema_keywords, false,
                          violations);
  std::string joined;
  for (std::size_t i = 0; i < violations.size(); ++i) {
    if (i > 0) {
      joined += ", ";
    }
    joined += violations[i];
  }
  INFO("non-snake_case keys in " << label << ": " << joined);
  CHECK(violations.empty());
}

}  // namespace pike::test
