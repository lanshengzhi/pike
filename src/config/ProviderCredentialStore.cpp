#include "pike/config/ProviderCredentialStore.hpp"

#include "ConfigUtil.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/Frontmatter.hpp"

#include <glaze/glaze.hpp>

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace pike::config {

// Named (not anonymous) so glaze reflection instantiates cleanly across TUs.
namespace provider_credentials_wire {

constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};

struct StoreWire {
  std::uint32_t version{1};
  std::map<std::string, ProviderCredential> providers{};
};

}  // namespace provider_credentials_wire

namespace {

class ScopedFd {
 public:
  explicit ScopedFd(int fd = -1) noexcept : fd_(fd) {}
  ~ScopedFd() { Close(); }
  ScopedFd(const ScopedFd&) = delete;
  ScopedFd& operator=(const ScopedFd&) = delete;
  ScopedFd(ScopedFd&& other) noexcept : fd_(other.fd_) { other.fd_ = -1; }
  ScopedFd& operator=(ScopedFd&& other) noexcept {
    if (this != &other) {
      Close();
      fd_ = other.fd_;
      other.fd_ = -1;
    }
    return *this;
  }

  [[nodiscard]] int get() const noexcept { return fd_; }
  int release() noexcept {
    const int fd = fd_;
    fd_ = -1;
    return fd;
  }
  int Close() noexcept {
    if (fd_ < 0) {
      return 0;
    }
    const int rc = ::close(fd_);
    fd_ = -1;
    return rc;
  }

 private:
  int fd_{-1};
};

std::string DirectoryOf(const std::string& path) {
  const std::size_t slash = path.find_last_of('/');
  if (slash == std::string::npos) {
    return ".";
  }
  if (slash == 0) {
    return "/";
  }
  return path.substr(0, slash);
}

std::string FormatOctalMode(mode_t mode) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "%04o", static_cast<unsigned>(mode & 0777));
  return std::string{buf};
}

std::int64_t NowUnixSeconds() noexcept {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

pike::Status MakeDirectories0700(const std::string& path) {
  if (path.empty() || path == ".") {
    return pike::Ok();
  }
  std::string prefix;
  std::size_t start = 0;
  if (path.front() == '/') {
    prefix = "/";
    start = 1;
  }
  while (start <= path.size()) {
    const std::size_t slash = path.find('/', start);
    const std::string component = path.substr(
        start, slash == std::string::npos ? std::string::npos : slash - start);
    if (!component.empty()) {
      if (!prefix.empty() && prefix.back() != '/') {
        prefix.push_back('/');
      }
      prefix += component;
      if (::mkdir(prefix.c_str(), 0700) == 0) {
        if (::chmod(prefix.c_str(), 0700) != 0) {
          return pike::Fail(pike::ErrorCode::kIoError,
                            "cannot set mode 0700 on credential directory '" +
                                prefix + "': " + std::strerror(errno));
        }
      } else if (errno != EEXIST) {
        return pike::Fail(pike::ErrorCode::kIoError,
                          "cannot create credential directory '" + prefix +
                              "': " + std::strerror(errno));
      }
      struct stat info{};
      if (::stat(prefix.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) {
        return pike::Fail(
            pike::ErrorCode::kIoError,
            "credential path component '" + prefix + "' is not a directory");
      }
    }
    if (slash == std::string::npos) {
      break;
    }
    start = slash + 1;
  }
  return pike::Ok();
}

pike::Status WriteAll(int fd, std::string_view bytes) {
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const ssize_t n = ::write(fd, bytes.data() + offset, bytes.size() - offset);
    if (n > 0) {
      offset += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot write provider credential store: " +
                          std::string{std::strerror(errno)});
  }
  return pike::Ok();
}

pike::Status CheckStatSecurity(const std::string& path, const struct stat& st) {
  if (S_ISLNK(st.st_mode)) {
    return pike::Fail(pike::ErrorCode::kPermissionDenied,
                      "refusing to load provider credential store '" + path +
                          "' because it is a symlink; replace it with a "
                          "regular file and run: chmod 600 " +
                          path);
  }
  if (!S_ISREG(st.st_mode)) {
    return pike::Fail(pike::ErrorCode::kPermissionDenied,
                      "refusing to load provider credential store '" + path +
                          "' because it is not a regular file");
  }
  if ((st.st_mode & 077) != 0) {
    return pike::Fail(
        pike::ErrorCode::kPermissionDenied,
        "refusing to load provider credential store '" + path +
            "' with unsafe permissions " + FormatOctalMode(st.st_mode) +
            " (group/world access prohibited). Run: chmod 600 " + path);
  }
  return pike::Ok();
}

// Non-blocking advisory flock guard on `<credentials_path>.lock`: never blocks
// the single-threaded reactor thread; returns kBusy on contention.
class CredentialFileLock {
 public:
  CredentialFileLock() = default;
  ~CredentialFileLock() { Release(); }
  CredentialFileLock(const CredentialFileLock&) = delete;
  CredentialFileLock& operator=(const CredentialFileLock&) = delete;
  CredentialFileLock(CredentialFileLock&& other) noexcept : fd_(other.fd_) {
    other.fd_ = -1;
  }
  CredentialFileLock& operator=(CredentialFileLock&& other) noexcept {
    if (this != &other) {
      Release();
      fd_ = other.fd_;
      other.fd_ = -1;
    }
    return *this;
  }

  static pike::Result<CredentialFileLock> Acquire(const std::string& store_path,
                                                  bool exclusive) {
    const std::string lock_path = store_path + ".lock";
    const int fd = ::open(lock_path.c_str(),
                          O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
      const int err = errno;
      const auto code = (err == ELOOP) ? pike::ErrorCode::kPermissionDenied
                                       : pike::ErrorCode::kIoError;
      return pike::Fail(code, "cannot open provider credential store lock '" +
                                  lock_path + "': " + std::strerror(err));
    }
    (void)::fchmod(fd, 0600);
    const int op = (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB;
    if (::flock(fd, op) != 0) {
      const int err = errno;
      (void)::close(fd);
      if (err == EWOULDBLOCK || err == EAGAIN) {
        return pike::Fail(
            pike::ErrorCode::kBusy,
            "provider credential store lock '" + lock_path + "' is busy");
      }
      return pike::Fail(pike::ErrorCode::kIoError,
                        "cannot acquire provider credential store lock '" +
                            lock_path + "': " + std::strerror(err));
    }
    CredentialFileLock lock;
    lock.fd_ = fd;
    return lock;
  }

 private:
  void Release() noexcept {
    if (fd_ >= 0) {
      (void)::flock(fd_, LOCK_UN);
      (void)::close(fd_);
      fd_ = -1;
    }
  }

  int fd_{-1};
};

pike::Result<std::map<std::string, ProviderCredential>> ReadStoreUnlocked(
    const std::string& path) {
  struct stat lst{};
  if (::lstat(path.c_str(), &lst) != 0) {
    if (errno == ENOENT) {
      return std::map<std::string, ProviderCredential>{};
    }
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat provider credential store '" + path +
                          "': " + std::strerror(errno));
  }
  PIKE_TRY(CheckStatSecurity(path, lst));

  const int raw_fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (raw_fd < 0) {
    if (errno == ENOENT) {
      return std::map<std::string, ProviderCredential>{};
    }
    if (errno == ELOOP) {
      return pike::Fail(pike::ErrorCode::kPermissionDenied,
                        "refusing to load provider credential store '" + path +
                            "' because it is a symlink; replace it with a "
                            "regular file and run: chmod 600 " +
                            path);
    }
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot open provider credential store '" + path +
                          "': " + std::strerror(errno));
  }
  ScopedFd fd{raw_fd};

  struct stat fst{};
  if (::fstat(fd.get(), &fst) != 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot fstat provider credential store '" + path +
                          "': " + std::strerror(errno));
  }
  PIKE_TRY(CheckStatSecurity(path, fst));

  std::string content;
  char buffer[4096];
  while (true) {
    const ssize_t n = ::read(fd.get(), buffer, sizeof(buffer));
    if (n > 0) {
      content.append(buffer, static_cast<std::size_t>(n));
      continue;
    }
    if (n == 0) {
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot read provider credential store '" + path +
                          "': " + std::strerror(errno));
  }
  (void)fd.Close();

  const std::string stripped = StripUtf8Bom(content);
  if (detail::TrimAscii(stripped).empty()) {
    return std::map<std::string, ProviderCredential>{};
  }

  provider_credentials_wire::StoreWire wire{};
  if (const auto ec =
          glz::read<provider_credentials_wire::kReadOpts>(wire, stripped);
      ec) {
    return pike::Fail(pike::ErrorCode::kParseError,
                      "malformed provider credential store '" + path +
                          "': " + glz::format_error(ec, stripped));
  }
  return wire.providers;
}

pike::Status WriteStoreAtomicUnlocked(
    const std::string& path,
    const std::map<std::string, ProviderCredential>& providers) {
  provider_credentials_wire::StoreWire wire{
      .version = 1,
      .providers = providers,
  };
  std::string json;
  if (const auto ec = glz::write<glz::opts{.prettify = true}>(wire, json); ec) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "failed to encode provider credential store: " +
                          glz::format_error(ec, json));
  }
  json.push_back('\n');

  static std::uint64_t next_tmp_seq = 0;
  std::string temp_path;
  int raw_fd = -1;
  int last_err = 0;
  for (int attempt = 0; attempt < 32; ++attempt) {
    temp_path = path + ".tmp." + std::to_string(::getpid()) + "." +
                std::to_string(++next_tmp_seq);
    raw_fd = ::open(temp_path.c_str(),
                    O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (raw_fd >= 0) {
      break;
    }
    last_err = errno;
    if (last_err != EEXIST) {
      break;
    }
  }
  if (raw_fd < 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot create temp file for provider credential store "
                      "'" +
                          path + "': " + std::strerror(last_err));
  }

  ScopedFd fd{raw_fd};
  if (::fchmod(fd.get(), 0600) != 0) {
    const int saved = errno;
    (void)fd.Close();
    (void)::unlink(temp_path.c_str());
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot set mode 0600 on provider credential store: " +
                          std::string{std::strerror(saved)});
  }

  if (const pike::Status written = WriteAll(fd.get(), json);
      !written.has_value()) {
    (void)fd.Close();
    (void)::unlink(temp_path.c_str());
    return written;
  }

  if (::fsync(fd.get()) != 0) {
    const int saved = errno;
    (void)fd.Close();
    (void)::unlink(temp_path.c_str());
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot flush provider credential store: " +
                          std::string{std::strerror(saved)});
  }

  if (fd.Close() != 0) {
    const int saved = errno;
    (void)::unlink(temp_path.c_str());
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot close provider credential store temp file: " +
                          std::string{std::strerror(saved)});
  }

  if (::rename(temp_path.c_str(), path.c_str()) != 0) {
    const int saved = errno;
    (void)::unlink(temp_path.c_str());
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot publish provider credential store '" + path +
                          "': " + std::strerror(saved));
  }

  return pike::Ok();
}

}  // namespace

ProviderCredentialStore::ProviderCredentialStore(std::string_view data_dir)
    : credentials_path_(data_dir.empty() ? std::string{}
                                         : ProviderCredentialsPath(data_dir)) {}

pike::Result<std::map<std::string, ProviderCredential>>
ProviderCredentialStore::LoadAll() const {
  if (credentials_path_.empty()) {
    return std::map<std::string, ProviderCredential>{};
  }

  // Fast path & fail-closed pre-check before touching the lock file: avoid
  // creating directories or `.lock` files when the store does not exist yet or
  // fails security validation.
  struct stat lst{};
  if (::lstat(credentials_path_.c_str(), &lst) != 0) {
    if (errno == ENOENT) {
      return std::map<std::string, ProviderCredential>{};
    }
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat provider credential store '" +
                          credentials_path_ + "': " + std::strerror(errno));
  }
  PIKE_TRY(CheckStatSecurity(credentials_path_, lst));

  auto lock =
      CredentialFileLock::Acquire(credentials_path_, /*exclusive=*/false);
  if (!lock.has_value()) {
    // Propagate contention (`kBusy`) and security errors; tolerate read-only
    // directories where `.lock` cannot be created only if the store itself is
    // readable.
    if (lock.error().code == pike::ErrorCode::kBusy ||
        lock.error().code == pike::ErrorCode::kPermissionDenied) {
      return std::unexpected(std::move(lock).error());
    }
  }
  return ReadStoreUnlocked(credentials_path_);
}

pike::Result<std::optional<ProviderCredential>> ProviderCredentialStore::Get(
    std::string_view provider_name) const {
  PIKE_ASSIGN_OR_RETURN(const auto all, LoadAll());
  if (provider_name.empty()) {
    return std::optional<ProviderCredential>{std::nullopt};
  }
  const auto it = all.find(std::string{provider_name});
  if (it == all.end()) {
    return std::optional<ProviderCredential>{std::nullopt};
  }
  return std::optional<ProviderCredential>{it->second};
}

pike::Result<bool> ProviderCredentialStore::Has(
    std::string_view provider_name) const {
  PIKE_ASSIGN_OR_RETURN(const auto cred, Get(provider_name));
  return cred.has_value() && !cred->api_key.empty();
}

pike::Status ProviderCredentialStore::Set(std::string_view provider_name,
                                          std::string_view api_key) const {
  if (credentials_path_.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot write provider credentials: data_dir is empty");
  }
  if (provider_name.empty()) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "cannot write provider credential: provider_name is empty");
  }
  if (api_key.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot write provider credential: api_key is empty");
  }

  PIKE_TRY(MakeDirectories0700(DirectoryOf(credentials_path_)));
  PIKE_ASSIGN_OR_RETURN(
      const auto lock,
      CredentialFileLock::Acquire(credentials_path_, /*exclusive=*/true));
  (void)lock;

  PIKE_ASSIGN_OR_RETURN(auto providers, ReadStoreUnlocked(credentials_path_));
  providers[std::string{provider_name}] = ProviderCredential{
      .api_key = std::string{api_key},
      .updated_at_unix_sec = NowUnixSeconds(),
  };
  return WriteStoreAtomicUnlocked(credentials_path_, providers);
}

pike::Result<bool> ProviderCredentialStore::Remove(
    std::string_view provider_name) const {
  if (credentials_path_.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot remove provider credential: data_dir is empty");
  }
  if (provider_name.empty()) {
    return false;
  }

  struct stat lst{};
  if (::lstat(credentials_path_.c_str(), &lst) != 0) {
    if (errno == ENOENT) {
      return false;
    }
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat provider credential store '" +
                          credentials_path_ + "': " + std::strerror(errno));
  }
  PIKE_TRY(CheckStatSecurity(credentials_path_, lst));

  PIKE_ASSIGN_OR_RETURN(
      const auto lock,
      CredentialFileLock::Acquire(credentials_path_, /*exclusive=*/true));
  (void)lock;

  PIKE_ASSIGN_OR_RETURN(auto providers, ReadStoreUnlocked(credentials_path_));
  if (providers.erase(std::string{provider_name}) == 0) {
    return false;
  }
  PIKE_TRY(WriteStoreAtomicUnlocked(credentials_path_, providers));
  return true;
}

}  // namespace pike::config
