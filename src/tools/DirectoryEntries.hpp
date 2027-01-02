#pragma once

#include "pike/support/UniqueFd.hpp"

#include <dirent.h>
#include <sys/stat.h>

#include <cstddef>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace pike::tools::detail {

struct DirectoryItem {
  std::string name{};
  unsigned char type{};
};

struct ListingError {
  enum class Kind { kIo, kCancelled, kTooLarge };
  Kind kind{Kind::kIo};
  int err_no{};
  std::string name{};
};

// A recovery hint may sample a prefix. Listings must prove EOF before sorting.
[[nodiscard]] std::expected<std::vector<DirectoryItem>, ListingError>
EnumerateDirectory(const pike::UniqueFd& fd, const std::function<bool()>& stop,
                   std::optional<std::size_t> sample_size = std::nullopt);

}  // namespace pike::tools::detail
