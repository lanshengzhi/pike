#pragma once

#include "ToolInvocation.hpp"
#include "pike/support/Json.hpp"
#include "pike/tools/HookOutputSpill.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tools::hook_blocks {

// Keeps model-visible `TextBlock` text identical to `out.content` whenever
// `content_blocks` already carries any `TextBlock` (wire serializers prefer
// text blocks over `content`). Collapses text entries into a single
// `TextBlock{.text = out.content}` at the first original `TextBlock` position
// while preserving non-text media blocks in their relative positions.
inline void SyncHookOutcomeTextBlocks(ToolOutcome& out) {
  bool has_text = false;
  for (const auto& b : out.content_blocks) {
    if (std::holds_alternative<pike::ai::TextBlock>(b)) {
      has_text = true;
      break;
    }
  }
  if (!has_text) return;

  std::vector<pike::ai::ContentBlock> synced;
  synced.reserve(out.content_blocks.size());
  bool placed_text = false;
  for (auto& b : out.content_blocks) {
    if (std::holds_alternative<pike::ai::TextBlock>(b)) {
      if (!placed_text) {
        synced.push_back(pike::ai::TextBlock{.text = out.content});
        placed_text = true;
      }
      continue;
    }
    synced.push_back(std::move(b));
  }
  out.content_blocks = std::move(synced);
}

// Appends a non-empty `<hook_context>` block to `out.content` and syncs text
// `content_blocks` so context guidance reaches the model on every route.
inline void AppendHookTextBlock(ToolOutcome& out, std::string_view block) {
  if (block.empty()) return;
  AppendHookContextPiece(out.content, block);
  SyncHookOutcomeTextBlocks(out);
}

inline std::string_view RouteWireName(detail::CallRoute route) noexcept {
  switch (route) {
    case detail::CallRoute::kDirect:
      return "direct";
    case detail::CallRoute::kToolCall:
      return "tool_call";
    case detail::CallRoute::kScript:
      return "script";
  }
  return "direct";
}

inline std::string ValidArgumentsObjectJson(std::string_view args_json) {
  const auto doc = pike::json::ParseDoc(args_json);
  if (doc.has_value() && doc->Root().IsObject()) {
    return doc->Root().AsRawJson();
  }
  return "{}";
}

}  // namespace pike::tools::hook_blocks
