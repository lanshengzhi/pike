#include <doctest/doctest.h>

#include "pike/support/Overloaded.hpp"

#include <string>
#include <variant>

TEST_CASE("Overloaded: visits std::variant exhaustively") {
  using Value = std::variant<int, std::string, bool>;

  auto describe = [](const Value& v) -> std::string {
    return std::visit(
        pike::Overloaded{
            [](int n) { return "int:" + std::to_string(n); },
            [](const std::string& s) { return "str:" + s; },
            [](bool b) { return std::string(b ? "bool:true" : "bool:false"); },
        },
        v);
  };

  CHECK(describe(Value{42}) == "int:42");
  CHECK(describe(Value{std::string{"pike"}}) == "str:pike");
  CHECK(describe(Value{true}) == "bool:true");
}
