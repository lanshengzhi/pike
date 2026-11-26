#pragma once

#include "TerminalCapabilities.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

struct CellDimensions {
  int width_px{9};
  int height_px{18};
};

struct ImageLineExtent {
  int first_row{0};  // Relative to the line holding the sequence.
  int last_row{0};
  int start_col{0};
  int end_col{0};  // Exclusive; INT32_MAX when unknown.
};

[[nodiscard]] std::string EncodeKittyImage(std::string_view base64_data,
                                           int columns, int rows,
                                           std::uint32_t image_id,
                                           bool move_cursor = false);

[[nodiscard]] std::string DeleteKittyImage(std::uint32_t image_id);
[[nodiscard]] std::string DeleteAllKittyImages();

[[nodiscard]] std::string EncodeITerm2Image(std::string_view base64_data,
                                            int columns, int rows,
                                            std::size_t raw_byte_size = 0);

// Renders an inline image into terminal lines using Kitty, iTerm2, or a clean
// text fallback when `protocol == ImageProtocol::kNone`.
[[nodiscard]] std::vector<std::string> RenderInlineImageLines(
    std::string_view base64_data, std::string_view mime_type, int width_px,
    int height_px, int max_width_cells, ImageProtocol protocol,
    CellDimensions cell_dims = {}, std::uint32_t image_id = 0);

[[nodiscard]] bool IsImageLine(std::string_view line);
[[nodiscard]] std::optional<ImageLineExtent> GetImageLineExtent(
    std::string_view line);
[[nodiscard]] std::string StripImageSequences(std::string_view line);
[[nodiscard]] std::vector<std::uint32_t> ExtractKittyImageIds(
    std::string_view line);

// Strips Kitty/iTerm2 image sequences from lines whose rendered cell rectangle
// intersects the floating overlay rectangle (`overlay_row` is relative to
// `viewport_start`).
void HideImagesUnderOverlay(std::vector<std::string>& lines, int overlay_row,
                            int overlay_col, int overlay_width,
                            int overlay_height, int viewport_start = 0);

}  // namespace pike::tui
