#pragma once

#include "ReadKernelTypes.hpp"
#include "pike/support/UniqueFd.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace pike::tools::read_kernel {

struct DirectoryEntry {
  std::string name{};
  FileKind kind{FileKind::kUnknown};
};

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

class OsDirectorySource {
 public:
  OsDirectorySource() = default;
  OsDirectorySource(pike::UniqueFd fd, FileIdentity initial_identity,
                    std::string canonical_path,
                    PathPolicy policy = {}) noexcept;

  OsDirectorySource(const OsDirectorySource&) = delete;
  OsDirectorySource& operator=(const OsDirectorySource&) = delete;
  OsDirectorySource(OsDirectorySource&&) noexcept = default;
  OsDirectorySource& operator=(OsDirectorySource&&) noexcept = default;
  ~OsDirectorySource() noexcept = default;

  // Lists directory entries directly from the opened directory descriptor
  // without following symlinks outside an active ConfinedToRoot boundary.
  // When `max_entries > 0`, stops scanning after collecting at most that many
  // entries.
  [[nodiscard]] std::expected<std::vector<DirectoryEntry>, ReadError>
  ListEntries(const StopCheck& stop = {}, std::size_t max_entries = 0U,
              bool sort_entries = true) const;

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
  PathPolicy policy_{};
};

using AcquiredTarget = std::variant<OsByteSource, OsDirectorySource>;

// Stage 1 (Acquire): Opens a local regular file or directory non-blockingly and
// validates its FileKind via fstat(fd). Rejects FIFOs, sockets, and device
// nodes with `UnsupportedFileKind`.
[[nodiscard]] std::expected<AcquiredTarget, ReadError> AcquireTarget(
    std::string_view resolved_path, const PathPolicy& policy);

}  // namespace pike::tools::read_kernel
