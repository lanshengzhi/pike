#pragma once

#include "pike/session/ReadModel.hpp"
#include "pike/support/Result.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

struct RgbColor {
  std::uint8_t r{0}, g{0}, b{0};
  bool operator==(const RgbColor&) const = default;
};

enum class ThemeAppearance : std::uint8_t { kDark = 0, kLight };

struct TerminalColors {
  std::optional<RgbColor> foreground{};
  std::optional<RgbColor> background{};
  std::vector<RgbColor> palette{};
};

enum class ThemeToken : std::uint8_t {
  kAccent = 0,
  kBorder,
  kBorderAccent,
  kBorderMuted,
  kSuccess,
  kError,
  kWarning,
  kMuted,
  kDim,
  kText,
  kThinkingText,
  kScrollbarTrack,
  kScrollbarThumb,
  kSelectedBg,
  kSearchMatchBg,
  kSearchMatchText,
  kUserMessageBg,
  kUserMessageText,
  kCustomMessageBg,
  kCustomMessageText,
  kCustomMessageLabel,
  kToolPendingBg,
  kToolSuccessBg,
  kToolErrorBg,
  kToolTitle,
  kToolOutput,
  kMdHeading,
  kMdLink,
  kMdLinkUrl,
  kMdCode,
  kMdCodeBlock,
  kMdCodeBlockBorder,
  kMdQuote,
  kMdQuoteBorder,
  kMdHr,
  kMdListBullet,
  kToolDiffAdded,
  kToolDiffRemoved,
  kToolDiffContext,
  kSyntaxComment,
  kSyntaxKeyword,
  kSyntaxFunction,
  kSyntaxVariable,
  kSyntaxString,
  kSyntaxNumber,
  kSyntaxType,
  kSyntaxOperator,
  kSyntaxPunctuation,
  kThinkingOff,
  kThinkingMinimal,
  kThinkingLow,
  kThinkingMedium,
  kThinkingHigh,
  kThinkingXhigh,
  kThinkingMax,
  kBashMode,
  kCount,
};

struct ThemeColorEntry {
  enum class Kind : std::uint8_t { kDefault = 0, kRgb, kAnsi256 };
  Kind kind{Kind::kDefault};
  RgbColor rgb{};
  std::uint8_t index{0};
  bool dim{false};
  bool operator==(const ThemeColorEntry&) const = default;
};

struct OscColorReply {
  int target{0};
  std::optional<RgbColor> rgb{};
};

[[nodiscard]] std::string TerminalColorQuerySequence();
[[nodiscard]] std::optional<OscColorReply> ParseOscColorResponse(
    std::string_view seq);
[[nodiscard]] std::optional<RgbColor> ParseColorString(std::string_view spec);
[[nodiscard]] RgbColor OkhslToRgb(double h, double s, double l);
[[nodiscard]] std::uint8_t RgbToAnsi256(RgbColor rgb);
[[nodiscard]] ThemeAppearance DetectTerminalAppearance(
    RgbColor bg, std::optional<RgbColor> fg = std::nullopt);

class Theme {
 public:
  Theme() = default;

  [[nodiscard]] static Theme Dark(bool true_color = true);
  [[nodiscard]] static Theme Light(bool true_color = true);
  [[nodiscard]] static Theme System(const TerminalColors& colors,
                                    bool true_color = true,
                                    std::optional<ThemeAppearance> hint = {});
  [[nodiscard]] static pike::Result<Theme> LoadFromJsonString(
      std::string_view json_text, std::string_view label,
      bool true_color = true, std::vector<std::string>* warnings_out = nullptr);
  [[nodiscard]] static pike::Result<Theme> LoadFromFile(
      std::string_view path, bool true_color = true,
      std::vector<std::string>* warnings_out = nullptr);
  [[nodiscard]] static Theme Resolve(
      std::string_view selector,
      const std::vector<pike::config::ThemeResource>& available_themes,
      const TerminalColors& terminal_colors, bool true_color,
      std::string* diagnostic_out = nullptr,
      std::optional<ThemeAppearance> appearance_hint = std::nullopt);

  [[nodiscard]] const std::string& name() const noexcept { return name_; }
  [[nodiscard]] ThemeAppearance appearance() const noexcept {
    return appearance_;
  }
  [[nodiscard]] bool true_color() const noexcept { return true_color_; }
  void SetTrueColor(bool enabled) noexcept { true_color_ = enabled; }
  [[nodiscard]] const ThemeColorEntry& Entry(ThemeToken token) const noexcept {
    return colors_[static_cast<std::size_t>(token)];
  }

  [[nodiscard]] std::string FgSgr(ThemeToken token) const;
  [[nodiscard]] std::string BgSgr(ThemeToken token) const;
  [[nodiscard]] std::string Fg(ThemeToken token, std::string_view text) const;
  [[nodiscard]] std::string Bg(ThemeToken token, std::string_view text) const;
  [[nodiscard]] std::string Bold(std::string_view text) const;
  [[nodiscard]] std::string Dim(std::string_view text) const;
  [[nodiscard]] std::string Italic(std::string_view text) const;
  [[nodiscard]] std::string Underline(std::string_view text) const;
  [[nodiscard]] std::string Strikethrough(std::string_view text) const;
  [[nodiscard]] std::string Inverse(std::string_view text) const;
  [[nodiscard]] ThemeToken ThinkingBorderToken(
      std::string_view thinking_level) const noexcept;

 private:
  std::string name_{"dark"};
  ThemeAppearance appearance_{ThemeAppearance::kDark};
  bool true_color_{true};
  std::array<ThemeColorEntry, static_cast<std::size_t>(ThemeToken::kCount)>
      colors_{};
};

}  // namespace pike::tui
