#include "SessionMedia.hpp"

#include "pike/support/ImageUtils.hpp"

#include <filesystem>
#include <system_error>

namespace pike::session {

void SessionMedia::UseDurableStore(std::string data_dir) {
  durable_.emplace(std::move(data_dir));
}

const pike::MediaBlobStore* SessionMedia::DurableStore() const noexcept {
  return durable_.has_value() ? &*durable_ : nullptr;
}

Result<pike::MediaRef> SessionMedia::Store(std::span<const std::uint8_t> bytes,
                                           std::string filename) {
  if (durable_.has_value()) {
    return durable_->StoreBytes(bytes, std::move(filename));
  }
  PIKE_ASSIGN_OR_RETURN(const pike::ValidatedMedia validated,
                        pike::ValidateMediaBytes(bytes));
  memory_blobs_.try_emplace(
      validated.sha256,
      std::string{reinterpret_cast<const char*>(bytes.data()), bytes.size()});
  return pike::MediaRef{
      .sha256 = validated.sha256,
      .mime_type = validated.mime_type,
      .byte_size = validated.byte_size,
      .filename = std::move(filename),
      .page_count = validated.page_count,
  };
}

Result<std::string> SessionMedia::Read(std::string_view sha256) const {
  if (const auto it = memory_blobs_.find(std::string{sha256});
      it != memory_blobs_.end()) {
    return it->second;
  }
  if (durable_.has_value()) {
    return durable_->ReadBytes(sha256);
  }
  return Fail(ErrorCode::kNotFound,
              "media blob not found: " + std::string{sha256});
}

bool SessionMedia::HasBlob(const std::string& sha256) const {
  if (memory_blobs_.contains(sha256)) return true;
  if (!durable_.has_value()) return false;
  const auto path = durable_->BlobPath(sha256);
  if (!path.has_value()) return false;
  std::error_code ec;
  return std::filesystem::exists(*path, ec) && !ec;
}

Result<std::string> SessionMedia::ReadBase64(std::string_view sha256) {
  const std::string key{sha256};
  if (const auto it = base64_index_.find(key); it != base64_index_.end()) {
    if (HasBlob(key)) {
      base64_lru_.splice(base64_lru_.begin(), base64_lru_, it->second);
      return it->second->second;
    }
    base64_bytes_ -= it->second->second.size();
    base64_lru_.erase(it->second);
    base64_index_.erase(it);
    return Fail(ErrorCode::kNotFound, "media blob not found: " + key);
  }
  auto raw = Read(sha256);
  if (!raw.has_value()) {
    return std::unexpected(raw.error());
  }
  std::string b64 = pike::Base64Encode(std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(raw->data()), raw->size()});
  if (b64.size() <= pike::kMaxActiveBase64Bytes) {
    while (!base64_lru_.empty() &&
           base64_bytes_ + b64.size() > pike::kMaxActiveBase64Bytes) {
      const auto& oldest = base64_lru_.back();
      base64_bytes_ -= oldest.second.size();
      base64_index_.erase(oldest.first);
      base64_lru_.pop_back();
    }
    base64_lru_.emplace_front(key, b64);
    base64_index_.emplace(key, base64_lru_.begin());
    base64_bytes_ += b64.size();
  }
  return b64;
}

}  // namespace pike::session
