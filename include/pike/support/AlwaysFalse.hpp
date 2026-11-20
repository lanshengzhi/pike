#pragma once

namespace pike {

// Makes a static_assert dependent on the type selected by a generic visitor.
template <typename>
inline constexpr bool kAlwaysFalse = false;

}  // namespace pike
