#include "BuiltinFileTools.hpp"

#include "BuiltinSearchTools.hpp"
#include "EditMatch.hpp"
#include "ReadAcquire.hpp"
#include "ReadKernel.hpp"
#include "ReadRender.hpp"
#include "UnifiedDiff.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tools::detail {

namespace {

constexpr std::size_t kStreamChunkBytes = std::size_t{64} * 1024;

FileIdentity IdentityOf(const struct stat& st) noexcept {
  return FileIdentity{.device = st.st_dev, .inode = st.st_ino};
}

bool MatchesIdentity(const struct stat& st,
                     const FileIdentity& identity) noexcept {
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
  std::uint64_t stat_size{0};
  FileIdentity identity{};
};

pike::Result<OpenedRegularFile> OpenRegularFile(
    const std::string& path, std::string_view display_path,
    std::optional<FileIdentity> expected_identity = std::nullopt) {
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
  if (!MatchesIdentity(opened, IdentityOf(st))) {
    return std::unexpected(TargetChanged("open", display_path));
  }
  if (expected_identity.has_value() &&
      !MatchesIdentity(opened, *expected_identity)) {
    return std::unexpected(TargetChanged("open", display_path));
  }
  const int flags = ::fcntl(fd.Get(), F_GETFL);
  if (flags >= 0 && (flags & O_NONBLOCK) != 0) {
    (void)::fcntl(fd.Get(), F_SETFL, flags & ~O_NONBLOCK);
  }
  return OpenedRegularFile{
      .fd = std::move(fd),
      .stat_size = opened.st_size > 0
                       ? static_cast<std::uint64_t>(opened.st_size)
                       : std::uint64_t{0},
      .identity = IdentityOf(opened),
  };
}

pike::Result<ssize_t> ReadChunkRetryIntr(int fd, char* buf, std::size_t len,
                                         std::string_view display_path) {
  for (;;) {
    const ssize_t n = ::read(fd, buf, len);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return pike::Fail(pike::ErrorCode::kIoError,
                        "cannot read '" + std::string{display_path} +
                            "': " + std::strerror(errno));
    }
    return n;
  }
}

struct FileSnapshot {
  std::string data{};
  FileIdentity identity{};
};

pike::Result<FileSnapshot> ReadWholeFile(
    const std::string& path, std::size_t max_bytes,
    std::optional<FileIdentity> expected_identity = std::nullopt) {
  PIKE_ASSIGN_OR_RETURN(OpenedRegularFile opened,
                        OpenRegularFile(path, path, expected_identity));
  std::string data;
  std::array<char, 16384> buffer{};
  bool truncated = false;
  for (;;) {
    PIKE_ASSIGN_OR_RETURN(const ssize_t n,
                          ReadChunkRetryIntr(opened.fd.Get(), buffer.data(),
                                             buffer.size(), path));
    if (n == 0) {
      break;
    }
    const std::size_t room = max_bytes - std::min(max_bytes, data.size());
    const std::size_t take = std::min(room, static_cast<std::size_t>(n));
    data.append(buffer.data(), take);
    if (take < static_cast<std::size_t>(n)) {
      truncated = true;
      break;
    }
  }
  if (truncated) {
    return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                      "file '" + path + "' exceeds the readable size limit");
  }
  return FileSnapshot{.data = std::move(data), .identity = opened.identity};
}

ToolOutcome FormatImageReadOutcome(const ToolCallRequest& request,
                                   const std::string& data,
                                   std::string_view mime) {
  const auto bytes = std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(data.data()), data.size()};
  const auto dims = pike::ParseImageDimensions(bytes, mime);
  const std::string b64 = pike::Base64Encode(bytes);
  const std::string note =
      pike::FormatImageReadNote(mime, dims, data.size(), true);

  ToolOutcome outcome = OkOutcome(request, note);
  outcome.content_blocks.push_back(pike::ai::TextBlock{.text = note});
  outcome.content_blocks.push_back(
      pike::ai::ImageBlock{.data = b64, .mime_type = std::string{mime}});

  std::string structured = "{\"type\":\"image\",\"data\":";
  AppendJsonEscaped(structured, b64);
  structured += ",\"mimeType\":";
  AppendJsonEscaped(structured, mime);
  structured += ",\"note\":";
  AppendJsonEscaped(structured, note);
  structured.push_back('}');
  outcome.structured_json = std::move(structured);
  return outcome;
}

std::optional<ToolOutcome> TryReadLegacyImage(
    const ToolCallRequest& request, const ReadArgs& args,
    read_kernel::OsByteSource& acquired, std::size_t max_read_bytes,
    const read_kernel::StopCheck& stop) {
  std::array<std::byte, 64> magic_buf{};
  const auto peek_n = acquired.ReadAt(0U, magic_buf);
  if (!peek_n.has_value()) {
    return FailOutcome(request,
                       read_kernel::RenderReadError(peek_n.error(), args.path));
  }
  const auto header_bytes = std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(magic_buf.data()), *peek_n};
  const auto mime = pike::DetectSupportedImageMimeType(header_bytes);
  if (!mime.has_value()) {
    return std::nullopt;
  }

  if (acquired.InitialIdentity().size > max_read_bytes) {
    return FailOutcome(
        request, pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                                 "file '" + args.path +
                                     "' exceeds the readable size limit"));
  }

  std::string image_data;
  image_data.reserve(static_cast<std::size_t>(acquired.InitialIdentity().size));
  std::vector<std::byte> chunk_buf(kStreamChunkBytes);
  std::uint64_t offset = 0;
  for (;;) {
    if (read_kernel::IsStopped(stop)) {
      return FailOutcome(request, read_kernel::RenderReadError(
                                      read_kernel::Cancelled{}, args.path));
    }
    const auto n = acquired.ReadAt(offset, chunk_buf);
    if (!n.has_value()) {
      return FailOutcome(request,
                         read_kernel::RenderReadError(n.error(), args.path));
    }
    if (*n == 0U) {
      break;
    }
    if (image_data.size() + *n > max_read_bytes) {
      return FailOutcome(
          request, pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                                   "file '" + args.path +
                                       "' exceeds the readable size limit"));
    }
    image_data.append(reinterpret_cast<const char*>(chunk_buf.data()), *n);
    offset += *n;
  }
  return FormatImageReadOutcome(request, image_data, *mime);
}

std::pair<std::string, std::string> SplitDirAndFilename(
    const std::string& path) {
  const std::size_t slash = path.find_last_of('/');
  if (slash == std::string::npos) {
    return {".", path};
  }
  if (slash == 0) {
    return {"/", path.substr(1)};
  }
  return {path.substr(0, slash), path.substr(slash + 1)};
}

pike::Status WriteWholeFile(const std::string& path, std::string_view content,
                            mode_t default_mode,
                            std::optional<FileIdentity> expected_identity) {
  struct stat before{};
  bool found_regular = false;
  FileIdentity before_identity{};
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

  const auto [parent_dir, base_name] = SplitDirAndFilename(path);
  std::string tmp_template =
      (parent_dir == "/" ? std::string{"/"} : (parent_dir + "/")) +
      ".pike-tmp-" + base_name + ".XXXXXX";
  pike::UniqueFd tmp_fd{::mkostemp(tmp_template.data(), O_CLOEXEC)};
  if (!tmp_fd) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot create temporary file for '" + path +
                          "': " + std::strerror(errno));
  }

  auto cleanup_tmp = [&]() noexcept { (void)::unlink(tmp_template.c_str()); };

  mode_t target_mode = effective_mode;
  if (!found_regular) {
    const mode_t cur_umask = ::umask(0);
    ::umask(cur_umask);
    target_mode = default_mode & ~cur_umask;
  }
  if (::fchmod(tmp_fd.Get(), target_mode) != 0) {
    const int saved = errno;
    (void)tmp_fd.Close();
    cleanup_tmp();
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot set permissions on temporary file for '" + path +
                          "': " + std::strerror(saved))
        .WithSysOrHttpCode(saved);
  }

  std::size_t written = 0;
  while (written < content.size()) {
    const ssize_t n = ::write(tmp_fd.Get(), content.data() + written,
                              content.size() - written);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      const int saved = errno;
      (void)tmp_fd.Close();
      cleanup_tmp();
      return pike::Fail(pike::ErrorCode::kIoError,
                        "cannot write '" + path + "': " + std::strerror(saved));
    }
    written += static_cast<std::size_t>(n);
  }

  if (::fsync(tmp_fd.Get()) != 0 && errno != EINVAL && errno != EROFS) {
    const int saved = errno;
    (void)tmp_fd.Close();
    cleanup_tmp();
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot fsync '" + path + "': " + std::strerror(saved));
  }
  if (tmp_fd.Close() != 0) {
    const int saved = errno;
    cleanup_tmp();
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot close '" + path + "': " + std::strerror(saved));
  }

  struct stat pre_rename{};
  if (::lstat(path.c_str(), &pre_rename) == 0) {
    if (!found_regular) {
      cleanup_tmp();
      if (!S_ISREG(pre_rename.st_mode) && !S_ISLNK(pre_rename.st_mode)) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "cannot write '" + path + "': not a regular file");
      }
      return std::unexpected(TargetChanged("write", path));
    }
    if (!S_ISREG(pre_rename.st_mode) ||
        !MatchesIdentity(pre_rename, before_identity)) {
      cleanup_tmp();
      return std::unexpected(TargetChanged("write", path));
    }
  } else if (errno != ENOENT || found_regular) {
    const int saved = errno;
    cleanup_tmp();
    if (found_regular) {
      return std::unexpected(TargetChanged("write", path));
    }
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat '" + path + "': " + std::strerror(saved));
  }

  if (::rename(tmp_template.c_str(), path.c_str()) != 0) {
    const int saved = errno;
    cleanup_tmp();
    if (saved == EISDIR || saved == ENOTDIR) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "cannot write '" + path + "': not a regular file");
    }
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot commit '" + path + "': " + std::strerror(saved));
  }
  return pike::Ok();
}

pike::Status CreateParentDirs(const std::string& path) {
  const std::size_t last_slash = path.find_last_of('/');
  if (last_slash == std::string::npos || last_slash == 0) {
    return pike::Ok();
  }
  const std::string prefix = path.substr(0, last_slash);
  for (std::size_t i = 1; i < prefix.size(); ++i) {
    if (prefix[i] != '/') {
      continue;
    }
    const std::string partial = prefix.substr(0, i);
    if (::mkdir(partial.c_str(), 0755) != 0 && errno != EEXIST) {
      return pike::Fail(
          pike::ErrorCode::kIoError,
          "cannot create directory '" + partial + "': " + std::strerror(errno));
    }
  }
  if (::mkdir(prefix.c_str(), 0755) != 0 && errno != EEXIST) {
    return pike::Fail(
        pike::ErrorCode::kIoError,
        "cannot create directory '" + prefix + "': " + std::strerror(errno));
  }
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

pike::Result<std::optional<FileIdentity>> InspectFileTarget(
    const std::string& resolved, std::string_view display_path) {
  struct stat st{};
  if (::stat(resolved.c_str(), &st) != 0) {
    if (errno == ENOENT) {
      return std::optional<FileIdentity>{};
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
  return std::optional<FileIdentity>{IdentityOf(st)};
}

ToolOutcome ExecuteRead(const ToolCallRequest& request, const ReadArgs& args,
                        const std::string& resolved, std::size_t max_read_bytes,
                        pike::CancelToken cancel_token) {
  const read_kernel::StopCheck stop = [cancel_token]() noexcept {
    return cancel_token.IsCancelled();
  };
  if (read_kernel::IsStopped(stop)) {
    return FailOutcome(request, read_kernel::RenderReadError(
                                    read_kernel::Cancelled{}, args.path));
  }

  auto acquired = read_kernel::AcquireFile(
      resolved, read_kernel::PathPolicy::Unrestricted());
  if (!acquired.has_value()) {
    return FailOutcome(
        request, read_kernel::RenderReadError(acquired.error(), args.path));
  }

  if (auto legacy_image =
          TryReadLegacyImage(request, args, *acquired, max_read_bytes, stop);
      legacy_image.has_value()) {
    return std::move(*legacy_image);
  }

  const std::uint64_t raw_line_offset = args.line_offset.value_or(1U);
  if (raw_line_offset >
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    return FailOutcome(
        request,
        pike::MakeError(pike::ErrorCode::kToolValidationFailed,
                        "read: line_offset exceeds maximum supported range"));
  }

  const read_kernel::ReadRequest kernel_req{
      .display_path = args.path,
      .line_offset = static_cast<std::int64_t>(raw_line_offset),
      .column_offset = 1U,
      .limit = args.limit.value_or(read_kernel::kDefaultLineLimit),
      .max_chars = read_kernel::kDefaultMaxChars,
      .raw = args.raw,
  };
  auto projected = read_kernel::ReadFromByteSource(
      *acquired, acquired->CanonicalPath(), kernel_req,
      read_kernel::ReadCapabilities{}, stop);
  if (!projected.has_value()) {
    return FailOutcome(
        request, read_kernel::RenderReadError(projected.error(), args.path));
  }

  ToolOutcome outcome =
      OkOutcome(request, read_kernel::RenderModelView(*projected, kernel_req));
  outcome.structured_json =
      read_kernel::RenderStructuredJson(*projected, kernel_req);
  return outcome;
}

ToolOutcome ExecuteWrite(const ToolCallRequest& request, const WriteArgs& args,
                         const std::string& resolved,
                         std::optional<FileIdentity> authorized_identity) {
  auto write_target = ResolveSymlinkChainForWrite(resolved);
  if (!write_target.has_value()) {
    return FailOutcome(request, std::move(write_target.error()));
  }
  if (const pike::Status st = CreateParentDirs(*write_target);
      !st.has_value()) {
    return FailOutcome(request, st.error());
  }
  if (const pike::Status st = WriteWholeFile(*write_target, args.content, 0644,
                                             authorized_identity);
      !st.has_value()) {
    return FailOutcome(request, st.error());
  }
  return OkOutcome(request, "wrote " + std::to_string(args.content.size()) +
                                " bytes to " + args.path);
}

ToolOutcome ExecuteEdit(const ToolCallRequest& request, const EditArgs& args,
                        const std::string& resolved, std::size_t max_read_bytes,
                        std::optional<FileIdentity> authorized_identity) {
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

  if (const pike::Status st = WriteWholeFile(*write_target, planned->updated,
                                             0644, snapshot->identity);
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

void ApplyBashSessionEnv(pike::ProcDriver::SpawnConfig& spawn,
                         const BashSessionEnv& env) {
  spawn.env_unset = {
      "PIKE_SESSION_ID",      "PIKE_SESSION_LOCATOR", "PIKE_MODEL",
      "PIKE_REASONING_LEVEL", "PIKE_PROVIDER",
  };
  if (!env.session_id.empty()) {
    spawn.env_set.emplace_back("PIKE_SESSION_ID", env.session_id);
  }
  if (!env.session_locator.empty()) {
    spawn.env_set.emplace_back("PIKE_SESSION_LOCATOR", env.session_locator);
  }
  if (!env.model.empty()) {
    spawn.env_set.emplace_back("PIKE_MODEL", env.model);
  }
  if (!env.reasoning_level.empty()) {
    spawn.env_set.emplace_back("PIKE_REASONING_LEVEL", env.reasoning_level);
  }
  if (!env.provider.empty()) {
    spawn.env_set.emplace_back("PIKE_PROVIDER", env.provider);
  }
}

ToolOutcome BashOutcome(const ToolCallRequest& request,
                        const pike::ProcDriver::Outcome& final,
                        const BashOutputResult& output,
                        std::optional<pike::EventLoop::Milliseconds> timeout,
                        double wall_time_seconds) {
  std::string content = "exit_code=" + std::to_string(final.exit_code) + "\n";
  content += output.body;

  auto build_structured = [&](int code) -> std::string {
    std::string j = "{\"output\":";
    AppendJsonEscaped(j, output.combined_output);
    j += ",\"truncated\":";
    j += output.truncated ? "true" : "false";
    j += ",\"exit_code\":";
    j += std::to_string(code);
    j += ",\"wall_time_seconds\":";
    j += std::format("{:.1f}", wall_time_seconds);
    if (output.spill_path.has_value()) {
      j += ",\"spill_path\":";
      AppendJsonEscaped(j, *output.spill_path);
    }
    j.push_back('}');
    return j;
  };

  switch (final.reason) {
    case pike::ProcDriver::ExitReason::kExited: {
      if (final.exit_code == 0) {
        ToolOutcome ok = OkOutcome(request, std::move(content));
        ok.structured_json = build_structured(0);
        return ok;
      }
      ToolOutcome fail =
          FailOutcome(request,
                      pike::MakeError(pike::ErrorCode::kSubprocessFailed,
                                      "bash: command exited with exit_code=" +
                                          std::to_string(final.exit_code)),
                      std::move(content));
      fail.structured_json = build_structured(final.exit_code);
      return fail;
    }
    case pike::ProcDriver::ExitReason::kSignaled:
      return FailOutcome(request,
                         pike::MakeError(pike::ErrorCode::kSubprocessFailed,
                                         "bash: command terminated by signal " +
                                             std::to_string(final.term_signal)),
                         std::move(content));
    case pike::ProcDriver::ExitReason::kTimeout:
      return FailOutcome(
          request,
          pike::MakeError(
              pike::ErrorCode::kTimeout,
              std::format("bash: command timed out after {:.3g} seconds",
                          static_cast<double>(
                              timeout.value_or(pike::EventLoop::Milliseconds{0})
                                  .count()) /
                              1000.0)),
          std::move(content));
    case pike::ProcDriver::ExitReason::kCancelled: {
      if (output.drain_limit_reached) {
        ToolOutcome fail = FailOutcome(
            request,
            pike::MakeError(pike::ErrorCode::kSubprocessFailed,
                            "bash: command output exceeded drain limit"),
            std::move(content));
        fail.structured_json = build_structured(-1);
        return fail;
      }
      return FailOutcome(
          request,
          pike::MakeError(pike::ErrorCode::kCancelled, "Operation aborted"),
          std::move(content));
    }
    case pike::ProcDriver::ExitReason::kSpawnFailed:
      return FailOutcome(request,
                         final.SpawnError("bash: failed to exec subprocess"));
  }
  return FailOutcome(request, pike::MakeError(pike::ErrorCode::kInternal,
                                              "bash: unreachable exit reason"));
}

std::optional<pike::EventLoop::Milliseconds> BashTimeout(
    const BashArgs& args, const ToolPipeline::Config& config) {
  if (args.timeout_seconds.has_value()) {
    const auto ms =
        static_cast<std::int64_t>(std::llround(*args.timeout_seconds * 1000.0));
    return pike::EventLoop::Milliseconds{std::max<std::int64_t>(1, ms)};
  }
  if (config.bash_default_timeout.count() <= 0) {
    return std::nullopt;
  }
  return config.bash_default_timeout;
}

}  // namespace pike::tools::detail
