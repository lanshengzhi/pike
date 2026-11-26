#pragma once

#include "Theme.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

struct MarkdownRenderOptions {
  bool hyperlinks{false};
  std::string code_block_indent{"  "};
};

// Renders CommonMark / GFM Markdown using md4c into themed, width-bounded ANSI
// lines suitable for the line-buffered differential renderer.
[[nodiscard]] std::vector<std::string> RenderMarkdownLines(
    std::string_view markdown, int width, const Theme& theme,
    const MarkdownRenderOptions& options = {});

}  // namespace pike::tui
