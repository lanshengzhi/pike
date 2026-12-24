#pragma once

#include <doctest/doctest.h>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// Seeded state-machine properties with shrinking. `run` executes an operation
// list against a fresh system under test and a simple model, and returns the
// violated property (no fatal assertions: shrinking reruns it). Operations must
// stay meaningful when earlier ones are removed (index modulo current state).
//
// PIKE_PROPERTY_SEED=<n> replays one seed; PIKE_PROPERTY_RUNS=<n> runs more.
//
// The exhaustive mode instead runs every sequence over a small alphabet up to
// a depth, shortest first, so the first failure is minimal. It uses `run` and
// `print` only. PIKE_PROPERTY_DEPTH=<n> explores deeper.
namespace pike::test::property {

// SplitMix64: the same seed gives the same sequence with every standard
// library.
class Rng {
 public:
  explicit Rng(std::uint64_t seed) : state_(seed) {}
  std::uint64_t Next() {
    std::uint64_t z = (state_ += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
  }
  std::uint32_t Below(std::uint32_t n) {
    return static_cast<std::uint32_t>(Next() % n);
  }

 private:
  std::uint64_t state_;
};

template <typename Op>
struct Property {
  std::function<Op(Rng&)> generate{};  // Unused by the exhaustive mode.
  std::function<std::optional<std::string>(const std::vector<Op>&)> run{};
  std::function<std::string(const Op&)> print{};
  // Optional: simpler replacements for one operation, simplest first.
  std::function<std::vector<Op>(const Op&)> simplify{};
};

struct Budget {
  std::uint64_t runs{100};  // Seeds 1..runs.
  std::uint32_t max_ops{30};
  bool env{true};  // Off for the helper's own tests.
};

template <typename Op>
struct Failure {
  std::uint64_t seed{0};
  std::vector<Op> ops{};
  std::string violation{};
};

inline std::optional<std::uint64_t> EnvNumber(const char* name) {
  const char* text = std::getenv(name);
  if (text == nullptr) return std::nullopt;
  const std::string value{text};
  std::uint64_t n = 0;
  const auto [end, ec] =
      std::from_chars(value.data(), value.data() + value.size(), n);
  if (ec != std::errc{} || end != value.data() + value.size()) {
    return std::nullopt;
  }
  return n;
}

// Removes ever smaller chunks while the property still fails, then tries the
// simpler forms of each remaining operation.
template <typename Op>
void Shrink(const Property<Op>& property, Failure<Op>& failure) {
  int attempts = 2000;
  const auto still_fails = [&](const std::vector<Op>& ops) {
    if (attempts <= 0) return false;
    --attempts;
    auto violation = property.run(ops);
    if (!violation) return false;
    failure.ops = ops;
    failure.violation = std::move(*violation);
    return true;
  };
  bool changed = true;
  while (changed) {
    changed = false;
    for (std::size_t chunk = std::max<std::size_t>(failure.ops.size() / 2, 1);
         chunk > 0; chunk /= 2) {
      for (std::size_t at = 0; at < failure.ops.size();) {
        std::vector<Op> ops = failure.ops;
        const auto from = ops.begin() + static_cast<std::ptrdiff_t>(at);
        ops.erase(from, from + static_cast<std::ptrdiff_t>(
                                   std::min(chunk, ops.size() - at)));
        if (still_fails(ops)) {
          changed = true;
        } else {
          at += chunk;
        }
      }
    }
    if (!property.simplify) continue;
    for (std::size_t i = 0; i < failure.ops.size(); ++i) {
      for (const Op& simpler : property.simplify(failure.ops[i])) {
        std::vector<Op> ops = failure.ops;
        ops[i] = simpler;
        if (still_fails(ops)) {
          changed = true;
          break;
        }
      }
    }
  }
}

template <typename Op>
std::optional<Failure<Op>> FindFailure(const Property<Op>& property,
                                       Budget budget) {
  const auto env = [&](const char* name) {
    return budget.env ? EnvNumber(name) : std::nullopt;
  };
  const auto replay = env("PIKE_PROPERTY_SEED");
  const std::uint64_t first = replay.value_or(1);
  const std::uint64_t count =
      replay ? 1 : env("PIKE_PROPERTY_RUNS").value_or(budget.runs);
  // Zero runs would pass without testing anything.
  REQUIRE(count > 0);
  for (std::uint64_t seed = first; seed < first + count; ++seed) {
    // Shown by doctest if the run crashes instead of returning.
    INFO("PIKE_PROPERTY_SEED=", seed);
    Rng rng{seed};
    std::vector<Op> ops(1 + rng.Below(budget.max_ops));
    for (Op& op : ops) op = property.generate(rng);
    if (auto violation = property.run(ops)) {
      Failure<Op> failure{seed, std::move(ops), std::move(*violation)};
      Shrink(property, failure);
      return failure;
    }
  }
  return std::nullopt;
}

template <typename Op>
std::string Report(const Property<Op>& property, const Failure<Op>& failure) {
  const auto* test = doctest::getContextOptions()->currentTest;
  std::string out = "property violated: " + failure.violation +
                    "\nseed: " + std::to_string(failure.seed) +
                    "\nminimal operations (" +
                    std::to_string(failure.ops.size()) + "):\n";
  for (std::size_t i = 0; i < failure.ops.size(); ++i) {
    out += "  " + std::to_string(i + 1) + ". " +
           property.print(failure.ops[i]) + "\n";
  }
  out += "rerun: PIKE_PROPERTY_SEED=" + std::to_string(failure.seed) +
         " ./scripts/check.sh \"" + std::string{test->m_name} + "\"\n";
  return out;
}

template <typename Op>
void Check(const Property<Op>& property, Budget budget = {}) {
  const auto failure = FindFailure(property, budget);
  const std::string report = failure ? Report(property, *failure) : "";
  CHECK_MESSAGE(!failure.has_value(), report);
}

struct Bound {
  std::uint32_t depth{4};  // Longest enumerated sequence.
  bool env{true};          // Off for the helper's own tests.
};

template <typename Op>
struct Exploration {
  std::uint64_t sequences{0};  // Sequences run.
  std::uint32_t depth{0};
  std::optional<Failure<Op>> failure{};
  // Running nothing is not a pass.
  [[nodiscard]] bool Passed() const { return sequences > 0 && !failure; }
};

// Runs `prefix` followed by every sequence of 1..depth alphabet operations.
template <typename Op>
Exploration<Op> Explore(const Property<Op>& property,
                        const std::vector<Op>& alphabet, Bound bound,
                        const std::vector<Op>& prefix = {}) {
  Exploration<Op> out{.depth = bound.depth};
  if (bound.env) {
    out.depth = static_cast<std::uint32_t>(std::max<std::uint64_t>(
        out.depth, EnvNumber("PIKE_PROPERTY_DEPTH").value_or(0)));
  }
  if (alphabet.empty()) return out;
  for (std::uint32_t length = 1; length <= out.depth; ++length) {
    std::vector<std::size_t> letters(length, 0);
    for (bool more = true; more;) {
      std::vector<Op> ops = prefix;
      for (const std::size_t letter : letters) ops.push_back(alphabet[letter]);
      // Shown by doctest if the run crashes instead of returning.
      INFO("exhaustive sequence number ", out.sequences + 1);
      ++out.sequences;
      if (auto violation = property.run(ops)) {
        out.failure = Failure<Op>{0, std::move(ops), std::move(*violation)};
        return out;
      }
      // Count up, last letter fastest.
      more = false;
      for (std::size_t at = length; at > 0 && !more; --at) {
        more = ++letters[at - 1] < alphabet.size();
        if (!more) letters[at - 1] = 0;
      }
    }
  }
  return out;
}

template <typename Op>
std::string Report(const Property<Op>& property,
                   const Exploration<Op>& result) {
  if (result.sequences == 0) return "exhaustive mode ran no sequences";
  if (!result.failure) return "";
  const auto* test = doctest::getContextOptions()->currentTest;
  const std::vector<Op>& ops = result.failure->ops;
  std::string out = "property violated: " + result.failure->violation +
                    "\nshortest sequence (" + std::to_string(ops.size()) +
                    " operations, found after " +
                    std::to_string(result.sequences) + " sequences):\n";
  for (std::size_t i = 0; i < ops.size(); ++i) {
    out += "  " + std::to_string(i + 1) + ". " + property.print(ops[i]) + "\n";
  }
  out += "rerun: PIKE_PROPERTY_DEPTH=" + std::to_string(result.depth) +
         " ./scripts/check.sh \"" + std::string{test->m_name} + "\"\n";
  return out;
}

template <typename Op>
void CheckExhaustive(const Property<Op>& property,
                     const std::vector<Op>& alphabet, Bound bound = {},
                     const std::vector<Op>& prefix = {}) {
  const auto result = Explore(property, alphabet, bound, prefix);
  MESSAGE("exhaustive: ", result.sequences, " sequences, alphabet ",
          alphabet.size(), ", depth ", result.depth);
  const std::string report = Report(property, result);
  CHECK_MESSAGE(result.Passed(), report);
}

}  // namespace pike::test::property
