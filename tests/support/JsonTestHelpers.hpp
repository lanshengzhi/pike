#pragma once

#include <doctest/doctest.h>
#include <glaze/glaze.hpp>

#include <string_view>

namespace pike::test {

inline glz::generic ParseJson(std::string_view raw) {
  glz::generic document{};
  INFO(raw);
  REQUIRE(!glz::read_json(document, raw));
  return document;
}

}  // namespace pike::test
