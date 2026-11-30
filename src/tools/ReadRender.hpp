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
[[nodiscard]] std::string_view PastEofKindName(PastEofKind kind) noexcept;

// Stage 4 (Render - model sink): Formats a ReadOutcome into the model-facing
// text view with a natural top range header, unpadded `{line}→{content}` lines
// (or plain lines on >4 MiB tail reads), and natural continuation or note
// footers only when actionable.
[[nodiscard]] pike::Result<std::string> RenderModelView(
    const ReadOutcome& outcome, const ReadRequest& request);

// Stage 4 (Render - structured details sink): Serializes compact, body-free
// structured metadata JSON for `ToolExecutionRecord::details_json`, ReadModel,
// JSONL Session Store, CLI, and TUI consumers.
[[nodiscard]] pike::Result<std::string> RenderStructuredJson(
    const ReadOutcome& outcome, const ReadRequest& request);

// Maps typed kernel errors to `pike::Error` with appropriate ErrorCodes and
// actionable model-facing messages.
[[nodiscard]] pike::Error RenderReadError(const ReadError& error,
                                          std::string_view display_path);

}  // namespace pike::tools::read_kernel
