#pragma once

#include "ToolInvocation.hpp"
#include "pike/support/Json.hpp"
#include "pike/tools/HookOutputSpill.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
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

// Collects all Hook text contributed to one outward business result (pre/post
// context and feedback, aggregated nested-script feedback, a pre-tool denial
// reason, or a post-tool replacement output) and applies one shared
// `kHookTextLimitBytes` allowance (L4 Q491 / L6 Q130). Small batches preserve
// the exact former per-block layout; an over-budget batch spills its combined
// verbatim text to one Output Spill file and emits a bounded head/tail preview
// with the recovery path.
class HookTextBatch {
 public:
  struct Segment {
    std::string raw{};
    std::string label{};
  };

  void AddSegment(std::string raw, std::string label) {
    if (raw.empty()) return;
    std::string stored_label = std::move(label);
    if (label_.empty() && !stored_label.empty()) label_ = stored_label;
    segments_.push_back(
        Segment{.raw = std::move(raw), .label = std::move(stored_label)});
  }

  void SetReplacement(std::string text) {
    has_replacement_ = true;
    replacement_ = std::move(text);
  }

  [[nodiscard]] bool Empty() const noexcept {
    return segments_.empty() && !has_replacement_;
  }

  void Apply(ToolOutcome& outcome,
             const HookOutputSpillContext& base_spill) const {
    if (Empty()) return;
    std::vector<std::string> blocks;
    blocks.reserve(segments_.size());
    for (const Segment& seg : segments_) {
      blocks.push_back(WrapHookContextBlock(seg.raw));
    }
    HookOutputSpillContext spill = base_spill;
    if (!label_.empty()) spill.label = label_;

    if (has_replacement_) {
      std::string full = replacement_;
      for (const std::string& block : blocks) {
        if (!full.empty()) full.append("\n\n");
        full.append(block);
      }
      if (full.size() <= kHookTextLimitBytes) {
        for (const std::string& block : blocks) {
          AppendHookTextBlock(outcome, block);
        }
        return;
      }
      const std::string preview = BudgetHookText(full, spill);
      ReplaceWithBudgetPreview(outcome, preview);
      return;
    }

    std::size_t added = 0U;
    bool nonempty = !outcome.content.empty();
    for (const std::string& block : blocks) {
      added += (nonempty ? 2U : 0U) + block.size();
      nonempty = true;
    }
    if (added <= kHookTextLimitBytes) {
      for (const std::string& block : blocks) {
        AppendHookTextBlock(outcome, block);
      }
      return;
    }

    std::string combined;
    for (const Segment& seg : segments_) {
      AppendHookContextPiece(combined, seg.raw);
    }
    const std::size_t leading = outcome.content.empty() ? 0U : 2U;
    const std::size_t block_limit =
        kHookTextLimitBytes > leading ? (kHookTextLimitBytes - leading) : 0U;
    const std::string block =
        BudgetHookContextBlock(combined, spill, block_limit);
    AppendHookTextBlock(outcome, block);
  }

 private:
  static void ReplaceWithBudgetPreview(ToolOutcome& outcome,
                                       const std::string& preview) {
    outcome.content = preview;
    outcome.spilled_output_path.reset();
    outcome.raw_byte_size = preview.size();
    if (outcome.structured_json.has_value()) {
      auto parsed = pike::json::Parse(*outcome.structured_json);
      if (auto* obj = parsed.has_value() ? parsed->AsObject() : nullptr;
          obj != nullptr) {
        for (const std::string_view key : {"message", "output"}) {
          const auto it = obj->find(key);
          if (it != obj->end() && it->second.AsString() != nullptr) {
            obj->insert_or_assign(std::string{key}, pike::json::Value(preview));
          }
        }
        const std::string written = pike::json::Write(*parsed);
        if (!written.empty()) outcome.structured_json = written;
      }
    }
    if (outcome.record_details_json.has_value()) {
      auto details = pike::json::Parse(*outcome.record_details_json);
      if (auto* obj = details.has_value() ? details->AsObject() : nullptr;
          obj != nullptr) {
        obj->erase("spill_path");
        const std::string written = pike::json::Write(*details);
        if (!written.empty()) outcome.record_details_json = written;
      }
    }
    if (!outcome.success) {
      outcome.error.message = preview;
      outcome.error_presentation = ToolErrorPresentation::kToolRenderedBody;
    }
    SyncHookOutcomeTextBlocks(outcome);
  }

  std::vector<Segment> segments_{};
  bool has_replacement_{false};
  std::string replacement_{};
  std::string label_{};
};

}  // namespace pike::tools::hook_blocks
