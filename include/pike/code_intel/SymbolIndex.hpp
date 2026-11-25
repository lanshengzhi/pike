#pragma once

#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pike::code_intel {

enum class SymbolKind : std::uint8_t {
  kNamespace = 0,
  kClass,
  kStruct,
  kEnum,
  kFunction,
  kMethod,
  kInterface,
  kTypeAlias,
};

[[nodiscard]] std::string_view SymbolKindToString(SymbolKind kind) noexcept;

struct SymbolEntry {
  SymbolKind kind{SymbolKind::kFunction};
  std::string name{};
  std::string qualified_name{};
  std::string signature{};
  std::uint32_t start_line{1};  // 1-based inclusive
  std::uint32_t end_line{1};    // 1-based inclusive
  bool operator==(const SymbolEntry&) const = default;
};

struct FileOutline {
  std::string relative_path{};
  std::vector<SymbolEntry> symbols{};
};

struct SymbolSnippet {
  SymbolEntry symbol{};
  std::string numbered_source{};
};

struct SymbolCacheKey {
  std::string canonical_path{};
  std::int64_t mtime_ns{0};
  std::uint64_t file_size{0};

  bool operator==(const SymbolCacheKey&) const = default;
};

struct SymbolCacheKeyHash {
  [[nodiscard]] std::size_t operator()(
      const SymbolCacheKey& key) const noexcept;
};

// Bounded, pure-value symbol cache keyed by (canonical_path, mtime_ns,
// file_size). Copyable and movable without locks so callers can either keep an
// instance on the single-threaded reactor or pass a value snapshot across
// OffloadPool and merge back on completion.
class SymbolCache {
 public:
  static constexpr std::size_t kDefaultMaxEntries = 2048;

  explicit SymbolCache(std::size_t max_entries = kDefaultMaxEntries) noexcept;

  [[nodiscard]] std::optional<std::vector<SymbolEntry>> Lookup(
      const SymbolCacheKey& key);

  void Store(SymbolCacheKey key, std::vector<SymbolEntry> symbols);

  void MergeFrom(const SymbolCache& other);

  void Clear() noexcept;

  [[nodiscard]] std::size_t Size() const noexcept { return entries_.size(); }
  [[nodiscard]] std::size_t Hits() const noexcept { return hits_; }
  [[nodiscard]] std::size_t Misses() const noexcept { return misses_; }

 private:
  std::size_t max_entries_{kDefaultMaxEntries};
  std::unordered_map<SymbolCacheKey, std::vector<SymbolEntry>,
                     SymbolCacheKeyHash>
      entries_{};
  std::deque<SymbolCacheKey> order_{};
  std::unordered_map<std::string, SymbolCacheKey> latest_by_path_{};
  std::size_t hits_{0};
  std::size_t misses_{0};
};

class SymbolIndex {
 public:
  [[nodiscard]] static bool SupportsPath(std::string_view file_path) noexcept;

  [[nodiscard]] static Result<std::vector<SymbolEntry>> ExtractFileSymbols(
      std::string_view file_path, std::string_view source);

  [[nodiscard]] static Result<std::vector<SymbolEntry>> IndexFile(
      const std::string& file_path, SymbolCache* cache = nullptr);

  [[nodiscard]] static Result<std::vector<FileOutline>> BuildRepoOutline(
      const std::string& target_path, std::size_t max_files = 100,
      SymbolCache* cache = nullptr);

  [[nodiscard]] static Result<SymbolSnippet> ReadSymbol(
      const std::string& file_path, std::string_view symbol_query,
      SymbolCache* cache = nullptr);

  static void ClearDefaultCache() noexcept;
};

}  // namespace pike::code_intel
