#pragma once

#include "ImageTestData.hpp"
#include "ReadKernel.hpp"
#include "ReadRender.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace pike::test {

namespace read_kernel = pike::tools::read_kernel;

class MemoryByteSource {
 public:
  explicit MemoryByteSource(std::string data,
                            read_kernel::FileIdentity initial_id = {})
      : data_(std::move(data)), identity_(initial_id) {
    identity_.size = data_.size();
  }

  void MutateAfterReads(std::size_t read_threshold,
                        read_kernel::FileIdentity mutated_id) {
    mutate_after_reads_ = read_threshold;
    mutated_identity_ = mutated_id;
  }

  void FailStatAfterReads(std::size_t read_threshold, int err_no) {
    fail_stat_after_reads_ = read_threshold;
    fail_stat_errno_ = err_no;
  }

  std::size_t ReadCallCount() const noexcept { return read_calls_; }

  std::expected<read_kernel::FileIdentity, read_kernel::ReadError> Stat() {
    if (fail_stat_after_reads_.has_value() &&
        read_calls_ >= *fail_stat_after_reads_) {
      return std::unexpected(read_kernel::IoError{.err_no = fail_stat_errno_});
    }
    if (mutate_after_reads_.has_value() &&
        read_calls_ >= *mutate_after_reads_) {
      return mutated_identity_;
    }
    return identity_;
  }

  std::expected<std::size_t, read_kernel::ReadError> ReadAt(
      std::uint64_t offset, std::span<std::byte> buf) {
    ++read_calls_;
    if (offset >= data_.size() || buf.empty()) {
      return std::size_t{0};
    }
    const std::size_t available =
        data_.size() - static_cast<std::size_t>(offset);
    const std::size_t count = std::min(available, buf.size());
    std::memcpy(buf.data(), data_.data() + offset, count);
    return count;
  }

 private:
  std::string data_{};
  read_kernel::FileIdentity identity_{};
  std::optional<std::size_t> mutate_after_reads_{};
  read_kernel::FileIdentity mutated_identity_{};
  std::optional<std::size_t> fail_stat_after_reads_{};
  int fail_stat_errno_{0};
  std::size_t read_calls_{0};
};

static_assert(read_kernel::ByteSource<MemoryByteSource>);

inline std::string MustRenderModelView(const read_kernel::ReadOutcome& outcome,
                                       const read_kernel::ReadRequest& req) {
  auto rendered = read_kernel::RenderModelView(outcome, req);
  REQUIRE(rendered.has_value());
  return std::move(*rendered);
}

inline std::string MustRenderStructuredJson(
    const read_kernel::ReadOutcome& outcome,
    const read_kernel::ReadRequest& req) {
  auto rendered = read_kernel::RenderStructuredJson(outcome, req);
  REQUIRE(rendered.has_value());
  return std::move(*rendered);
}

}  // namespace pike::test
