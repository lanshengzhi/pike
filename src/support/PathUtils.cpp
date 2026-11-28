#include "pike/support/PathUtils.hpp"

#include <pwd.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <filesystem>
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

}  // namespace

std::string NormalizePathInput(std::string_view raw_path) {
  std::string cleaned = TrimAsciiWhitespace(NormalizeUnicodeSpaces(raw_path));
  if (cleaned.starts_with('@')) {
    cleaned.erase(0, 1);
    cleaned = TrimAsciiWhitespace(cleaned);
  }
  return cleaned;
}

Result<std::string> ResolvePathToCwd(std::string_view raw_path,
                                     std::string_view cwd) {
  if (raw_path.find('\0') != std::string_view::npos) {
    return Fail(ErrorCode::kInvalidArgument,
                "path contains an embedded NUL byte");
  }
  if (cwd.find('\0') != std::string_view::npos) {
    return Fail(ErrorCode::kInvalidArgument,
                "working directory contains an embedded NUL byte");
  }

  const std::string cleaned = NormalizePathInput(raw_path);
  if (cleaned.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "path must not be empty");
  }

  const std::string home_dir = ResolveHomeDir();
  fs::path expanded = ExpandHomePrefix(cleaned, home_dir);
  if (expanded.is_relative()) {
    PIKE_ASSIGN_OR_RETURN(const fs::path base_dir,
                          ResolveBaseDir(cwd, home_dir));
    expanded = base_dir / expanded;
  }
  return NormalizeLexical(expanded).generic_string();
}

}  // namespace pike
