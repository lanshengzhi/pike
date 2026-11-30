#pragma once

#include "ReadKernelTypes.hpp"

#include <cstddef>
#include <expected>
#include <span>

namespace pike::tools::read_kernel {

// Stage 3 (Project - Text): Streams decoded UTF-8 lines from `source`, applies
// addressing and ReadBudget bounds, computes single-pass 64-bit `page_hash`,
// and polls `stop` at 64 KiB chunk boundaries.
[[nodiscard]] std::expected<TextProjection, ReadError> ProjectText(
    ByteSourceView source, const FileIdentity& initial_identity,
    std::span<const std::byte> initial_peek, const TextClass& text_class,
    const ReadRequest& request, const ReadBudget& budget,
    const StopCheck& stop = {});

}  // namespace pike::tools::read_kernel
