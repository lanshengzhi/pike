#include "McpOutput.hpp"

#include "pike/ai/ModelMessage.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/Utf8.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tools {
namespace {

constexpr std::size_t kMaxMcpOutputBytes = std::size_t{20} * 1024U;

std::string ResolveMcpArtifactsDir(std::string_view configured_dir) {
  if (!configured_dir.empty()) return std::string{configured_dir};
  if (auto state_dir = pike::config::ResolveStateDir();
      state_dir.has_value() && !state_dir->empty()) {
    return pike::config::ArtifactsDir(*state_dir) + "/mcp";
  }
  std::error_code ec;
  const std::filesystem::path tmp = std::filesystem::temp_directory_path(ec);
  if (!ec && !tmp.empty()) {
    return (tmp / "pike-mcp-artifacts").string();
  }
  return "/tmp/pike-mcp-artifacts";
}

std::string LimitMcpTextOutput(std::string text, std::string_view artifacts_dir,
                               std::vector<pike::ai::ContentBlock>& blocks,
                               std::string& saved_path) {
  if (text.size() <= kMaxMcpOutputBytes) return text;
  auto is_boundary = [&text](std::size_t idx) noexcept {
    return idx >= text.size() ||
           (static_cast<unsigned char>(text[idx]) & 0xC0U) != 0x80U;
  };
  const std::size_t half = kMaxMcpOutputBytes / 2U;
  std::size_t head_end = half;
  while (head_end > 0U && !is_boundary(head_end)) --head_end;
  std::size_t tail_start = text.size() - (kMaxMcpOutputBytes - half);
  while (tail_start < text.size() && !is_boundary(tail_start)) ++tail_start;

  std::size_t removed_chars = 0U;
  for (std::size_t i = head_end; i < tail_start; ++i) {
    if ((static_cast<unsigned char>(text[i]) & 0xC0U) != 0x80U) {
      ++removed_chars;
    }
  }
  std::size_t total_lines = 1U;
  for (const char c : text) {
    if (c == '\n') ++total_lines;
  }
  if (!text.empty() && text.back() == '\n' && total_lines > 0U) {
    --total_lines;
  }
  const std::size_t tokens = (text.size() + 3U) / 4U;

  std::string where;
  if (auto saved = SaveMcpArtifact(artifacts_dir, text, ".txt");
      saved.has_value()) {
    where = "\n\n[Full output: " + *saved + " (read it with offset/limit)]";
    saved_path = *saved;
  } else {
    where =
        "\n\n[Could not save the full output: " + saved.error().message + "]";
  }

  std::string limited =
      "Warning: truncated output (original token count: " +
      std::to_string(tokens) +
      ")\nTotal output lines: " + std::to_string(total_lines) + "\n\n" +
      text.substr(0, head_end) + "\xE2\x80\xA6" +
      std::to_string(removed_chars) + " chars truncated\xE2\x80\xA6" +
      text.substr(tail_start) + where;

  if (!blocks.empty()) {
    std::vector<pike::ai::ContentBlock> rebuilt;
    rebuilt.reserve(1U + blocks.size());
    rebuilt.push_back(pike::ai::TextBlock{.text = limited});
    for (pike::ai::ContentBlock& blk : blocks) {
      if (std::holds_alternative<pike::ai::ImageBlock>(blk)) {
        rebuilt.push_back(std::move(blk));
      }
    }
    blocks = std::move(rebuilt);
  }
  return limited;
}

}  // namespace

Result<std::string> SaveMcpArtifact(std::string_view configured_dir,
                                    std::string_view bytes,
                                    std::string_view extension) {
  static std::atomic<std::uint64_t> seq{0};
  const std::uint64_t id = seq.fetch_add(1U, std::memory_order_relaxed) + 1U;
  const std::string dir = ResolveMcpArtifactsDir(configured_dir);
  const std::string path = dir + "/mcp-" +
                           std::to_string(static_cast<long>(::getpid())) + "-" +
                           std::to_string(id) + std::string{extension};
  PIKE_TRY(pike::WriteFileAtomically(path, bytes,
                                     {.mode = 0600,
                                      .create_parent_dirs = true,
                                      .fsync = false,
                                      .label = "MCP artifact"}));
  return path;
}

std::string ResourceListStatus(std::string_view server,
                               std::string_view detail) {
  // Reserve the head of the model preview for all service outcomes.
  constexpr std::size_t kPreviewBytes = 80;
  const auto size = utf8::SafeCutHead(detail, kPreviewBytes);
  std::string line =
      std::string{server} + ": " + std::string{detail.substr(0, size)};
  if (size < detail.size()) line += "…";
  return line;
}

void FinishMcpResult(DynamicToolResult& out, std::string_view server,
                     std::string_view tool, std::string_view artifacts_dir,
                     std::string_view servers_json) {
  std::string saved_path;
  out.content = LimitMcpTextOutput(std::move(out.content), artifacts_dir,
                                   out.content_blocks, saved_path);
  pike::json::Writer w;
  w.BeginObject();
  w.Field("server", server);
  w.Field("tool", tool);
  if (!servers_json.empty()) w.RawField("servers", servers_json);
  if (!saved_path.empty()) w.Field("spill_path", saved_path);
  w.EndObject();
  out.record_details_json = w.Finish();
}

}  // namespace pike::tools
