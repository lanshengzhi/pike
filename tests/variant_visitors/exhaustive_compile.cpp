#include "pike/support/AlwaysFalse.hpp"

#include <type_traits>
#include <variant>

namespace pike {
namespace {

struct Alpha {};
struct Beta {};
struct Gamma {};

#ifdef PIKE_TEST_UNHANDLED_ALTERNATIVE
using SampleVariant = std::variant<Alpha, Beta, Gamma>;
#else
using SampleVariant = std::variant<Alpha, Beta>;
#endif

[[maybe_unused]] int Dispatch(const SampleVariant& value) {
  return std::visit(
      [](const auto& item) -> int {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, Alpha>) {
          return 1;
        } else if constexpr (std::is_same_v<T, Beta>) {
          return 2;
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled sample variant");
        }
      },
      value);
}

}  // namespace
}  // namespace pike
