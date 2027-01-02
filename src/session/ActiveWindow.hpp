#pragma once

#include "pike/session/ConversationRecord.hpp"

#include <cstddef>
#include <optional>
#include <string_view>
#include <vector>

namespace pike::session {

// The Active Window of a branch, resolved by
// `ConversationHistory::ResolveActiveWindow`. Points into the history and the
// staged records, so it is valid until the history changes or they are gone.
struct ActiveWindow {
  struct Entry {
    std::string_view id{};  // Empty for a record not appended yet.
    const ConversationRecord* record{nullptr};
    std::string_view turn_id{};
  };

  // Records older than the window. The model sees none of them, but the Prompt
  // Prefix is replayed from them.
  std::vector<const ConversationRecord*> before{};
  // The latest Compaction Boundary; null without one.
  const CompactionBoundaryRecord* boundary{nullptr};
  // The records `boundary` kept, then everything after it. Never holds
  // `boundary` itself.
  std::vector<Entry> records{};
  // How many of `records` are older than `boundary`.
  std::size_t kept_count{0};
};

namespace detail {

// Positions on a branch listed from its root.
struct ActiveWindowSpan {
  std::optional<std::size_t> boundary{};
  std::size_t start{0};
};

// The one rule for where the Active Window starts: at the record before the
// latest boundary that has the boundary's first-kept id. If there is none, the
// boundary kept nothing.
//
// `id_at(i)` is the id at position `i`. `first_kept_at(i)` is the first-kept
// id, or nullopt if position `i` is not a Compaction Boundary.
template <typename IdAt, typename FirstKeptAt>
[[nodiscard]] ActiveWindowSpan LocateActiveWindow(
    std::size_t count, const IdAt& id_at, const FirstKeptAt& first_kept_at) {
  for (std::size_t boundary = count; boundary-- > 0;) {
    const std::optional<std::string_view> first_kept = first_kept_at(boundary);
    if (!first_kept) continue;
    for (std::size_t i = boundary; !first_kept->empty() && i-- > 0;) {
      if (id_at(i) == *first_kept) return {.boundary = boundary, .start = i};
    }
    return {.boundary = boundary, .start = boundary};
  }
  return {};
}

[[nodiscard]] std::optional<std::string_view> FirstKeptId(
    const ConversationRecord& record) noexcept;

}  // namespace detail

}  // namespace pike::session
