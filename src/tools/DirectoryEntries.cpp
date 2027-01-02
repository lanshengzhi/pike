#include "DirectoryEntries.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <memory>
#include <string_view>

namespace pike::tools::detail {

std::expected<std::vector<DirectoryItem>, ListingError> EnumerateDirectory(
    const pike::UniqueFd& fd, const std::function<bool()>& stop,
    std::size_t sample_size) {
  constexpr std::size_t kMaxEntries = 65536U;
  pike::UniqueFd copy{::fcntl(fd.Get(), F_DUPFD_CLOEXEC, 0)};
  if (!copy || ::lseek(copy.Get(), 0, SEEK_SET) < 0) {
    return std::unexpected(ListingError{errno});
  }
  const auto close_dir = [](DIR* dir) { (void)::closedir(dir); };
  std::unique_ptr<DIR, decltype(close_dir)> dir{::fdopendir(copy.Get())};
  if (!dir) return std::unexpected(ListingError{errno});
  (void)copy.Release();
  std::vector<DirectoryItem> entries;
  for (;;) {
    if (stop && stop()) return std::unexpected(ListingError{ECANCELED});
    if (sample_size != 0U && entries.size() == sample_size) break;
    errno = 0;
    const auto* ent = ::readdir(dir.get());
    if (!ent) {
      if (errno != 0) return std::unexpected(ListingError{errno});
      break;
    }
    const std::string_view name{ent->d_name};
    if (name == "." || name == "..") continue;
    if (entries.size() == kMaxEntries) {
      return std::unexpected(ListingError{EOVERFLOW});
    }
    unsigned char type = ent->d_type;
    if (type == DT_UNKNOWN) {
      struct stat st{};
      if (::fstatat(fd.Get(), ent->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        return std::unexpected(ListingError{errno, std::string{name}});
      }
      type = static_cast<unsigned char>(IFTODT(st.st_mode));
    }
    entries.push_back({std::string{name}, type});
  }
  if (sample_size == 0U) {
    std::ranges::sort(entries, {}, &DirectoryItem::name);
  }
  return entries;
}

}  // namespace pike::tools::detail
