#pragma once

#include "ReadKernelTypes.hpp"
#include "pike/support/Result.hpp"

#include <string>
#include <string_view>

namespace pike::tools::read_kernel {

[[nodiscard]] std::string_view FileKindName(FileKind kind) noexcept;
[[nodiscard]] std::string_view TextEncodingName(TextEncoding encoding) noexcept;
[[nodiscard]] std::string_view LineEndingsName(LineEndings endings) noexcept;
[[nodiscard]] std::string_view ImageMimeName(ImageMime mime) noexcept;
[[nodiscard]] std::string_view PageStopName(const PageStop& stop) noexcept;

// Stage 4 (Render): Pure multi-sink projections from ReadOutcome.
// ModelView: unpadded `{line}→{content}` (or verbatim decoded text when
// `request.raw` is true) plus zero-noise conditional `<read_meta>`.
[[nodiscard]] std::string RenderModelView(const ReadOutcome& outcome,
                                          const ReadRequest& request);

// WireView / UiView: compact, body-free typed JSON metadata for
// `ToolOutcome::structured_json` / `ConversationRecord::details_json`.
[[nodiscard]] std::string RenderStructuredJson(const ReadOutcome& outcome,
                                               const ReadRequest& request);

// Maps typed kernel ReadError to pike::Error with actionable diagnostics.
[[nodiscard]] pike::Error RenderReadError(const ReadError& error,
                                          std::string_view display_path);

}  // namespace pike::tools::read_kernel
