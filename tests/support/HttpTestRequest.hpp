#pragma once

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::testing {

// One fully received HTTP request captured by a fake peer.
struct RecordedHttpRequest {
  std::string method{};
  std::string target{};
  std::string body{};
  std::vector<std::pair<std::string, std::string>> headers{};

  [[nodiscard]] std::string Header(std::string_view name) const {
    return std::string{FindHeader(name).value_or(std::string_view{})};
  }

  [[nodiscard]] bool HasHeader(std::string_view name) const {
    return FindHeader(name).has_value();
  }

  [[nodiscard]] std::size_t ContentLength() const {
    auto value = FindHeader("content-length").value_or(std::string_view{});
    const auto start = value.find_first_not_of(" \t");
    if (start == std::string_view::npos) {
      return 0;
    }
    value.remove_prefix(start);
    std::size_t length = 0;
    std::from_chars(value.data(), value.data() + value.size(), length);
    return length;
  }

 private:
  [[nodiscard]] std::optional<std::string_view> FindHeader(
      std::string_view name) const {
    const auto ascii_lower = [](char ch) {
      return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
    };
    for (const auto& [header_name, value] : headers) {
      if (std::ranges::equal(header_name, name, {}, ascii_lower, ascii_lower)) {
        return value;
      }
    }
    return std::nullopt;
  }
};

inline RecordedHttpRequest ParseRecordedRequest(std::string_view raw) {
  RecordedHttpRequest request;
  const std::size_t header_end = raw.find("\r\n\r\n");
  const std::string_view head =
      header_end == std::string_view::npos ? raw : raw.substr(0, header_end);
  if (header_end != std::string_view::npos) {
    request.body = std::string{raw.substr(header_end + 4)};
  }

  std::size_t line_start = 0;
  bool first_line = true;
  while (line_start <= head.size()) {
    const std::size_t line_end = head.find("\r\n", line_start);
    const std::string_view line = head.substr(
        line_start, line_end == std::string_view::npos ? std::string_view::npos
                                                       : line_end - line_start);
    if (first_line) {
      const std::size_t first = line.find(' ');
      const std::size_t second = first == std::string_view::npos
                                     ? std::string_view::npos
                                     : line.find(' ', first + 1);
      if (first != std::string_view::npos && second != std::string_view::npos) {
        request.method = std::string{line.substr(0, first)};
        request.target =
            std::string{line.substr(first + 1, second - first - 1)};
      }
      first_line = false;
    } else if (!line.empty()) {
      const std::size_t colon = line.find(':');
      if (colon != std::string_view::npos) {
        std::string_view value = line.substr(colon + 1);
        if (!value.empty() && value.front() == ' ') {
          value.remove_prefix(1);
        }
        request.headers.emplace_back(std::string{line.substr(0, colon)},
                                     std::string{value});
      }
    }
    if (line_end == std::string_view::npos) {
      break;
    }
    line_start = line_end + 2;
  }
  return request;
}

}  // namespace pike::testing
