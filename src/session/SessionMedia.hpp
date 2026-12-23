#pragma once

#include "pike/support/MediaBlobStore.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace pike::session {

// One session's attachment bytes. A session with a durable store keeps them in
// the content-addressed Media Blob Store; any other session keeps them in
// memory for its lifetime. Base64 encodings handed to inference are cached up
// to `kMaxActiveBase64Bytes`, evicting the least recently used first.
class SessionMedia {
 public:
  // Stores every later attachment under `<data_dir>/blobs/`.
  void UseDurableStore(std::string data_dir);
  // Null while attachments live only in memory.
  [[nodiscard]] const pike::MediaBlobStore* DurableStore() const noexcept;

  [[nodiscard]] Result<pike::MediaRef> Store(
      std::span<const std::uint8_t> bytes, std::string filename);
  [[nodiscard]] Result<std::string> Read(std::string_view sha256) const;
  // Fails with kNotFound, and drops the cached encoding, once the blob behind
  // a cached encoding is gone.
  [[nodiscard]] Result<std::string> ReadBase64(std::string_view sha256);

 private:
  using Base64LruList = std::list<std::pair<std::string, std::string>>;

  [[nodiscard]] bool HasBlob(const std::string& sha256) const;

  std::optional<pike::MediaBlobStore> durable_{};
  std::unordered_map<std::string, std::string> memory_blobs_{};
  Base64LruList base64_lru_{};
  std::unordered_map<std::string, Base64LruList::iterator> base64_index_{};
  std::size_t base64_bytes_{0};
};

}  // namespace pike::session
