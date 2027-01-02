#pragma once

#include "ToolInvocation.hpp"
#include "pike/support/Json.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/tools/HookOutputSpill.hpp"

#include <algorithm>
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tools::hook_blocks {

inline std::vector<std::string_view> BatchOperations(
    const detail::ValidatedCall& call) {
  if (std::holds_alternative<detail::ReadManyArgs>(call.args)) return {"read"};
  const auto* batch = std::get_if<detail::EditManyArgs>(&call.args);
  if (!batch) return {};
  std::vector<std::string_view> operations;
  if (std::ranges::any_of(batch->files, [](const auto& file) {
        return file.content.has_value();
      }))
    operations.push_back("write");
  if (std::ranges::any_of(batch->files, [](const auto& file) {
        return !file.content.has_value();
      }))
    operations.push_back("edit");
  return operations;
}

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

// Removes a stale Output Spill reference from record details, resetting the
// field when it cannot be parsed as an object (matching final rewrite rules).
inline void ClearRecordDetailsSpillReference(ToolOutcome& out) {
  if (!out.record_details_json.has_value()) return;
  auto details = pike::json::Parse(*out.record_details_json);
  if (auto* obj = details.has_value() ? details->AsObject() : nullptr;
      obj != nullptr) {
    obj->erase("spill_path");
    const std::string written = pike::json::Write(*details);
    if (!written.empty()) {
      out.record_details_json = written;
      return;
    }
  }
  out.record_details_json.reset();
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
  void AddSegment(std::string raw, std::string label) {
    if (raw.empty()) return;
    if (label_.empty() && !label.empty()) label_ = std::move(label);
    segments_.push_back(std::move(raw));
  }

  void SetReplacement(std::string text, std::string_view separator = "\n\n") {
    has_replacement_ = true;
    replacement_ = std::move(text);
    replacement_separator_ = std::string{separator};
  }

  [[nodiscard]] bool Empty() const noexcept {
    return segments_.empty() && !has_replacement_;
  }

  void Apply(ToolOutcome& outcome,
             const HookOutputSpillContext& base_spill) const {
    if (Empty()) return;
    std::vector<std::string> blocks;
    blocks.reserve(segments_.size());
    for (const std::string& raw : segments_) {
      blocks.push_back(WrapHookContextBlock(raw));
    }
    HookOutputSpillContext spill = base_spill;
    if (!label_.empty()) spill.label = label_;

    if (has_replacement_) {
      std::string full = replacement_;
      for (const std::string& block : blocks) {
        if (!full.empty()) full.append(replacement_separator_);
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

    const bool framework_prefix =
        !outcome.success &&
        outcome.error_presentation == ToolErrorPresentation::kFrameworkPrefix &&
        !outcome.error.message.empty();
    const std::size_t first_separator =
        !outcome.content.empty() ? 2U : (framework_prefix ? 1U : 0U);
    std::size_t added = 0U;
    for (std::size_t i = 0U; i < blocks.size(); ++i) {
      added += (i == 0U ? first_separator : 2U) + blocks.at(i).size();
    }
    if (added <= kHookTextLimitBytes) {
      for (const std::string& block : blocks) {
        AppendHookTextBlock(outcome, block);
      }
      return;
    }

    std::string combined;
    for (const std::string& raw : segments_) {
      AppendHookContextPiece(combined, raw);
    }
    const std::size_t block_limit =
        kHookTextLimitBytes > first_separator
            ? (kHookTextLimitBytes - first_separator)
            : 0U;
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
    ClearRecordDetailsSpillReference(outcome);
    if (!outcome.success) {
      outcome.error.message = preview;
      outcome.error_presentation = ToolErrorPresentation::kToolRenderedBody;
    }
    SyncHookOutcomeTextBlocks(outcome);
  }

  std::vector<std::string> segments_{};
  bool has_replacement_{false};
  std::string replacement_{};
  std::string replacement_separator_{"\n\n"};
  std::string label_{};
};

}  // namespace pike::tools::hook_blocks
