#include "Theme.hpp"

#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <map>
#include <numbers>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tui {
namespace {

using ColorValueWire = std::variant<std::string, double>;
using Vec3 = std::array<double, 3>;
using Mat3 = std::array<Vec3, 3>;

constexpr Mat3 kLinearSrgbToLms = {{
    {0.4122214694707629, 0.5363325372617349, 0.0514459932675022},
    {0.2119034958178251, 0.6806995506452344, 0.1073969535369405},
    {0.0883024591900564, 0.2817188391361215, 0.6299787016738222},
}};
constexpr Mat3 kLmsToLab = {{
    {0.210454268309314, 0.793617774702305, -0.0040720430116193},
    {1.9779985324311684, -2.42859224204858, 0.450593709617411},
    {0.0259040424655478, 0.7827717124575296, -0.8086757549230774},
}};
constexpr Mat3 kLabToLms = {{
    {1.0, 0.3963377773761749, 0.2158037573099136},
    {1.0, -0.1055613458156586, -0.0638541728258133},
    {1.0, -0.0894841775298119, -1.2914855480194092},
}};
constexpr Mat3 kLmsToLinearSrgb = {{
    {4.0767416360759583, -3.3077115392580629, 0.2309699031821043},
    {-1.2684379732850315, 2.6097573492876882, -0.341319376002657},
    {-0.0041960761386756, -0.7034186179359362, 1.7076146940746117},
}};

constexpr double kK1 = 0.206;
constexpr double kK2 = 0.03;
constexpr double kK3 = (1.0 + kK1) / (1.0 + kK2);

Vec3 Mul(const Mat3& m, const Vec3& v) {
  return {
      m[0][0] * v[0] + m[0][1] * v[1] + m[0][2] * v[2],
      m[1][0] * v[0] + m[1][1] * v[1] + m[1][2] * v[2],
      m[2][0] * v[0] + m[2][1] * v[1] + m[2][2] * v[2],
  };
}

double Dot3(const Vec3& a, const Vec3& b) {
  return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

double LinearToSrgb(double v) {
  return v > 0.0031308 ? 1.055 * std::pow(v, 1.0 / 2.4) - 0.055 : 12.92 * v;
}

double SrgbToLinear(double v) {
  return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
}

double OklabToOkhslL(double x) {
  return 0.5 *
         (kK3 * x - kK1 +
          std::sqrt((kK3 * x - kK1) * (kK3 * x - kK1) + 4.0 * kK2 * kK3 * x));
}

double OkhslToOklabL(double x) { return (x * x + kK1 * x) / (kK3 * (x + kK2)); }

Vec3 OklabToLinearSrgb(const Vec3& lab) {
  const Vec3 lms = Mul(kLabToLms, lab);
  return Mul(kLmsToLinearSrgb,
             {lms[0] * lms[0] * lms[0], lms[1] * lms[1] * lms[1],
              lms[2] * lms[2] * lms[2]});
}

Vec3 RgbToOklab(RgbColor rgb) {
  const Vec3 lin = {SrgbToLinear(rgb.r / 255.0), SrgbToLinear(rgb.g / 255.0),
                    SrgbToLinear(rgb.b / 255.0)};
  const Vec3 lms = Mul(kLinearSrgbToLms, lin);
  return Mul(kLmsToLab,
             {std::cbrt(lms[0]), std::cbrt(lms[1]), std::cbrt(lms[2])});
}

RgbColor LinearSrgbToRgb(const Vec3& lin) {
  const auto ch = [](double v) -> std::uint8_t {
    const double s = std::clamp(LinearToSrgb(v), 0.0, 1.0);
    return static_cast<std::uint8_t>(std::lround(s * 255.0));
  };
  return {.r = ch(lin[0]), .g = ch(lin[1]), .b = ch(lin[2])};
}

Vec3 LmsSlopes(double a, double b) {
  return {kLabToLms[0][1] * a + kLabToLms[0][2] * b,
          kLabToLms[1][1] * a + kLabToLms[1][2] * b,
          kLabToLms[2][1] * a + kLabToLms[2][2] * b};
}

double MaxSaturation(double a, double b) {
  struct Fit {
    double x, y;
    std::array<double, 5> k;
  };
  static constexpr std::array<Fit, 3> kFits = {{
      {-1.8817031,
       -0.80936501,
       {1.19086277, 1.76576728, 0.59662641, 0.75515197, 0.56771245}},
      {1.8144408,
       -1.19445267,
       {0.73956515, -0.45954404, 0.08285427, 0.12541073, -0.14503204}},
      {0.13110758,
       1.81333971,
       {1.35733652, -0.00915799, -1.1513021, -0.50559606, 0.00692167}},
  }};
  std::size_t ch = 2;
  if (kFits[0].x * a + kFits[0].y * b > 1.0) {
    ch = 0;
  } else if (kFits[1].x * a + kFits[1].y * b > 1.0) {
    ch = 1;
  }
  const auto& k = kFits[ch].k;
  const Vec3& w = kLmsToLinearSrgb[ch];
  const double s = k[0] + k[1] * a + k[2] * b + k[3] * a * a + k[4] * a * b;
  const Vec3 sl = LmsSlopes(a, b);
  const Vec3 base = {1.0 + s * sl[0], 1.0 + s * sl[1], 1.0 + s * sl[2]};
  const Vec3 cubes = {base[0] * base[0] * base[0], base[1] * base[1] * base[1],
                      base[2] * base[2] * base[2]};
  const Vec3 d1 = {3.0 * sl[0] * base[0] * base[0],
                   3.0 * sl[1] * base[1] * base[1],
                   3.0 * sl[2] * base[2] * base[2]};
  const Vec3 d2 = {6.0 * sl[0] * sl[0] * base[0], 6.0 * sl[1] * sl[1] * base[1],
                   6.0 * sl[2] * sl[2] * base[2]};
  const double f = Dot3(w, cubes);
  const double f1 = Dot3(w, d1);
  const double f2 = Dot3(w, d2);
  return s - (f * f1) / (f1 * f1 - 0.5 * f * f2);
}

std::pair<double, double> Cusp(double a, double b) {
  const double s = MaxSaturation(a, b);
  const Vec3 rgb = OklabToLinearSrgb({1.0, s * a, s * b});
  const double l = std::cbrt(1.0 / std::max({rgb[0], rgb[1], rgb[2]}));
  return {l, l * s};
}

double MaxChroma(double a, double b, double l, std::pair<double, double> peak) {
  if (l <= peak.first) {
    return (peak.second * l) / peak.first;
  }
  const double t = (peak.second * (l - 1.0)) / (peak.first - 1.0);
  const Vec3 sl = LmsSlopes(a, b);
  const Vec3 lms = {l + t * sl[0], l + t * sl[1], l + t * sl[2]};
  const Vec3 cubes = {lms[0] * lms[0] * lms[0], lms[1] * lms[1] * lms[1],
                      lms[2] * lms[2] * lms[2]};
  const Vec3 d1 = {3.0 * sl[0] * lms[0] * lms[0], 3.0 * sl[1] * lms[1] * lms[1],
                   3.0 * sl[2] * lms[2] * lms[2]};
  const Vec3 d2 = {6.0 * sl[0] * sl[0] * lms[0], 6.0 * sl[1] * sl[1] * lms[1],
                   6.0 * sl[2] * sl[2] * lms[2]};
  double best = 1e30;
  for (std::size_t i = 0; i < 3; ++i) {
    const Vec3& row = kLmsToLinearSrgb[i];
    const double f = Dot3(row, cubes) - 1.0;
    const double f1 = Dot3(row, d1);
    const double f2 = Dot3(row, d2);
    const double u = f1 / (f1 * f1 - 0.5 * f * f2);
    if (u >= 0.0) {
      best = std::min(best, -f * u);
    }
  }
  return t + best;
}

Vec3 ChromaStops(double l, double a, double b) {
  const auto peak = Cusp(a, b);
  const double c_max = MaxChroma(a, b, l, peak);
  const double k =
      c_max / std::min(l * (peak.second / peak.first),
                       (1.0 - l) * (peak.second / (1.0 - peak.first)));
  const double mid_s =
      0.11516993 +
      1.0 / (7.4477897 + 4.1590124 * b +
             a * (-2.19557347 + 1.75198401 * b +
                  a * (-2.13704948 - 10.02301043 * b +
                       a * (-4.24894561 + 5.38770819 * b + 4.69891013 * a))));
  const double mid_t =
      0.11239642 +
      1.0 / (1.6132032 - 0.68124379 * b +
             a * (0.40370612 + 0.90148123 * b +
                  a * (-0.27087943 + 0.6122399 * b +
                       a * (0.00299215 - 0.45399568 * b - 0.14661872 * a))));
  const double c_mid =
      0.9 * k *
      std::sqrt(std::sqrt(1.0 / (1.0 / std::pow(l * mid_s, 4.0) +
                                 1.0 / std::pow((1.0 - l) * mid_t, 4.0))));
  const double c0 =
      std::sqrt(1.0 / (1.0 / ((l * 0.4) * (l * 0.4)) +
                       1.0 / (((1.0 - l) * 0.8) * ((1.0 - l) * 0.8))));
  return {c0, c_mid, c_max};
}

struct Okhsl {
  double h{0.0};
  double s{0.0};
  double l{0.0};
};

Okhsl RgbToOkhsl(RgbColor rgb) {
  const Vec3 lab = RgbToOklab(rgb);
  const double chroma = std::hypot(lab[1], lab[2]);
  const double lightness = OklabToOkhslL(lab[0]);
  if (chroma < 1e-9 || lightness <= 0.0 || lightness >= 1.0) {
    return {.h = 0.0, .s = 0.0, .l = lightness};
  }
  const double hue = std::fmod(
      std::atan2(lab[2], lab[1]) * 180.0 / std::numbers::pi + 360.0, 360.0);
  const Vec3 stops = ChromaStops(lab[0], lab[1] / chroma, lab[2] / chroma);
  double sat = 0.0;
  if (chroma < stops[1]) {
    const double k1 = 0.8 * stops[0];
    sat = 0.8 * (chroma / (k1 + (1.0 - k1 / stops[1]) * chroma));
  } else {
    const double k1 = (0.2 * stops[1] * stops[1] * 1.25 * 1.25) / stops[0];
    const double offset = chroma - stops[1];
    sat = 0.8 +
          0.2 * (offset / (k1 + (1.0 - k1 / (stops[2] - stops[1])) * offset));
  }
  return {.h = hue, .s = std::clamp(sat, 0.0, 1.0), .l = lightness};
}

RgbColor OklchToRgb(double l, double c, double h_deg) {
  const double rad = h_deg * std::numbers::pi / 180.0;
  return LinearSrgbToRgb(
      OklabToLinearSrgb({l, c * std::cos(rad), c * std::sin(rad)}));
}

double RelativeLuminance(RgbColor rgb) {
  return 0.2126 * SrgbToLinear(rgb.r / 255.0) +
         0.7152 * SrgbToLinear(rgb.g / 255.0) +
         0.0722 * SrgbToLinear(rgb.b / 255.0);
}

double WcagContrast(RgbColor a, RgbColor b) {
  const double la = RelativeLuminance(a);
  const double lb = RelativeLuminance(b);
  return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
}

int HexDigit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

std::optional<std::uint8_t> ParseOscHexChannel(std::string_view ch) {
  if (ch.empty() || ch.size() > 4) {
    return std::nullopt;
  }
  unsigned long val = 0;
  unsigned long max = 1;
  for (const char c : ch) {
    const int d = HexDigit(c);
    if (d < 0) return std::nullopt;
    val = (val << 4) | static_cast<unsigned long>(d);
    max <<= 4;
  }
  max -= 1;
  if (max == 0) return std::nullopt;
  return static_cast<std::uint8_t>(
      std::lround((static_cast<double>(val) / static_cast<double>(max)) * 255));
}

struct TokenMeta {
  ThemeToken token;
  std::string_view name;
  bool is_bg;
  bool is_neutral;
  std::uint8_t family_slot;
  std::optional<ThemeToken> fallback;
};

constexpr std::array<TokenMeta, static_cast<std::size_t>(ThemeToken::kCount)>
    kTokenMeta = {{
        {ThemeToken::kAccent, "accent", false, false, 5, std::nullopt},
        {ThemeToken::kBorder, "border", false, false, 4, std::nullopt},
        {ThemeToken::kBorderAccent, "border_accent", false, false, 5,
         std::nullopt},
        {ThemeToken::kBorderMuted, "border_muted", false, true, 8,
         std::nullopt},
        {ThemeToken::kSuccess, "success", false, false, 2, std::nullopt},
        {ThemeToken::kError, "error", false, false, 1, std::nullopt},
        {ThemeToken::kWarning, "warning", false, false, 3, std::nullopt},
        {ThemeToken::kMuted, "muted", false, true, 8, std::nullopt},
        {ThemeToken::kDim, "dim", false, true, 8, std::nullopt},
        {ThemeToken::kText, "text", false, true, 8, std::nullopt},
        {ThemeToken::kThinkingText, "thinking_text", false, true, 8,
         std::nullopt},
        {ThemeToken::kScrollbarTrack, "scrollbar_track", false, true, 8,
         ThemeToken::kMuted},
        {ThemeToken::kScrollbarThumb, "scrollbar_thumb", false, true, 8,
         ThemeToken::kText},
        {ThemeToken::kSelectedBg, "selected_bg", true, false, 4, std::nullopt},
        {ThemeToken::kSearchMatchBg, "search_match_bg", true, false, 3,
         ThemeToken::kSelectedBg},
        {ThemeToken::kSearchMatchText, "search_match_text", false, true, 8,
         ThemeToken::kText},
        {ThemeToken::kUserMessageBg, "user_message_bg", true, false, 4,
         std::nullopt},
        {ThemeToken::kUserMessageText, "user_message_text", false, true, 8,
         std::nullopt},
        {ThemeToken::kCustomMessageBg, "custom_message_bg", true, false, 5,
         std::nullopt},
        {ThemeToken::kCustomMessageText, "custom_message_text", false, true, 8,
         std::nullopt},
        {ThemeToken::kCustomMessageLabel, "custom_message_label", false, false,
         5, std::nullopt},
        {ThemeToken::kToolPendingBg, "tool_pending_bg", true, true, 8,
         std::nullopt},
        {ThemeToken::kToolSuccessBg, "tool_success_bg", true, false, 2,
         std::nullopt},
        {ThemeToken::kToolErrorBg, "tool_error_bg", true, false, 1,
         std::nullopt},
        {ThemeToken::kToolTitle, "tool_title", false, true, 8, std::nullopt},
        {ThemeToken::kToolOutput, "tool_output", false, true, 8, std::nullopt},
        {ThemeToken::kMdHeading, "md_heading", false, false, 3, std::nullopt},
        {ThemeToken::kMdLink, "md_link", false, false, 4, std::nullopt},
        {ThemeToken::kMdLinkUrl, "md_link_url", false, true, 8, std::nullopt},
        {ThemeToken::kMdCode, "md_code", false, false, 5, std::nullopt},
        {ThemeToken::kMdCodeBlock, "md_code_block", false, false, 2,
         std::nullopt},
        {ThemeToken::kMdCodeBlockBorder, "md_code_block_border", false, true, 8,
         std::nullopt},
        {ThemeToken::kMdQuote, "md_quote", false, true, 8, std::nullopt},
        {ThemeToken::kMdQuoteBorder, "md_quote_border", false, true, 8,
         std::nullopt},
        {ThemeToken::kMdHr, "md_hr", false, true, 8, std::nullopt},
        {ThemeToken::kMdListBullet, "md_list_bullet", false, false, 5,
         std::nullopt},
        {ThemeToken::kToolDiffAdded, "tool_diff_added", false, false, 2,
         std::nullopt},
        {ThemeToken::kToolDiffRemoved, "tool_diff_removed", false, false, 1,
         std::nullopt},
        {ThemeToken::kToolDiffContext, "tool_diff_context", false, true, 8,
         std::nullopt},
        {ThemeToken::kSyntaxComment, "syntax_comment", false, true, 8,
         std::nullopt},
        {ThemeToken::kSyntaxKeyword, "syntax_keyword", false, false, 4,
         std::nullopt},
        {ThemeToken::kSyntaxFunction, "syntax_function", false, false, 3,
         std::nullopt},
        {ThemeToken::kSyntaxVariable, "syntax_variable", false, false, 6,
         std::nullopt},
        {ThemeToken::kSyntaxString, "syntax_string", false, false, 2,
         std::nullopt},
        {ThemeToken::kSyntaxNumber, "syntax_number", false, false, 5,
         std::nullopt},
        {ThemeToken::kSyntaxType, "syntax_type", false, false, 5, std::nullopt},
        {ThemeToken::kSyntaxOperator, "syntax_operator", false, true, 8,
         std::nullopt},
        {ThemeToken::kSyntaxPunctuation, "syntax_punctuation", false, true, 8,
         std::nullopt},
        {ThemeToken::kThinkingOff, "thinking_off", false, true, 8,
         std::nullopt},
        {ThemeToken::kThinkingMinimal, "thinking_minimal", false, false, 4,
         std::nullopt},
        {ThemeToken::kThinkingLow, "thinking_low", false, false, 4,
         std::nullopt},
        {ThemeToken::kThinkingMedium, "thinking_medium", false, false, 6,
         std::nullopt},
        {ThemeToken::kThinkingHigh, "thinking_high", false, false, 5,
         std::nullopt},
        {ThemeToken::kThinkingXhigh, "thinking_xhigh", false, false, 13,
         std::nullopt},
        {ThemeToken::kThinkingMax, "thinking_max", false, false, 1,
         ThemeToken::kThinkingXhigh},
        {ThemeToken::kBashMode, "bash_mode", false, false, 2, std::nullopt},
    }};

consteval bool TokenMetaInOrder() {
  for (std::size_t i = 0; i < kTokenMeta.size(); ++i) {
    if (static_cast<std::size_t>(kTokenMeta[i].token) != i) {
      return false;
    }
  }
  return true;
}
static_assert(TokenMetaInOrder(), "kTokenMeta must match ThemeToken indices");

bool IsSupportedThemeKey(std::string_view key) noexcept {
  constexpr std::array<std::string_view, 5> kKeys = {
      "$schema", "name", "appearance", "vars", "colors"};
  return std::find(kKeys.begin(), kKeys.end(), key) != kKeys.end();
}

bool IsSupportedThemeColorToken(std::string_view key) noexcept {
  return std::any_of(kTokenMeta.begin(), kTokenMeta.end(),
                     [key](const TokenMeta& m) { return m.name == key; });
}

void AppendWarning(std::vector<std::string>* warnings_out, std::string msg) {
  if (warnings_out != nullptr) {
    warnings_out->push_back(std::move(msg));
  }
}

std::string JoinWarnings(const std::vector<std::string>& warnings) {
  std::string out;
  for (std::size_t i = 0; i < warnings.size(); ++i) {
    if (i > 0) {
      out += "; ";
    }
    out += warnings[i];
  }
  return out;
}

constexpr const char* kDarkThemeJson = R"json({
  "name": "dark", "appearance": "dark",
  "vars": {
    "text": "okhsl(234 3% 89%)", "muted": "okhsl(229 6% 67%)",
    "violet": "okhsl(295 50% 67%)", "blue": "okhsl(232 54% 67%)",
    "green": "okhsl(159 59% 67%)", "red": "okhsl(20 72% 67%)",
    "yellow": "okhsl(83 88% 67%)", "blue_bg": "okhsl(233 41% 24%)"
  },
  "colors": {
    "accent": "violet", "border": "okhsl(231 57% 65%)", "border_accent": "okhsl(295 53% 64%)",
    "border_muted": "okhsl(229 8% 53%)", "success": "green", "error": "red",
    "warning": "yellow", "muted": "muted", "dim": "okhsl(229 8% 56%)",
    "text": "text", "thinking_text": "okhsl(226 7% 65%)", "selected_bg": "blue_bg",
    "scrollbar_track": "okhsl(237 7% 33%)", "scrollbar_thumb": "okhsl(232 7% 65%)",
    "search_match_bg": "okhsl(53 51% 24%)", "search_match_text": "muted",
    "user_message_bg": "blue_bg", "user_message_text": "text",
    "custom_message_bg": "okhsl(295 42% 24%)", "custom_message_text": "muted",
    "custom_message_label": "violet", "tool_pending_bg": "okhsl(229 5% 24%)",
    "tool_success_bg": "okhsl(158 46% 25%)", "tool_error_bg": "okhsl(19 54% 25%)",
    "tool_title": "text", "tool_output": "muted", "md_heading": "yellow",
    "md_link": "blue", "md_link_url": "muted", "md_code": "violet",
    "md_code_block": "green", "md_code_block_border": "muted",
    "md_quote": "muted", "md_quote_border": "muted", "md_hr": "muted",
    "md_list_bullet": "violet", "tool_diff_added": "green", "tool_diff_removed": "red",
    "tool_diff_context": "muted", "syntax_comment": "muted", "syntax_keyword": "blue",
    "syntax_function": "yellow", "syntax_variable": "okhsl(202 58% 67%)",
    "syntax_string": "okhsl(52 67% 67%)", "syntax_number": "green",
    "syntax_type": "violet", "syntax_operator": "muted", "syntax_punctuation": "muted",
    "thinking_off": "okhsl(229 8% 49%)", "thinking_minimal": "okhsl(232 20% 52%)",
    "thinking_low": "okhsl(232 45% 54%)", "thinking_medium": "okhsl(263 59% 56%)",
    "thinking_high": "okhsl(295 73% 59%)", "thinking_xhigh": "okhsl(337 81% 61%)",
    "thinking_max": "okhsl(20 99% 63%)", "bash_mode": "okhsl(159 64% 65%)"
  }
})json";

constexpr const char* kLightThemeJson = R"json({
  "name": "light", "appearance": "light",
  "vars": {
    "text": "okhsl(225 5% 27%)", "muted": "okhsl(229 8% 47%)",
    "violet": "okhsl(295 60% 46%)", "blue": "okhsl(231 68% 47%)",
    "green": "okhsl(159 75% 46%)", "red": "okhsl(20 91% 47%)",
    "yellow": "okhsl(83 99% 47%)", "blue_bg": "okhsl(235 19% 91%)"
  },
  "colors": {
    "accent": "violet", "border": "okhsl(231 67% 55%)", "border_accent": "okhsl(295 59% 55%)",
    "border_muted": "okhsl(235 7% 66%)", "success": "green", "error": "red",
    "warning": "yellow", "muted": "muted", "dim": "okhsl(229 7% 59%)",
    "text": "text", "thinking_text": "okhsl(234 8% 55%)", "selected_bg": "blue_bg",
    "scrollbar_track": "okhsl(248 3% 90%)", "scrollbar_thumb": "okhsl(226 7% 65%)",
    "search_match_bg": "okhsl(56 22% 91%)", "search_match_text": "muted",
    "user_message_bg": "blue_bg", "user_message_text": "text",
    "custom_message_bg": "okhsl(295 25% 91%)", "custom_message_text": "muted",
    "custom_message_label": "violet", "tool_pending_bg": "okhsl(248 3% 91%)",
    "tool_success_bg": "okhsl(156 21% 91%)", "tool_error_bg": "okhsl(24 23% 91%)",
    "tool_title": "text", "tool_output": "muted", "md_heading": "yellow",
    "md_link": "blue", "md_link_url": "muted", "md_code": "violet",
    "md_code_block": "green", "md_code_block_border": "muted",
    "md_quote": "muted", "md_quote_border": "muted", "md_hr": "muted",
    "md_list_bullet": "violet", "tool_diff_added": "green", "tool_diff_removed": "red",
    "tool_diff_context": "muted", "syntax_comment": "muted", "syntax_keyword": "blue",
    "syntax_function": "yellow", "syntax_variable": "okhsl(203 73% 46%)",
    "syntax_string": "okhsl(52 84% 46%)", "syntax_number": "green",
    "syntax_type": "violet", "syntax_operator": "muted", "syntax_punctuation": "muted",
    "thinking_off": "okhsl(223 5% 80%)", "thinking_minimal": "okhsl(229 14% 78%)",
    "thinking_low": "okhsl(232 33% 76%)", "thinking_medium": "okhsl(264 48% 74%)",
    "thinking_high": "okhsl(295 62% 72%)", "thinking_xhigh": "okhsl(337 74% 70%)",
    "thinking_max": "okhsl(20 98% 68%)", "bash_mode": "okhsl(159 74% 55%)"
  }
})json";

std::optional<ColorValueWire> ParseColorValueWire(pike::json::View value) {
  if (const auto s = value.AsString(); s.has_value()) {
    return ColorValueWire{std::string{*s}};
  }
  if (const auto d = value.AsDouble(); d.has_value()) {
    return ColorValueWire{*d};
  }
  return std::nullopt;
}

std::optional<ThemeColorEntry> ResolveColorValue(
    const ColorValueWire& val,
    const std::map<std::string, ColorValueWire>& vars, int depth = 0) {
  if (depth > 8) {
    return std::nullopt;
  }
  if (const auto* d = std::get_if<double>(&val)) {
    if (std::isfinite(*d) && *d >= 0.0 && *d <= 255.0 && std::floor(*d) == *d) {
      return ThemeColorEntry{.kind = ThemeColorEntry::Kind::kAnsi256,
                             .index = static_cast<std::uint8_t>(*d)};
    }
    return std::nullopt;
  }
  const std::string_view str = pike::TrimAscii(std::get<std::string>(val));
  if (str.empty()) {
    return ThemeColorEntry{.kind = ThemeColorEntry::Kind::kDefault};
  }
  auto var_it = vars.find(std::string{str});
  if (var_it == vars.end() && str.size() > 1 && str.front() == '$') {
    var_it = vars.find(std::string{str.substr(1)});
  }
  if (var_it != vars.end()) {
    return ResolveColorValue(var_it->second, vars, depth + 1);
  }
  if (const auto rgb = ParseColorString(str); rgb.has_value()) {
    return ThemeColorEntry{.kind = ThemeColorEntry::Kind::kRgb, .rgb = *rgb};
  }
  return std::nullopt;
}

double BellWeight(double lightness) {
  const auto g = [](double x) {
    return std::exp(-((x - 0.5) * (x - 0.5)) / (2.0 * 0.25 * 0.25));
  };
  return (g(lightness) - g(0.0)) / (1.0 - g(0.0));
}

bool IsBodyTextToken(ThemeToken token) {
  return token == ThemeToken::kText || token == ThemeToken::kUserMessageText ||
         token == ThemeToken::kToolTitle;
}

double TargetLightnessForToken(ThemeToken token, ThemeAppearance app,
                               double bg_l) {
  const bool dark = app == ThemeAppearance::kDark;
  if (kTokenMeta[static_cast<std::size_t>(token)].is_bg) {
    return dark ? std::clamp(bg_l + 0.08, 0.14, 0.35)
                : std::clamp(bg_l - 0.07, 0.72, 0.94);
  }
  if (token == ThemeToken::kScrollbarTrack) {
    return dark ? std::clamp(bg_l + 0.16, 0.24, 0.48)
                : std::clamp(bg_l - 0.08, 0.70, 0.92);
  }
  if (token == ThemeToken::kDim || token == ThemeToken::kBorderMuted) {
    return dark ? std::clamp(bg_l + 0.36, 0.48, 0.70)
                : std::clamp(bg_l - 0.35, 0.35, 0.62);
  }
  if (IsBodyTextToken(token)) {
    return dark ? 0.89 : 0.24;
  }
  return dark ? 0.69 : 0.46;
}

std::optional<RgbColor> ParseHexColor(std::string_view hex) {
  if (hex.size() == 3) {
    const int r = HexDigit(hex[0]);
    const int g = HexDigit(hex[1]);
    const int b = HexDigit(hex[2]);
    if (r < 0 || g < 0 || b < 0) return std::nullopt;
    return RgbColor{.r = static_cast<std::uint8_t>(r * 17),
                    .g = static_cast<std::uint8_t>(g * 17),
                    .b = static_cast<std::uint8_t>(b * 17)};
  }
  if (hex.size() == 6) {
    std::array<int, 6> d{};
    for (std::size_t i = 0; i < 6; ++i) {
      d[i] = HexDigit(hex[i]);
      if (d[i] < 0) return std::nullopt;
    }
    return RgbColor{.r = static_cast<std::uint8_t>((d[0] << 4) | d[1]),
                    .g = static_cast<std::uint8_t>((d[2] << 4) | d[3]),
                    .b = static_cast<std::uint8_t>((d[4] << 4) | d[5])};
  }
  return std::nullopt;
}

bool ParseColorNumber(std::string_view tok, double& out, bool& pct) {
  pct = false;
  if (tok.ends_with('%')) {
    pct = true;
    tok.remove_suffix(1);
  } else if (tok.ends_with("deg")) {
    tok.remove_suffix(3);
  }
  if (tok.empty()) return false;
  std::string owned{tok};
  char* end = nullptr;
  out = std::strtod(owned.c_str(), &end);
  return end != owned.c_str() && *end == '\0' && std::isfinite(out);
}

bool ParseThreeColorArgs(std::string_view body, double& a, bool& a_pct,
                         double& b, bool& b_pct, double& c, bool& c_pct) {
  std::vector<std::string_view> parts;
  std::size_t pos = 0;
  while (pos < body.size()) {
    while (pos < body.size() &&
           (body[pos] == ' ' || body[pos] == '\t' || body[pos] == ',')) {
      ++pos;
    }
    if (pos >= body.size()) break;
    std::size_t end = pos;
    while (end < body.size() && body[end] != ' ' && body[end] != '\t' &&
           body[end] != ',') {
      ++end;
    }
    parts.push_back(body.substr(pos, end - pos));
    pos = end;
  }
  return parts.size() == 3 && ParseColorNumber(parts[0], a, a_pct) &&
         ParseColorNumber(parts[1], b, b_pct) &&
         ParseColorNumber(parts[2], c, c_pct);
}

std::string FormatColorSgr(const ThemeColorEntry& entry, bool true_color,
                           bool is_bg) {
  if (entry.kind == ThemeColorEntry::Kind::kDefault) {
    return (!is_bg && entry.dim) ? "\x1b[2m" : std::string{};
  }
  const std::string_view prefix = is_bg ? "\x1b[48;" : "\x1b[38;";
  if (entry.kind == ThemeColorEntry::Kind::kAnsi256) {
    return std::string{prefix} + "5;" + std::to_string(entry.index) + "m";
  }
  if (true_color) {
    return std::string{prefix} + "2;" + std::to_string(entry.rgb.r) + ";" +
           std::to_string(entry.rgb.g) + ";" + std::to_string(entry.rgb.b) +
           "m";
  }
  return std::string{prefix} + "5;" + std::to_string(RgbToAnsi256(entry.rgb)) +
         "m";
}

pike::Status ApplyThemeFallbacks(
    std::string_view json_text, ThemeAppearance appearance, bool true_color,
    std::array<ThemeColorEntry, static_cast<std::size_t>(ThemeToken::kCount)>&
        colors,
    std::array<bool, static_cast<std::size_t>(ThemeToken::kCount)>& resolved) {
  for (const TokenMeta& meta : kTokenMeta) {
    const std::size_t idx = static_cast<std::size_t>(meta.token);
    if (!resolved[idx] && meta.fallback.has_value() &&
        resolved[static_cast<std::size_t>(*meta.fallback)]) {
      colors[idx] = colors[static_cast<std::size_t>(*meta.fallback)];
      resolved[idx] = true;
    }
  }
  if (std::all_of(resolved.begin(), resolved.end(), [](bool r) { return r; })) {
    return pike::Ok();
  }
  if (json_text.data() == kDarkThemeJson ||
      json_text.data() == kLightThemeJson) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "built-in theme missing required tokens");
  }
  const Theme fallback_base = appearance == ThemeAppearance::kLight
                                  ? Theme::Light(true_color)
                                  : Theme::Dark(true_color);
  for (const TokenMeta& meta : kTokenMeta) {
    const std::size_t idx = static_cast<std::size_t>(meta.token);
    if (!resolved[idx]) {
      colors[idx] = fallback_base.Entry(meta.token);
    }
  }
  return pike::Ok();
}

}  // namespace

ThemeAppearance DetectTerminalAppearance(RgbColor bg,
                                         std::optional<RgbColor> fg) {
  const double white_c = WcagContrast({255, 255, 255}, bg);
  const double black_c = WcagContrast({0, 0, 0}, bg);
  if (fg.has_value()) {
    const double fg_l = RgbToOklab(*fg)[0];
    const double bg_l = RgbToOklab(bg)[0];
    if (std::abs(fg_l - bg_l) > 0.05) {
      const ThemeAppearance app =
          fg_l > bg_l ? ThemeAppearance::kDark : ThemeAppearance::kLight;
      if ((app == ThemeAppearance::kDark ? white_c : black_c) >= 4.5) {
        return app;
      }
    }
  }
  return white_c >= black_c ? ThemeAppearance::kDark : ThemeAppearance::kLight;
}

std::string TerminalColorQuerySequence() {
  std::string q = "\x1b]10;?\x07\x1b]11;?\x07";
  for (int i = 0; i < 16; ++i) {
    q += "\x1b]4;" + std::to_string(i) + ";?\x07";
  }
  q += "\x1b[c";
  return q;
}

std::optional<OscColorReply> ParseOscColorResponse(std::string_view seq) {
  if (!seq.starts_with("\x1b]")) {
    return std::nullopt;
  }
  if (seq.ends_with("\x07")) {
    seq.remove_suffix(1);
  } else if (seq.ends_with("\x1b\\")) {
    seq.remove_suffix(2);
  } else {
    return std::nullopt;
  }
  seq.remove_prefix(2);

  int target = 0;
  std::string_view color_part;
  if (seq.starts_with("10;")) {
    target = -1;
    color_part = seq.substr(3);
  } else if (seq.starts_with("11;")) {
    target = -2;
    color_part = seq.substr(3);
  } else if (seq.starts_with("4;")) {
    const std::size_t semi = seq.find(';', 2);
    if (semi == std::string_view::npos || semi == 2) {
      return std::nullopt;
    }
    int idx = 0;
    for (std::size_t i = 2; i < semi; ++i) {
      if (seq[i] < '0' || seq[i] > '9') return std::nullopt;
      idx = idx * 10 + (seq[i] - '0');
    }
    if (idx > 255) return std::nullopt;
    target = idx;
    color_part = seq.substr(semi + 1);
  } else {
    return std::nullopt;
  }

  OscColorReply reply{.target = target, .rgb = std::nullopt};
  color_part = pike::TrimAscii(color_part);
  if (color_part.starts_with('#')) {
    const std::string_view hex = color_part.substr(1);
    if (hex.size() == 6) {
      reply.rgb = ParseColorString(color_part);
    } else if (hex.size() == 12) {
      const auto r = ParseOscHexChannel(hex.substr(0, 4));
      const auto g = ParseOscHexChannel(hex.substr(4, 4));
      const auto b = ParseOscHexChannel(hex.substr(8, 4));
      if (r && g && b) {
        reply.rgb = {.r = *r, .g = *g, .b = *b};
      }
    }
    return reply;
  }

  if (color_part.starts_with("rgb:") || color_part.starts_with("RGB:")) {
    color_part.remove_prefix(4);
  } else if (color_part.starts_with("rgba:") ||
             color_part.starts_with("RGBA:")) {
    color_part.remove_prefix(5);
  }
  const std::size_t s1 = color_part.find('/');
  const std::size_t s2 = s1 != std::string_view::npos
                             ? color_part.find('/', s1 + 1)
                             : std::string_view::npos;
  if (s2 == std::string_view::npos) {
    return reply;
  }
  const std::size_t s3 = color_part.find('/', s2 + 1);
  const auto r = ParseOscHexChannel(color_part.substr(0, s1));
  const auto g = ParseOscHexChannel(color_part.substr(s1 + 1, s2 - s1 - 1));
  const auto b = ParseOscHexChannel(
      s3 == std::string_view::npos ? color_part.substr(s2 + 1)
                                   : color_part.substr(s2 + 1, s3 - s2 - 1));
  if (r && g && b) {
    reply.rgb = {.r = *r, .g = *g, .b = *b};
  }
  return reply;
}

RgbColor OkhslToRgb(double hue, double saturation, double lightness) {
  const double l = OkhslToOklabL(std::clamp(lightness, 0.0, 1.0));
  Vec3 lab = {l, 0.0, 0.0};
  if (l > 0.0 && l < 1.0 && saturation > 0.0) {
    const double wrapped = std::fmod(std::fmod(hue, 360.0) + 360.0, 360.0);
    const double angle = 2.0 * std::numbers::pi * wrapped / 360.0;
    const double a = std::cos(angle);
    const double b = std::sin(angle);
    const Vec3 stops = ChromaStops(l, a, b);
    double chroma = 0.0;
    if (saturation < 0.8) {
      const double t = 1.25 * saturation;
      const double k1 = 0.8 * stops[0];
      chroma = (t * k1) / (1.0 - (1.0 - k1 / stops[1]) * t);
    } else {
      const double t = 5.0 * (saturation - 0.8);
      const double k1 = (0.2 * stops[1] * stops[1] * 1.25 * 1.25) / stops[0];
      chroma =
          stops[1] + (t * k1) / (1.0 - (1.0 - k1 / (stops[2] - stops[1])) * t);
    }
    lab = {l, chroma * a, chroma * b};
  }
  return LinearSrgbToRgb(OklabToLinearSrgb(lab));
}

std::optional<RgbColor> ParseColorString(std::string_view spec) {
  spec = pike::TrimAscii(spec);
  if (spec.empty()) {
    return std::nullopt;
  }
  if (spec.front() == '#') {
    return ParseHexColor(spec.substr(1));
  }
  if (spec.starts_with("okhsl(") && spec.ends_with(')')) {
    double h = 0, s = 0, l = 0;
    bool hp = false, sp = false, lp = false;
    if (!ParseThreeColorArgs(spec.substr(6, spec.size() - 7), h, hp, s, sp, l,
                             lp)) {
      return std::nullopt;
    }
    return OkhslToRgb(h, sp ? s / 100.0 : s, lp ? l / 100.0 : l);
  }
  if (spec.starts_with("oklch(") && spec.ends_with(')')) {
    double l = 0, c = 0, h = 0;
    bool lp = false, cp = false, hp = false;
    if (!ParseThreeColorArgs(spec.substr(6, spec.size() - 7), l, lp, c, cp, h,
                             hp)) {
      return std::nullopt;
    }
    return OklchToRgb(lp ? l / 100.0 : l, cp ? (c / 100.0) * 0.4 : c, h);
  }
  return std::nullopt;
}

std::uint8_t RgbToAnsi256(RgbColor rgb) {
  static constexpr std::array<std::uint8_t, 6> kCube = {0,   95,  135,
                                                        175, 215, 255};
  auto nearest_cube = [](std::uint8_t v) -> std::size_t {
    std::size_t best = 0;
    int best_d = 999;
    for (std::size_t i = 0; i < kCube.size(); ++i) {
      const int d = std::abs(static_cast<int>(v) - static_cast<int>(kCube[i]));
      if (d < best_d) {
        best_d = d;
        best = i;
      }
    }
    return best;
  };
  const std::size_t ri = nearest_cube(rgb.r);
  const std::size_t gi = nearest_cube(rgb.g);
  const std::size_t bi = nearest_cube(rgb.b);
  const int cube_idx = 16 + 36 * static_cast<int>(ri) +
                       6 * static_cast<int>(gi) + static_cast<int>(bi);
  const auto sq_err = [](RgbColor c, int r, int g, int b) {
    const int dr = static_cast<int>(c.r) - r;
    const int dg = static_cast<int>(c.g) - g;
    const int db = static_cast<int>(c.b) - b;
    return dr * dr + dg * dg + db * db;
  };
  const int cube_err = sq_err(rgb, kCube[ri], kCube[gi], kCube[bi]);
  const int avg = (static_cast<int>(rgb.r) + static_cast<int>(rgb.g) +
                   static_cast<int>(rgb.b)) /
                  3;
  const int gray_step = std::clamp((avg - 8) / 10, 0, 23);
  const int gray_val = 8 + gray_step * 10;
  const int gray_err = sq_err(rgb, gray_val, gray_val, gray_val);
  return static_cast<std::uint8_t>(gray_err < cube_err ? (232 + gray_step)
                                                       : cube_idx);
}

Theme::Theme() = default;

Theme Theme::Dark(bool true_color) {
  auto loaded = LoadFromJsonString(kDarkThemeJson, "dark", true_color);
  return loaded.has_value() ? std::move(*loaded) : Theme{};
}

Theme Theme::Light(bool true_color) {
  auto loaded = LoadFromJsonString(kLightThemeJson, "light", true_color);
  return loaded.has_value() ? std::move(*loaded) : Theme{};
}

Theme Theme::System(const TerminalColors& colors, bool true_color,
                    std::optional<ThemeAppearance> hint) {
  Theme theme;
  theme.name_ = "system";
  theme.true_color_ = true_color;

  if (!colors.background.has_value()) {
    theme.appearance_ = hint.value_or(ThemeAppearance::kDark);
    for (const TokenMeta& meta : kTokenMeta) {
      const std::size_t idx = static_cast<std::size_t>(meta.token);
      if (meta.is_bg) {
        theme.colors_[idx] = {.kind = ThemeColorEntry::Kind::kDefault};
      } else if (meta.is_neutral) {
        theme.colors_[idx] = {.kind = ThemeColorEntry::Kind::kDefault,
                              .dim = !IsBodyTextToken(meta.token)};
      } else {
        theme.colors_[idx] = {.kind = ThemeColorEntry::Kind::kAnsi256,
                              .index = meta.family_slot};
      }
    }
    return theme;
  }

  const RgbColor bg = *colors.background;
  theme.appearance_ = DetectTerminalAppearance(bg, colors.foreground);
  const double bg_l = RgbToOklab(bg)[0];
  const bool has_palette = colors.palette.size() >= 16;
  const Theme ref =
      theme.appearance_ == ThemeAppearance::kDark ? Dark(true) : Light(true);

  for (const TokenMeta& meta : kTokenMeta) {
    const std::size_t idx = static_cast<std::size_t>(meta.token);
    if (IsBodyTextToken(meta.token) && colors.foreground.has_value() &&
        WcagContrast(*colors.foreground, bg) >= 4.5) {
      theme.colors_[idx] = {.kind = ThemeColorEntry::Kind::kDefault};
      continue;
    }
    const double target_okhsl_l = OklabToOkhslL(
        TargetLightnessForToken(meta.token, theme.appearance_, bg_l));
    if (has_palette && !meta.is_neutral) {
      const Okhsl src = RgbToOkhsl(colors.palette[meta.family_slot]);
      const double sat = std::clamp(
          src.s * (0.35 + 0.65 * BellWeight(target_okhsl_l)), 0.08, 0.95);
      theme.colors_[idx] = {.kind = ThemeColorEntry::Kind::kRgb,
                            .rgb = OkhslToRgb(src.h, sat, target_okhsl_l)};
    } else if (ref.colors_[idx].kind == ThemeColorEntry::Kind::kRgb) {
      const Okhsl src = RgbToOkhsl(ref.colors_[idx].rgb);
      theme.colors_[idx] = {.kind = ThemeColorEntry::Kind::kRgb,
                            .rgb = OkhslToRgb(src.h, src.s, target_okhsl_l)};
    } else {
      theme.colors_[idx] = ref.colors_[idx];
    }
  }
  return theme;
}

pike::Result<Theme> Theme::LoadFromJsonString(
    std::string_view json_text, std::string_view label, bool true_color,
    std::vector<std::string>* warnings_out) {
  auto doc = pike::json::ParseDoc(json_text);
  if (!doc.has_value() || !doc->Root().IsObject()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "invalid theme JSON in " + std::string{label});
  }

  std::map<std::string, pike::json::View, std::less<>> raw_root;
  for (auto it = doc->Root().ObjectIter(); it.Next();) {
    raw_root.insert_or_assign(std::string{it.Key()}, it.Value());
  }

  std::string theme_name{label};
  if (const auto it = raw_root.find("name"); it != raw_root.end()) {
    const auto parsed_name = it->second.AsString();
    if (!parsed_name.has_value()) {
      AppendWarning(warnings_out, "invalid value for theme key 'name' in " +
                                      std::string{label} + ": expected string");
    } else if (!parsed_name->empty()) {
      theme_name.assign(*parsed_name);
    }
  }

  const auto colors_it = raw_root.find("colors");
  if (colors_it == raw_root.end() || !colors_it->second.IsObject()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "theme \"" + theme_name + "\" missing colors object");
  }
  std::map<std::string, pike::json::View, std::less<>> raw_colors;
  for (auto it = colors_it->second.ObjectIter(); it.Next();) {
    raw_colors.insert_or_assign(std::string{it.Key()}, it.Value());
  }

  for (const auto& [key, _] : raw_root) {
    if (!IsSupportedThemeKey(key)) {
      AppendWarning(warnings_out, "unknown theme key '" + key + "' in " +
                                      std::string{label} + " (check spelling)");
    }
  }
  for (const auto& [key, _] : raw_colors) {
    if (!IsSupportedThemeColorToken(key)) {
      AppendWarning(warnings_out, "unknown theme colors token '" + key +
                                      "' in theme \"" + theme_name +
                                      "\" (check spelling)");
    }
  }

  if (theme_name != label && theme_name.find('/') != std::string::npos) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "invalid theme name containing '/' in " + std::string{label});
  }

  Theme theme;
  theme.true_color_ = true_color;
  theme.name_ = theme_name;

  if (const auto it = raw_root.find("appearance"); it != raw_root.end()) {
    const auto app = it->second.AsString();
    if (!app.has_value()) {
      AppendWarning(warnings_out,
                    "invalid value for theme key 'appearance' in theme \"" +
                        theme_name + "\": expected 'dark' or 'light'");
    } else if (*app == "light") {
      theme.appearance_ = ThemeAppearance::kLight;
    } else if (*app == "dark") {
      theme.appearance_ = ThemeAppearance::kDark;
    } else {
      AppendWarning(warnings_out, "invalid theme appearance '" +
                                      std::string{*app} + "' in theme \"" +
                                      theme.name_ +
                                      "\"; expected 'dark' or 'light'");
    }
  }

  std::map<std::string, ColorValueWire> vars;
  if (const auto it = raw_root.find("vars"); it != raw_root.end()) {
    if (!it->second.IsObject()) {
      AppendWarning(warnings_out,
                    "invalid value for theme key 'vars' in theme \"" +
                        theme_name + "\": expected object");
    } else {
      std::map<std::string, pike::json::View, std::less<>> raw_vars;
      for (auto vit = it->second.ObjectIter(); vit.Next();) {
        raw_vars.insert_or_assign(std::string{vit.Key()}, vit.Value());
      }
      for (const auto& [vk, vv] : raw_vars) {
        auto val = ParseColorValueWire(vv);
        if (!val.has_value()) {
          AppendWarning(warnings_out,
                        "invalid value for theme var '" + vk + "' in theme \"" +
                            theme_name +
                            "\": expected color string or ANSI-256 index");
        } else {
          vars.emplace(vk, std::move(*val));
        }
      }
    }
  }

  std::array<bool, static_cast<std::size_t>(ThemeToken::kCount)> resolved{};
  for (const TokenMeta& meta : kTokenMeta) {
    const auto it = raw_colors.find(meta.name);
    if (it == raw_colors.end()) {
      continue;
    }
    const auto val = ParseColorValueWire(it->second);
    if (!val.has_value()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "invalid color for token \"" + std::string{meta.name} +
                            "\" in theme \"" + theme.name_ + "\"");
    }
    const auto entry = ResolveColorValue(*val, vars);
    if (!entry.has_value()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "invalid color for token \"" + std::string{meta.name} +
                            "\" in theme \"" + theme.name_ + "\"");
    }
    const std::size_t idx = static_cast<std::size_t>(meta.token);
    theme.colors_[idx] = *entry;
    resolved[idx] = true;
  }

  PIKE_TRY(ApplyThemeFallbacks(json_text, theme.appearance_, true_color,
                               theme.colors_, resolved));
  return theme;
}

pike::Result<Theme> Theme::LoadFromFile(
    std::string_view path, bool true_color,
    std::vector<std::string>* warnings_out) {
  const std::string owned{path};
  auto content = pike::ReadFileToString(owned);
  if (!content.has_value()) {
    return pike::Fail(content.error().code == pike::ErrorCode::kNotFound
                          ? pike::ErrorCode::kNotFound
                          : pike::ErrorCode::kIoError,
                      (content.error().code == pike::ErrorCode::kNotFound
                           ? "cannot open theme file: "
                           : "failed reading theme file: ") +
                          owned);
  }
  return LoadFromJsonString(pike::StripUtf8BomView(*content), path, true_color,
                            warnings_out);
}

Theme Theme::Resolve(
    std::string_view selector,
    const std::vector<pike::config::ThemeResource>& available_themes,
    const TerminalColors& terminal_colors, bool true_color,
    std::string* diagnostic_out,
    std::optional<ThemeAppearance> appearance_hint) {
  std::string_view target = pike::TrimAscii(selector);
  if (target.empty()) {
    target = "system";
  }

  if (const std::size_t slash = target.find('/');
      slash != std::string_view::npos) {
    const ThemeAppearance app =
        terminal_colors.background.has_value()
            ? DetectTerminalAppearance(*terminal_colors.background,
                                       terminal_colors.foreground)
            : appearance_hint.value_or(ThemeAppearance::kDark);
    target = pike::TrimAscii(app == ThemeAppearance::kLight
                                 ? target.substr(0, slash)
                                 : target.substr(slash + 1));
  }

  if (target == "system") {
    return System(terminal_colors, true_color, appearance_hint);
  }
  if (target == "dark") {
    return Dark(true_color);
  }
  if (target == "light") {
    return Light(true_color);
  }

  for (const pike::config::ThemeResource& rt : available_themes) {
    if (rt.name == target) {
      std::vector<std::string> warnings;
      auto loaded = LoadFromFile(rt.file_path, true_color, &warnings);
      if (loaded.has_value()) {
        if (diagnostic_out != nullptr && !warnings.empty()) {
          *diagnostic_out = JoinWarnings(warnings);
        }
        return std::move(*loaded);
      }
      if (diagnostic_out != nullptr) {
        *diagnostic_out = loaded.error().message;
      }
      return System(terminal_colors, true_color, appearance_hint);
    }
  }

  if (diagnostic_out != nullptr) {
    *diagnostic_out =
        "unknown theme \"" + std::string{target} + "\"; falling back to system";
  }
  return System(terminal_colors, true_color, appearance_hint);
}

std::string Theme::FgSgr(ThemeToken token) const {
  return FormatColorSgr(colors_[static_cast<std::size_t>(token)], true_color_,
                        /*is_bg=*/false);
}

std::string Theme::BgSgr(ThemeToken token) const {
  return FormatColorSgr(colors_[static_cast<std::size_t>(token)], true_color_,
                        /*is_bg=*/true);
}

std::string Theme::Fg(ThemeToken token, std::string_view text) const {
  const std::string sgr = FgSgr(token);
  return sgr.empty() ? std::string{text} : sgr + std::string{text} + "\x1b[0m";
}

std::string Theme::Bg(ThemeToken token, std::string_view text) const {
  const std::string sgr = BgSgr(token);
  return sgr.empty() ? std::string{text} : sgr + std::string{text} + "\x1b[0m";
}

std::string Theme::Bold(std::string_view text) const {
  return "\x1b[1m" + std::string{text} + "\x1b[22m";
}

std::string Theme::Dim(std::string_view text) const {
  return "\x1b[2m" + std::string{text} + "\x1b[22m";
}

std::string Theme::Italic(std::string_view text) const {
  return "\x1b[3m" + std::string{text} + "\x1b[23m";
}

std::string Theme::Underline(std::string_view text) const {
  return "\x1b[4m" + std::string{text} + "\x1b[24m";
}

std::string Theme::Strikethrough(std::string_view text) const {
  return "\x1b[9m" + std::string{text} + "\x1b[29m";
}

std::string Theme::Inverse(std::string_view text) const {
  return "\x1b[7m" + std::string{text} + "\x1b[27m";
}

ThemeToken Theme::ThinkingBorderToken(
    std::string_view thinking_level) const noexcept {
  if (thinking_level == "minimal") return ThemeToken::kThinkingMinimal;
  if (thinking_level == "low") return ThemeToken::kThinkingLow;
  if (thinking_level == "medium") return ThemeToken::kThinkingMedium;
  if (thinking_level == "high") return ThemeToken::kThinkingHigh;
  if (thinking_level == "xhigh") return ThemeToken::kThinkingXhigh;
  if (thinking_level == "max") return ThemeToken::kThinkingMax;
  return ThemeToken::kThinkingOff;
}

}  // namespace pike::tui
