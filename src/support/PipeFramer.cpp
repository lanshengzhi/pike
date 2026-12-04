#include "pike/support/PipeFramer.hpp"

#include <cerrno>
#include <cstring>
#include <limits>
#include <unistd.h>

namespace pike {
namespace {

constexpr std::size_t kOutboundCompactThreshold = 4096U;

Status OversizedInboundError(std::size_t max_bytes) {
  return Fail(ErrorCode::kProtocolError,
              "PipeFramer inbound line exceeded limit of " +
                  std::to_string(max_bytes) + " bytes");
}

bool ExceedsUnterminatedLimit(std::size_t current_len, std::size_t added_len,
                              bool ends_with_cr,
                              std::size_t max_bytes) noexcept {
  const std::size_t cr_slack =
      (ends_with_cr && max_bytes < std::numeric_limits<std::size_t>::max())
          ? 1U
          : 0U;
  const std::size_t limit = max_bytes + cr_slack;
  return added_len > limit || current_len > limit - added_len;
}

}  // namespace

PipeFramer::PipeFramer(PipeFramerLimits limits) noexcept
    : max_inbound_line_bytes_(
          limits.max_inbound_line_bytes == 0U
              ? PipeFramerLimits::kDefaultMaxInboundLineBytes
              : limits.max_inbound_line_bytes),
      max_outbound_bytes_(limits.max_outbound_bytes == 0U
                              ? PipeFramerLimits::kDefaultMaxOutboundBytes
                              : limits.max_outbound_bytes),
      skip_empty_lines_(limits.skip_empty_lines) {}

Status PipeFramer::Feed(std::string_view chunk, LineHandler on_line) {
  if (chunk.empty()) {
    return Ok();
  }

  // Snapshot configuration into locals so a handler that destroys `*this` and
  // returns a non-Ok `Status` never causes a post-return member access.
  const std::size_t max_inbound = max_inbound_line_bytes_;
  const bool skip_empty = skip_empty_lines_;

  if (!inbound_.empty()) {
    const std::size_t nl = chunk.find('\n');
    if (nl == std::string_view::npos) {
      if (ExceedsUnterminatedLimit(inbound_.size(), chunk.size(),
                                   chunk.back() == '\r', max_inbound)) {
        inbound_.clear();
        return OversizedInboundError(max_inbound);
      }
      inbound_.append(chunk);
      return Ok();
    }

    const bool has_cr =
        nl > 0U ? (chunk[nl - 1U] == '\r') : (inbound_.back() == '\r');
    if (ExceedsUnterminatedLimit(inbound_.size(), nl, has_cr, max_inbound)) {
      inbound_.clear();
      return OversizedInboundError(max_inbound);
    }

    std::string completed = std::move(inbound_);
    inbound_.clear();
    completed.append(chunk.substr(0, nl));
    if (has_cr && !completed.empty()) {
      completed.pop_back();
    }
    chunk.remove_prefix(nl + 1U);

    if ((!completed.empty() || !skip_empty) && on_line) {
      PIKE_TRY(on_line(completed));
    }
  }

  while (!chunk.empty()) {
    const std::size_t nl = chunk.find('\n');
    if (nl == std::string_view::npos) {
      if (ExceedsUnterminatedLimit(0U, chunk.size(), chunk.back() == '\r',
                                   max_inbound)) {
        inbound_.clear();
        return OversizedInboundError(max_inbound);
      }
      inbound_.assign(chunk);
      return Ok();
    }

    std::size_t end = nl;
    if (end > 0U && chunk[end - 1U] == '\r') {
      --end;
    }
    if (end > max_inbound) {
      inbound_.clear();
      return OversizedInboundError(max_inbound);
    }

    const std::string_view line = chunk.substr(0, end);
    chunk.remove_prefix(nl + 1U);
    if ((!line.empty() || !skip_empty) && on_line) {
      PIKE_TRY(on_line(line));
    }
  }

  return Ok();
}

Status PipeFramer::EnqueueLine(std::string_view line) {
  if (line.find('\n') != std::string_view::npos) {
    return Fail(ErrorCode::kInvalidArgument,
                "PipeFramer outbound line must not contain newline");
  }
  if (line.size() >= max_outbound_bytes_) {
    return Fail(ErrorCode::kIoError,
                "PipeFramer outbound frame exceeded buffer limit of " +
                    std::to_string(max_outbound_bytes_) + " bytes");
  }
  const std::size_t needed = line.size() + 1U;
  if (PendingWriteBytes() > max_outbound_bytes_ - needed) {
    return Fail(ErrorCode::kIoError,
                "PipeFramer outbound buffer exceeded limit of " +
                    std::to_string(max_outbound_bytes_) + " bytes");
  }
  if (outbound_offset_ > 0U &&
      outbound_.size() > max_outbound_bytes_ - needed) {
    outbound_.erase(0U, outbound_offset_);
    outbound_offset_ = 0U;
  }
  outbound_.append(line);
  outbound_.push_back('\n');
  return Ok();
}

Result<bool> PipeFramer::FlushToFd(int fd) {
  if (fd < 0) {
    return Fail(ErrorCode::kInvalidArgument,
                "PipeFramer::FlushToFd requires a valid file descriptor");
  }
  while (HasPendingWrite()) {
    const std::string_view pending = PendingWriteView();
    const ssize_t written = ::write(fd, pending.data(), pending.size());
    if (written > 0) {
      ConsumeOutbound(static_cast<std::size_t>(written));
      continue;
    }
    if (written == 0) {
      return false;
    }
    const int err = errno;
    if (err == EINTR) {
      continue;
    }
    if (err == EAGAIN || err == EWOULDBLOCK) {
      return false;
    }
    return Fail(ErrorCode::kIoError, std::strerror(err)).WithSysOrHttpCode(err);
  }
  return true;
}

void PipeFramer::ConsumeOutbound(std::size_t bytes) noexcept {
  const std::size_t pending = PendingWriteBytes();
  const std::size_t consumed = bytes < pending ? bytes : pending;
  outbound_offset_ += consumed;
  if (outbound_offset_ >= outbound_.size()) {
    outbound_.clear();
    outbound_offset_ = 0U;
    return;
  }
  if (outbound_offset_ >= kOutboundCompactThreshold &&
      outbound_offset_ * 2U >= outbound_.size()) {
    outbound_.erase(0U, outbound_offset_);
    outbound_offset_ = 0U;
  }
}

}  // namespace pike
