#pragma once

#include "ReadKernelTypes.hpp"
#include "pike/support/UniqueFd.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>

namespace pike::tools::read_kernel {

class OsByteSource {
 public:
  OsByteSource() = default;
  OsByteSource(pike::UniqueFd fd, FileIdentity initial_identity,
               std::string canonical_path) noexcept;

  OsByteSource(const OsByteSource&) = delete;
  OsByteSource& operator=(const OsByteSource&) = delete;
  OsByteSource(OsByteSource&&) noexcept = default;
  OsByteSource& operator=(OsByteSource&&) noexcept = default;
  ~OsByteSource() noexcept = default;

  [[nodiscard]] std::expected<FileIdentity, ReadError> Stat() const;
  [[nodiscard]] std::expected<std::size_t, ReadError> ReadAt(
      std::uint64_t offset, std::span<std::byte> buf) const;

  [[nodiscard]] const FileIdentity& InitialIdentity() const noexcept {
    return initial_identity_;
  }
  [[nodiscard]] const std::string& CanonicalPath() const noexcept {
    return canonical_path_;
  }

 private:
  pike::UniqueFd fd_{};
  FileIdentity initial_identity_{};
  std::string canonical_path_{};
};

static_assert(ByteSource<OsByteSource>);

// Stage 1 (Acquire): Opens a local regular file non-blockingly and validates
// its FileKind via fstat(fd). Rejects directories, FIFOs, sockets, and device
// nodes with `UnsupportedFileKind`.
[[nodiscard]] std::expected<OsByteSource, ReadError> AcquireFile(
    std::string_view resolved_path, const PathPolicy& policy);

}  // namespace pike::tools::read_kernel
