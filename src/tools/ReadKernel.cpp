#include "ReadKernel.hpp"

#include "ReadClassify.hpp"
#include "ReadImageProject.hpp"
#include "ReadTextProject.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tools::read_kernel {

namespace {

std::expected<std::vector<std::byte>, ReadError> PeekInitialChunk(
    ByteSourceView source, const StopCheck& stop) {
  std::vector<std::byte> peek(kPeekChunkBytes);
  std::size_t filled = 0;
  while (filled < kPeekChunkBytes) {
    if (IsStopped(stop)) {
      return std::unexpected(Cancelled{});
    }
    auto n = source.ReadAt(
        filled,
        std::span<std::byte>{peek.data() + filled, kPeekChunkBytes - filled});
    if (!n.has_value()) {
      return std::unexpected(std::move(n.error()));
    }
    if (*n == 0U) {
      break;
    }
    filled += *n;
  }
  peek.resize(filled);
  return peek;
}

ReadBudget BuildBudget(const ReadRequest& request) noexcept {
  const std::uint64_t max_chars =
      request.max_chars == 0U ? kDefaultMaxChars : request.max_chars;
  return ReadBudget{
      .max_lines = request.limit == 0U ? kDefaultLineLimit : request.limit,
      .max_chars = max_chars,
      .max_est_tokens = (max_chars + 3U) / 4U,
      .per_line_soft_cap = kDefaultPerLineSoftCap,
  };
}

}  // namespace

std::expected<ReadOutcome, ReadError> ReadFromByteSourceView(
    ByteSourceView source, std::string canonical_path,
    const ReadRequest& request, const ReadCapabilities& capabilities,
    const StopCheck& stop) {
  if (IsStopped(stop)) {
    return std::unexpected(Cancelled{});
  }

  auto initial_stat = source.Stat();
  if (!initial_stat.has_value()) {
    return std::unexpected(std::move(initial_stat.error()));
  }
  const FileIdentity initial_identity = *initial_stat;

  auto peek = PeekInitialChunk(source, stop);
  if (!peek.has_value()) {
    return std::unexpected(std::move(peek.error()));
  }

  const FileClass file_class = ClassifyHeader(*peek, initial_identity.size);

  if (const auto* bin = std::get_if<BinaryClass>(&file_class)) {
    return std::unexpected(BinaryFile{
        .size_bytes = initial_identity.size,
        .detected_kind = bin->detected_kind,
    });
  }

  if (const auto* img = std::get_if<ImageClass>(&file_class)) {
    auto projected_image =
        ProjectImage(source, initial_identity, *peek, img->mime,
                     request.display_path, capabilities, stop);
    if (!projected_image.has_value()) {
      return std::unexpected(std::move(projected_image.error()));
    }
    return ReadOutcome{
        .canonical_path = std::move(canonical_path),
        .file_kind = FileKind::kRegular,
        .identity = projected_image->identity,
        .mutated_during_read = false,
        .content = std::move(projected_image->image),
    };
  }

  const auto& text_class = std::get<TextClass>(file_class);
  const ReadBudget budget = BuildBudget(request);
  auto projected = ProjectText(source, initial_identity, *peek, text_class,
                               request, budget, stop);
  if (!projected.has_value()) {
    return std::unexpected(std::move(projected.error()));
  }

  bool mutated = false;
  if (const auto post_stat = source.Stat(); post_stat.has_value()) {
    mutated = (*post_stat != initial_identity);
  }

  return ReadOutcome{
      .canonical_path = std::move(canonical_path),
      .file_kind = FileKind::kRegular,
      .identity = initial_identity,
      .mutated_during_read = mutated,
      .content = std::move(*projected),
  };
}

std::expected<ReadOutcome, ReadError> ReadFromPath(
    std::string_view resolved_path, const PathPolicy& policy,
    const ReadRequest& request, const ReadCapabilities& capabilities,
    const StopCheck& stop) {
  if (IsStopped(stop)) {
    return std::unexpected(Cancelled{});
  }
  auto acquired = AcquireFile(resolved_path, policy);
  if (!acquired.has_value()) {
    return std::unexpected(std::move(acquired.error()));
  }
  const std::string canonical = acquired->CanonicalPath();
  return ReadFromByteSource(*acquired, canonical, request, capabilities, stop);
}

}  // namespace pike::tools::read_kernel
