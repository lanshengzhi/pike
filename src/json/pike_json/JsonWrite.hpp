#pragma once

#include <glaze/glaze.hpp>
#include <string>
#include <utility>

namespace pike::json {

// Single source of truth for RFC-8259-compliant JSON serialization in Pike.
// Glaze leaves ASCII control characters (0x00-0x1F) unescaped by default, which
// produces invalid JSON whenever arbitrary tool output, ANSI escapes, or user
// text contains control bytes. Every production JSON write routes through these
// helpers so `escape_control_characters_opt_tag` is always applied.
template <glz::opts Opts = glz::opts{}>
inline constexpr auto kSafeOpts =
    glz::opt_true<Opts, glz::escape_control_characters_opt_tag{}>;

inline constexpr glz::opts kSkipNullOpts{.skip_null_members = true};

template <glz::opts Opts = glz::opts{}, typename T, typename Buffer>
[[nodiscard]] auto Write(T&& value, Buffer&& buffer) {
  return glz::write<kSafeOpts<Opts>>(std::forward<T>(value),
                                     std::forward<Buffer>(buffer));
}

template <glz::opts Opts = glz::opts{}, typename T>
[[nodiscard]] auto Write(T&& value) {
  return glz::write<kSafeOpts<Opts>>(std::forward<T>(value));
}

template <glz::opts Opts = glz::opts{}, typename T>
[[nodiscard]] std::string WriteOrEmpty(T&& value) {
  std::string out;
  if (glz::write<kSafeOpts<Opts>>(std::forward<T>(value), out)) {
    return {};
  }
  return out;
}

}  // namespace pike::json
