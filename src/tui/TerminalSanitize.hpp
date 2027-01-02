#pragma once

#include <string>
#include <string_view>

namespace pike::tui {

[[nodiscard]] std::string SanitizeUntrustedOutput(std::string_view text);
[[nodiscard]] std::string SanitizeUntrustedOneLine(std::string_view text);
// Preserve joiners that connect pictographs in the editable draft.
[[nodiscard]] std::string SanitizeDraftOutput(std::string_view text);
// For text the operator decides on, spell out controls, invisible and invalid
// characters instead of dropping them. Keep newlines if requested.
[[nodiscard]] std::string RevealUntrusted(std::string_view text,
                                          bool keep_newlines);

}  // namespace pike::tui
