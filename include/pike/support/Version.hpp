#pragma once

#include <string_view>

#ifndef PIKE_VERSION_STRING
#define PIKE_VERSION_STRING "0.1.0"
#endif

namespace pike {

inline constexpr std::string_view kVersion = PIKE_VERSION_STRING;

}  // namespace pike
