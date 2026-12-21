#pragma once

#include <cstdint>
#include <span>

namespace pike::session::export_html_assets {

extern const std::span<const std::uint8_t> kTemplateHtmlZlib;
extern const std::span<const std::uint8_t> kTemplateCssZlib;
extern const std::span<const std::uint8_t> kTemplateJsZlib;
extern const std::span<const std::uint8_t> kMarkedJsZlib;
extern const std::span<const std::uint8_t> kMarkedCjkFriendlyJsZlib;
extern const std::span<const std::uint8_t> kHighlightJsZlib;

}  // namespace pike::session::export_html_assets
