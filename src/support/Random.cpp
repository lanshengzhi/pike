#include "pike/support/Random.hpp"

#include "pike/support/UniqueFd.hpp"

#include <fcntl.h>
#include <sys/random.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace pike {

Result<void> FillRandomBytes(std::span<std::uint8_t> out) {
  std::size_t filled = 0;
  while (filled < out.size()) {
    const ssize_t n = ::getrandom(out.data() + filled, out.size() - filled, 0U);
    if (n > 0) {
      filled += static_cast<std::size_t>(n);
    } else if (n < 0 && errno != EINTR) {
      break;
    }
  }
  if (filled == out.size()) return Ok();
  UniqueFd urand{::open("/dev/urandom", O_RDONLY | O_CLOEXEC)};
  if (!urand.Valid()) {
    return Fail(ErrorCode::kIoError,
                std::string{"cannot read randomness: "} + std::strerror(errno));
  }
  while (filled < out.size()) {
    const ssize_t n =
        ::read(urand.Get(), out.data() + filled, out.size() - filled);
    if (n > 0) {
      filled += static_cast<std::size_t>(n);
    } else if (!(n < 0 && errno == EINTR)) {
      return Fail(ErrorCode::kIoError, std::string{"cannot read randomness: "} +
                                           std::strerror(errno));
    }
  }
  return Ok();
}

}  // namespace pike
