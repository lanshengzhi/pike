#include "InlineImage.hpp"

#include "TextLayout.hpp"
#include "pike/support/ImageUtils.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {
namespace {

constexpr std::string_view kKittyPre = "\x1b_G";
constexpr std::string_view kITerm2Pre = "\x1b]1337;File=";
constexpr std::size_t kKittyChunk = 4096;

std::optional<int> ParsePositiveControl(std::string_view controls, char key) {
  for (std::size_t pos = 0; pos < controls.size();) {
    const auto comma = controls.find(',', pos);
    const auto part = comma == std::string_view::npos
                          ? controls.substr(pos)
                          : controls.substr(pos, comma - pos);
    if (part.size() >= 3 && part[0] == key && part[1] == '=') {
      if (const auto v = ParseIntExact<int>(part.substr(2)); v && *v > 0) {
        return v;
      }
    }
    if (comma == std::string_view::npos) break;
    pos = comma + 1;
  }
  return std::nullopt;
}

std::size_t EstimateB64Bytes(std::string_view b64) {
  if (b64.empty()) return 0;
  std::size_t pad = 0;
  if (b64.back() == '=') ++pad;
  if (b64.size() >= 2 && b64[b64.size() - 2] == '=') ++pad;
  return (b64.size() * 3) / 4 - pad;
}

}  // namespace

std::string EncodeKittyImage(std::string_view b64, int cols, int rows,
                             std::uint32_t id, bool move_cursor) {
  std::string params = "a=T,f=100,q=2";
  if (!move_cursor) params += ",C=1";
  if (cols > 0) params += ",c=" + std::to_string(cols);
  if (rows > 0) params += ",r=" + std::to_string(rows);
  if (id > 0) params += ",i=" + std::to_string(id);
  if (b64.size() <= kKittyChunk) {
    return "\x1b_G" + params + ";" + std::string{b64} + "\x1b\\";
  }
  std::string out;
  out.reserve(b64.size() + 256);
  for (std::size_t off = 0; off < b64.size();) {
    const std::size_t take = std::min(kKittyChunk, b64.size() - off);
    const bool last = off + take >= b64.size();
    out += off == 0 ? ("\x1b_G" + params + ",m=1;")
                    : (last ? "\x1b_Gm=0;" : "\x1b_Gm=1;");
    out.append(b64.substr(off, take));
    out += "\x1b\\";
    off += take;
  }
  return out;
}

std::string EncodeKittyPlacement(int cols, int rows, std::uint32_t id,
                                 bool move_cursor) {
  std::string params = "a=p,q=2";
  if (!move_cursor) params += ",C=1";
  if (cols > 0) params += ",c=" + std::to_string(cols);
  if (rows > 0) params += ",r=" + std::to_string(rows);
  if (id > 0) params += ",i=" + std::to_string(id);
  return "\x1b_G" + params + ";\x1b\\";
}

std::string DeleteKittyImage(std::uint32_t id) {
  return "\x1b_Ga=d,d=I,i=" + std::to_string(id) + ",q=2\x1b\\";
}

std::string DeleteAllKittyImages() { return "\x1b_Ga=d,d=A,q=2\x1b\\"; }

std::string EncodeITerm2Image(std::string_view b64, int cols, int rows,
                              std::size_t raw_size) {
  std::string params =
      "inline=1;size=" +
      std::to_string(raw_size > 0 ? raw_size : EstimateB64Bytes(b64));
  if (cols > 0) params += ";width=" + std::to_string(cols);
  if (rows > 0) params += ";height=" + std::to_string(rows);
  return "\x1b]1337;File=" + params + ":" + std::string{b64} + "\x07";
}

std::vector<std::string> RenderInlineImageLines(std::string_view b64,
                                                std::string_view mime, int w_px,
                                                int h_px, int max_w_cells,
                                                ImageProtocol proto,
                                                CellDimensions cell,
                                                std::uint32_t id) {
  const int cap = std::max(1, max_w_cells);
  auto make_placeholder = [&]() -> std::vector<std::string> {
    std::string lbl = "[image";
    if (!mime.empty()) lbl += " " + std::string{mime};
    if (w_px > 0 && h_px > 0) {
      lbl += " " + std::to_string(w_px) + "x" + std::to_string(h_px);
    }
    return {TruncateToWidth(lbl + "]", cap)};
  };
  if (proto == ImageProtocol::kNone || b64.empty()) {
    return make_placeholder();
  }
  std::string transcoded_b64;
  std::string_view effective_b64 = b64;
  if (proto == ImageProtocol::kKitty && mime != "image/png") {
    auto decoded = pike::Base64Decode(b64);
    if (!decoded.has_value()) {
      return make_placeholder();
    }
    const std::span<const std::uint8_t> raw_bytes{
        reinterpret_cast<const std::uint8_t*>(decoded->data()),
        decoded->size()};
    auto png = pike::TranscodeImageToPng(raw_bytes, mime);
    if (!png.has_value()) {
      return make_placeholder();
    }
    transcoded_b64 = pike::Base64Encode(std::span<const std::uint8_t>{
        reinterpret_cast<const std::uint8_t*>(png->data()), png->size()});
    effective_b64 = transcoded_b64;
  }
  const int sw = w_px > 0 ? w_px : 320, sh = h_px > 0 ? h_px : 240;
  const int cw = std::max(1, cell.width_px), ch = std::max(1, cell.height_px);
  const int cols = std::clamp(
      static_cast<int>(std::ceil(static_cast<double>(sw) / cw)), 1, cap);
  const int rows = std::clamp(
      static_cast<int>(std::ceil((static_cast<double>(cols * cw) * sh) /
                                 (static_cast<double>(sw) * ch))),
      1, 20);
  std::vector<std::string> lines(static_cast<std::size_t>(rows));
  if (proto == ImageProtocol::kKitty) {
    lines.front() =
        EncodeKittyImage(effective_b64, cols, rows, id > 0 ? id : 1, false);
  } else {
    lines.back() =
        (rows > 1 ? ("\x1b[" + std::to_string(rows - 1) + "A") : "") +
        EncodeITerm2Image(b64, cols, rows);
  }
  return lines;
}

bool IsImageLine(std::string_view line) {
  return line.find(kKittyPre) != std::string_view::npos ||
         line.find(kITerm2Pre) != std::string_view::npos;
}

std::optional<ImageLineExtent> GetImageLineExtent(std::string_view line) {
  if (const auto k = line.find(kKittyPre); k != std::string_view::npos) {
    const auto semi = line.find(';', k + kKittyPre.size());
    const auto ctl =
        semi == std::string_view::npos
            ? std::string_view{}
            : line.substr(k + kKittyPre.size(), semi - k - kKittyPre.size());
    const int sc = VisibleWidth(line.substr(0, k));
    const auto cols = ParsePositiveControl(ctl, 'c');
    return ImageLineExtent{0, ParsePositiveControl(ctl, 'r').value_or(1) - 1,
                           sc,
                           cols ? sc + *cols : std::numeric_limits<int>::max()};
  }
  if (const auto it = line.find(kITerm2Pre); it != std::string_view::npos) {
    auto before = line.substr(0, it);
    int move_up = 0;
    if (before.ends_with('A')) {
      if (const auto esc = before.rfind("\x1b[");
          esc != std::string_view::npos) {
        if (const auto n = ParseIntExact<int>(
                before.substr(esc + 2, before.size() - esc - 3));
            n && *n > 0) {
          move_up = *n;
          before = before.substr(0, esc);
        }
      }
    }
    const int sc = VisibleWidth(before);
    int ec = std::numeric_limits<int>::max();
    const auto rest = line.substr(it);
    if (const auto wp = rest.find("width="); wp != std::string_view::npos) {
      const auto end = rest.find_first_of(";:", wp + 6);
      if (end != std::string_view::npos) {
        if (const auto w =
                ParseIntExact<int>(rest.substr(wp + 6, end - wp - 6));
            w) {
          ec = sc + *w;
        }
      }
    }
    return ImageLineExtent{-move_up, 0, sc, ec};
  }
  return std::nullopt;
}

std::string StripImageSequences(std::string_view line) {
  std::string out;
  out.reserve(line.size());
  for (std::size_t pos = 0; pos < line.size();) {
    if (line.substr(pos).starts_with(kKittyPre)) {
      const auto st = line.find("\x1b\\", pos + kKittyPre.size());
      if (st == std::string_view::npos) break;
      pos = st + 2;
      continue;
    }
    if (line[pos] == '\x1b' && pos + 1 < line.size() && line[pos + 1] == '[') {
      std::size_t i = pos + 2;
      while (i < line.size() && line[i] >= '0' && line[i] <= '9') ++i;
      if (i > pos + 2 && i < line.size() && line[i] == 'A' &&
          line.substr(i + 1).starts_with(kITerm2Pre)) {
        const auto bel = line.find('\x07', i + 1 + kITerm2Pre.size());
        if (bel == std::string_view::npos) break;
        pos = bel + 1;
        continue;
      }
    }
    if (line.substr(pos).starts_with(kITerm2Pre)) {
      const auto bel = line.find('\x07', pos + kITerm2Pre.size());
      if (bel == std::string_view::npos) break;
      pos = bel + 1;
      continue;
    }
    out.push_back(line[pos++]);
  }
  return out;
}

std::vector<std::uint32_t> ExtractKittyImageIds(std::string_view line) {
  std::vector<std::uint32_t> ids;
  for (std::size_t pos = 0;
       (pos = line.find(kKittyPre, pos)) != std::string_view::npos;) {
    const auto semi = line.find(';', pos + kKittyPre.size());
    if (semi == std::string_view::npos) break;
    if (const auto id = ParsePositiveControl(
            line.substr(pos + kKittyPre.size(), semi - pos - kKittyPre.size()),
            'i')) {
      ids.push_back(static_cast<std::uint32_t>(*id));
    }
    pos = semi + 1;
  }
  return ids;
}

void HideImagesUnderOverlay(std::vector<std::string>& lines, int ov_row,
                            int ov_col, int ov_w, int ov_h, int vp_start) {
  if (ov_h <= 0 || ov_w <= 0) return;
  for (int i = std::max(0, vp_start - 24); i < static_cast<int>(lines.size());
       ++i) {
    const auto ext = GetImageLineExtent(lines[static_cast<std::size_t>(i)]);
    if (!ext) continue;
    const int fr = i + ext->first_row - vp_start;
    const int lr = i + ext->last_row - vp_start;
    if (fr < ov_row + ov_h && lr >= ov_row && ext->start_col < ov_col + ov_w &&
        ext->end_col > ov_col) {
      lines[static_cast<std::size_t>(i)] =
          StripImageSequences(lines[static_cast<std::size_t>(i)]);
    }
  }
}

}  // namespace pike::tui
