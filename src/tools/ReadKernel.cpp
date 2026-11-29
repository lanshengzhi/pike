#include "ReadKernel.hpp"

#include "ReadClassify.hpp"
#include "ReadImageProject.hpp"
#include "ReadTextProject.hpp"
#include "pike/support/Overloaded.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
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
  const std::uint64_t max_chars = request.max_chars;
  return ReadBudget{
      .max_lines = request.limit,
      .max_chars = max_chars,
      .max_est_tokens = (max_chars + 3U) / 4U,
      .per_line_soft_cap = kDefaultPerLineSoftCap,
  };
}

std::expected<ReadOutcome, ReadError> ReadFromByteSourceImpl(
    ByteSourceView source, std::string canonical_path,
    const ReadRequest& request, const ReadCapabilities& capabilities,
    const StopCheck& stop,
    std::optional<FileIdentity> precomputed_initial_identity) {
  if (IsStopped(stop)) {
    return std::unexpected(Cancelled{});
  }
  if (auto invalid = ValidateReadRequest(request); invalid.has_value()) {
    return std::unexpected(std::move(*invalid));
  }

  FileIdentity initial_identity{};
  if (precomputed_initial_identity.has_value()) {
    initial_identity = *precomputed_initial_identity;
  } else {
    auto initial_stat = source.Stat();
    if (!initial_stat.has_value()) {
      return std::unexpected(std::move(initial_stat.error()));
    }
    initial_identity = *initial_stat;
  }

  auto peek = PeekInitialChunk(source, stop);
  if (!peek.has_value()) {
    return std::unexpected(std::move(peek.error()));
  }

  const FileClass file_class = ClassifyHeader(*peek, initial_identity.size);

  return std::visit(
      pike::Overloaded{
          [&](const BinaryClass& bin) -> std::expected<ReadOutcome, ReadError> {
            return std::unexpected(BinaryFile{
                .size_bytes = initial_identity.size,
                .detected_kind = bin.detected_kind,
            });
          },
          [&](const ImageClass& img) -> std::expected<ReadOutcome, ReadError> {
            auto projected_image =
                ProjectImage(source, initial_identity, *peek, img.mime,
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
          },
          [&](const TextClass& text_class)
              -> std::expected<ReadOutcome, ReadError> {
            const ReadBudget budget = BuildBudget(request);
            auto projected = ProjectText(source, initial_identity, *peek,
                                         text_class, request, budget, stop);
            if (!projected.has_value()) {
              return std::unexpected(std::move(projected.error()));
            }

            auto post_stat = source.Stat();
            if (!post_stat.has_value()) {
              return std::unexpected(std::move(post_stat.error()));
            }
            const bool mutated = (*post_stat != initial_identity);

            return ReadOutcome{
                .canonical_path = std::move(canonical_path),
                .file_kind = FileKind::kRegular,
                .identity = initial_identity,
                .mutated_during_read = mutated,
                .content = std::move(*projected),
            };
          },
      },
      file_class);
}

}  // namespace

std::expected<ReadOutcome, ReadError> ReadFromByteSourceView(
    ByteSourceView source, std::string canonical_path,
    const ReadRequest& request, const ReadCapabilities& capabilities,
    const StopCheck& stop) {
  return ReadFromByteSourceImpl(source, std::move(canonical_path), request,
                                capabilities, stop, std::nullopt);
}

std::expected<ReadOutcome, ReadError> ReadFromPath(
    std::string_view resolved_path, const PathPolicy& policy,
    const ReadRequest& request, const ReadCapabilities& capabilities,
    const StopCheck& stop) {
  if (IsStopped(stop)) {
    return std::unexpected(Cancelled{});
  }
  if (auto invalid = ValidateReadRequest(request); invalid.has_value()) {
    return std::unexpected(std::move(*invalid));
  }
  auto acquired = AcquireFile(resolved_path, policy);
  if (!acquired.has_value()) {
    return std::unexpected(std::move(acquired.error()));
  }
  const std::string canonical = acquired->CanonicalPath();
  const FileIdentity initial_identity = acquired->InitialIdentity();
  return ReadFromByteSourceImpl(ByteSourceView{*acquired}, canonical, request,
                                capabilities, stop, initial_identity);
}

}  // namespace pike::tools::read_kernel
