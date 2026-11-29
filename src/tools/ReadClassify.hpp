#pragma once

#include "ReadKernelTypes.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace pike::tools::read_kernel {

// Stage 2 (Classify): Classifies a file from a single up-to-64 KiB peek at
// offset 0 into TextClass, ImageClass, or BinaryClass.
[[nodiscard]] FileClass ClassifyHeader(std::span<const std::byte> peek_bytes,
                                       std::uint64_t file_size);

}  // namespace pike::tools::read_kernel
