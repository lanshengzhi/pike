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

struct RecordedHttpRequest {
  std::string method{}, target{}, body{};
  std::vector<std::pair<std::string, std::string>> headers{};

  [[nodiscard]] std::string Header(std::string_view name) const {
    return std::string{FindHeader(name).value_or(std::string_view{})};
  }
  [[nodiscard]] bool HasHeader(std::string_view name) const {
    return FindHeader(name).has_value();
  }
  [[nodiscard]] std::size_t ContentLength() const {
    auto v = FindHeader("content-length").value_or(std::string_view{});
    const auto s = v.find_first_not_of(" \t");
    if (s == std::string_view::npos) return 0;
    v.remove_prefix(s);
    std::size_t len = 0;
    std::from_chars(v.data(), v.data() + v.size(), len);
    return len;
  }

 private:
  [[nodiscard]] std::optional<std::string_view> FindHeader(
      std::string_view name) const {
    auto lo = [](char c) {
      return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    for (const auto& [k, v] : headers)
      if (std::ranges::equal(k, name, {}, lo, lo)) return v;
    return std::nullopt;
  }
};

inline RecordedHttpRequest ParseRecordedRequest(std::string_view raw) {
  RecordedHttpRequest req;
  const auto hend = raw.find("\r\n\r\n");
  const auto head = hend == std::string_view::npos ? raw : raw.substr(0, hend);
  if (hend != std::string_view::npos)
    req.body = std::string{raw.substr(hend + 4)};
  bool first = true;
  for (std::size_t s = 0; s <= head.size();) {
    const auto e = head.find("\r\n", s);
    const auto line = head.substr(s, e == std::string_view::npos ? e : e - s);
    if (first) {
      const auto a = line.find(' ');
      const auto b = a == std::string_view::npos ? a : line.find(' ', a + 1);
      if (b != std::string_view::npos) {
        req.method = std::string{line.substr(0, a)};
        req.target = std::string{line.substr(a + 1, b - a - 1)};
      }
      first = false;
    } else if (const auto col = line.find(':'); col != std::string_view::npos) {
      auto v = line.substr(col + 1);
      if (!v.empty() && v.front() == ' ') v.remove_prefix(1);
      req.headers.emplace_back(std::string{line.substr(0, col)},
                               std::string{v});
    }
    if (e == std::string_view::npos) break;
    s = e + 2;
  }
  return req;
}

}  // namespace pike::testing
