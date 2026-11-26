#include "InlineImage.hpp"

#include "TextLayout.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {
namespace {

constexpr std::string_view kKittyPrefix = "\x1b_G";
constexpr std::string_view kITerm2Prefix = "\x1b]1337;File=";
constexpr std::size_t kKittyChunkSize = 4096;

std::optional<int> ParseControlInt(std::string_view controls, char key) {
  std::size_t pos = 0;
  while (pos < controls.size()) {
    const std::size_t comma = controls.find(',', pos);
    const std::string_view part = comma == std::string_view::npos
                                      ? controls.substr(pos)
                                      : controls.substr(pos, comma - pos);
    if (part.size() >= 3 && part[0] == key && part[1] == '=') {
      int value = 0;
      bool ok = true;
      for (std::size_t i = 2; i < part.size(); ++i) {
        if (part[i] < '0' || part[i] > '9') {
          ok = false;
          break;
        }
        value = value * 10 + (part[i] - '0');
      }
      if (ok && value > 0) {
        return value;
      }
    }
    if (comma == std::string_view::npos) {
      break;
    }
    pos = comma + 1;
  }
  return std::nullopt;
}

std::size_t EstimateDecodedBase64Bytes(std::string_view b64) {
  if (b64.empty()) {
    return 0;
  }
  std::size_t padding = 0;
  if (b64.size() >= 1 && b64[b64.size() - 1] == '=') {
    ++padding;
  }
  if (b64.size() >= 2 && b64[b64.size() - 2] == '=') {
    ++padding;
  }
  return (b64.size() * 3) / 4 - std::min<std::size_t>(padding, 2);
}

}  // namespace

std::string EncodeKittyImage(std::string_view base64_data, int columns,
                             int rows, std::uint32_t image_id,
                             bool move_cursor) {
  std::string params = "a=T,f=100,q=2";
  if (!move_cursor) {
    params += ",C=1";
  }
  if (columns > 0) {
    params += ",c=" + std::to_string(columns);
  }
  if (rows > 0) {
    params += ",r=" + std::to_string(rows);
  }
  if (image_id > 0) {
    params += ",i=" + std::to_string(image_id);
  }

  if (base64_data.size() <= kKittyChunkSize) {
    return "\x1b_G" + params + ";" + std::string{base64_data} + "\x1b\\";
  }

  std::string out;
  out.reserve(base64_data.size() + 256);
  std::size_t offset = 0;
  bool first = true;
  while (offset < base64_data.size()) {
    const std::size_t take =
        std::min(kKittyChunkSize, base64_data.size() - offset);
    const bool last = (offset + take >= base64_data.size());
    const std::string_view chunk = base64_data.substr(offset, take);
    if (first) {
      out += "\x1b_G" + params + ",m=1;";
      first = false;
    } else if (last) {
      out += "\x1b_Gm=0;";
    } else {
      out += "\x1b_Gm=1;";
    }
    out.append(chunk);
    out += "\x1b\\";
    offset += take;
  }
  return out;
}

std::string DeleteKittyImage(std::uint32_t image_id) {
  return "\x1b_Ga=d,d=I,i=" + std::to_string(image_id) + ",q=2\x1b\\";
}

std::string DeleteAllKittyImages() { return "\x1b_Ga=d,d=A,q=2\x1b\\"; }

std::string EncodeITerm2Image(std::string_view base64_data, int columns,
                              int rows, std::size_t raw_byte_size) {
  const std::size_t size = raw_byte_size > 0
                               ? raw_byte_size
                               : EstimateDecodedBase64Bytes(base64_data);
  std::string params = "inline=1;size=" + std::to_string(size);
  if (columns > 0) {
    params += ";width=" + std::to_string(columns);
  }
  if (rows > 0) {
    params += ";height=" + std::to_string(rows);
  }
  return "\x1b]1337;File=" + params + ":" + std::string{base64_data} + "\x07";
}

std::vector<std::string> RenderInlineImageLines(
    std::string_view base64_data, std::string_view mime_type, int width_px,
    int height_px, int max_width_cells, ImageProtocol protocol,
    CellDimensions cell_dims, std::uint32_t image_id) {
  const int safe_w = width_px > 0 ? width_px : 320;
  const int safe_h = height_px > 0 ? height_px : 240;
  const int safe_cell_w = std::max(1, cell_dims.width_px);
  const int safe_cell_h = std::max(1, cell_dims.height_px);
  const int cap_cols = std::max(1, max_width_cells);

  if (protocol == ImageProtocol::kNone || base64_data.empty()) {
    std::string label = "[image";
    if (!mime_type.empty()) {
      label += " ";
      label.append(mime_type);
    }
    if (width_px > 0 && height_px > 0) {
      label += " " + std::to_string(width_px) + "x" + std::to_string(height_px);
    }
    label += "]";
    return {TruncateToWidth(label, cap_cols)};
  }

  const int cols = std::clamp(
      static_cast<int>(std::ceil(static_cast<double>(safe_w) / safe_cell_w)), 1,
      cap_cols);
  const double aspect =
      static_cast<double>(safe_h) / static_cast<double>(safe_w);
  const int rows = std::clamp(
      static_cast<int>(std::ceil(static_cast<double>(cols * safe_cell_w) *
                                 aspect / static_cast<double>(safe_cell_h))),
      1, 20);

  if (protocol == ImageProtocol::kKitty) {
    const std::uint32_t id = image_id > 0 ? image_id : 1;
    std::vector<std::string> lines;
    lines.reserve(static_cast<std::size_t>(rows));
    lines.push_back(EncodeKittyImage(base64_data, cols, rows, id,
                                     /*move_cursor=*/false));
    for (int r = 1; r < rows; ++r) {
      lines.emplace_back();
    }
    return lines;
  }

  // iTerm2 renders downward from cursor; place blank spacer rows above and
  // move up on the last row so the image sits cleanly in the reserved rows.
  std::vector<std::string> lines;
  lines.reserve(static_cast<std::size_t>(rows));
  for (int r = 0; r + 1 < rows; ++r) {
    lines.emplace_back();
  }
  std::string seq;
  if (rows > 1) {
    seq += "\x1b[" + std::to_string(rows - 1) + "A";
  }
  seq += EncodeITerm2Image(base64_data, cols, rows);
  lines.push_back(std::move(seq));
  return lines;
}

bool IsImageLine(std::string_view line) {
  return line.find(kKittyPrefix) != std::string_view::npos ||
         line.find(kITerm2Prefix) != std::string_view::npos;
}

std::optional<ImageLineExtent> GetImageLineExtent(std::string_view line) {
  if (const std::size_t kitty = line.find(kKittyPrefix);
      kitty != std::string_view::npos) {
    const std::size_t semi = line.find(';', kitty + kKittyPrefix.size());
    const std::string_view controls =
        semi == std::string_view::npos
            ? std::string_view{}
            : line.substr(kitty + kKittyPrefix.size(),
                          semi - (kitty + kKittyPrefix.size()));
    const int start_col = VisibleWidth(line.substr(0, kitty));
    const int rows = ParseControlInt(controls, 'r').value_or(1);
    const auto cols = ParseControlInt(controls, 'c');
    return ImageLineExtent{
        .first_row = 0,
        .last_row = rows - 1,
        .start_col = start_col,
        .end_col = cols.has_value() ? start_col + *cols
                                    : std::numeric_limits<int>::max(),
    };
  }

  if (const std::size_t iterm = line.find(kITerm2Prefix);
      iterm != std::string_view::npos) {
    std::string_view before = line.substr(0, iterm);
    int move_up = 0;
    // Detect trailing "\x1b[<N>A" directly before the iTerm2 sequence.
    if (before.ends_with('A')) {
      const std::size_t esc = before.rfind("\x1b[");
      if (esc != std::string_view::npos) {
        int n = 0;
        bool digits_ok = (esc + 2 < before.size() - 1);
        for (std::size_t i = esc + 2; i + 1 < before.size(); ++i) {
          if (before[i] < '0' || before[i] > '9') {
            digits_ok = false;
            break;
          }
          n = n * 10 + (before[i] - '0');
        }
        if (digits_ok && n > 0) {
          move_up = n;
          before = before.substr(0, esc);
        }
      }
    }
    const int start_col = VisibleWidth(before);
    int end_col = std::numeric_limits<int>::max();
    const std::string_view rest = line.substr(iterm);
    if (const std::size_t wpos = rest.find("width=");
        wpos != std::string_view::npos) {
      std::size_t i = wpos + 6;
      int w = 0;
      bool digits = false;
      while (i < rest.size() && rest[i] >= '0' && rest[i] <= '9') {
        w = w * 10 + (rest[i] - '0');
        digits = true;
        ++i;
      }
      if (digits && i < rest.size() && (rest[i] == ';' || rest[i] == ':')) {
        end_col = start_col + w;
      }
    }
    return ImageLineExtent{
        .first_row = -move_up,
        .last_row = 0,
        .start_col = start_col,
        .end_col = end_col,
    };
  }
  return std::nullopt;
}

std::string StripImageSequences(std::string_view line) {
  std::string out;
  out.reserve(line.size());
  std::size_t pos = 0;
  while (pos < line.size()) {
    if (line.substr(pos).starts_with(kKittyPrefix)) {
      const std::size_t st = line.find("\x1b\\", pos + kKittyPrefix.size());
      if (st == std::string_view::npos) {
        break;
      }
      pos = st + 2;
      continue;
    }
    // Check optional cursor-up prefix immediately before iTerm2 sequence.
    if (line[pos] == '\x1b' && pos + 1 < line.size() && line[pos + 1] == '[') {
      std::size_t i = pos + 2;
      while (i < line.size() && line[i] >= '0' && line[i] <= '9') {
        ++i;
      }
      if (i > pos + 2 && i < line.size() && line[i] == 'A' &&
          line.substr(i + 1).starts_with(kITerm2Prefix)) {
        const std::size_t bel = line.find('\x07', i + 1 + kITerm2Prefix.size());
        if (bel == std::string_view::npos) {
          break;
        }
        pos = bel + 1;
        continue;
      }
    }
    if (line.substr(pos).starts_with(kITerm2Prefix)) {
      const std::size_t bel = line.find('\x07', pos + kITerm2Prefix.size());
      if (bel == std::string_view::npos) {
        break;
      }
      pos = bel + 1;
      continue;
    }
    out.push_back(line[pos]);
    ++pos;
  }
  return out;
}

std::vector<std::uint32_t> ExtractKittyImageIds(std::string_view line) {
  std::vector<std::uint32_t> ids;
  std::size_t pos = 0;
  while ((pos = line.find(kKittyPrefix, pos)) != std::string_view::npos) {
    const std::size_t semi = line.find(';', pos + kKittyPrefix.size());
    if (semi == std::string_view::npos) {
      break;
    }
    const std::string_view controls = line.substr(
        pos + kKittyPrefix.size(), semi - (pos + kKittyPrefix.size()));
    if (const auto id = ParseControlInt(controls, 'i'); id.has_value()) {
      ids.push_back(static_cast<std::uint32_t>(*id));
    }
    pos = semi + 1;
  }
  return ids;
}

void HideImagesUnderOverlay(std::vector<std::string>& lines, int overlay_row,
                            int overlay_col, int overlay_width,
                            int overlay_height, int viewport_start) {
  if (overlay_height <= 0 || overlay_width <= 0) {
    return;
  }
  // Scan up to 24 lines above `viewport_start` because Kitty placements extend
  // downward across multiple rows.
  const int scan_begin = std::max(0, viewport_start - 24);
  for (int i = scan_begin; i < static_cast<int>(lines.size()); ++i) {
    const auto extent = GetImageLineExtent(lines[static_cast<std::size_t>(i)]);
    if (!extent.has_value()) {
      continue;
    }
    const int first_row = i + extent->first_row - viewport_start;
    const int last_row = i + extent->last_row - viewport_start;
    if (first_row < overlay_row + overlay_height && last_row >= overlay_row &&
        extent->start_col < overlay_col + overlay_width &&
        extent->end_col > overlay_col) {
      lines[static_cast<std::size_t>(i)] =
          StripImageSequences(lines[static_cast<std::size_t>(i)]);
    }
  }
}

}  // namespace pike::tui
