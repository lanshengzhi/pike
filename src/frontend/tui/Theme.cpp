#include "Theme.hpp"

#include "pike/support/AlwaysFalse.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <numbers>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tui {

// ---- Declarative theme Wire Structs (ADR-0013) ------------------------------
// Named (not anonymous) so glaze reflection instantiates cleanly across TUs.
// Field names mirror `spec/pi/schemas/theme.schema.json` (pi v1.6.0) and are
// mechanically checked against `spec/pi/parity/theme.parity.json` by
// `scripts/check_pi_parity.py`.
namespace theme_wire {

using ColorValueWire = std::variant<std::string, double>;

struct ThemeColorsWire {
  std::optional<ColorValueWire> accent{};
  std::optional<ColorValueWire> border{};
  std::optional<ColorValueWire> borderAccent{};
  std::optional<ColorValueWire> borderMuted{};
  std::optional<ColorValueWire> success{};
  std::optional<ColorValueWire> error{};
  std::optional<ColorValueWire> warning{};
  std::optional<ColorValueWire> muted{};
  std::optional<ColorValueWire> dim{};
  std::optional<ColorValueWire> text{};
  std::optional<ColorValueWire> thinkingText{};
  std::optional<ColorValueWire> scrollbarTrack{};
  std::optional<ColorValueWire> scrollbarThumb{};
  std::optional<ColorValueWire> selectedBg{};
  std::optional<ColorValueWire> searchMatchBg{};
  std::optional<ColorValueWire> searchMatchText{};
  std::optional<ColorValueWire> userMessageBg{};
  std::optional<ColorValueWire> userMessageText{};
  std::optional<ColorValueWire> customMessageBg{};
  std::optional<ColorValueWire> customMessageText{};
  std::optional<ColorValueWire> customMessageLabel{};
  std::optional<ColorValueWire> toolPendingBg{};
  std::optional<ColorValueWire> toolSuccessBg{};
  std::optional<ColorValueWire> toolErrorBg{};
  std::optional<ColorValueWire> toolTitle{};
  std::optional<ColorValueWire> toolOutput{};
  std::optional<ColorValueWire> mdHeading{};
  std::optional<ColorValueWire> mdLink{};
  std::optional<ColorValueWire> mdLinkUrl{};
  std::optional<ColorValueWire> mdCode{};
  std::optional<ColorValueWire> mdCodeBlock{};
  std::optional<ColorValueWire> mdCodeBlockBorder{};
  std::optional<ColorValueWire> mdQuote{};
  std::optional<ColorValueWire> mdQuoteBorder{};
  std::optional<ColorValueWire> mdHr{};
  std::optional<ColorValueWire> mdListBullet{};
  std::optional<ColorValueWire> toolDiffAdded{};
  std::optional<ColorValueWire> toolDiffRemoved{};
  std::optional<ColorValueWire> toolDiffContext{};
  std::optional<ColorValueWire> syntaxComment{};
  std::optional<ColorValueWire> syntaxKeyword{};
  std::optional<ColorValueWire> syntaxFunction{};
  std::optional<ColorValueWire> syntaxVariable{};
  std::optional<ColorValueWire> syntaxString{};
  std::optional<ColorValueWire> syntaxNumber{};
  std::optional<ColorValueWire> syntaxType{};
  std::optional<ColorValueWire> syntaxOperator{};
  std::optional<ColorValueWire> syntaxPunctuation{};
  std::optional<ColorValueWire> thinkingOff{};
  std::optional<ColorValueWire> thinkingMinimal{};
  std::optional<ColorValueWire> thinkingLow{};
  std::optional<ColorValueWire> thinkingMedium{};
  std::optional<ColorValueWire> thinkingHigh{};
  std::optional<ColorValueWire> thinkingXhigh{};
  std::optional<ColorValueWire> thinkingMax{};
  std::optional<ColorValueWire> bashMode{};
};

struct ThemeExportWire {
  std::optional<ColorValueWire> pageBg{};
  std::optional<ColorValueWire> cardBg{};
  std::optional<ColorValueWire> infoBg{};
};

struct ThemeWire {
  std::optional<std::string> name{};
  std::optional<std::string> appearance{};
  std::optional<std::map<std::string, ColorValueWire>> vars{};
  std::optional<ThemeColorsWire> colors{};
  // Maps to JSON key `"export"` (a C++ keyword) via glz::meta below.
  std::optional<ThemeExportWire> export_colors{};
};

}  // namespace theme_wire
}  // namespace pike::tui

template <>
struct glz::meta<pike::tui::theme_wire::ThemeWire> {
  using T = pike::tui::theme_wire::ThemeWire;
  static constexpr auto value =  // NOLINT(readability-identifier-naming)
      glz::object("name", &T::name, "appearance", &T::appearance, "vars",
                  &T::vars, "colors", &T::colors, "export", &T::export_colors);
};

namespace pike::tui {
namespace {

constexpr glz::opts kWireReadOpts{.error_on_unknown_keys = false};

// Upstream pi v1.6.0 top-level theme keys supported by ThemeWire
// (ADR-0013). Mechanically verified against `spec/pi/parity/theme.parity.json`.
constexpr std::array<std::string_view, 5> kSupportedPiThemeKeys = {
    "name", "appearance", "vars", "colors", "export",
};

// Upstream pi v1.6.0 top-level theme keys intentionally excluded from Pike
// (ADR-0013). Mechanically verified against `spec/pi/parity/theme.parity.json`.
constexpr std::array<std::string_view, 0> kExcludedPiThemeKeys = {};

// Valid upstream pi v1.6.0 top-level theme keys deferred to future work.
// Mechanically verified against `spec/pi/parity/theme.parity.json`.
constexpr std::array<std::string_view, 0> kDeferredPiThemeKeys = {};

consteval bool ThemeWireKeysMatchSupported() {
  constexpr auto kWireKeys = glz::reflect<theme_wire::ThemeWire>::keys;
  if (kWireKeys.size() != kSupportedPiThemeKeys.size()) {
    return false;
  }
  for (std::size_t i = 0; i < kSupportedPiThemeKeys.size(); ++i) {
    if (kWireKeys[i] != kSupportedPiThemeKeys[i]) {
      return false;
    }
  }
  return true;
}

static_assert(ThemeWireKeysMatchSupported(),
              "kSupportedPiThemeKeys must match ThemeWire reflected keys 1:1");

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
  return RgbColor{.r = ch(lin[0]), .g = ch(lin[1]), .b = ch(lin[2])};
}

Vec3 LmsSlopes(double a, double b) {
  return {kLabToLms[0][1] * a + kLabToLms[0][2] * b,
          kLabToLms[1][1] * a + kLabToLms[1][2] * b,
          kLabToLms[2][1] * a + kLabToLms[2][2] * b};
}

double MaxSaturation(double a, double b) {
  struct Fit {
    double x, y;
    double k[5];
  };
  static constexpr Fit kFits[3] = {
      {-1.8817031,
       -0.80936501,
       {1.19086277, 1.76576728, 0.59662641, 0.75515197, 0.56771245}},
      {1.8144408,
       -1.19445267,
       {0.73956515, -0.45954404, 0.08285427, 0.12541073, -0.14503204}},
      {0.13110758,
       1.81333971,
       {1.35733652, -0.00915799, -1.1513021, -0.50559606, 0.00692167}},
  };
  int ch = 2;
  if (kFits[0].x * a + kFits[0].y * b > 1.0) {
    ch = 0;
  } else if (kFits[1].x * a + kFits[1].y * b > 1.0) {
    ch = 1;
  }
  const auto& k = kFits[ch].k;
  const Vec3& w = kLmsToLinearSrgb[static_cast<std::size_t>(ch)];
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
  for (int i = 0; i < 3; ++i) {
    const Vec3& row = kLmsToLinearSrgb[static_cast<std::size_t>(i)];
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
  double hue = std::fmod(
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
      const double best = app == ThemeAppearance::kDark ? white_c : black_c;
      if (best >= 4.5) {
        return app;
      }
    }
  }
  return white_c >= black_c ? ThemeAppearance::kDark : ThemeAppearance::kLight;
}

namespace {

RgbColor Ansi256ToRgb(std::uint8_t index) {
  static constexpr std::array<RgbColor, 16> kAnsi16 = {{
      {.r = 0, .g = 0, .b = 0},
      {.r = 128, .g = 0, .b = 0},
      {.r = 0, .g = 128, .b = 0},
      {.r = 128, .g = 128, .b = 0},
      {.r = 0, .g = 0, .b = 128},
      {.r = 128, .g = 0, .b = 128},
      {.r = 0, .g = 128, .b = 128},
      {.r = 192, .g = 192, .b = 192},
      {.r = 128, .g = 128, .b = 128},
      {.r = 255, .g = 0, .b = 0},
      {.r = 0, .g = 255, .b = 0},
      {.r = 255, .g = 255, .b = 0},
      {.r = 0, .g = 0, .b = 255},
      {.r = 255, .g = 0, .b = 255},
      {.r = 0, .g = 255, .b = 255},
      {.r = 255, .g = 255, .b = 255},
  }};
  if (index < 16) {
    return kAnsi16[index];
  }
  if (index < 232) {
    static constexpr std::array<std::uint8_t, 6> kLevels = {0,   95,  135,
                                                            175, 215, 255};
    const int c = static_cast<int>(index) - 16;
    return RgbColor{
        .r = kLevels[static_cast<std::size_t>(c / 36)],
        .g = kLevels[static_cast<std::size_t>((c / 6) % 6)],
        .b = kLevels[static_cast<std::size_t>(c % 6)],
    };
  }
  const auto gray = static_cast<std::uint8_t>(8 + (index - 232) * 10);
  return RgbColor{.r = gray, .g = gray, .b = gray};
}

std::string FormatHexColor(RgbColor c) {
  char buf[8];
  std::snprintf(buf, sizeof(buf), "#%02x%02x%02x", c.r, c.g, c.b);
  return std::string{buf};
}

RgbColor AdjustRgbBrightness(RgbColor c, double factor) {
  const auto adj = [factor](std::uint8_t ch) -> std::uint8_t {
    return static_cast<std::uint8_t>(
        std::clamp(std::lround(static_cast<double>(ch) * factor), 0L, 255L));
  };
  return RgbColor{.r = adj(c.r), .g = adj(c.g), .b = adj(c.b)};
}

ThemeExportColors DeriveExportColors(const ThemeColorEntry& user_msg_bg,
                                     ThemeAppearance appearance) {
  if (user_msg_bg.kind == ThemeColorEntry::Kind::kDefault) {
    if (appearance == ThemeAppearance::kLight) {
      return ThemeExportColors{
          .page_bg = FormatHexColor(OkhslToRgb(17.0, 0.03, 0.94)),
          .card_bg = FormatHexColor(OkhslToRgb(17.0, 0.05, 0.97)),
          .info_bg = FormatHexColor(OkhslToRgb(56.0, 0.22, 0.91)),
      };
    }
    return ThemeExportColors{
        .page_bg = FormatHexColor(OkhslToRgb(262.0, 0.14, 0.16)),
        .card_bg = FormatHexColor(OkhslToRgb(264.0, 0.13, 0.19)),
        .info_bg = FormatHexColor(OkhslToRgb(53.0, 0.51, 0.24)),
    };
  }

  const RgbColor base = user_msg_bg.kind == ThemeColorEntry::Kind::kRgb
                            ? user_msg_bg.rgb
                            : Ansi256ToRgb(user_msg_bg.index);
  const bool is_light = RelativeLuminance(base) > 0.5;
  if (is_light) {
    return ThemeExportColors{
        .page_bg = FormatHexColor(AdjustRgbBrightness(base, 0.96)),
        .card_bg = FormatHexColor(base),
        .info_bg = FormatHexColor(RgbColor{
            .r = static_cast<std::uint8_t>(std::min(255, base.r + 10)),
            .g = static_cast<std::uint8_t>(std::min(255, base.g + 5)),
            .b = static_cast<std::uint8_t>(std::max(0, base.b - 20)),
        }),
    };
  }
  return ThemeExportColors{
      .page_bg = FormatHexColor(AdjustRgbBrightness(base, 0.7)),
      .card_bg = FormatHexColor(AdjustRgbBrightness(base, 0.85)),
      .info_bg = FormatHexColor(RgbColor{
          .r = static_cast<std::uint8_t>(std::min(255, base.r + 20)),
          .g = static_cast<std::uint8_t>(std::min(255, base.g + 15)),
          .b = base.b,
      }),
  };
}

std::string_view TrimWs(std::string_view s) {
  while (!s.empty() &&
         std::isspace(static_cast<unsigned char>(s.front())) != 0) {
    s.remove_prefix(1);
  }
  while (!s.empty() &&
         std::isspace(static_cast<unsigned char>(s.back())) != 0) {
    s.remove_suffix(1);
  }
  return s;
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
  std::optional<theme_wire::ColorValueWire> theme_wire::ThemeColorsWire::*
      field;
  bool is_bg;
  std::optional<ThemeToken> fallback;
};

constexpr std::array<TokenMeta, static_cast<std::size_t>(ThemeToken::kCount)>
    kTokenMeta = {{
        {ThemeToken::kAccent, "accent", &theme_wire::ThemeColorsWire::accent,
         false, std::nullopt},
        {ThemeToken::kBorder, "border", &theme_wire::ThemeColorsWire::border,
         false, std::nullopt},
        {ThemeToken::kBorderAccent, "borderAccent",
         &theme_wire::ThemeColorsWire::borderAccent, false, std::nullopt},
        {ThemeToken::kBorderMuted, "borderMuted",
         &theme_wire::ThemeColorsWire::borderMuted, false, std::nullopt},
        {ThemeToken::kSuccess, "success", &theme_wire::ThemeColorsWire::success,
         false, std::nullopt},
        {ThemeToken::kError, "error", &theme_wire::ThemeColorsWire::error,
         false, std::nullopt},
        {ThemeToken::kWarning, "warning", &theme_wire::ThemeColorsWire::warning,
         false, std::nullopt},
        {ThemeToken::kMuted, "muted", &theme_wire::ThemeColorsWire::muted,
         false, std::nullopt},
        {ThemeToken::kDim, "dim", &theme_wire::ThemeColorsWire::dim, false,
         std::nullopt},
        {ThemeToken::kText, "text", &theme_wire::ThemeColorsWire::text, false,
         std::nullopt},
        {ThemeToken::kThinkingText, "thinkingText",
         &theme_wire::ThemeColorsWire::thinkingText, false, std::nullopt},
        {ThemeToken::kScrollbarTrack, "scrollbarTrack",
         &theme_wire::ThemeColorsWire::scrollbarTrack, false,
         ThemeToken::kMuted},
        {ThemeToken::kScrollbarThumb, "scrollbarThumb",
         &theme_wire::ThemeColorsWire::scrollbarThumb, false,
         ThemeToken::kText},
        {ThemeToken::kSelectedBg, "selectedBg",
         &theme_wire::ThemeColorsWire::selectedBg, true, std::nullopt},
        {ThemeToken::kSearchMatchBg, "searchMatchBg",
         &theme_wire::ThemeColorsWire::searchMatchBg, true,
         ThemeToken::kSelectedBg},
        {ThemeToken::kSearchMatchText, "searchMatchText",
         &theme_wire::ThemeColorsWire::searchMatchText, false,
         ThemeToken::kText},
        {ThemeToken::kUserMessageBg, "userMessageBg",
         &theme_wire::ThemeColorsWire::userMessageBg, true, std::nullopt},
        {ThemeToken::kUserMessageText, "userMessageText",
         &theme_wire::ThemeColorsWire::userMessageText, false, std::nullopt},
        {ThemeToken::kCustomMessageBg, "customMessageBg",
         &theme_wire::ThemeColorsWire::customMessageBg, true, std::nullopt},
        {ThemeToken::kCustomMessageText, "customMessageText",
         &theme_wire::ThemeColorsWire::customMessageText, false, std::nullopt},
        {ThemeToken::kCustomMessageLabel, "customMessageLabel",
         &theme_wire::ThemeColorsWire::customMessageLabel, false, std::nullopt},
        {ThemeToken::kToolPendingBg, "toolPendingBg",
         &theme_wire::ThemeColorsWire::toolPendingBg, true, std::nullopt},
        {ThemeToken::kToolSuccessBg, "toolSuccessBg",
         &theme_wire::ThemeColorsWire::toolSuccessBg, true, std::nullopt},
        {ThemeToken::kToolErrorBg, "toolErrorBg",
         &theme_wire::ThemeColorsWire::toolErrorBg, true, std::nullopt},
        {ThemeToken::kToolTitle, "toolTitle",
         &theme_wire::ThemeColorsWire::toolTitle, false, std::nullopt},
        {ThemeToken::kToolOutput, "toolOutput",
         &theme_wire::ThemeColorsWire::toolOutput, false, std::nullopt},
        {ThemeToken::kMdHeading, "mdHeading",
         &theme_wire::ThemeColorsWire::mdHeading, false, std::nullopt},
        {ThemeToken::kMdLink, "mdLink", &theme_wire::ThemeColorsWire::mdLink,
         false, std::nullopt},
        {ThemeToken::kMdLinkUrl, "mdLinkUrl",
         &theme_wire::ThemeColorsWire::mdLinkUrl, false, std::nullopt},
        {ThemeToken::kMdCode, "mdCode", &theme_wire::ThemeColorsWire::mdCode,
         false, std::nullopt},
        {ThemeToken::kMdCodeBlock, "mdCodeBlock",
         &theme_wire::ThemeColorsWire::mdCodeBlock, false, std::nullopt},
        {ThemeToken::kMdCodeBlockBorder, "mdCodeBlockBorder",
         &theme_wire::ThemeColorsWire::mdCodeBlockBorder, false, std::nullopt},
        {ThemeToken::kMdQuote, "mdQuote", &theme_wire::ThemeColorsWire::mdQuote,
         false, std::nullopt},
        {ThemeToken::kMdQuoteBorder, "mdQuoteBorder",
         &theme_wire::ThemeColorsWire::mdQuoteBorder, false, std::nullopt},
        {ThemeToken::kMdHr, "mdHr", &theme_wire::ThemeColorsWire::mdHr, false,
         std::nullopt},
        {ThemeToken::kMdListBullet, "mdListBullet",
         &theme_wire::ThemeColorsWire::mdListBullet, false, std::nullopt},
        {ThemeToken::kToolDiffAdded, "toolDiffAdded",
         &theme_wire::ThemeColorsWire::toolDiffAdded, false, std::nullopt},
        {ThemeToken::kToolDiffRemoved, "toolDiffRemoved",
         &theme_wire::ThemeColorsWire::toolDiffRemoved, false, std::nullopt},
        {ThemeToken::kToolDiffContext, "toolDiffContext",
         &theme_wire::ThemeColorsWire::toolDiffContext, false, std::nullopt},
        {ThemeToken::kSyntaxComment, "syntaxComment",
         &theme_wire::ThemeColorsWire::syntaxComment, false, std::nullopt},
        {ThemeToken::kSyntaxKeyword, "syntaxKeyword",
         &theme_wire::ThemeColorsWire::syntaxKeyword, false, std::nullopt},
        {ThemeToken::kSyntaxFunction, "syntaxFunction",
         &theme_wire::ThemeColorsWire::syntaxFunction, false, std::nullopt},
        {ThemeToken::kSyntaxVariable, "syntaxVariable",
         &theme_wire::ThemeColorsWire::syntaxVariable, false, std::nullopt},
        {ThemeToken::kSyntaxString, "syntaxString",
         &theme_wire::ThemeColorsWire::syntaxString, false, std::nullopt},
        {ThemeToken::kSyntaxNumber, "syntaxNumber",
         &theme_wire::ThemeColorsWire::syntaxNumber, false, std::nullopt},
        {ThemeToken::kSyntaxType, "syntaxType",
         &theme_wire::ThemeColorsWire::syntaxType, false, std::nullopt},
        {ThemeToken::kSyntaxOperator, "syntaxOperator",
         &theme_wire::ThemeColorsWire::syntaxOperator, false, std::nullopt},
        {ThemeToken::kSyntaxPunctuation, "syntaxPunctuation",
         &theme_wire::ThemeColorsWire::syntaxPunctuation, false, std::nullopt},
        {ThemeToken::kThinkingOff, "thinkingOff",
         &theme_wire::ThemeColorsWire::thinkingOff, false, std::nullopt},
        {ThemeToken::kThinkingMinimal, "thinkingMinimal",
         &theme_wire::ThemeColorsWire::thinkingMinimal, false, std::nullopt},
        {ThemeToken::kThinkingLow, "thinkingLow",
         &theme_wire::ThemeColorsWire::thinkingLow, false, std::nullopt},
        {ThemeToken::kThinkingMedium, "thinkingMedium",
         &theme_wire::ThemeColorsWire::thinkingMedium, false, std::nullopt},
        {ThemeToken::kThinkingHigh, "thinkingHigh",
         &theme_wire::ThemeColorsWire::thinkingHigh, false, std::nullopt},
        {ThemeToken::kThinkingXhigh, "thinkingXhigh",
         &theme_wire::ThemeColorsWire::thinkingXhigh, false, std::nullopt},
        {ThemeToken::kThinkingMax, "thinkingMax",
         &theme_wire::ThemeColorsWire::thinkingMax, false,
         ThemeToken::kThinkingXhigh},
        {ThemeToken::kBashMode, "bashMode",
         &theme_wire::ThemeColorsWire::bashMode, false, std::nullopt},
    }};

consteval bool TokenMetaMatchesWire() {
  constexpr auto kWireKeys = glz::reflect<theme_wire::ThemeColorsWire>::keys;
  if (kWireKeys.size() != kTokenMeta.size()) {
    return false;
  }
  for (std::size_t i = 0; i < kTokenMeta.size(); ++i) {
    if (kTokenMeta[i].name != kWireKeys[i]) {
      return false;
    }
  }
  return true;
}

static_assert(TokenMetaMatchesWire(),
              "kTokenMeta must match ThemeColorsWire reflected fields 1:1");

[[nodiscard]] bool IsSupportedThemeKey(std::string_view key) noexcept {
  if (key == "$schema") {
    return true;
  }
  constexpr auto kWireKeys = glz::reflect<theme_wire::ThemeWire>::keys;
  return std::find(kWireKeys.begin(), kWireKeys.end(), key) != kWireKeys.end();
}

[[nodiscard]] bool IsSilentlyIgnoredPiThemeKey(std::string_view key) noexcept {
  return std::find(kExcludedPiThemeKeys.begin(), kExcludedPiThemeKeys.end(),
                   key) != kExcludedPiThemeKeys.end() ||
         std::find(kDeferredPiThemeKeys.begin(), kDeferredPiThemeKeys.end(),
                   key) != kDeferredPiThemeKeys.end();
}

[[nodiscard]] bool IsSupportedThemeColorToken(std::string_view key) noexcept {
  constexpr auto kWireKeys = glz::reflect<theme_wire::ThemeColorsWire>::keys;
  return std::find(kWireKeys.begin(), kWireKeys.end(), key) != kWireKeys.end();
}

[[nodiscard]] bool IsSupportedThemeExportKey(std::string_view key) noexcept {
  constexpr auto kWireKeys = glz::reflect<theme_wire::ThemeExportWire>::keys;
  return std::find(kWireKeys.begin(), kWireKeys.end(), key) != kWireKeys.end();
}

struct ExportFieldMeta {
  std::string_view name;
  std::optional<theme_wire::ColorValueWire> theme_wire::ThemeExportWire::*
      wire_field;
  std::string ThemeExportColors::* out_field;
};

constexpr std::array<ExportFieldMeta, 3> kExportFieldMeta = {{
    {"pageBg", &theme_wire::ThemeExportWire::pageBg,
     &ThemeExportColors::page_bg},
    {"cardBg", &theme_wire::ThemeExportWire::cardBg,
     &ThemeExportColors::card_bg},
    {"infoBg", &theme_wire::ThemeExportWire::infoBg,
     &ThemeExportColors::info_bg},
}};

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
  "name": "dark",
  "appearance": "dark",
  "vars": {
    "text": "okhsl(234 3% 89%)",
    "muted": "okhsl(229 6% 67%)",
    "violet": "okhsl(295 50% 67%)",
    "blue": "okhsl(232 54% 67%)",
    "green": "okhsl(159 59% 67%)",
    "red": "okhsl(20 72% 67%)",
    "yellow": "okhsl(83 88% 67%)",
    "blueBg": "okhsl(233 41% 24%)"
  },
  "colors": {
    "accent": "violet",
    "border": "okhsl(231 57% 65%)",
    "borderAccent": "okhsl(295 53% 64%)",
    "borderMuted": "okhsl(229 8% 53%)",
    "success": "green",
    "error": "red",
    "warning": "yellow",
    "muted": "muted",
    "dim": "okhsl(229 8% 56%)",
    "text": "text",
    "thinkingText": "okhsl(226 7% 65%)",
    "selectedBg": "blueBg",
    "scrollbarTrack": "okhsl(237 7% 33%)",
    "scrollbarThumb": "okhsl(232 7% 65%)",
    "searchMatchBg": "okhsl(53 51% 24%)",
    "searchMatchText": "muted",
    "userMessageBg": "blueBg",
    "userMessageText": "text",
    "customMessageBg": "okhsl(295 42% 24%)",
    "customMessageText": "muted",
    "customMessageLabel": "violet",
    "toolPendingBg": "okhsl(229 5% 24%)",
    "toolSuccessBg": "okhsl(158 46% 25%)",
    "toolErrorBg": "okhsl(19 54% 25%)",
    "toolTitle": "text",
    "toolOutput": "muted",
    "mdHeading": "yellow",
    "mdLink": "blue",
    "mdLinkUrl": "muted",
    "mdCode": "violet",
    "mdCodeBlock": "green",
    "mdCodeBlockBorder": "muted",
    "mdQuote": "muted",
    "mdQuoteBorder": "muted",
    "mdHr": "muted",
    "mdListBullet": "violet",
    "toolDiffAdded": "green",
    "toolDiffRemoved": "red",
    "toolDiffContext": "muted",
    "syntaxComment": "muted",
    "syntaxKeyword": "blue",
    "syntaxFunction": "yellow",
    "syntaxVariable": "okhsl(202 58% 67%)",
    "syntaxString": "okhsl(52 67% 67%)",
    "syntaxNumber": "green",
    "syntaxType": "violet",
    "syntaxOperator": "muted",
    "syntaxPunctuation": "muted",
    "thinkingOff": "okhsl(229 8% 49%)",
    "thinkingMinimal": "okhsl(232 20% 52%)",
    "thinkingLow": "okhsl(232 45% 54%)",
    "thinkingMedium": "okhsl(263 59% 56%)",
    "thinkingHigh": "okhsl(295 73% 59%)",
    "thinkingXhigh": "okhsl(337 81% 61%)",
    "thinkingMax": "okhsl(20 99% 63%)",
    "bashMode": "okhsl(159 64% 65%)"
  },
  "export": {
    "pageBg": "okhsl(262 14% 16%)",
    "cardBg": "okhsl(264 13% 19%)",
    "infoBg": "okhsl(53 51% 24%)"
  }
})json";

constexpr const char* kLightThemeJson = R"json({
  "name": "light",
  "appearance": "light",
  "vars": {
    "text": "okhsl(225 5% 27%)",
    "muted": "okhsl(229 8% 47%)",
    "violet": "okhsl(295 60% 46%)",
    "blue": "okhsl(231 68% 47%)",
    "green": "okhsl(159 75% 46%)",
    "red": "okhsl(20 91% 47%)",
    "yellow": "okhsl(83 99% 47%)",
    "blueBg": "okhsl(235 19% 91%)"
  },
  "colors": {
    "accent": "violet",
    "border": "okhsl(231 67% 55%)",
    "borderAccent": "okhsl(295 59% 55%)",
    "borderMuted": "okhsl(235 7% 66%)",
    "success": "green",
    "error": "red",
    "warning": "yellow",
    "muted": "muted",
    "dim": "okhsl(229 7% 59%)",
    "text": "text",
    "thinkingText": "okhsl(234 8% 55%)",
    "selectedBg": "blueBg",
    "scrollbarTrack": "okhsl(248 3% 90%)",
    "scrollbarThumb": "okhsl(226 7% 65%)",
    "searchMatchBg": "okhsl(56 22% 91%)",
    "searchMatchText": "muted",
    "userMessageBg": "blueBg",
    "userMessageText": "text",
    "customMessageBg": "okhsl(295 25% 91%)",
    "customMessageText": "muted",
    "customMessageLabel": "violet",
    "toolPendingBg": "okhsl(248 3% 91%)",
    "toolSuccessBg": "okhsl(156 21% 91%)",
    "toolErrorBg": "okhsl(24 23% 91%)",
    "toolTitle": "text",
    "toolOutput": "muted",
    "mdHeading": "yellow",
    "mdLink": "blue",
    "mdLinkUrl": "muted",
    "mdCode": "violet",
    "mdCodeBlock": "green",
    "mdCodeBlockBorder": "muted",
    "mdQuote": "muted",
    "mdQuoteBorder": "muted",
    "mdHr": "muted",
    "mdListBullet": "violet",
    "toolDiffAdded": "green",
    "toolDiffRemoved": "red",
    "toolDiffContext": "muted",
    "syntaxComment": "muted",
    "syntaxKeyword": "blue",
    "syntaxFunction": "yellow",
    "syntaxVariable": "okhsl(203 73% 46%)",
    "syntaxString": "okhsl(52 84% 46%)",
    "syntaxNumber": "green",
    "syntaxType": "violet",
    "syntaxOperator": "muted",
    "syntaxPunctuation": "muted",
    "thinkingOff": "okhsl(223 5% 80%)",
    "thinkingMinimal": "okhsl(229 14% 78%)",
    "thinkingLow": "okhsl(232 33% 76%)",
    "thinkingMedium": "okhsl(264 48% 74%)",
    "thinkingHigh": "okhsl(295 62% 72%)",
    "thinkingXhigh": "okhsl(337 74% 70%)",
    "thinkingMax": "okhsl(20 98% 68%)",
    "bashMode": "okhsl(159 74% 55%)"
  },
  "export": {
    "pageBg": "okhsl(17 3% 94%)",
    "cardBg": "okhsl(17 5% 97%)",
    "infoBg": "okhsl(56 22% 91%)"
  }
})json";

std::optional<ThemeColorEntry> ResolveColorValue(
    const theme_wire::ColorValueWire& val,
    const std::map<std::string, theme_wire::ColorValueWire>& vars,
    int depth = 0) {
  if (depth > 8) {
    return std::nullopt;
  }
  std::optional<ThemeColorEntry> result;
  std::visit(
      [&](const auto& v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, double>) {
          if (std::isfinite(v) && v >= 0.0 && v <= 255.0 &&
              std::floor(v) == v) {
            result = ThemeColorEntry{.kind = ThemeColorEntry::Kind::kAnsi256,
                                     .index = static_cast<std::uint8_t>(v)};
          }
        } else if constexpr (std::is_same_v<T, std::string>) {
          const std::string_view str = TrimWs(v);
          if (str.empty()) {
            result = ThemeColorEntry{.kind = ThemeColorEntry::Kind::kDefault};
          } else {
            auto var_it = vars.find(std::string{str});
            if (var_it == vars.end() && str.size() > 1 && str.front() == '$') {
              var_it = vars.find(std::string{str.substr(1)});
            }
            if (var_it != vars.end()) {
              result = ResolveColorValue(var_it->second, vars, depth + 1);
            } else if (const auto rgb = ParseColorString(str);
                       rgb.has_value()) {
              result = ThemeColorEntry{.kind = ThemeColorEntry::Kind::kRgb,
                                       .rgb = *rgb};
            }
          }
        } else {
          static_assert(kAlwaysFalse<T>,
                        "unhandled ColorValueWire alternative");
        }
      },
      val);
  return result;
}

double BellWeight(double lightness) {
  const auto g = [](double x) {
    return std::exp(-((x - 0.5) * (x - 0.5)) / (2.0 * 0.25 * 0.25));
  };
  return (g(lightness) - g(0.0)) / (1.0 - g(0.0));
}

int FamilySlotForToken(ThemeToken token) {
  switch (token) {
    case ThemeToken::kAccent:
    case ThemeToken::kBorderAccent:
    case ThemeToken::kCustomMessageLabel:
    case ThemeToken::kCustomMessageBg:
    case ThemeToken::kMdCode:
    case ThemeToken::kMdListBullet:
    case ThemeToken::kSyntaxType:
    case ThemeToken::kSyntaxNumber:
    case ThemeToken::kThinkingHigh:
      return 5;
    case ThemeToken::kBorder:
    case ThemeToken::kMdLink:
    case ThemeToken::kSyntaxKeyword:
    case ThemeToken::kSelectedBg:
    case ThemeToken::kUserMessageBg:
    case ThemeToken::kThinkingMinimal:
    case ThemeToken::kThinkingLow:
      return 4;
    case ThemeToken::kSuccess:
    case ThemeToken::kMdCodeBlock:
    case ThemeToken::kToolDiffAdded:
    case ThemeToken::kBashMode:
    case ThemeToken::kToolSuccessBg:
    case ThemeToken::kSyntaxString:
      return 2;
    case ThemeToken::kError:
    case ThemeToken::kToolDiffRemoved:
    case ThemeToken::kToolErrorBg:
    case ThemeToken::kThinkingMax:
      return 1;
    case ThemeToken::kWarning:
    case ThemeToken::kMdHeading:
    case ThemeToken::kSyntaxFunction:
    case ThemeToken::kSearchMatchBg:
      return 3;
    case ThemeToken::kSyntaxVariable:
    case ThemeToken::kThinkingMedium:
      return 6;
    case ThemeToken::kThinkingXhigh:
      return 13;
    default:
      return 8;
  }
}

bool IsNeutralToken(ThemeToken token) {
  switch (token) {
    case ThemeToken::kText:
    case ThemeToken::kUserMessageText:
    case ThemeToken::kCustomMessageText:
    case ThemeToken::kToolTitle:
    case ThemeToken::kSyntaxOperator:
    case ThemeToken::kSyntaxPunctuation:
    case ThemeToken::kMuted:
    case ThemeToken::kDim:
    case ThemeToken::kThinkingText:
    case ThemeToken::kToolOutput:
    case ThemeToken::kMdLinkUrl:
    case ThemeToken::kMdQuote:
    case ThemeToken::kMdQuoteBorder:
    case ThemeToken::kMdHr:
    case ThemeToken::kMdCodeBlockBorder:
    case ThemeToken::kToolDiffContext:
    case ThemeToken::kSyntaxComment:
    case ThemeToken::kScrollbarTrack:
    case ThemeToken::kScrollbarThumb:
    case ThemeToken::kSearchMatchText:
    case ThemeToken::kBorderMuted:
    case ThemeToken::kToolPendingBg:
    case ThemeToken::kThinkingOff:
      return true;
    default:
      return false;
  }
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

}  // namespace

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
  color_part = TrimWs(color_part);
  if (color_part.starts_with('#')) {
    const std::string_view hex = color_part.substr(1);
    if (hex.size() == 6) {
      reply.rgb = ParseColorString(color_part);
    } else if (hex.size() == 12) {
      const auto r = ParseOscHexChannel(hex.substr(0, 4));
      const auto g = ParseOscHexChannel(hex.substr(4, 4));
      const auto b = ParseOscHexChannel(hex.substr(8, 4));
      if (r && g && b) {
        reply.rgb = RgbColor{.r = *r, .g = *g, .b = *b};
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
  if (s1 == std::string_view::npos) {
    return reply;
  }
  const std::size_t s2 = color_part.find('/', s1 + 1);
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
    reply.rgb = RgbColor{.r = *r, .g = *g, .b = *b};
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

namespace {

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
    const int r1 = HexDigit(hex[0]);
    const int r2 = HexDigit(hex[1]);
    const int g1 = HexDigit(hex[2]);
    const int g2 = HexDigit(hex[3]);
    const int b1 = HexDigit(hex[4]);
    const int b2 = HexDigit(hex[5]);
    if (r1 < 0 || r2 < 0 || g1 < 0 || g2 < 0 || b1 < 0 || b2 < 0) {
      return std::nullopt;
    }
    return RgbColor{.r = static_cast<std::uint8_t>((r1 << 4) | r2),
                    .g = static_cast<std::uint8_t>((g1 << 4) | g2),
                    .b = static_cast<std::uint8_t>((b1 << 4) | b2)};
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
  if (parts.size() != 3) return false;
  return ParseColorNumber(parts[0], a, a_pct) &&
         ParseColorNumber(parts[1], b, b_pct) &&
         ParseColorNumber(parts[2], c, c_pct);
}

}  // namespace

std::optional<RgbColor> ParseColorString(std::string_view spec) {
  spec = TrimWs(spec);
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
    if (sp) s /= 100.0;
    if (lp) l /= 100.0;
    return OkhslToRgb(h, s, l);
  }

  if (spec.starts_with("oklch(") && spec.ends_with(')')) {
    double l = 0, c = 0, h = 0;
    bool lp = false, cp = false, hp = false;
    if (!ParseThreeColorArgs(spec.substr(6, spec.size() - 7), l, lp, c, cp, h,
                             hp)) {
      return std::nullopt;
    }
    if (lp) l /= 100.0;
    if (cp) c = (c / 100.0) * 0.4;
    return OklchToRgb(l, c, h);
  }

  return std::nullopt;
}

std::uint8_t RgbToAnsi256(RgbColor rgb) {
  static constexpr std::uint8_t kCube[6] = {0, 95, 135, 175, 215, 255};
  auto nearest_cube = [](std::uint8_t v) -> int {
    int best = 0;
    int best_d = 999;
    for (int i = 0; i < 6; ++i) {
      const int d = std::abs(static_cast<int>(v) - static_cast<int>(kCube[i]));
      if (d < best_d) {
        best_d = d;
        best = i;
      }
    }
    return best;
  };
  const int ri = nearest_cube(rgb.r);
  const int gi = nearest_cube(rgb.g);
  const int bi = nearest_cube(rgb.b);
  const int cube_idx = 16 + 36 * ri + 6 * gi + bi;
  const int dr = static_cast<int>(rgb.r) - static_cast<int>(kCube[ri]);
  const int dg = static_cast<int>(rgb.g) - static_cast<int>(kCube[gi]);
  const int db = static_cast<int>(rgb.b) - static_cast<int>(kCube[bi]);
  const int cube_err = dr * dr + dg * dg + db * db;

  const int avg = (static_cast<int>(rgb.r) + static_cast<int>(rgb.g) +
                   static_cast<int>(rgb.b)) /
                  3;
  const int gray_step = std::clamp((avg - 8) / 10, 0, 23);
  const int gray_val = 8 + gray_step * 10;
  const int gdr = static_cast<int>(rgb.r) - gray_val;
  const int gdg = static_cast<int>(rgb.g) - gray_val;
  const int gdb = static_cast<int>(rgb.b) - gray_val;
  const int gray_err = gdr * gdr + gdg * gdg + gdb * gdb;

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

  // Tier 3: terminal did not report background — emit ANSI palette indices
  // (0..15) and SGR dim so the terminal's own native theme renders everything.
  if (!colors.background.has_value()) {
    theme.appearance_ = hint.value_or(ThemeAppearance::kDark);
    for (const TokenMeta& meta : kTokenMeta) {
      const std::size_t idx = static_cast<std::size_t>(meta.token);
      if (meta.is_bg) {
        theme.colors_[idx] =
            ThemeColorEntry{.kind = ThemeColorEntry::Kind::kDefault};
      } else if (IsNeutralToken(meta.token)) {
        theme.colors_[idx] = ThemeColorEntry{
            .kind = ThemeColorEntry::Kind::kDefault,
            .dim = !IsBodyTextToken(meta.token),
        };
      } else {
        theme.colors_[idx] = ThemeColorEntry{
            .kind = ThemeColorEntry::Kind::kAnsi256,
            .index = static_cast<std::uint8_t>(FamilySlotForToken(meta.token)),
        };
      }
    }
    theme.export_colors_ = DeriveExportColors(
        theme.colors_[static_cast<std::size_t>(ThemeToken::kUserMessageBg)],
        theme.appearance_);
    return theme;
  }

  // Tier 1 (bg + palette) & Tier 2 (bg only): derive theme colors from the
  // terminal's background and optional ANSI 0..15 palette in OKHSL.
  const RgbColor bg = *colors.background;
  theme.appearance_ = DetectTerminalAppearance(bg, colors.foreground);
  const double bg_l = RgbToOklab(bg)[0];
  const bool has_palette = colors.palette.size() >= 16;

  // Start from dark/light reference palette hues when no terminal palette was
  // reported, then anchor lightness and saturation to the terminal background.
  const Theme ref =
      theme.appearance_ == ThemeAppearance::kDark ? Dark(true) : Light(true);

  for (const TokenMeta& meta : kTokenMeta) {
    const std::size_t idx = static_cast<std::size_t>(meta.token);
    if (IsBodyTextToken(meta.token) && colors.foreground.has_value() &&
        WcagContrast(*colors.foreground, bg) >= 4.5) {
      theme.colors_[idx] =
          ThemeColorEntry{.kind = ThemeColorEntry::Kind::kDefault};
      continue;
    }

    const double target_oklab_l =
        TargetLightnessForToken(meta.token, theme.appearance_, bg_l);
    const double target_okhsl_l = OklabToOkhslL(target_oklab_l);

    if (has_palette && !IsNeutralToken(meta.token)) {
      const int slot = FamilySlotForToken(meta.token);
      const Okhsl src =
          RgbToOkhsl(colors.palette[static_cast<std::size_t>(slot)]);
      const double sat = std::clamp(
          src.s * (0.35 + 0.65 * BellWeight(target_okhsl_l)), 0.08, 0.95);
      theme.colors_[idx] = ThemeColorEntry{
          .kind = ThemeColorEntry::Kind::kRgb,
          .rgb = OkhslToRgb(src.h, sat, target_okhsl_l),
      };
    } else if (ref.colors_[idx].kind == ThemeColorEntry::Kind::kRgb) {
      const Okhsl src = RgbToOkhsl(ref.colors_[idx].rgb);
      theme.colors_[idx] = ThemeColorEntry{
          .kind = ThemeColorEntry::Kind::kRgb,
          .rgb = OkhslToRgb(src.h, src.s, target_okhsl_l),
      };
    } else {
      theme.colors_[idx] = ref.colors_[idx];
    }
  }
  theme.export_colors_ = DeriveExportColors(
      theme.colors_[static_cast<std::size_t>(ThemeToken::kUserMessageBg)],
      theme.appearance_);
  return theme;
}

namespace {

void TriageThemeKeys(const std::map<std::string, glz::raw_json>& raw_root,
                     const std::map<std::string, glz::raw_json>& raw_colors,
                     std::string_view label, const std::string& theme_name,
                     std::vector<std::string>* warnings_out) {
  for (const auto& [key, unused_raw] : raw_root) {
    (void)unused_raw;
    if (IsSupportedThemeKey(key) || IsSilentlyIgnoredPiThemeKey(key)) {
      continue;
    }
    AppendWarning(warnings_out,
                  "unknown theme key '" + key + "' in " + std::string{label} +
                      " (not in pi v1.6.0 theme schema; check spelling)");
  }
  for (const auto& [key, unused_raw] : raw_colors) {
    (void)unused_raw;
    if (!IsSupportedThemeColorToken(key)) {
      AppendWarning(warnings_out,
                    "unknown theme colors token '" + key + "' in theme \"" +
                        theme_name +
                        "\" (not in pi v1.6.0 theme schema; check spelling)");
    }
  }
  if (const auto export_it = raw_root.find("export");
      export_it != raw_root.end()) {
    std::map<std::string, glz::raw_json> raw_export{};
    if (!glz::read_json(raw_export, export_it->second.str)) {
      for (const auto& [key, unused_raw] : raw_export) {
        (void)unused_raw;
        if (!IsSupportedThemeExportKey(key)) {
          AppendWarning(warnings_out,
                        "unknown theme export key '" + key + "' in theme \"" +
                            theme_name +
                            "\" (expected pageBg, cardBg, or infoBg)");
        }
      }
    }
  }
}

void DecodeOptionalTopLevelFields(
    const std::map<std::string, glz::raw_json>& raw_root,
    std::string_view label, const std::string& theme_name,
    theme_wire::ThemeWire& wire, std::vector<std::string>* warnings_out) {
  if (const auto it = raw_root.find("name"); it != raw_root.end()) {
    std::string parsed_name;
    if (glz::read_json(parsed_name, it->second.str)) {
      AppendWarning(warnings_out, "invalid value for theme key 'name' in " +
                                      std::string{label} + ": expected string");
    } else {
      wire.name = std::move(parsed_name);
    }
  }
  if (const auto it = raw_root.find("appearance"); it != raw_root.end()) {
    std::string parsed_appearance;
    if (glz::read_json(parsed_appearance, it->second.str)) {
      AppendWarning(warnings_out,
                    "invalid value for theme key 'appearance' in theme \"" +
                        theme_name + "\": expected 'dark' or 'light'");
    } else {
      wire.appearance = std::move(parsed_appearance);
    }
  }
  if (const auto it = raw_root.find("vars"); it != raw_root.end()) {
    std::map<std::string, glz::raw_json> raw_vars{};
    if (glz::read_json(raw_vars, it->second.str)) {
      AppendWarning(warnings_out,
                    "invalid value for theme key 'vars' in theme \"" +
                        theme_name + "\": expected object");
    } else {
      std::map<std::string, theme_wire::ColorValueWire> decoded_vars;
      for (const auto& [vk, vv] : raw_vars) {
        theme_wire::ColorValueWire val{};
        if (glz::read_json(val, vv.str)) {
          AppendWarning(warnings_out,
                        "invalid value for theme var '" + vk + "' in theme \"" +
                            theme_name +
                            "\": expected color string or ANSI-256 index");
        } else {
          decoded_vars.emplace(vk, std::move(val));
        }
      }
      wire.vars = std::move(decoded_vars);
    }
  }
  if (const auto it = raw_root.find("export"); it != raw_root.end()) {
    std::map<std::string, glz::raw_json> raw_export{};
    if (glz::read_json(raw_export, it->second.str)) {
      AppendWarning(warnings_out,
                    "invalid value for theme key 'export' in theme \"" +
                        theme_name + "\": expected object");
    } else {
      theme_wire::ThemeExportWire decoded_export{};
      for (const ExportFieldMeta& meta : kExportFieldMeta) {
        const auto fit = raw_export.find(std::string{meta.name});
        if (fit == raw_export.end()) {
          continue;
        }
        theme_wire::ColorValueWire val{};
        if (glz::read_json(val, fit->second.str)) {
          AppendWarning(warnings_out,
                        "invalid value for theme export." +
                            std::string{meta.name} + " in theme \"" +
                            theme_name +
                            "\": expected color string or ANSI-256 index");
        } else {
          decoded_export.*meta.wire_field = std::move(val);
        }
      }
      wire.export_colors = std::move(decoded_export);
    }
  }
}

pike::Result<theme_wire::ThemeWire> DecodeThemeWire(
    std::string_view json_text,
    const std::map<std::string, glz::raw_json>& raw_root,
    const std::map<std::string, glz::raw_json>& raw_colors,
    std::string_view label, const std::string& theme_name,
    std::vector<std::string>* warnings_out) {
  theme_wire::ThemeWire wire{};
  if (!glz::read<kWireReadOpts>(wire, json_text) && wire.colors.has_value()) {
    return wire;
  }

  // Fallback: isolate per-field type mismatches so one bad optional field never
  // discards valid theme data, while invalid supported color values fail with
  // the exact token name.
  wire = theme_wire::ThemeWire{};
  DecodeOptionalTopLevelFields(raw_root, label, theme_name, wire, warnings_out);

  theme_wire::ThemeColorsWire decoded_colors{};
  for (const TokenMeta& meta : kTokenMeta) {
    const auto it = raw_colors.find(std::string{meta.name});
    if (it == raw_colors.end()) {
      continue;
    }
    theme_wire::ColorValueWire val{};
    if (glz::read_json(val, it->second.str)) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "invalid color for token \"" + std::string{meta.name} +
                            "\" in theme \"" + theme_name + "\"");
    }
    decoded_colors.*meta.field = std::move(val);
  }
  wire.colors = std::move(decoded_colors);
  return wire;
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

  const bool any_unresolved =
      std::any_of(resolved.begin(), resolved.end(), [](bool r) { return !r; });
  if (!any_unresolved) {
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

pike::Result<Theme> Theme::LoadFromJsonString(
    std::string_view json_text, std::string_view label, bool true_color,
    std::vector<std::string>* warnings_out) {
  std::map<std::string, glz::raw_json> raw_root{};
  if (const auto ec = glz::read_json(raw_root, json_text); ec) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "invalid theme JSON in " + std::string{label});
  }

  std::string theme_name{label};
  if (const auto it = raw_root.find("name"); it != raw_root.end()) {
    std::string parsed_name;
    if (!glz::read_json(parsed_name, it->second.str) && !parsed_name.empty()) {
      theme_name = std::move(parsed_name);
    }
  }

  const auto colors_raw_it = raw_root.find("colors");
  std::map<std::string, glz::raw_json> raw_colors{};
  if (colors_raw_it == raw_root.end() ||
      glz::read_json(raw_colors, colors_raw_it->second.str)) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "theme \"" + theme_name + "\" missing colors object");
  }

  TriageThemeKeys(raw_root, raw_colors, label, theme_name, warnings_out);

  PIKE_ASSIGN_OR_RETURN(theme_wire::ThemeWire wire,
                        DecodeThemeWire(json_text, raw_root, raw_colors, label,
                                        theme_name, warnings_out));
  if (!wire.colors.has_value()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "theme \"" + theme_name + "\" missing colors object");
  }

  Theme theme;
  theme.true_color_ = true_color;
  if (wire.name.has_value() && !wire.name->empty()) {
    theme.name_ = *wire.name;
    if (theme.name_.find('/') != std::string::npos) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "invalid theme name containing '/' in " + std::string{label});
    }
  } else {
    theme.name_ = std::string{label};
  }

  if (wire.appearance.has_value()) {
    if (*wire.appearance == "light") {
      theme.appearance_ = ThemeAppearance::kLight;
    } else if (*wire.appearance == "dark") {
      theme.appearance_ = ThemeAppearance::kDark;
    } else {
      AppendWarning(warnings_out, "invalid theme appearance '" +
                                      *wire.appearance + "' in theme \"" +
                                      theme.name_ +
                                      "\"; expected 'dark' or 'light'");
      theme.appearance_ = ThemeAppearance::kDark;
    }
  }

  const std::map<std::string, theme_wire::ColorValueWire> kEmptyVars{};
  const auto& vars = wire.vars.has_value() ? *wire.vars : kEmptyVars;
  const theme_wire::ThemeColorsWire& wire_colors = *wire.colors;

  std::array<bool, static_cast<std::size_t>(ThemeToken::kCount)> resolved{};
  for (const TokenMeta& meta : kTokenMeta) {
    const std::size_t idx = static_cast<std::size_t>(meta.token);
    const auto& opt_val = wire_colors.*meta.field;
    if (!opt_val.has_value()) {
      continue;
    }
    const auto entry = ResolveColorValue(*opt_val, vars);
    if (!entry.has_value()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "invalid color for token \"" + std::string{meta.name} +
                            "\" in theme \"" + theme.name_ + "\"");
    }
    theme.colors_[idx] = *entry;
    resolved[idx] = true;
  }

  PIKE_TRY(ApplyThemeFallbacks(json_text, theme.appearance_, true_color,
                               theme.colors_, resolved));

  theme.export_colors_ = DeriveExportColors(
      theme.colors_[static_cast<std::size_t>(ThemeToken::kUserMessageBg)],
      theme.appearance_);
  if (wire.export_colors.has_value()) {
    for (const ExportFieldMeta& meta : kExportFieldMeta) {
      const auto& opt_val = (*wire.export_colors).*meta.wire_field;
      if (!opt_val.has_value()) {
        continue;
      }
      const auto entry = ResolveColorValue(*opt_val, vars);
      if (!entry.has_value()) {
        AppendWarning(warnings_out, "invalid color for theme export." +
                                        std::string{meta.name} +
                                        " in theme \"" + theme.name_ + "\"");
        continue;
      }
      if (entry->kind == ThemeColorEntry::Kind::kRgb) {
        theme.export_colors_.*meta.out_field = FormatHexColor(entry->rgb);
      } else if (entry->kind == ThemeColorEntry::Kind::kAnsi256) {
        theme.export_colors_.*meta.out_field =
            FormatHexColor(Ansi256ToRgb(entry->index));
      }
    }
  }
  return theme;
}

pike::Result<Theme> Theme::LoadFromFile(
    std::string_view path, bool true_color,
    std::vector<std::string>* warnings_out) {
  const std::string owned{path};
  std::FILE* file = std::fopen(owned.c_str(), "rb");
  if (file == nullptr) {
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "cannot open theme file: " + owned);
  }
  std::string content;
  char buf[4096];
  while (const std::size_t n = std::fread(buf, 1, sizeof(buf), file)) {
    content.append(buf, n);
    if (n < sizeof(buf)) break;
  }
  const bool err = std::ferror(file) != 0;
  std::fclose(file);
  if (err) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "failed reading theme file: " + owned);
  }
  if (content.starts_with("\xEF\xBB\xBF")) {
    content.erase(0, 3);
  }
  return LoadFromJsonString(content, path, true_color, warnings_out);
}

Theme Theme::Resolve(
    std::string_view selector,
    const std::vector<pike::session::ReadTheme>& available_themes,
    const TerminalColors& terminal_colors, bool true_color,
    std::string* diagnostic_out,
    std::optional<ThemeAppearance> appearance_hint) {
  std::string_view target = TrimWs(selector);
  if (target.empty()) {
    target = "system";
  }

  // Handle dual light/dark spec: "<light-theme>/<dark-theme>".
  if (const std::size_t slash = target.find('/');
      slash != std::string_view::npos) {
    const ThemeAppearance app =
        terminal_colors.background.has_value()
            ? DetectTerminalAppearance(*terminal_colors.background,
                                       terminal_colors.foreground)
            : appearance_hint.value_or(ThemeAppearance::kDark);
    target = app == ThemeAppearance::kLight ? target.substr(0, slash)
                                            : target.substr(slash + 1);
    target = TrimWs(target);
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

  for (const pike::session::ReadTheme& rt : available_themes) {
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
  const ThemeColorEntry& entry = colors_[static_cast<std::size_t>(token)];
  if (entry.kind == ThemeColorEntry::Kind::kDefault) {
    return entry.dim ? "\x1b[2m" : std::string{};
  }
  if (entry.kind == ThemeColorEntry::Kind::kAnsi256) {
    return "\x1b[38;5;" + std::to_string(entry.index) + "m";
  }
  if (true_color_) {
    return "\x1b[38;2;" + std::to_string(entry.rgb.r) + ";" +
           std::to_string(entry.rgb.g) + ";" + std::to_string(entry.rgb.b) +
           "m";
  }
  return "\x1b[38;5;" + std::to_string(RgbToAnsi256(entry.rgb)) + "m";
}

std::string Theme::BgSgr(ThemeToken token) const {
  const ThemeColorEntry& entry = colors_[static_cast<std::size_t>(token)];
  if (entry.kind == ThemeColorEntry::Kind::kDefault) {
    return {};
  }
  if (entry.kind == ThemeColorEntry::Kind::kAnsi256) {
    return "\x1b[48;5;" + std::to_string(entry.index) + "m";
  }
  if (true_color_) {
    return "\x1b[48;2;" + std::to_string(entry.rgb.r) + ";" +
           std::to_string(entry.rgb.g) + ";" + std::to_string(entry.rgb.b) +
           "m";
  }
  return "\x1b[48;5;" + std::to_string(RgbToAnsi256(entry.rgb)) + "m";
}

std::string Theme::Fg(ThemeToken token, std::string_view text) const {
  const std::string sgr = FgSgr(token);
  if (sgr.empty()) {
    return std::string{text};
  }
  return sgr + std::string{text} + "\x1b[0m";
}

std::string Theme::Bg(ThemeToken token, std::string_view text) const {
  const std::string sgr = BgSgr(token);
  if (sgr.empty()) {
    return std::string{text};
  }
  return sgr + std::string{text} + "\x1b[0m";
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
