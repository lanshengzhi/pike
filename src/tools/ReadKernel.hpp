#pragma once

#include "ReadAcquire.hpp"
#include "ReadKernelTypes.hpp"

#include <expected>
#include <string>
#include <string_view>
#include <utility>

namespace pike::tools::read_kernel {

// Compiled kernel entry point over any ByteSourceView.
[[nodiscard]] std::expected<ReadOutcome, ReadError> ReadFromByteSourceView(
    ByteSourceView source, std::string canonical_path,
    const ReadRequest& request, const ReadCapabilities& capabilities,
    const StopCheck& stop);

// Minimal kernel seam for scripted ByteSource tests (e.g. MemoryByteSource,
// mid-read mutation tests, and chunk-boundary cancellation tests).
template <ByteSource S>
[[nodiscard]] std::expected<ReadOutcome, ReadError> ReadFromByteSource(
    S& source, std::string canonical_path, const ReadRequest& request,
    const ReadCapabilities& capabilities = {}, const StopCheck& stop = {}) {
  return ReadFromByteSourceView(ByteSourceView{source},
                                std::move(canonical_path), request,
                                capabilities, stop);
}

// End-to-end local filesystem read through Acquire -> Path Recovery ->
// Classify -> Project for files and directories.
[[nodiscard]] std::expected<ReadOutcome, ReadError> ReadFromPath(
    std::string_view resolved_path, const PathPolicy& policy,
    const ReadRequest& request, const ReadCapabilities& capabilities = {},
    const StopCheck& stop = {});

}  // namespace pike::tools::read_kernel
