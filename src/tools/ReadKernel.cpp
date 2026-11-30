#include "ReadKernel.hpp"

#include "ReadClassify.hpp"
#include "ReadDecode.hpp"
#include "ReadHash.hpp"
#include "ReadImageProject.hpp"
#include "ReadPathRecovery.hpp"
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
  return ReadBudget{
      .max_lines = request.limit,
      .max_chars = kDefaultMaxChars,
      .max_est_tokens = (kDefaultMaxChars + 3U) / 4U,
      .per_line_soft_cap = kDefaultPerLineSoftCap,
  };
}

std::expected<ReadOutcome, ReadError> ProjectDirectory(
    const OsDirectorySource& dir, const ReadRequest& request,
    const StopCheck& stop) {
  if (request.offset < 0) {
    return std::unexpected(InvalidArgument{
        .detail = "negative offset is not supported for directories",
    });
  }

  auto listed = dir.ListEntries(stop);
  if (!listed.has_value()) {
    return std::unexpected(std::move(listed.error()));
  }

  const ReadBudget budget = BuildBudget(request);
  const std::uint64_t total = listed->size();
  const auto start_idx = static_cast<std::uint64_t>(request.offset - 1);

  DirectoryProjection proj{
      .total_entries = total,
      .requested_offset = request.offset,
  };
  PageHasher hasher;

  if (total == 0U) {
    proj.past_end = (request.offset > 1);
    proj.page_hash = hasher.Finalize();
    proj.stop = EmptyFile{};
  } else if (start_idx >= total) {
    proj.past_end = true;
    proj.page_hash = hasher.Finalize();
    proj.stop = EndOfFile{};
  } else {
    proj.start_entry = static_cast<std::uint64_t>(request.offset);
    const std::uint64_t max_quarters = budget.max_est_tokens * 4U;
    std::uint64_t used_quarters = 0U;

    for (std::uint64_t idx = start_idx; idx < total; ++idx) {
      if (proj.entries.size() >= budget.max_lines) {
        proj.has_more = true;
        proj.stop = LineLimitReached{
            .next = ReadCursor{.offset = static_cast<std::int64_t>(idx + 1U)},
        };
        break;
      }
      const DirectoryEntry& raw_entry =
          (*listed)[static_cast<std::size_t>(idx)];
      // Guarantee strictly valid UTF-8 for directory entry names before budget
      // measurement, hashing, and rendering.
      std::string entry = SanitizeUtf8(raw_entry.name);
      if (raw_entry.kind == FileKind::kDirectory) {
        entry.push_back('/');
      }
      const CodepointSlice measured = MeasureUtf8Segment(entry);
      const std::uint64_t entry_quarters =
          measured.token_quarters == 0U ? 1U : measured.token_quarters;
      if (!proj.entries.empty() &&
          (proj.budget_used.chars + measured.codepoints > budget.max_chars ||
           used_quarters + entry_quarters > max_quarters)) {
        proj.has_more = true;
        proj.stop = BudgetExhausted{
            .next = ReadCursor{.offset = static_cast<std::int64_t>(idx + 1U)},
        };
        break;
      }
      hasher.Update(entry);
      hasher.UpdateByte(0U);
      proj.entries.push_back(std::move(entry));
      ++proj.budget_used.lines;
      proj.budget_used.chars += measured.codepoints;
      used_quarters += entry_quarters;
      proj.budget_used.est_tokens = (used_quarters + 3U) / 4U;
    }
    proj.page_hash = hasher.Finalize();
  }

  return ReadOutcome{
      .canonical_path = dir.CanonicalPath(),
      .file_kind = FileKind::kDirectory,
      .identity = dir.InitialIdentity(),
      .mutated_during_read = false,
      .content = std::move(proj),
  };
}

std::expected<ReadOutcome, ReadError> ReadFromByteSourceImpl(
    ByteSourceView source, std::string canonical_path,
    const ReadRequest& raw_request, const ReadCapabilities& capabilities,
    const StopCheck& stop,
    std::optional<FileIdentity> precomputed_initial_identity) {
  if (IsStopped(stop)) {
    return std::unexpected(Cancelled{});
  }
  const ReadRequest request = NormalizeReadRequest(raw_request);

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
    const ReadRequest& raw_request, const ReadCapabilities& capabilities,
    const StopCheck& stop) {
  if (IsStopped(stop)) {
    return std::unexpected(Cancelled{});
  }
  ReadRequest request = NormalizeReadRequest(raw_request);

  std::string recovered_display;
  auto acquired = AcquireTarget(resolved_path, policy);
  if (!acquired.has_value()) {
    if (std::holds_alternative<NotFound>(acquired.error())) {
      const ReadPathPair path_pair{
          .resolved = resolved_path,
          .display = request.display_path,
      };
      auto recovery = RecoverNotFoundInParent(path_pair, policy, stop);
      if (!recovery.has_value()) {
        return std::unexpected(std::move(recovery.error()));
      }
      if (recovery->recovered.has_value()) {
        auto retry = AcquireTarget(recovery->recovered->resolved_path, policy);
        if (retry.has_value() && std::holds_alternative<OsByteSource>(*retry)) {
          recovered_display = recovery->recovered->display_path;
          request.display_path = recovery->recovered->display_path;
          acquired = std::move(*retry);
        }
      }
      if (!acquired.has_value()) {
        return std::unexpected(NotFound{.detail = std::move(recovery->detail)});
      }
    } else {
      return std::unexpected(std::move(acquired.error()));
    }
  }

  auto result = std::visit(
      pike::Overloaded{
          [&](OsByteSource& file) -> std::expected<ReadOutcome, ReadError> {
            const std::string canonical = file.CanonicalPath();
            const FileIdentity initial_identity = file.InitialIdentity();
            return ReadFromByteSourceImpl(ByteSourceView{file}, canonical,
                                          request, capabilities, stop,
                                          initial_identity);
          },
          [&](const OsDirectorySource& dir)
              -> std::expected<ReadOutcome, ReadError> {
            return ProjectDirectory(dir, request, stop);
          },
      },
      *acquired);

  if (result.has_value() && !recovered_display.empty()) {
    result->resolved_display_path = std::move(recovered_display);
  }
  return result;
}

}  // namespace pike::tools::read_kernel
