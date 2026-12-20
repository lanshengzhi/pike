#include "Theme.hpp"

#include "TextLayout.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <sys/epoll.h>
#include <sys/inotify.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <numbers>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tui {
namespace {

constexpr std::size_t kTokenCount =
    static_cast<std::size_t>(ThemeToken::kCount);
using Vec3 = std::array<double, 3>;
using Mat3 = std::array<Vec3, 3>;

constexpr Mat3 kLinToLms = {{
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
constexpr Mat3 kLmsToLin = {{
    {4.0767416360759583, -3.3077115392580629, 0.2309699031821043},
    {-1.2684379732850315, 2.6097573492876882, -0.341319376002657},
    {-0.0041960761386756, -0.7034186179359362, 1.7076146940746117},
}};

constexpr double kK1 = 0.206, kK2 = 0.03, kK3 = (1.0 + kK1) / (1.0 + kK2);

Vec3 Mul(const Mat3& m, const Vec3& v) noexcept {
  return {m[0][0] * v[0] + m[0][1] * v[1] + m[0][2] * v[2],
          m[1][0] * v[0] + m[1][1] * v[1] + m[1][2] * v[2],
          m[2][0] * v[0] + m[2][1] * v[1] + m[2][2] * v[2]};
}
double Dot3(const Vec3& a, const Vec3& b) noexcept {
  return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}
double LinToSrgb(double v) {
  return v > 0.0031308 ? 1.055 * std::pow(v, 1.0 / 2.4) - 0.055 : 12.92 * v;
}
double SrgbToLin(double v) {
  return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
}
double LabToHslL(double x) {
  return 0.5 *
         (kK3 * x - kK1 +
          std::sqrt((kK3 * x - kK1) * (kK3 * x - kK1) + 4.0 * kK2 * kK3 * x));
}
double HslToLabL(double x) noexcept {
  return (x * x + kK1 * x) / (kK3 * (x + kK2));
}
Vec3 OklabToLin(const Vec3& lab) noexcept {
  const Vec3 l = Mul(kLabToLms, lab);
  return Mul(kLmsToLin,
             {l[0] * l[0] * l[0], l[1] * l[1] * l[1], l[2] * l[2] * l[2]});
}
Vec3 RgbToOklab(RgbColor c) {
  const Vec3 l = Mul(kLinToLms, {SrgbToLin(c.r / 255.0), SrgbToLin(c.g / 255.0),
                                 SrgbToLin(c.b / 255.0)});
  return Mul(kLmsToLab, {std::cbrt(l[0]), std::cbrt(l[1]), std::cbrt(l[2])});
}
RgbColor LinToRgb(const Vec3& lin) {
  auto ch = [](double v) {
    return static_cast<std::uint8_t>(
        std::lround(std::clamp(LinToSrgb(v), 0.0, 1.0) * 255.0));
  };
  return {ch(lin[0]), ch(lin[1]), ch(lin[2])};
}

struct CubicDerivs {
  Vec3 c, d1, d2;
};

CubicDerivs LmsCubicDerivs(double base_l, double t, double a,
                           double b) noexcept {
  const Vec3 sl = {kLabToLms[0][1] * a + kLabToLms[0][2] * b,
                   kLabToLms[1][1] * a + kLabToLms[1][2] * b,
                   kLabToLms[2][1] * a + kLabToLms[2][2] * b};
  const Vec3 x = {base_l + t * sl[0], base_l + t * sl[1], base_l + t * sl[2]};
  return {{x[0] * x[0] * x[0], x[1] * x[1] * x[1], x[2] * x[2] * x[2]},
          {3.0 * sl[0] * x[0] * x[0], 3.0 * sl[1] * x[1] * x[1],
           3.0 * sl[2] * x[2] * x[2]},
          {6.0 * sl[0] * sl[0] * x[0], 6.0 * sl[1] * sl[1] * x[1],
           6.0 * sl[2] * sl[2] * x[2]}};
}

double MaxSaturation(double a, double b) noexcept {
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
  const std::size_t ch =
      (kFits[0].x * a + kFits[0].y * b > 1.0)
          ? 0
          : ((kFits[1].x * a + kFits[1].y * b > 1.0) ? 1 : 2);
  const auto& k = kFits[ch].k;
  const double s = k[0] + k[1] * a + k[2] * b + k[3] * a * a + k[4] * a * b;
  const auto cd = LmsCubicDerivs(1.0, s, a, b);
  const Vec3& w = kLmsToLin[ch];
  const double f = Dot3(w, cd.c), f1 = Dot3(w, cd.d1), f2 = Dot3(w, cd.d2);
  return s - (f * f1) / (f1 * f1 - 0.5 * f * f2);
}

Vec3 ChromaStops(double l, double a, double b) {
  const double ms = MaxSaturation(a, b);
  const Vec3 rgb = OklabToLin({1.0, ms * a, ms * b});
  const double pl = std::cbrt(1.0 / std::max({rgb[0], rgb[1], rgb[2]}));
  const double pc = pl * ms;
  double c_max = (pc * l) / pl;
  if (l > pl) {
    const double t = (pc * (l - 1.0)) / (pl - 1.0);
    const auto cd = LmsCubicDerivs(l, t, a, b);
    double best = 1e30;
    for (std::size_t i = 0; i < 3; ++i) {
      const double f = Dot3(kLmsToLin[i], cd.c) - 1.0;
      const double f1 = Dot3(kLmsToLin[i], cd.d1);
      const double f2 = Dot3(kLmsToLin[i], cd.d2);
      if (const double u = f1 / (f1 * f1 - 0.5 * f * f2); u >= 0.0) {
        best = std::min(best, -f * u);
      }
    }
    c_max = t + best;
  }
  const double k =
      c_max / std::min(l * (pc / pl), (1.0 - l) * (pc / (1.0 - pl)));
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
  double h{0}, s{0}, l{0};
};

Okhsl RgbToOkhsl(RgbColor c) {
  const Vec3 lab = RgbToOklab(c);
  const double ch = std::hypot(lab[1], lab[2]);
  const double l = LabToHslL(lab[0]);
  if (ch < 1e-9 || l <= 0.0 || l >= 1.0) return {0.0, 0.0, l};
  const double h = std::fmod(
      std::atan2(lab[2], lab[1]) * 180.0 / std::numbers::pi + 360.0, 360.0);
  const Vec3 st = ChromaStops(lab[0], lab[1] / ch, lab[2] / ch);
  double sat = 0.0;
  if (ch < st[1]) {
    const double k1 = 0.8 * st[0];
    sat = 0.8 * (ch / (k1 + (1.0 - k1 / st[1]) * ch));
  } else {
    const double k1 = (0.2 * st[1] * st[1] * 1.25 * 1.25) / st[0];
    const double off = ch - st[1];
    sat = 0.8 + 0.2 * (off / (k1 + (1.0 - k1 / (st[2] - st[1])) * off));
  }
  return {h, std::clamp(sat, 0.0, 1.0), l};
}

double WcagContrast(RgbColor a, RgbColor b) {
  auto lum = [](RgbColor c) {
    return 0.2126 * SrgbToLin(c.r / 255.0) + 0.7152 * SrgbToLin(c.g / 255.0) +
           0.0722 * SrgbToLin(c.b / 255.0);
  };
  const double la = lum(a), lb = lum(b);
  return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
}

int HexDigit(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

std::optional<std::uint8_t> ParseOscHex(std::string_view ch) {
  if (ch.empty() || ch.size() > 4) return std::nullopt;
  unsigned long val = 0, max = 1;
  for (const char c : ch) {
    const int d = HexDigit(c);
    if (d < 0) return std::nullopt;
    val = (val << 4) | static_cast<unsigned long>(d);
    max <<= 4;
  }
  return static_cast<std::uint8_t>(std::lround(
      (static_cast<double>(val) / static_cast<double>(max - 1)) * 255));
}

// Single unified SSOT table: token metadata + pre-evaluated dark & light hex.
constexpr std::uint8_t kFg = 0;
constexpr std::uint8_t kBg = 1;
constexpr std::uint8_t kNeut = 2;
constexpr std::uint8_t kBgNeut = 3;

struct TokenSpec {
  std::string_view name;
  std::uint8_t flags;
  std::uint8_t slot;
  std::uint32_t dark;
  std::uint32_t light;
  int fallback{-1};

  constexpr bool is_bg() const noexcept { return (flags & kBg) != 0; }
  constexpr bool is_neutral() const noexcept { return (flags & kNeut) != 0; }
};

constexpr RgbColor HexRgb(std::uint32_t h) noexcept {
  return {static_cast<std::uint8_t>((h >> 16) & 0xFFU),
          static_cast<std::uint8_t>((h >> 8) & 0xFFU),
          static_cast<std::uint8_t>(h & 0xFFU)};
}

constexpr std::array<TokenSpec, kTokenCount> kTokens = {{
    {"accent", kFg, 5, 0xA798D7, 0x7459B4},
    {"border", kFg, 4, 0x5FA8CC, 0x3D8EB3},
    {"border_accent", kFg, 5, 0xA08ED5, 0x8A72CB},
    {"border_muted", kNeut, 8, 0x768186, 0x9AA2A7},
    {"success", kFg, 2, 0x68B78D, 0x337E58},
    {"error", kFg, 1, 0xEA7F81, 0xC8253D},
    {"warning", kFg, 3, 0xCD9A22, 0x8F6802},
    {"muted", kNeut, 8, 0x9DA5A9, 0x677176},
    {"dim", kNeut, 8, 0x7E888E, 0x879095},
    {"text", kNeut, 8, 0xDEE0E1, 0x3B3F41},
    {"thinking_text", kNeut, 8, 0x96A0A4, 0x7C868C},
    {"scrollbar_track", kNeut, 8, 0x484E52, 0xE1E3E4, 7},
    {"scrollbar_thumb", kNeut, 8, 0x97A0A5, 0x96A0A4, 9},
    {"selected_bg", kBg, 4, 0x213B49, 0xDFE7EC},
    {"search_match_bg", kBg, 3, 0x4E2F1B, 0xEDE3DD, 13},
    {"search_match_text", kNeut, 8, 0x9DA5A9, 0x677176, 9},
    {"user_message_bg", kBg, 4, 0x213B49, 0xDFE7EC},
    {"user_message_text", kNeut, 8, 0xDEE0E1, 0x3B3F41},
    {"custom_message_bg", kBg, 5, 0x3A3055, 0xE6E4EE},
    {"custom_message_text", kNeut, 8, 0x9DA5A9, 0x677176},
    {"custom_message_label", kFg, 5, 0xA798D7, 0x7459B4},
    {"tool_pending_bg", kBgNeut, 8, 0x34383A, 0xE4E5E6},
    {"tool_success_bg", kBg, 2, 0x254131, 0xDEE9E1},
    {"tool_error_bg", kBg, 1, 0x5B282A, 0xEEE2E1},
    {"tool_title", kNeut, 8, 0xDEE0E1, 0x3B3F41},
    {"tool_output", kNeut, 8, 0x9DA5A9, 0x677176},
    {"md_heading", kFg, 3, 0xCD9A22, 0x8F6802},
    {"md_link", kFg, 4, 0x69ADD0, 0x2F7899},
    {"md_link_url", kNeut, 8, 0x9DA5A9, 0x677176},
    {"md_code", kFg, 5, 0xA798D7, 0x7459B4},
    {"md_code_block", kFg, 2, 0x68B78D, 0x337E58},
    {"md_code_block_border", kNeut, 8, 0x9DA5A9, 0x677176},
    {"md_quote", kNeut, 8, 0x9DA5A9, 0x677176},
    {"md_quote_border", kNeut, 8, 0x9DA5A9, 0x677176},
    {"md_hr", kNeut, 8, 0x9DA5A9, 0x677176},
    {"md_list_bullet", kFg, 5, 0xA798D7, 0x7459B4},
    {"tool_diff_added", kFg, 2, 0x68B78D, 0x337E58},
    {"tool_diff_removed", kFg, 1, 0xEA7F81, 0xC8253D},
    {"tool_diff_context", kNeut, 8, 0x9DA5A9, 0x677176},
    {"syntax_comment", kNeut, 8, 0x9DA5A9, 0x677176},
    {"syntax_keyword", kFg, 4, 0x69ADD0, 0x2F7899},
    {"syntax_function", kFg, 3, 0xCD9A22, 0x8F6802},
    {"syntax_variable", kFg, 6, 0x5DB3BA, 0x287A81},
    {"syntax_string", kFg, 2, 0xDE8D5A, 0xA45417},
    {"syntax_number", kFg, 5, 0x68B78D, 0x337E58},
    {"syntax_type", kFg, 5, 0xA798D7, 0x7459B4},
    {"syntax_operator", kNeut, 8, 0x9DA5A9, 0x677176},
    {"syntax_punctuation", kNeut, 8, 0x9DA5A9, 0x677176},
    {"thinking_off", kNeut, 8, 0x6C767B, 0xC2C8CA},
    {"thinking_minimal", kFg, 4, 0x68808D, 0xB5C4CB},
    {"thinking_low", kFg, 4, 0x5489A4, 0x9FC2D5},
    {"thinking_medium", kFg, 6, 0x6185CC, 0xA2B7E0},
    {"thinking_high", kFg, 5, 0x9776E5, 0xB5A5E8},
    {"thinking_xhigh", kFg, 13, 0xDE54C1, 0xE585CD},
    {"thinking_max", kFg, 1, 0xFE5462, 0xFE7479, 53},
    {"bash_mode", kFg, 2, 0x5EB286, 0x40976C},
}};

static_assert(kTokens[static_cast<std::size_t>(ThemeToken::kMuted)].name ==
                  "muted" &&
              static_cast<std::size_t>(ThemeToken::kMuted) == 7);
static_assert(kTokens[static_cast<std::size_t>(ThemeToken::kText)].name ==
                  "text" &&
              static_cast<std::size_t>(ThemeToken::kText) == 9);
static_assert(kTokens[static_cast<std::size_t>(ThemeToken::kSelectedBg)].name ==
                  "selected_bg" &&
              static_cast<std::size_t>(ThemeToken::kSelectedBg) == 13);
static_assert(kTokens[static_cast<std::size_t>(ThemeToken::kThinkingXhigh)]
                      .name == "thinking_xhigh" &&
              static_cast<std::size_t>(ThemeToken::kThinkingXhigh) == 53);
static_assert(kTokens[static_cast<std::size_t>(ThemeToken::kBashMode)].name ==
                  "bash_mode" &&
              static_cast<std::size_t>(ThemeToken::kBashMode) == 55);

bool IsBodyText(ThemeToken tok) noexcept {
  return tok == ThemeToken::kText || tok == ThemeToken::kUserMessageText ||
         tok == ThemeToken::kToolTitle;
}

std::optional<ThemeColorEntry> ResolveColorView(pike::json::View val,
                                                pike::json::View vars,
                                                int depth = 0) {
  if (depth > 8 || !val) return std::nullopt;
  if (const auto d = val.AsDouble()) {
    return (std::isfinite(*d) && *d >= 0.0 && *d <= 255.0 &&
            std::floor(*d) == *d)
               ? std::optional{ThemeColorEntry{ThemeColorEntry::Kind::kAnsi256,
                                               {},
                                               static_cast<std::uint8_t>(*d)}}
               : std::nullopt;
  }
  const auto raw = val.AsString();
  if (!raw) return std::nullopt;
  const auto str = pike::TrimAscii(*raw);
  if (str.empty()) return ThemeColorEntry{ThemeColorEntry::Kind::kDefault};
  if (vars.IsObject()) {
    auto vv = vars.Find(str);
    if (!vv && str.size() > 1 && str.front() == '$')
      vv = vars.Find(str.substr(1));
    if (vv) return ResolveColorView(vv, vars, depth + 1);
  }
  if (const auto rgb = ParseColorString(str)) {
    return ThemeColorEntry{ThemeColorEntry::Kind::kRgb, *rgb};
  }
  return std::nullopt;
}

double TargetLightness(ThemeToken tok, ThemeAppearance app,
                       double bg_l) noexcept {
  const bool dark = app == ThemeAppearance::kDark;
  if (kTokens[static_cast<std::size_t>(tok)].is_bg()) {
    return dark ? std::clamp(bg_l + 0.08, 0.14, 0.35)
                : std::clamp(bg_l - 0.07, 0.72, 0.94);
  }
  if (tok == ThemeToken::kScrollbarTrack) {
    return dark ? std::clamp(bg_l + 0.16, 0.24, 0.48)
                : std::clamp(bg_l - 0.08, 0.70, 0.92);
  }
  if (tok == ThemeToken::kDim || tok == ThemeToken::kBorderMuted) {
    return dark ? std::clamp(bg_l + 0.36, 0.48, 0.70)
                : std::clamp(bg_l - 0.35, 0.35, 0.62);
  }
  if (IsBodyText(tok)) return dark ? 0.89 : 0.24;
  return dark ? 0.69 : 0.46;
}

bool ParseThreeArgs(std::string_view body, std::array<double, 3>& v,
                    std::array<bool, 3>& pct) noexcept {
  std::size_t count = 0;
  for (std::size_t pos = 0; pos < body.size();) {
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
    if (count >= 3) return false;
    auto tok = body.substr(pos, end - pos);
    pct[count] = false;
    if (tok.ends_with('%')) {
      pct[count] = true;
      tok.remove_suffix(1);
    } else if (tok.ends_with("deg")) {
      tok.remove_suffix(3);
    }
    if (tok.empty()) return false;
    const auto [ptr, ec] =
        std::from_chars(tok.data(), tok.data() + tok.size(), v[count]);
    if (ec != std::errc{} || ptr != tok.data() + tok.size() ||
        !std::isfinite(v[count])) {
      return false;
    }
    ++count;
    pos = end;
  }
  return count == 3;
}

std::string_view FormatSgrToBuf(std::array<char, 32>& buf,
                                const ThemeColorEntry& e, bool tc,
                                bool is_bg) noexcept {
  if (e.kind == ThemeColorEntry::Kind::kDefault) {
    return (!is_bg && e.dim) ? std::string_view{"\x1b[2m"} : std::string_view{};
  }
  char* p = buf.data();
  const char* pre = is_bg ? "\x1b[48;" : "\x1b[38;";
  for (int i = 0; i < 5; ++i) *p++ = pre[i];
  auto push = [&](std::uint8_t v) noexcept {
    p = std::to_chars(p, buf.data() + buf.size(), v).ptr;
  };
  if (e.kind == ThemeColorEntry::Kind::kAnsi256 || !tc) {
    *p++ = '5';
    *p++ = ';';
    push(e.kind == ThemeColorEntry::Kind::kAnsi256 ? e.index
                                                   : RgbToAnsi256(e.rgb));
  } else {
    *p++ = '2';
    *p++ = ';';
    push(e.rgb.r);
    *p++ = ';';
    push(e.rgb.g);
    *p++ = ';';
    push(e.rgb.b);
  }
  *p++ = 'm';
  return {buf.data(), static_cast<std::size_t>(p - buf.data())};
}

std::string WrapSgr(std::string_view open, std::string_view text,
                    std::string_view close) {
  std::string out;
  out.reserve(open.size() + text.size() + close.size());
  out.append(open).append(text).append(close);
  return out;
}

}  // namespace

ThemeAppearance DetectTerminalAppearance(RgbColor bg,
                                         std::optional<RgbColor> fg) {
  const double wc = WcagContrast({255, 255, 255}, bg);
  const double bc = WcagContrast({0, 0, 0}, bg);
  if (fg) {
    const double fl = RgbToOklab(*fg)[0], bl = RgbToOklab(bg)[0];
    if (std::abs(fl - bl) > 0.05) {
      const auto app =
          fl > bl ? ThemeAppearance::kDark : ThemeAppearance::kLight;
      if ((app == ThemeAppearance::kDark ? wc : bc) >= 4.5) return app;
    }
  }
  return wc >= bc ? ThemeAppearance::kDark : ThemeAppearance::kLight;
}

std::string TerminalColorQuerySequence(bool include_da_sentinel) {
  std::string q = "\x1b]10;?\x07\x1b]11;?\x07";
  for (int i = 0; i < 16; ++i) q += "\x1b]4;" + std::to_string(i) + ";?\x07";
  if (include_da_sentinel) q += "\x1b[c";
  return q;
}

std::optional<OscColorReply> ParseOscColorResponse(std::string_view seq) {
  if (!seq.starts_with("\x1b]")) return std::nullopt;
  if (seq.ends_with("\x07"))
    seq.remove_suffix(1);
  else if (seq.ends_with("\x1b\\"))
    seq.remove_suffix(2);
  else
    return std::nullopt;
  seq.remove_prefix(2);
  int target = 0;
  std::string_view cp;
  if (seq.starts_with("10;")) {
    target = -1;
    cp = seq.substr(3);
  } else if (seq.starts_with("11;")) {
    target = -2;
    cp = seq.substr(3);
  } else if (seq.starts_with("4;")) {
    const auto semi = seq.find(';', 2);
    const auto idx = semi == std::string_view::npos
                         ? std::nullopt
                         : ParseIntExact<int>(seq.substr(2, semi - 2));
    if (!idx || *idx < 0 || *idx > 255) return std::nullopt;
    target = *idx;
    cp = seq.substr(semi + 1);
  } else {
    return std::nullopt;
  }
  OscColorReply reply{target, std::nullopt};
  cp = pike::TrimAscii(cp);
  if (cp.starts_with('#')) {
    const auto hex = cp.substr(1);
    if (hex.size() == 6) {
      reply.rgb = ParseColorString(cp);
    } else if (hex.size() == 12) {
      const auto r = ParseOscHex(hex.substr(0, 4)),
                 g = ParseOscHex(hex.substr(4, 4)),
                 b = ParseOscHex(hex.substr(8, 4));
      if (r && g && b) reply.rgb = {*r, *g, *b};
    }
    return reply;
  }
  if (cp.starts_with("rgb:") || cp.starts_with("RGB:"))
    cp.remove_prefix(4);
  else if (cp.starts_with("rgba:") || cp.starts_with("RGBA:"))
    cp.remove_prefix(5);
  const auto s1 = cp.find('/');
  const auto s2 = s1 != std::string_view::npos ? cp.find('/', s1 + 1)
                                               : std::string_view::npos;
  if (s2 == std::string_view::npos) return reply;
  const auto s3 = cp.find('/', s2 + 1);
  const auto r = ParseOscHex(cp.substr(0, s1)),
             g = ParseOscHex(cp.substr(s1 + 1, s2 - s1 - 1)),
             b = ParseOscHex(s3 == std::string_view::npos
                                 ? cp.substr(s2 + 1)
                                 : cp.substr(s2 + 1, s3 - s2 - 1));
  if (r && g && b) reply.rgb = {*r, *g, *b};
  return reply;
}

RgbColor OkhslToRgb(double hue, double sat, double lightness) {
  const double l = HslToLabL(std::clamp(lightness, 0.0, 1.0));
  Vec3 lab = {l, 0.0, 0.0};
  if (l > 0.0 && l < 1.0 && sat > 0.0) {
    const double ang = 2.0 * std::numbers::pi *
                       std::fmod(std::fmod(hue, 360.0) + 360.0, 360.0) / 360.0;
    const double a = std::cos(ang), b = std::sin(ang);
    const Vec3 st = ChromaStops(l, a, b);
    double ch = 0.0;
    if (sat < 0.8) {
      const double t = 1.25 * sat, k1 = 0.8 * st[0];
      ch = (t * k1) / (1.0 - (1.0 - k1 / st[1]) * t);
    } else {
      const double t = 5.0 * (sat - 0.8);
      const double k1 = (0.2 * st[1] * st[1] * 1.25 * 1.25) / st[0];
      ch = st[1] + (t * k1) / (1.0 - (1.0 - k1 / (st[2] - st[1])) * t);
    }
    lab = {l, ch * a, ch * b};
  }
  return LinToRgb(OklabToLin(lab));
}

std::optional<RgbColor> ParseColorString(std::string_view spec) {
  spec = pike::TrimAscii(spec);
  if (spec.empty()) return std::nullopt;
  if (spec.front() == '#') {
    const auto h = spec.substr(1);
    if (h.size() == 3) {
      const int r = HexDigit(h[0]), g = HexDigit(h[1]), b = HexDigit(h[2]);
      if (r < 0 || g < 0 || b < 0) return std::nullopt;
      return RgbColor{static_cast<std::uint8_t>(r * 17),
                      static_cast<std::uint8_t>(g * 17),
                      static_cast<std::uint8_t>(b * 17)};
    }
    if (h.size() == 6) {
      std::array<int, 6> d{};
      for (std::size_t i = 0; i < 6; ++i) {
        d[i] = HexDigit(h[i]);
        if (d[i] < 0) return std::nullopt;
      }
      return RgbColor{static_cast<std::uint8_t>((d[0] << 4) | d[1]),
                      static_cast<std::uint8_t>((d[2] << 4) | d[3]),
                      static_cast<std::uint8_t>((d[4] << 4) | d[5])};
    }
    return std::nullopt;
  }
  if ((spec.starts_with("okhsl(") || spec.starts_with("oklch(")) &&
      spec.ends_with(')')) {
    std::array<double, 3> v{};
    std::array<bool, 3> p{};
    if (!ParseThreeArgs(spec.substr(6, spec.size() - 7), v, p)) {
      return std::nullopt;
    }
    if (spec[2] == 'h') {
      return OkhslToRgb(v[0], p[1] ? v[1] / 100.0 : v[1],
                        p[2] ? v[2] / 100.0 : v[2]);
    }
    const double rad = v[2] * std::numbers::pi / 180.0;
    const double ch = p[1] ? (v[1] / 100.0) * 0.4 : v[1];
    return LinToRgb(OklabToLin(
        {p[0] ? v[0] / 100.0 : v[0], ch * std::cos(rad), ch * std::sin(rad)}));
  }
  return std::nullopt;
}

std::uint8_t RgbToAnsi256(RgbColor c) {
  static constexpr std::array<std::uint8_t, 6> kCube = {0,   95,  135,
                                                        175, 215, 255};
  auto near = [](std::uint8_t v) {
    std::size_t best = 0;
    int bd = 999;
    for (std::size_t i = 0; i < 6; ++i) {
      if (const int d = std::abs(int{v} - int{kCube[i]}); d < bd) {
        bd = d;
        best = i;
      }
    }
    return best;
  };
  const std::size_t ri = near(c.r), gi = near(c.g), bi = near(c.b);
  auto sq = [&](int r, int g, int b) {
    return (int{c.r} - r) * (int{c.r} - r) + (int{c.g} - g) * (int{c.g} - g) +
           (int{c.b} - b) * (int{c.b} - b);
  };
  const int gs =
      std::clamp(((int{c.r} + int{c.g} + int{c.b}) / 3 - 8) / 10, 0, 23);
  const int gv = 8 + gs * 10;
  return static_cast<std::uint8_t>(
      sq(gv, gv, gv) < sq(kCube[ri], kCube[gi], kCube[bi])
          ? (232 + gs)
          : (16 + 36 * static_cast<int>(ri) + 6 * static_cast<int>(gi) +
             static_cast<int>(bi)));
}

Theme Theme::Dark(bool true_color) {
  Theme t;
  t.name_ = "dark";
  t.appearance_ = ThemeAppearance::kDark;
  t.true_color_ = true_color;
  for (std::size_t i = 0; i < kTokenCount; ++i) {
    t.colors_[i] = {ThemeColorEntry::Kind::kRgb, HexRgb(kTokens[i].dark)};
  }
  return t;
}

Theme Theme::Light(bool true_color) {
  Theme t;
  t.name_ = "light";
  t.appearance_ = ThemeAppearance::kLight;
  t.true_color_ = true_color;
  for (std::size_t i = 0; i < kTokenCount; ++i) {
    t.colors_[i] = {ThemeColorEntry::Kind::kRgb, HexRgb(kTokens[i].light)};
  }
  return t;
}

Theme Theme::System(const TerminalColors& colors, bool true_color,
                    std::optional<ThemeAppearance> hint) {
  Theme t;
  t.name_ = "system";
  t.true_color_ = true_color;
  if (!colors.background) {
    t.appearance_ = hint.value_or(ThemeAppearance::kDark);
    for (std::size_t i = 0; i < kTokenCount; ++i) {
      const auto& m = kTokens[i];
      const auto tok = static_cast<ThemeToken>(i);
      if (m.is_bg()) {
        t.colors_[i] = {ThemeColorEntry::Kind::kDefault};
      } else if (m.is_neutral()) {
        t.colors_[i] = {.kind = ThemeColorEntry::Kind::kDefault,
                        .dim = !IsBodyText(tok)};
      } else {
        t.colors_[i] = {.kind = ThemeColorEntry::Kind::kAnsi256,
                        .index = m.slot};
      }
    }
    return t;
  }
  const RgbColor bg = *colors.background;
  t.appearance_ = DetectTerminalAppearance(bg, colors.foreground);
  const double bg_l = RgbToOklab(bg)[0];
  const bool has_pal = colors.palette.size() >= 16;
  const bool is_dark = t.appearance_ == ThemeAppearance::kDark;
  auto bell = [](double l) {
    auto g = [](double x) {
      return std::exp(-((x - 0.5) * (x - 0.5)) / (2.0 * 0.25 * 0.25));
    };
    return (g(l) - g(0.0)) / (1.0 - g(0.0));
  };
  for (std::size_t i = 0; i < kTokenCount; ++i) {
    const auto& m = kTokens[i];
    const auto tok = static_cast<ThemeToken>(i);
    if (IsBodyText(tok) && colors.foreground &&
        WcagContrast(*colors.foreground, bg) >= 4.5) {
      t.colors_[i] = {ThemeColorEntry::Kind::kDefault};
      continue;
    }
    const double tl = LabToHslL(TargetLightness(tok, t.appearance_, bg_l));
    if (has_pal && !m.is_neutral()) {
      const Okhsl s = RgbToOkhsl(colors.palette[m.slot]);
      t.colors_[i] = {
          ThemeColorEntry::Kind::kRgb,
          OkhslToRgb(
              s.h, std::clamp(s.s * (0.35 + 0.65 * bell(tl)), 0.08, 0.95), tl)};
    } else {
      const Okhsl s = RgbToOkhsl(HexRgb(is_dark ? m.dark : m.light));
      t.colors_[i] = {ThemeColorEntry::Kind::kRgb, OkhslToRgb(s.h, s.s, tl)};
    }
  }
  return t;
}

namespace {
[[nodiscard]] std::string ColorEntryToHex(const ThemeColorEntry& entry);
}

pike::Result<Theme> Theme::LoadFromJsonString(
    std::string_view json_text, std::string_view label, bool true_color,
    std::vector<std::string>* warnings) {
  auto warn = [&](std::string msg) {
    if (warnings) warnings->push_back(std::move(msg));
  };
  auto doc = pike::json::ParseDoc(json_text);
  if (!doc || !doc->Root().IsObject()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "invalid theme JSON in " + std::string{label});
  }
  const auto root = doc->Root();
  std::string name{label};
  if (const auto nv = root.Find("name"); nv) {
    if (const auto s = nv.AsString(); !s) {
      warn("invalid value for theme key 'name' in " + std::string{label} +
           ": expected string");
    } else if (!s->empty()) {
      name.assign(*s);
    }
  }
  const auto cv = root.Find("colors");
  if (!cv || !cv.IsObject()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "theme \"" + name + "\" missing colors object");
  }
  constexpr std::array<std::string_view, 6> kTopKeys = {
      "$schema", "name", "appearance", "vars", "colors", "export"};
  for (auto it = root.ObjectIter(); it.Next();) {
    if (std::find(kTopKeys.begin(), kTopKeys.end(), it.Key()) ==
        kTopKeys.end()) {
      warn("unknown theme key '" + std::string{it.Key()} + "' in " +
           std::string{label} + " (check spelling)");
    }
  }
  for (auto it = cv.ObjectIter(); it.Next();) {
    if (std::none_of(kTokens.begin(), kTokens.end(),
                     [&](const auto& m) { return m.name == it.Key(); })) {
      warn("unknown theme colors token '" + std::string{it.Key()} +
           "' in theme \"" + name + "\" (check spelling)");
    }
  }
  if (name != label && name.find('/') != std::string::npos) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "invalid theme name containing '/' in " + std::string{label});
  }
  Theme t;
  t.true_color_ = true_color;
  t.name_ = name;
  if (const auto av = root.Find("appearance"); av) {
    if (const auto a = av.AsString(); !a) {
      warn("invalid value for theme key 'appearance' in theme \"" + name +
           "\": expected 'dark' or 'light'");
    } else if (*a == "light") {
      t.appearance_ = ThemeAppearance::kLight;
    } else if (*a == "dark") {
      t.appearance_ = ThemeAppearance::kDark;
    } else {
      warn("invalid theme appearance '" + std::string{*a} + "' in theme \"" +
           name + "\"; expected 'dark' or 'light'");
    }
  }
  pike::json::View vars;
  if (const auto vv = root.Find("vars"); vv) {
    if (!vv.IsObject()) {
      warn("invalid value for theme key 'vars' in theme \"" + name +
           "\": expected object");
    } else {
      vars = vv;
      for (auto it = vars.ObjectIter(); it.Next();) {
        if (!it.Value().IsString() && !it.Value().IsNumber()) {
          warn("invalid value for theme var '" + std::string{it.Key()} +
               "' in theme \"" + name +
               "\": expected color string or ANSI-256 index");
        }
      }
    }
  }
  std::array<bool, kTokenCount> resolved{};
  for (std::size_t i = 0; i < kTokenCount; ++i) {
    const auto tv = cv.Find(kTokens[i].name);
    if (!tv) continue;
    const auto e = ResolveColorView(tv, vars);
    if (!e) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "invalid color for token \"" +
                            std::string{kTokens[i].name} + "\" in theme \"" +
                            t.name_ + "\"");
    }
    t.colors_[i] = *e;
    resolved[i] = true;
  }
  const bool light = t.appearance_ == ThemeAppearance::kLight;
  for (std::size_t i = 0; i < kTokenCount; ++i) {
    if (resolved[i]) continue;
    const int fb = kTokens[i].fallback;
    if (fb >= 0 && resolved[static_cast<std::size_t>(fb)]) {
      t.colors_[i] = t.colors_[static_cast<std::size_t>(fb)];
    } else {
      t.colors_[i] = {ThemeColorEntry::Kind::kRgb,
                      HexRgb(light ? kTokens[i].light : kTokens[i].dark)};
    }
  }
  if (const auto ev = root.Find("export"); ev.IsObject()) {
    auto read_export_bg =
        [&](std::string_view key) -> std::optional<std::string> {
      const auto val = ev.Find(key);
      if (!val) return std::nullopt;
      const auto entry = ResolveColorView(val, vars);
      if (!entry) {
        warn("invalid theme export color '" + std::string{key} +
             "' in theme \"" + name + "\"");
        return std::nullopt;
      }
      return ColorEntryToHex(*entry);
    };
    t.export_page_bg_ = read_export_bg("pageBg");
    t.export_card_bg_ = read_export_bg("cardBg");
    t.export_info_bg_ = read_export_bg("infoBg");
  }
  return t;
}

namespace {
std::optional<RgbColor> Ansi256ToRgb(std::uint8_t idx) noexcept {
  static constexpr std::array<RgbColor, 16> kBase = {{
      {0, 0, 0},
      {128, 0, 0},
      {0, 128, 0},
      {128, 128, 0},
      {0, 0, 128},
      {128, 0, 128},
      {0, 128, 128},
      {192, 192, 192},
      {128, 128, 128},
      {255, 0, 0},
      {0, 255, 0},
      {255, 255, 0},
      {0, 0, 255},
      {255, 0, 255},
      {0, 255, 255},
      {255, 255, 255},
  }};
  if (idx < 16) return kBase[idx];
  static constexpr std::array<std::uint8_t, 6> kCube = {0,   95,  135,
                                                        175, 215, 255};
  if (idx < 232) {
    const std::size_t v = static_cast<std::size_t>(idx - 16);
    return RgbColor{kCube[(v / 36) % 6], kCube[(v / 6) % 6], kCube[v % 6]};
  }
  const std::uint8_t g = static_cast<std::uint8_t>(8 + (idx - 232) * 10);
  return RgbColor{g, g, g};
}

std::string ColorEntryToHex(const ThemeColorEntry& entry) {
  RgbColor rgb = entry.rgb;
  if (entry.kind == ThemeColorEntry::Kind::kAnsi256) {
    rgb = Ansi256ToRgb(entry.index).value_or(RgbColor{});
  } else if (entry.kind == ThemeColorEntry::Kind::kDefault) {
    rgb = RgbColor{212, 212, 212};
  }
  std::array<char, 8> buf{};
  std::snprintf(buf.data(), buf.size(), "#%02x%02x%02x", rgb.r, rgb.g, rgb.b);
  return std::string{buf.data()};
}

}  // namespace

pike::session::ExportSessionTheme Theme::ExportTheme() const {
  pike::session::ExportSessionTheme out;
  for (std::size_t i = 0; i < kTokenCount; ++i) {
    out.colors.emplace(std::string{kTokens[i].name},
                       ColorEntryToHex(colors_[i]));
  }
  out.page_bg = export_page_bg_;
  out.card_bg = export_card_bg_;
  out.info_bg = export_info_bg_;
  return out;
}

pike::Result<Theme> Theme::LoadFromFile(std::string_view path, bool true_color,
                                        std::vector<std::string>* warnings) {
  const std::string owned{path};
  auto content = pike::ReadFileToString(owned);
  if (!content) {
    const bool nf = content.error().code == pike::ErrorCode::kNotFound;
    return pike::Fail(
        nf ? pike::ErrorCode::kNotFound : pike::ErrorCode::kIoError,
        (nf ? "cannot open theme file: " : "failed reading theme file: ") +
            owned);
  }
  return LoadFromJsonString(pike::StripUtf8BomView(*content), path, true_color,
                            warnings);
}

Theme Theme::Resolve(
    std::string_view selector,
    const std::vector<pike::config::ThemeResource>& available_themes,
    const TerminalColors& terminal_colors, bool true_color,
    std::string* diag_out, std::optional<ThemeAppearance> hint,
    std::string* resolved_file_path_out) {
  if (resolved_file_path_out) resolved_file_path_out->clear();
  auto target = pike::TrimAscii(selector);
  if (target.empty()) target = "system";
  if (const auto sl = target.find('/'); sl != std::string_view::npos) {
    const auto app = terminal_colors.background
                         ? DetectTerminalAppearance(*terminal_colors.background,
                                                    terminal_colors.foreground)
                         : hint.value_or(ThemeAppearance::kDark);
    target =
        pike::TrimAscii(app == ThemeAppearance::kLight ? target.substr(0, sl)
                                                       : target.substr(sl + 1));
  }
  if (target == "system") return System(terminal_colors, true_color, hint);
  if (target == "dark") return Dark(true_color);
  if (target == "light") return Light(true_color);
  for (const auto& rt : available_themes) {
    if (rt.name != target) continue;
    if (resolved_file_path_out) *resolved_file_path_out = rt.file_path;
    std::vector<std::string> w;
    if (auto loaded = LoadFromFile(rt.file_path, true_color, &w)) {
      if (diag_out && !w.empty()) *diag_out = JoinStrings(w, "; ");
      return std::move(*loaded);
    } else {
      if (diag_out) *diag_out = loaded.error().message;
      return System(terminal_colors, true_color, hint);
    }
  }
  if (diag_out) {
    *diag_out =
        "unknown theme \"" + std::string{target} + "\"; falling back to system";
  }
  return System(terminal_colors, true_color, hint);
}

std::string_view Theme::FormatFgSgr(ThemeToken tok,
                                    std::array<char, 32>& buf) const noexcept {
  return FormatSgrToBuf(buf, colors_[static_cast<std::size_t>(tok)],
                        true_color_, false);
}
std::string Theme::FgSgr(ThemeToken tok) const {
  std::array<char, 32> buf{};
  return std::string{FormatSgrToBuf(buf, colors_[static_cast<std::size_t>(tok)],
                                    true_color_, false)};
}
std::string Theme::BgSgr(ThemeToken tok) const {
  std::array<char, 32> buf{};
  return std::string{FormatSgrToBuf(buf, colors_[static_cast<std::size_t>(tok)],
                                    true_color_, true)};
}
std::string Theme::Fg(ThemeToken tok, std::string_view text) const {
  std::array<char, 32> buf{};
  const auto sgr = FormatSgrToBuf(buf, colors_[static_cast<std::size_t>(tok)],
                                  true_color_, false);
  return sgr.empty() ? std::string{text} : WrapSgr(sgr, text, "\x1b[0m");
}
std::string Theme::Bg(ThemeToken tok, std::string_view text) const {
  std::array<char, 32> buf{};
  const auto sgr = FormatSgrToBuf(buf, colors_[static_cast<std::size_t>(tok)],
                                  true_color_, true);
  return sgr.empty() ? std::string{text} : WrapSgr(sgr, text, "\x1b[0m");
}
std::string Theme::Bold(std::string_view t) const {
  return WrapSgr("\x1b[1m", t, "\x1b[22m");
}
std::string Theme::Dim(std::string_view t) const {
  return WrapSgr("\x1b[2m", t, "\x1b[22m");
}
std::string Theme::Italic(std::string_view t) const {
  return WrapSgr("\x1b[3m", t, "\x1b[23m");
}
std::string Theme::Underline(std::string_view t) const {
  return WrapSgr("\x1b[4m", t, "\x1b[24m");
}
std::string Theme::Strikethrough(std::string_view t) const {
  return WrapSgr("\x1b[9m", t, "\x1b[29m");
}
std::string Theme::Inverse(std::string_view t) const {
  return WrapSgr("\x1b[7m", t, "\x1b[27m");
}

ThemeToken Theme::ThinkingBorderToken(std::string_view lvl) const noexcept {
  constexpr std::array<std::pair<std::string_view, ThemeToken>, 6> kLvls = {{
      {"minimal", ThemeToken::kThinkingMinimal},
      {"low", ThemeToken::kThinkingLow},
      {"medium", ThemeToken::kThinkingMedium},
      {"high", ThemeToken::kThinkingHigh},
      {"xhigh", ThemeToken::kThinkingXhigh},
      {"max", ThemeToken::kThinkingMax},
  }};
  for (const auto& [name, tok] : kLvls) {
    if (name == lvl) return tok;
  }
  return ThemeToken::kThinkingOff;
}

ThemeFileWatcher::ThemeFileWatcher(pike::EventLoop& loop)
    : loop_(loop), debounce_timer_(loop) {}

void ThemeFileWatcher::Stop() noexcept {
  lifetime_.Invalidate();
  (void)debounce_timer_.Cancel();
  ClearWatch();
  watched_path_.clear();
  target_filename_.clear();
  on_change_ = {};
}

void ThemeFileWatcher::ClearWatch() noexcept {
  if (!inotify_fd_.Valid()) return;
  if (dir_wd_ >= 0) {
    (void)::inotify_rm_watch(inotify_fd_.Get(), std::exchange(dir_wd_, -1));
  }
  (void)loop_.RemoveFd(inotify_fd_.Get());
  (void)inotify_fd_.Close();
}

void ThemeFileWatcher::Watch(std::string_view file_path,
                             ChangeCallback on_change) {
  if (file_path.empty()) {
    Stop();
    return;
  }
  if (watched_path_ == file_path && inotify_fd_.Valid() && dir_wd_ >= 0) {
    on_change_ = std::move(on_change);
    return;
  }
  Stop();
  const std::filesystem::path p{file_path};
  const std::string dir = p.parent_path().string();
  const std::string fname = p.filename().string();
  if (dir.empty() || fname.empty()) return;

  inotify_fd_.Reset(::inotify_init1(IN_NONBLOCK | IN_CLOEXEC));
  if (!inotify_fd_) return;
  constexpr std::uint32_t kMask = IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE |
                                  IN_DELETE | IN_MODIFY | IN_ATTRIB;
  dir_wd_ = ::inotify_add_watch(inotify_fd_.Get(), dir.c_str(), kMask);
  if (dir_wd_ < 0) {
    (void)inotify_fd_.Close();
    return;
  }
  lifetime_.Reset(this);
  watched_path_ = std::string{file_path};
  target_filename_ = fname;
  on_change_ = std::move(on_change);
  if (!loop_.RegisterFd(inotify_fd_.Get(), EPOLLIN,
                        [w = lifetime_.Weak()](std::uint32_t) {
                          if (auto* self = w.Get()) self->OnInotifyReadable();
                        })) {
    Stop();
  }
}

void ThemeFileWatcher::OnInotifyReadable() {
  if (!inotify_fd_.Valid()) return;
  bool relevant = false;
  alignas(struct inotify_event) std::array<char, 4096> buf{};
  for (;;) {
    const ssize_t n = ::read(inotify_fd_.Get(), buf.data(), buf.size());
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (n == 0) break;
    for (ssize_t off = 0;
         off + static_cast<ssize_t>(sizeof(struct inotify_event)) <= n;) {
      struct inotify_event ev{};
      std::memcpy(&ev, buf.data() + off, sizeof(ev));
      std::string_view name;
      if (ev.len > 0 && off + static_cast<ssize_t>(sizeof(ev) + ev.len) <= n) {
        const char* raw = buf.data() + off + sizeof(ev);
        const char* nul =
            static_cast<const char*>(std::memchr(raw, '\0', ev.len));
        name = {raw, nul ? static_cast<std::size_t>(nul - raw) : ev.len};
      }
      if ((ev.mask & IN_Q_OVERFLOW) != 0 ||
          (dir_wd_ >= 0 && ev.wd == dir_wd_ &&
           (name.empty() || name == target_filename_ ||
            (ev.mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF)) != 0))) {
        relevant = true;
      }
      off += static_cast<ssize_t>(sizeof(ev) + ev.len);
    }
  }
  if (relevant) ScheduleNotify();
}

void ThemeFileWatcher::ScheduleNotify() {
  debounce_timer_.ScheduleAfter(pike::EventLoop::Milliseconds{50},
                                [w = lifetime_.Weak()]() {
                                  auto* self = w.Get();
                                  if (!self || !self->on_change_) return;
                                  auto cb = self->on_change_;
                                  cb();
                                });
}

}  // namespace pike::tui
