#pragma once

#include <doctest/doctest.h>
#include <glaze/glaze.hpp>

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
inline void CollectNonSnakeCaseKeys(const glz::generic& value,
                                    const std::string& path,
                                    bool allow_json_schema_keywords,
                                    bool inside_schema_properties,
                                    std::vector<std::string>& violations) {
  if (value.is_object()) {
    for (const auto& [key, child] : value.get_object()) {
      const std::string child_path = path.empty() ? key : (path + "." + key);
      const bool key_allowed =
          IsSnakeCaseKey(key) ||
          (allow_json_schema_keywords && !inside_schema_properties &&
           IsJsonSchemaKeyword(key));
      if (!key_allowed) {
        violations.push_back(child_path);
      }

      if (allow_json_schema_keywords && !inside_schema_properties &&
          key == "required" && child.is_array()) {
        for (const auto& req : child.get_array()) {
          if (req.is_string() && !IsSnakeCaseKey(req.get_string())) {
            violations.push_back(child_path + "[" + req.get_string() + "]");
          }
        }
        continue;
      }

      const bool child_is_props = allow_json_schema_keywords &&
                                  !inside_schema_properties &&
                                  key == "properties";
      CollectNonSnakeCaseKeys(child, child_path, allow_json_schema_keywords,
                              child_is_props, violations);
    }
    return;
  }

  if (value.is_array()) {
    const auto& arr = value.get_array();
    for (std::size_t i = 0; i < arr.size(); ++i) {
      CollectNonSnakeCaseKeys(arr[i], path + "[" + std::to_string(i) + "]",
                              allow_json_schema_keywords, false, violations);
    }
  }
}

// Compare the full JSON documents independently of formatting and key order.
inline void CheckPersistedJson(std::string_view actual,
                               std::string_view expected) {
  glz::generic_sorted actual_doc;
  glz::generic_sorted expected_doc;
  REQUIRE_FALSE(glz::read_json(actual_doc, actual));
  REQUIRE_FALSE(glz::read_json(expected_doc, expected));
  const auto actual_canonical = actual_doc.dump();
  const auto expected_canonical = expected_doc.dump();
  REQUIRE(actual_canonical.has_value());
  REQUIRE(expected_canonical.has_value());
  CHECK(*actual_canonical == *expected_canonical);
}

inline void AssertJsonSnakeCase(std::string_view label, std::string_view json,
                                bool allow_json_schema_keywords = false) {
  glz::generic doc{};
  const auto ec = glz::read_json(doc, json);
  INFO("label=" << label << " json=" << json);
  REQUIRE(!ec);

  std::vector<std::string> violations;
  CollectNonSnakeCaseKeys(doc, "", allow_json_schema_keywords, false,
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
