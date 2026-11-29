#pragma once

#include "ReadKernelTypes.hpp"

#include <cstddef>
#include <expected>
#include <span>
#include <string_view>

namespace pike::tools::read_kernel {

struct ProjectedImageResult {
  FileIdentity identity{};
  ImageProjection image{};
};

// Stage 3 (Project — image path): Vision capability gate, full image
// acquisition with retry-once Stat() concurrent mutation guard, structural
// header+trailer validation (PNG IEND, JPEG EOI, GIF 0x3B, WebP RIFF size),
// optional host-injected ImageProcessor policy hook, and hard 3.75 MiB /
// 8,000 px caps.
[[nodiscard]] std::expected<ProjectedImageResult, ReadError> ProjectImage(
    ByteSourceView source, const FileIdentity& initial_identity,
    std::span<const std::byte> peek_bytes, ImageMime initial_mime,
    std::string_view display_path, const ReadCapabilities& capabilities,
    const StopCheck& stop);

}  // namespace pike::tools::read_kernel
