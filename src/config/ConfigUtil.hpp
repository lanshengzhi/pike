#pragma once

#include "pike/config/Frontmatter.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace pike::config::detail {

inline std::string_view TrimAscii(std::string_view text) {
  const std::size_t first = text.find_first_not_of(" \t\r\n\v\f");
  if (first == std::string_view::npos) {
    return {};
  }
  const std::size_t last = text.find_last_not_of(" \t\r\n\v\f");
  return text.substr(first, last - first + 1);
}

inline std::optional<std::string> ReadTextFile(const std::string& path,
                                               std::string& error_out,
                                               bool strip_bom = false) {
  std::FILE* file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) {
    error_out = std::strerror(errno);
    return std::nullopt;
  }
  std::string content;
  char buffer[4096];
  while (const std::size_t n = std::fread(buffer, 1, sizeof(buffer), file)) {
    content.append(buffer, n);
    if (n < sizeof(buffer)) {
      break;
    }
  }
  const bool err = std::ferror(file) != 0;
  std::fclose(file);
  if (err) {
    error_out = "failed to read file";
    return std::nullopt;
  }
  if (strip_bom) {
    return StripUtf8Bom(content);
  }
  return content;
}

inline std::vector<std::filesystem::directory_entry> ReadSortedDirEntries(
    const std::string& dir) {
  namespace fs = std::filesystem;
  std::vector<fs::directory_entry> entries;
  std::error_code ec;
  const fs::path root{dir};
  if (!fs::is_directory(root, ec) || ec) {
    return entries;
  }
  fs::directory_iterator it{root, fs::directory_options::skip_permission_denied,
                            ec};
  if (ec) {
    return entries;
  }
  const fs::directory_iterator end{};
  for (; it != end; it.increment(ec)) {
    if (ec) {
      ec.clear();
      break;
    }
    entries.push_back(*it);
  }
  std::sort(entries.begin(), entries.end(),
            [](const fs::directory_entry& a, const fs::directory_entry& b) {
              return a.path().filename().string() <
                     b.path().filename().string();
            });
  return entries;
}

}  // namespace pike::config::detail
