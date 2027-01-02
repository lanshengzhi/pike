#pragma once

#include "pike/support/LifetimeGuard.hpp"

#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace pike::frontend {

// Only Show can construct terminal text. Apply styling after this conversion.
class TerminalText {
 public:
  [[nodiscard]] static TerminalText Show(std::string_view outside);
  [[nodiscard]] static TerminalText Reveal(std::string_view outside);
  [[nodiscard]] std::string_view View() const noexcept PIKE_LIFETIMEBOUND {
    return text_;
  }
  [[nodiscard]] std::string Take() && { return std::move(text_); }

 private:
  TerminalText() = default;
  std::string text_;
};

// Also used by decision prompts, which spell out these characters.
[[nodiscard]] bool IsHiddenCharacter(char32_t cp) noexcept;

// Select the representation separately for each destination.
[[nodiscard]] std::optional<TerminalText> ShowIfTerminal(int fd,
                                                         std::string_view text);
[[nodiscard]] std::string TextForOutput(int fd, std::string_view text);
void WriteOutputLine(FILE* stream, std::string_view text);
void PrintDiagnostic(std::string_view text);

}  // namespace pike::frontend
