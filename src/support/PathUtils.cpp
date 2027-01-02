#include "pike/support/PathUtils.hpp"

#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace pike {
namespace {

namespace fs = std::filesystem;

std::string TrimAsciiWhitespace(std::string_view sv) {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' ||
                         sv.front() == '\r' || sv.front() == '\n')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' ||
                         sv.back() == '\r' || sv.back() == '\n')) {
    sv.remove_suffix(1);
  }
  return std::string{sv};
}

int HexNibble(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

bool StartsWithCaseInsensitive(std::string_view sv,
                               std::string_view prefix) noexcept {
  if (sv.size() < prefix.size()) return false;
  for (std::size_t i = 0; i < prefix.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(sv[i])) !=
        std::tolower(static_cast<unsigned char>(prefix[i]))) {
      return false;
    }
  }
  return true;
}

Result<std::optional<std::string>> MaybeDecodeFileUri(std::string_view sv) {
  if (!StartsWithCaseInsensitive(sv, "file://")) {
    return std::optional<std::string>{std::nullopt};
  }
  std::string_view rest = sv.substr(7U);
  if (StartsWithCaseInsensitive(rest, "localhost/")) {
    rest.remove_prefix(9U);  // Keep leading '/'
  } else if (!rest.starts_with('/')) {
    return Fail(ErrorCode::kInvalidArgument,
                "unsupported non-local file:// URI host");
  }
  std::string decoded;
  decoded.reserve(rest.size());
  for (std::size_t i = 0; i < rest.size(); ++i) {
    if (rest[i] == '%' && i + 2U < rest.size()) {
      const int hi = HexNibble(rest[i + 1U]);
      const int lo = HexNibble(rest[i + 2U]);
      if (hi >= 0 && lo >= 0) {
        const auto byte = static_cast<char>((hi << 4) | lo);
        if (byte == '\0') {
          return Fail(ErrorCode::kInvalidArgument,
                      "file:// URI decodes to an embedded NUL byte");
        }
        decoded.push_back(byte);
        i += 2U;
        continue;
      }
    }
    decoded.push_back(rest[i]);
  }
  return std::optional<std::string>{std::move(decoded)};
}

std::string StripAtPrefix(std::string_view sv) {
  std::string cleaned = TrimAsciiWhitespace(sv);
  if (cleaned.starts_with('@')) {
    cleaned.erase(0, 1);
    cleaned = TrimAsciiWhitespace(cleaned);
  }
  return cleaned;
}

std::string NormalizeUnicodeSpaces(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  for (std::size_t i = 0; i < raw.size();) {
    const auto b0 = static_cast<unsigned char>(raw[i]);
    if (b0 == 0xC2 && i + 1 < raw.size() &&
        static_cast<unsigned char>(raw[i + 1]) == 0xA0) {
      out.push_back(' ');
      i += 2;
      continue;
    }
    if (b0 == 0xE2 && i + 2 < raw.size()) {
      const auto b1 = static_cast<unsigned char>(raw[i + 1]);
      const auto b2 = static_cast<unsigned char>(raw[i + 2]);
      if ((b1 == 0x80 && ((b2 >= 0x80 && b2 <= 0x8A) || b2 == 0xAF)) ||
          (b1 == 0x81 && b2 == 0x9F)) {
        out.push_back(' ');
        i += 3;
        continue;
      }
    }
    if (b0 == 0xE3 && i + 2 < raw.size() &&
        static_cast<unsigned char>(raw[i + 1]) == 0x80 &&
        static_cast<unsigned char>(raw[i + 2]) == 0x80) {
      out.push_back(' ');
      i += 3;
      continue;
    }
    out.push_back(raw[i]);
    ++i;
  }
  return out;
}

std::string ResolveHomeDir() {
  if (const char* home_env = std::getenv("HOME");
      home_env != nullptr && home_env[0] != '\0') {
    return std::string{home_env};
  }
  const long sys_size = ::sysconf(_SC_GETPW_R_SIZE_MAX);
  std::size_t buf_size =
      sys_size > 0 ? static_cast<std::size_t>(sys_size) : std::size_t{16384};
  constexpr std::size_t kMaxPasswdBufSize = std::size_t{1024} * 1024;
  struct passwd pwd{};
  struct passwd* result = nullptr;
  for (;;) {
    std::vector<char> buf(buf_size);
    const int rc =
        ::getpwuid_r(::getuid(), &pwd, buf.data(), buf.size(), &result);
    if (rc == 0) {
      if (result != nullptr && result->pw_dir != nullptr &&
          result->pw_dir[0] != '\0') {
        return std::string{result->pw_dir};
      }
      return {};
    }
    if (rc != ERANGE || buf_size >= kMaxPasswdBufSize) {
      return {};
    }
    buf_size = std::min(buf_size * 2, kMaxPasswdBufSize);
  }
}

fs::path ExpandHomePrefix(std::string_view raw, std::string_view home_dir) {
  if (!home_dir.empty()) {
    if (raw == "~") {
      return fs::path{home_dir};
    }
    if (raw.starts_with("~/")) {
      return fs::path{home_dir} / raw.substr(2);
    }
  }
  return fs::path{raw};
}

fs::path NormalizeLexical(const fs::path& p) {
  std::string s = p.lexically_normal().generic_string();
  while (s.size() > 1 && s.back() == '/') {
    s.pop_back();
  }
  return fs::path{s};
}

Result<fs::path> CurrentProcessCwd() {
  std::error_code ec;
  fs::path proc_cwd = fs::current_path(ec);
  if (ec || proc_cwd.empty()) {
    return Fail(ErrorCode::kIoError,
                "cannot determine current working directory: " +
                    (ec ? ec.message() : std::string{"empty path"}));
  }
  return NormalizeLexical(proc_cwd);
}

Result<fs::path> ResolveBaseDir(std::string_view cwd,
                                std::string_view home_dir) {
  const std::string cleaned = NormalizePathInput(cwd);
  if (cleaned.empty()) {
    return CurrentProcessCwd();
  }
  fs::path base = ExpandHomePrefix(cleaned, home_dir);
  if (base.is_relative()) {
    PIKE_ASSIGN_OR_RETURN(const fs::path proc_cwd, CurrentProcessCwd());
    base = proc_cwd / base;
  }
  return NormalizeLexical(base);
}

Result<fs::path> ResolveAbsolutePath(std::string_view cleaned,
                                     std::string_view cwd,
                                     std::string_view home_dir) {
  if (cleaned.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "path must not be empty");
  }
  fs::path expanded = ExpandHomePrefix(cleaned, home_dir);
  if (expanded.is_relative()) {
    PIKE_ASSIGN_OR_RETURN(const fs::path base_dir,
                          ResolveBaseDir(cwd, home_dir));
    expanded = base_dir / expanded;
  }
  return expanded;
}

Result<std::string> ResolveSingleCleaned(std::string_view cleaned,
                                         std::string_view cwd,
                                         std::string_view home_dir) {
  PIKE_ASSIGN_OR_RETURN(const auto expanded,
                        ResolveAbsolutePath(cleaned, cwd, home_dir));
  return NormalizeLexical(expanded).generic_string();
}

Result<std::string> DecodePathPrefix(std::string_view raw_path) {
  const std::string stripped = StripAtPrefix(raw_path);
  if (stripped.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "path must not be empty");
  }
  PIKE_ASSIGN_OR_RETURN(std::optional<std::string> decoded_uri,
                        MaybeDecodeFileUri(stripped));
  if (decoded_uri.has_value()) {
    if (decoded_uri->empty()) {
      return Fail(ErrorCode::kInvalidArgument, "path must not be empty");
    }
    return std::move(*decoded_uri);
  }
  return stripped;
}

}  // namespace

std::string NormalizePathInput(std::string_view raw_path) {
  return StripAtPrefix(NormalizeUnicodeSpaces(raw_path));
}

Result<std::vector<std::string>> ResolvePathCandidates(
    std::string_view raw_path, std::string_view cwd) {
  if (raw_path.find('\0') != std::string_view::npos) {
    return Fail(ErrorCode::kInvalidArgument,
                "path contains an embedded NUL byte");
  }
  if (cwd.find('\0') != std::string_view::npos) {
    return Fail(ErrorCode::kInvalidArgument,
                "working directory contains an embedded NUL byte");
  }

  PIKE_ASSIGN_OR_RETURN(const std::string literal_cleaned,
                        DecodePathPrefix(raw_path));
  const std::string normalized_cleaned =
      TrimAsciiWhitespace(NormalizeUnicodeSpaces(literal_cleaned));
  if (normalized_cleaned.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "path must not be empty");
  }

  const std::string home_dir = ResolveHomeDir();
  PIKE_ASSIGN_OR_RETURN(std::string literal_resolved,
                        ResolveSingleCleaned(literal_cleaned, cwd, home_dir));

  std::vector<std::string> out;
  out.push_back(std::move(literal_resolved));

  if (!normalized_cleaned.empty() && normalized_cleaned != literal_cleaned) {
    PIKE_ASSIGN_OR_RETURN(
        std::string norm_resolved,
        ResolveSingleCleaned(normalized_cleaned, cwd, home_dir));
    if (norm_resolved != out.front()) {
      out.push_back(std::move(norm_resolved));
    }
  }
  return out;
}

Result<std::string> ResolveDirectoryToCwd(std::string_view raw_path,
                                          std::string_view cwd) {
  if (raw_path.contains('\0') || cwd.contains('\0')) {
    return Fail(ErrorCode::kInvalidArgument,
                "path contains an embedded NUL byte");
  }
  PIKE_ASSIGN_OR_RETURN(const auto input, DecodePathPrefix(raw_path));
  PIKE_ASSIGN_OR_RETURN(const auto absolute,
                        ResolveAbsolutePath(input, cwd, ResolveHomeDir()));
  std::error_code ec;
  const auto resolved = fs::canonical(absolute, ec);
  if (ec || !fs::is_directory(resolved, ec)) {
    return Fail(ErrorCode::kInvalidArgument,
                "expected an existing directory: " + std::string{raw_path});
  }
  return resolved.string();
}

Result<std::string> ResolvePathToCwd(std::string_view raw_path,
                                     std::string_view cwd) {
  PIKE_ASSIGN_OR_RETURN(std::vector<std::string> candidates,
                        ResolvePathCandidates(raw_path, cwd));
  return std::move(candidates.back());
}

Result<std::string> ResolveBestPathToCwd(std::string_view raw_path,
                                         std::string_view cwd) {
  PIKE_ASSIGN_OR_RETURN(std::vector<std::string> candidates,
                        ResolvePathCandidates(raw_path, cwd));
  if (candidates.size() == 1U) {
    return std::move(candidates.front());
  }
  for (std::string& cand : candidates) {
    struct stat st{};
    if (::lstat(cand.c_str(), &st) == 0) {
      return std::move(cand);
    }
  }
  return std::move(candidates.back());
}

}  // namespace pike
