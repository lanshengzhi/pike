#include "PropertyTest.hpp"

#include <doctest/doctest.h>

#include <optional>
#include <string>
#include <vector>

namespace {

using pike::test::property::Bound;
using pike::test::property::Budget;
using pike::test::property::Explore;
using pike::test::property::FindFailure;
using pike::test::property::Property;
using pike::test::property::Report;
using pike::test::property::Rng;

// A broken counter: it forgets one increment once it has reached three. The
// shortest counterexample is four increments of one.
Property<int> BrokenCounter() {
  return {
      .generate = [](Rng& rng) { return static_cast<int>(rng.Below(12)) - 2; },
      .run = [](const std::vector<int>& ops) -> std::optional<std::string> {
        int actual = 0;
        int model = 0;
        for (const int op : ops) {
          if (op <= 0) continue;  // Noise that shrinking must remove.
          if (actual != 3) ++actual;
          ++model;
          if (actual != model) return "count differs";
        }
        return std::nullopt;
      },
      .print = [](const int& op) { return "add " + std::to_string(op); },
      .simplify =
          [](const int& op) {
            return op > 1 ? std::vector<int>{1} : std::vector<int>{};
          },
  };
}

// Fails only when the last three operations are exactly 2, 0, 1.
Property<int> OneOrdering() {
  return {
      .run = [](const std::vector<int>& ops) -> std::optional<std::string> {
        const std::size_t n = ops.size();
        if (n >= 3 && ops[n - 3] == 2 && ops[n - 2] == 0 && ops[n - 1] == 1) {
          return "reached";
        }
        return std::nullopt;
      },
      .print = [](const int& op) { return "op " + std::to_string(op); },
  };
}

}  // namespace

TEST_CASE(
    "PropertyTest: exhaustive mode finds one ordering at minimal length") {
  const auto property = OneOrdering();
  const auto found = Explore(property, {0, 1, 2}, Bound{.env = false});
  REQUIRE(found.failure.has_value());
  CHECK(found.failure->ops == std::vector<int>{2, 0, 1});
  // All 3 + 9 shorter ones, then 201 base 3 is the 20th of length three.
  CHECK(found.sequences == 3 + 9 + 20);
  CHECK_FALSE(found.Passed());
  CHECK(Report(property, found).find("3. op 1") != std::string::npos);

  const auto clean = Explore(property, {0, 1}, Bound{.env = false});
  CHECK(clean.Passed());
  CHECK(clean.sequences == 2 + 4 + 8 + 16);

  const auto prefixed =
      Explore(property, {1}, Bound{.depth = 2, .env = false}, {2, 0});
  REQUIRE(prefixed.failure.has_value());
  CHECK(prefixed.failure->ops == std::vector<int>{2, 0, 1});
}

TEST_CASE("PropertyTest: exhaustive mode never passes without running") {
  const auto property = OneOrdering();
  CHECK_FALSE(Explore(property, {}, Bound{.env = false}).Passed());
  CHECK_FALSE(Explore(property, {0}, Bound{.depth = 0, .env = false}).Passed());
}

TEST_CASE("PropertyTest: a broken system is caught, shrunk and reproducible") {
  const auto property = BrokenCounter();
  const auto failure = FindFailure(property, Budget{.env = false});
  REQUIRE(failure.has_value());
  CHECK(failure->ops == std::vector<int>{1, 1, 1, 1});
  CHECK(failure->violation == "count differs");

  const auto again = FindFailure(property, Budget{.env = false});
  REQUIRE(again.has_value());
  CHECK(again->seed == failure->seed);
  CHECK(again->ops == failure->ops);

  const std::string report = Report(property, *failure);
  CHECK(report.find("4. add 1") != std::string::npos);
  CHECK(report.find("PIKE_PROPERTY_SEED=" + std::to_string(failure->seed)) !=
        std::string::npos);
}

TEST_CASE("PropertyTest: the generator is identical across libraries") {
  Rng rng{1};
  CHECK(rng.Next() == 0x910A2DEC89025CC1ULL);
}
