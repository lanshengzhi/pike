#include "BuiltinFileTools.hpp"

#include "EditMatch.hpp"
#include "ReadKernel.hpp"
#include "UnifiedDiff.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace pike::tools::detail {
namespace {

DeviceInode IdentityOf(const struct stat& st) noexcept {
  return DeviceInode{.device = st.st_dev, .inode = st.st_ino};
}

bool MatchesIdentity(const struct stat& st,
                     const DeviceInode& identity) noexcept {
  return st.st_dev == identity.device && st.st_ino == identity.inode;
}

pike::Error TargetChanged(std::string_view action, std::string_view path) {
  return pike::MakeError(
      pike::ErrorCode::kInvalidArgument,
      "cannot " + std::string{action} + " '" + std::string{path} +
          "': target changed after authorization (possible symlink swap)");
}

struct OpenedRegularFile {
  pike::UniqueFd fd{};
  DeviceInode identity{};
};

pike::Result<OpenedRegularFile> OpenRegularFile(
    const std::string& path, std::string_view display_path,
    std::optional<DeviceInode> expected_identity = std::nullopt) {
  struct stat st{};
  if (::stat(path.c_str(), &st) != 0) {
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "cannot open '" + std::string{display_path} +
                          "': " + std::strerror(errno));
  }
  if (!S_ISREG(st.st_mode)) {
    if (expected_identity.has_value()) {
      return std::unexpected(TargetChanged("open", display_path));
    }
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "cannot open '" + std::string{display_path} + "': not a regular file");
  }
  if (expected_identity.has_value() &&
      !MatchesIdentity(st, *expected_identity)) {
    return std::unexpected(TargetChanged("open", display_path));
  }
  const int raw_fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (raw_fd < 0) {
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "cannot open '" + std::string{display_path} +
                          "': " + std::strerror(errno));
  }
  pike::UniqueFd fd{raw_fd};
  struct stat opened{};
  if (::fstat(fd.Get(), &opened) != 0) {
    const int saved = errno;
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat '" + std::string{display_path} +
                          "': " + std::strerror(saved));
  }
  if (!S_ISREG(opened.st_mode)) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "cannot open '" + std::string{display_path} + "': not a regular file");
  }
  if (!MatchesIdentity(opened, IdentityOf(st)) ||
      (expected_identity.has_value() &&
       !MatchesIdentity(opened, *expected_identity))) {
    return std::unexpected(TargetChanged("open", display_path));
  }
  const int flags = ::fcntl(fd.Get(), F_GETFL);
  if (flags >= 0 && (flags & O_NONBLOCK) != 0) {
    (void)::fcntl(fd.Get(), F_SETFL, flags & ~O_NONBLOCK);
  }
  return OpenedRegularFile{.fd = std::move(fd), .identity = IdentityOf(opened)};
}

struct FileSnapshot {
  std::string data{};
  DeviceInode identity{};
};

pike::Result<FileSnapshot> ReadWholeFile(
    const std::string& path, std::size_t max_bytes,
    std::optional<DeviceInode> expected_identity = std::nullopt) {
  PIKE_ASSIGN_OR_RETURN(OpenedRegularFile opened,
                        OpenRegularFile(path, path, expected_identity));
  std::string data;
  std::array<char, 16384> buffer{};
  for (;;) {
    const ssize_t n = ::read(opened.fd.Get(), buffer.data(), buffer.size());
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return pike::Fail(pike::ErrorCode::kIoError,
                        "cannot read '" + path + "': " + std::strerror(errno));
    }
    if (n == 0) {
      break;
    }
    const std::size_t room = max_bytes - std::min(max_bytes, data.size());
    const std::size_t take = std::min(room, static_cast<std::size_t>(n));
    data.append(buffer.data(), take);
    if (take < static_cast<std::size_t>(n)) {
      return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                        "file '" + path + "' exceeds the readable size limit");
    }
  }
  return FileSnapshot{.data = std::move(data), .identity = opened.identity};
}

struct UnlinkGuard {
  explicit UnlinkGuard(std::string p) noexcept : path(std::move(p)) {}
  ~UnlinkGuard() noexcept {
    if (armed && !path.empty()) {
      (void)::unlink(path.c_str());
    }
  }
  UnlinkGuard(const UnlinkGuard&) = delete;
  UnlinkGuard& operator=(const UnlinkGuard&) = delete;
  UnlinkGuard(UnlinkGuard&&) = delete;
  UnlinkGuard& operator=(UnlinkGuard&&) = delete;
  std::string path{};
  bool armed{true};
};

// Atomic temp-file write + rename guarded by pre-write and pre-rename
// `DeviceInode` File Identity verification, reusing `pike::WriteAllFd` and
// `pike::DirectoryOfPath`.
pike::Status WriteFileAtomicallyWithIdentity(
    const std::string& path, std::string_view content, mode_t default_mode,
    std::optional<DeviceInode> expected_identity) {
  struct stat before{};
  bool found_regular = false;
  DeviceInode before_identity{};
  mode_t effective_mode = default_mode;

  if (::lstat(path.c_str(), &before) == 0) {
    if (!S_ISREG(before.st_mode)) {
      if (expected_identity.has_value()) {
        return std::unexpected(TargetChanged("write", path));
      }
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "cannot write '" + path + "': not a regular file");
    }
    found_regular = true;
    before_identity = IdentityOf(before);
    effective_mode = before.st_mode & 07777;
    if (expected_identity.has_value() &&
        !(before_identity == *expected_identity)) {
      return std::unexpected(TargetChanged("write", path));
    }
  } else if (errno != ENOENT) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat '" + path + "': " + std::strerror(errno));
  }
  if (expected_identity.has_value() && !found_regular) {
    return std::unexpected(TargetChanged("write", path));
  }

  const std::string parent_dir = pike::DirectoryOfPath(path);
  const std::size_t slash = path.find_last_of('/');
  const std::string_view base_name =
      slash == std::string::npos ? std::string_view{path}
                                 : std::string_view{path}.substr(slash + 1U);
  std::string tmp_template =
      (parent_dir == "/" ? std::string{"/"} : (parent_dir + "/")) +
      ".pike-tmp-" + std::string{base_name} + ".XXXXXX";
  pike::UniqueFd tmp_fd{::mkostemp(tmp_template.data(), O_CLOEXEC)};
  if (!tmp_fd) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot create temporary file for '" + path +
                          "': " + std::strerror(errno));
  }
  UnlinkGuard cleanup{tmp_template};

  mode_t target_mode = effective_mode;
  if (!found_regular) {
    const mode_t cur_umask = ::umask(0);
    ::umask(cur_umask);
    target_mode = default_mode & ~cur_umask;
  }
  if (::fchmod(tmp_fd.Get(), target_mode) != 0) {
    const int saved = errno;
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot set permissions on temporary file for '" + path +
                          "': " + std::strerror(saved))
        .WithSysOrHttpCode(saved);
  }

  PIKE_TRY(pike::WriteAllFd(tmp_fd.Get(), content, "'" + path + "'"));

  if (::fsync(tmp_fd.Get()) != 0 && errno != EINVAL && errno != EROFS) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot fsync '" + path + "': " + std::strerror(errno));
  }
  if (tmp_fd.Close() != 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot close '" + path + "': " + std::strerror(errno));
  }

  struct stat pre_rename{};
  if (::lstat(path.c_str(), &pre_rename) == 0) {
    if (!found_regular) {
      if (!S_ISREG(pre_rename.st_mode) && !S_ISLNK(pre_rename.st_mode)) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "cannot write '" + path + "': not a regular file");
      }
      return std::unexpected(TargetChanged("write", path));
    }
    if (!S_ISREG(pre_rename.st_mode) ||
        !MatchesIdentity(pre_rename, before_identity)) {
      return std::unexpected(TargetChanged("write", path));
    }
  } else if (errno != ENOENT || found_regular) {
    if (found_regular) {
      return std::unexpected(TargetChanged("write", path));
    }
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat '" + path + "': " + std::strerror(errno));
  }

  if (::rename(tmp_template.c_str(), path.c_str()) != 0) {
    const int saved = errno;
    if (saved == EISDIR || saved == ENOTDIR) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "cannot write '" + path + "': not a regular file");
    }
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot commit '" + path + "': " + std::strerror(saved));
  }
  cleanup.armed = false;
  return pike::Ok();
}

pike::Result<std::string> ResolveSymlinkChainForWrite(const std::string& path) {
  namespace fs = std::filesystem;
  std::string current = path;
  for (int hop = 0; hop < 40; ++hop) {
    struct stat st{};
    if (::lstat(current.c_str(), &st) != 0) {
      if (errno == ENOENT) {
        return current;
      }
      return pike::Fail(
          pike::ErrorCode::kIoError,
          "cannot stat '" + current + "': " + std::strerror(errno));
    }
    if (!S_ISLNK(st.st_mode)) {
      return current;
    }
    std::error_code ec;
    fs::path target = fs::read_symlink(fs::path{current}, ec);
    if (ec) {
      return pike::Fail(
          pike::ErrorCode::kIoError,
          "cannot read symlink '" + current + "': " + ec.message());
    }
    if (target.is_relative()) {
      target = fs::path{current}.parent_path() / target;
    }
    current = target.lexically_normal().generic_string();
    while (current.size() > 1 && current.back() == '/') {
      current.pop_back();
    }
  }
  return pike::Fail(
      pike::ErrorCode::kIoError,
      "cannot resolve '" + path + "': too many levels of symbolic links");
}

}  // namespace

pike::Result<std::optional<DeviceInode>> InspectFileTarget(
    const std::string& resolved, std::string_view display_path) {
  struct stat st{};
  if (::stat(resolved.c_str(), &st) != 0) {
    if (errno == ENOENT) {
      return std::optional<DeviceInode>{};
    }
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat '" + std::string{display_path} +
                          "': " + std::strerror(errno));
  }
  if (!S_ISREG(st.st_mode)) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot access '" + std::string{display_path} +
                          "': not a regular file");
  }
  return std::optional<DeviceInode>{IdentityOf(st)};
}

ToolOutcome ExecuteRead(const ToolCallRequest& request, const ReadArgs& args,
                        const std::string& resolved,
                        const ReadExecutionOptions& options,
                        pike::CancelToken cancel_token) {
  const read_kernel::StopCheck stop = [cancel_token]() noexcept {
    return cancel_token.IsCancelled();
  };
  if (read_kernel::IsStopped(stop)) {
    return FailOutcome(request, read_kernel::RenderReadError(
                                    read_kernel::Cancelled{}, args.path));
  }

  const read_kernel::ReadCapabilities capabilities{
      .image_input = options.supports_image_input,
  };
  const read_kernel::ReadRequest kernel_req{
      .display_path = args.path,
      .offset = args.offset.value_or(1),
      .limit = args.limit.value_or(read_kernel::kDefaultLineLimit),
  };
  auto projected =
      read_kernel::ReadFromPath(resolved, kernel_req, capabilities, stop);
  if (!projected.has_value()) {
    return FailOutcome(
        request, read_kernel::RenderReadError(projected.error(), args.path));
  }

  auto model_view = read_kernel::RenderModelView(*projected, kernel_req);
  if (!model_view.has_value()) {
    return FailOutcome(request, std::move(model_view.error()));
  }
  auto structured_json =
      read_kernel::RenderStructuredJson(*projected, kernel_req);
  if (!structured_json.has_value()) {
    return FailOutcome(request, std::move(structured_json.error()));
  }

  ToolOutcome outcome = OkOutcome(request, *model_view);
  if (const auto* image =
          std::get_if<read_kernel::ImageProjection>(&projected->content)) {
    const auto raw_bytes = std::span<const std::uint8_t>{
        reinterpret_cast<const std::uint8_t*>(image->bytes.data()),
        image->bytes.size()};
    outcome.content_blocks.push_back(
        pike::ai::TextBlock{.text = std::move(*model_view)});
    outcome.content_blocks.push_back(pike::ai::ImageBlock{
        .data = pike::Base64Encode(raw_bytes),
        .mime_type = std::string{read_kernel::ImageMimeName(image->mime)},
    });
  }
  outcome.structured_json = std::move(*structured_json);
  return outcome;
}

ToolOutcome ExecuteWrite(const ToolCallRequest& request, const WriteArgs& args,
                         const std::string& resolved,
                         std::optional<DeviceInode> authorized_identity) {
  auto write_target = ResolveSymlinkChainForWrite(resolved);
  if (!write_target.has_value()) {
    return FailOutcome(request, std::move(write_target.error()));
  }
  if (const pike::Status st = pike::MakeDirectories(
          pike::DirectoryOfPath(*write_target), 0755, false, "directory");
      !st.has_value()) {
    return FailOutcome(request, st.error());
  }
  if (const pike::Status st = WriteFileAtomicallyWithIdentity(
          *write_target, args.content, 0644, authorized_identity);
      !st.has_value()) {
    return FailOutcome(request, st.error());
  }
  return OkOutcome(request, "wrote " + std::to_string(args.content.size()) +
                                " bytes to " + args.path);
}

ToolOutcome ExecuteEdit(const ToolCallRequest& request, const EditArgs& args,
                        const std::string& resolved, std::size_t max_read_bytes,
                        std::optional<DeviceInode> authorized_identity) {
  auto write_target = ResolveSymlinkChainForWrite(resolved);
  if (!write_target.has_value()) {
    return FailOutcome(request, std::move(write_target.error()));
  }
  auto snapshot =
      ReadWholeFile(*write_target, max_read_bytes, authorized_identity);
  if (!snapshot.has_value()) {
    return FailOutcome(request, std::move(snapshot.error()));
  }

  pike::Result<EditPlan> planned =
      BuildEditPlan(snapshot->data, args.edits, args.path);
  if (!planned.has_value()) {
    return FailOutcome(request, std::move(planned.error()));
  }

  if (const pike::Status st = WriteFileAtomicallyWithIdentity(
          *write_target, planned->updated, 0644, snapshot->identity);
      !st.has_value()) {
    return FailOutcome(request, st.error());
  }

  std::string summary = planned->edit_count == 1
                            ? ("edited " + args.path)
                            : ("edited " + args.path + " (" +
                               std::to_string(planned->edit_count) + " edits)");
  const std::string diff = MakeUnifiedDiff(planned->old_text, planned->new_text,
                                           "a/" + args.path, "b/" + args.path);
  if (!diff.empty()) {
    summary.push_back('\n');
    summary += diff;
  }
  return OkOutcome(request, std::move(summary));
}

}  // namespace pike::tools::detail
