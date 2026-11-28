#include "OutputSpillover.hpp"

#include "pike/support/UniqueFd.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

namespace pike::tools::detail {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kSpillHeadTailBudgetBytes = std::size_t{6} * 1024U;

bool IsUtf8Continuation(unsigned char byte) noexcept {
  return (byte & 0xC0U) == 0x80U;
}

std::size_t SafeUtf8HeadEnd(std::string_view text, std::size_t max_bytes) {
  if (text.size() <= max_bytes) {
    return text.size();
  }
  std::size_t cut = max_bytes;
  std::size_t backed = 0;
  while (cut > 0 && backed < 3 &&
         IsUtf8Continuation(static_cast<unsigned char>(text[cut]))) {
    --cut;
    ++backed;
  }
  return cut;
}

std::size_t SafeUtf8TailStart(std::string_view text, std::size_t max_bytes) {
  if (text.size() <= max_bytes) {
    return 0;
  }
  std::size_t start = text.size() - max_bytes;
  std::size_t skipped = 0;
  while (start < text.size() && skipped < 3 &&
         IsUtf8Continuation(static_cast<unsigned char>(text[start]))) {
    ++start;
    ++skipped;
  }
  return start;
}

std::string SanitizePathComponent(std::string_view raw,
                                  std::string_view fallback) {
  std::string out;
  out.reserve(raw.size());
  for (const char ch : raw) {
    const auto uc = static_cast<unsigned char>(ch);
    if (std::isalnum(uc) != 0 || ch == '-' || ch == '_' || ch == '.') {
      out.push_back(ch);
    } else {
      out.push_back('_');
    }
  }
  if (out.empty() || out == "." || out == "..") {
    return std::string{fallback};
  }
  return out;
}

bool WriteAllFile(const fs::path& path, std::string_view data) noexcept {
  pike::UniqueFd fd{
      ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)};
  if (!fd) {
    return false;
  }
  std::size_t offset = 0;
  while (offset < data.size()) {
    const ssize_t n =
        ::write(fd.Get(), data.data() + offset, data.size() - offset);
    if (n > 0) {
      offset += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    return false;
  }
  return fd.Close() == 0;
}

}  // namespace

void MaybeSpillToolOutput(ToolOutcome& outcome, std::string_view raw_output,
                          const ToolPipeline::Config& config,
                          std::string_view session_id) {
  const std::string_view source =
      raw_output.empty() ? std::string_view{outcome.content} : raw_output;
  outcome.raw_byte_size = source.size();

  if (config.artifacts_dir.empty() || config.spillover_threshold_bytes == 0 ||
      source.size() <= config.spillover_threshold_bytes) {
    return;
  }

  std::error_code ec;
  const fs::path session_dir = fs::path{config.artifacts_dir} /
                               SanitizePathComponent(session_id, "default");
  (void)fs::create_directories(session_dir, ec);
  if (ec) {
    return;
  }

  const fs::path log_file =
      session_dir /
      (SanitizePathComponent(outcome.tool_call_id, "call") + ".log");
  if (!WriteAllFile(log_file, source)) {
    return;
  }

  const std::size_t half_cap =
      source.size() > 2 ? (source.size() - 1U) / 2U : 0U;
  const std::size_t side_budget =
      std::min<std::size_t>(kSpillHeadTailBudgetBytes, half_cap);

  const std::size_t head_end = SafeUtf8HeadEnd(source, side_budget);
  const std::size_t tail_start =
      std::max(head_end, SafeUtf8TailStart(source, side_budget));

  const std::string_view head = source.substr(0, head_end);
  const std::string_view omitted =
      source.substr(head_end, tail_start - head_end);
  const std::string_view tail = source.substr(tail_start);

  const std::size_t omitted_bytes = omitted.size();
  const auto omitted_lines = static_cast<std::size_t>(
      std::count(omitted.begin(), omitted.end(), '\n'));

  const std::string log_path_str = log_file.generic_string();
  std::string formatted;
  formatted.reserve(head.size() + tail.size() + log_path_str.size() + 128);
  formatted.append(head);
  if (!formatted.empty() && formatted.back() != '\n') {
    formatted.push_back('\n');
  }
  formatted.append("[... ");
  formatted.append(std::to_string(omitted_bytes));
  formatted.append(" bytes / ");
  formatted.append(std::to_string(omitted_lines));
  formatted.append(" lines omitted — full output saved at ");
  formatted.append(log_path_str);
  formatted.append(" ...]\n");
  formatted.append(tail);

  outcome.spilled_output_path = log_path_str;
  outcome.raw_byte_size = source.size();
  outcome.content = std::move(formatted);
}

}  // namespace pike::tools::detail
