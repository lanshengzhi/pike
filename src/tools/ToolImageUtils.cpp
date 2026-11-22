#include "ToolImageUtils.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace pike::tools::detail {

pike::Result<std::string> WriteTempOutputFile(std::string_view prefix,
                                              std::string_view extension,
                                              std::string_view data) {
  std::string tmpl = "/tmp/";
  tmpl.append(prefix.data(), prefix.size());
  tmpl += "-XXXXXX";
  tmpl.append(extension.data(), extension.size());
  std::vector<char> buf(tmpl.begin(), tmpl.end());
  buf.push_back('\0');
  const int suffix_len = static_cast<int>(extension.size());
  const int fd = ::mkstemps(buf.data(), suffix_len);
  if (fd < 0) {
    return pike::Fail(
        pike::ErrorCode::kIoError,
        std::string{"cannot create temp file: "} + std::strerror(errno));
  }
  std::size_t written = 0;
  while (written < data.size()) {
    const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      const int saved = errno;
      ::close(fd);
      (void)::unlink(buf.data());
      return pike::Fail(
          pike::ErrorCode::kIoError,
          std::string{"cannot write temp file: "} + std::strerror(saved));
    }
    written += static_cast<std::size_t>(n);
  }
  ::close(fd);
  return std::string{buf.data()};
}

}  // namespace pike::tools::detail
