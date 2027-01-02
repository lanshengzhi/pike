#include "pike/support/UniqueFd.hpp"

#include <array>
#include <cerrno>
#include <cstring>

namespace pike {

Result<std::string> ReadFileToString(const std::string& path,
                                     std::size_t max_bytes) {
  UniqueFile file = OpenFile(path.c_str(), "rb");
  if (file == nullptr) {
    const int err = errno;
    const ErrorCode code =
        (err == ENOENT) ? ErrorCode::kNotFound : ErrorCode::kIoError;
    return Fail(code, std::strerror(err)).WithSysOrHttpCode(err);
  }

  std::string content;
  std::array<char, 8192> buffer{};
  while (true) {
    const std::size_t n =
        std::fread(buffer.data(), 1, buffer.size(), file.get());
    if (n > max_bytes - content.size()) {
      return Fail(ErrorCode::kInvalidArgument, "file exceeds size limit");
    }
    if (n > 0) {
      content.append(buffer.data(), n);
    }
    if (n < buffer.size() || std::feof(file.get()) != 0 ||
        std::ferror(file.get()) != 0) {
      break;
    }
  }
  const bool read_failed = std::ferror(file.get()) != 0;
  const int read_errno = errno;
  (void)CloseFile(file);
  if (read_failed) {
    const std::string msg = read_errno != 0
                                ? std::string{std::strerror(read_errno)}
                                : std::string{"failed to read file"};
    return Fail(ErrorCode::kIoError, msg).WithSysOrHttpCode(read_errno);
  }
  return content;
}

}  // namespace pike
