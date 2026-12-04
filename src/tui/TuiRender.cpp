#include "TuiController.hpp"

#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "Unicode.hpp"
#include "pike/support/Utf8.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tui::detail {

int EditorVisibleLineCap(int terminal_rows) {
  const int thirty_pct = std::max(5, (terminal_rows * 3) / 10);
  return std::clamp(thirty_pct, 1, std::max(1, terminal_rows - 6));
}

namespace {

constexpr auto kSpinnerInterval = pike::EventLoop::Milliseconds{80};
constexpr std::size_t kMaxLiveUserBashOutputBytes =
    std::size_t{64} * std::size_t{1024};
constexpr std::array<std::string_view, 10> kSpinnerFrames = {
    "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};

std::string RepeatRule(int count) {
  if (count <= 0) {
    return {};
  }
  std::string rule;
  rule.reserve(static_cast<std::size_t>(count) * 3);
  for (int i = 0; i < count; ++i) {
    rule += "─";
  }
  return rule;
}

std::string CreateScrollBorderText(std::string_view direction,
                                   int hidden_line_count, int width) {
  const int available_w = std::max(0, width);
  if (available_w == 0) {
    return {};
  }
  const std::string label = " " + std::string{direction} + " " +
                            std::to_string(hidden_line_count) + " more ";
  const int label_w = VisibleWidth(label);
  if (label_w + 2 <= available_w) {
    const int left_w = (available_w - label_w) / 2;
    const int right_w = available_w - left_w - label_w;
    return RepeatRule(left_w) + label + RepeatRule(right_w);
  }
  const std::string indicator = "─── " + std::string{direction} + " " +
                                std::to_string(hidden_line_count) + " more ";
  const int remaining = available_w - VisibleWidth(indicator);
  if (remaining >= 0) {
    return indicator + RepeatRule(remaining);
  }
  return TruncateToWidth(indicator, available_w, "...");
}

std::string FormatKeyPart(std::string_view part, bool capitalize) {
  std::string lower;
  lower.reserve(part.size());
  for (const char c : part) {
    lower.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  if (lower == "escape") {
    return capitalize ? "Esc" : "esc";
  }
  if (capitalize && !lower.empty()) {
    lower[0] =
        static_cast<char>(std::toupper(static_cast<unsigned char>(lower[0])));
  }
  return lower;
}

std::string FormatActionKeyLabel(const KeybindingsManager& keybindings,
                                 std::string_view action_id,
                                 std::string_view fallback, bool capitalize) {
  const std::vector<std::string> keys = keybindings.KeysFor(action_id);
  const std::string_view raw = (!keys.empty() && !keys.front().empty())
                                   ? std::string_view{keys.front()}
                                   : fallback;
  std::string out;
  std::size_t pos = 0;
  while (pos <= raw.size()) {
    const std::size_t plus = raw.find('+', pos);
    const std::string_view part = plus == std::string_view::npos
                                      ? raw.substr(pos)
                                      : raw.substr(pos, plus - pos);
    if (!out.empty()) {
      out.push_back('+');
    }
    out += FormatKeyPart(part, capitalize);
    if (plus == std::string_view::npos) {
      break;
    }
    pos = plus + 1;
  }
  return out;
}

std::string FormatFooterTokens(std::int64_t count) {
  if (count < 1000) {
    return std::to_string(count);
  }
  std::array<char, 32> buf{};
  if (count < 10000) {
    std::snprintf(buf.data(), buf.size(), "%.1fk",
                  static_cast<double>(count) / 1000.0);
    return buf.data();
  }
  if (count < 1000000) {
    std::snprintf(buf.data(), buf.size(), "%lldk",
                  static_cast<long long>(
                      std::llround(static_cast<double>(count) / 1000.0)));
    return buf.data();
  }
  if (count < 10000000) {
    std::snprintf(buf.data(), buf.size(), "%.1fM",
                  static_cast<double>(count) / 1000000.0);
    return buf.data();
  }
  std::snprintf(buf.data(), buf.size(), "%lldM",
                static_cast<long long>(
                    std::llround(static_cast<double>(count) / 1000000.0)));
  return buf.data();
}

std::optional<double> ComputeLatestCacheHitRate(
    const pike::session::ReadModelBase& base) {
  std::optional<double> latest;
  for (const pike::session::ReadRecord& rec : base.records) {
    const auto* asst =
        std::get_if<pike::session::AssistantTurnRecord>(&rec.record);
    if (asst == nullptr || !asst->usage.has_value()) {
      continue;
    }
    const pike::ai::TokenUsage& u = *asst->usage;
    const std::int64_t prompt_tokens = u.input + u.cache_read + u.cache_write;
    if (prompt_tokens > 0) {
      latest = (static_cast<double>(u.cache_read) /
                static_cast<double>(prompt_tokens)) *
               100.0;
    } else {
      latest.reset();
    }
  }
  return latest;
}

void AppendBoundedUserBashTail(std::string& output, std::string_view chunk) {
  if (chunk.empty()) {
    return;
  }
  output.append(chunk);
  if (output.size() <= kMaxLiveUserBashOutputBytes) {
    return;
  }
  std::size_t drop = output.size() - kMaxLiveUserBashOutputBytes;
  const std::size_t nl = output.find('\n', drop);
  if (nl != std::string::npos && nl + 1 < output.size()) {
    drop = nl + 1;
  } else {
    while (drop < output.size() &&
           pike::utf8::IsContinuationByte(
               static_cast<unsigned char>(output[drop]))) {
      ++drop;
    }
  }
  output.erase(0, drop);
}

struct EmbeddedStatusSpec {
  bool active{false};
  ThemeToken spinner_token{ThemeToken::kAccent};
  std::string text{};
};

EmbeddedStatusSpec BuildEmbeddedStatusSpec(
    const pike::session::ReadModelBase& base,
    std::string_view compaction_reason, std::string_view interrupt_key) {
  if (base.recovery.phase == pike::session::RecoveryPhase::kRetryScheduled) {
    const std::uint64_t rem_ms = base.recovery.retry_remaining_ms > 0
                                     ? base.recovery.retry_remaining_ms
                                     : base.recovery.retry_delay_ms;
    const std::uint64_t ceil_sec = (rem_ms + 999) / 1000;
    return EmbeddedStatusSpec{
        .active = true,
        .spinner_token = ThemeToken::kWarning,
        .text = "Retrying (" + std::to_string(base.recovery.retry_attempt) +
                "/" + std::to_string(base.recovery.retry_budget) + ") in " +
                std::to_string(ceil_sec) + "s... (" +
                std::string{interrupt_key} + " to cancel)",
    };
  }
  if (base.recovery.phase == pike::session::RecoveryPhase::kCompacting) {
    std::string label;
    if (compaction_reason == "overflow") {
      label = "Context overflow detected, Auto-compacting... (";
    } else if (compaction_reason == "threshold") {
      label = "Auto-compacting... (";
    } else {
      label = "Compacting context... (";
    }
    label += std::string{interrupt_key} + " to cancel)";
    return EmbeddedStatusSpec{
        .active = true,
        .spinner_token = ThemeToken::kAccent,
        .text = std::move(label),
    };
  }
  if (base.status == pike::session::SessionStatus::kRunning) {
    return EmbeddedStatusSpec{
        .active = true,
        .spinner_token = ThemeToken::kAccent,
        .text = base.interrupt_requested ? "Stopping..." : "Working...",
    };
  }
  return {};
}

std::string BuildIdleTopBorder(const Theme& theme, ThemeToken border_token,
                               int width, int hidden_above) {
  const std::string border =
      hidden_above > 0 ? CreateScrollBorderText("↑", hidden_above, width)
                       : RepeatRule(width);
  return theme.Fg(border_token, border);
}

std::string BuildTopBorder(const Theme& theme, ThemeToken border_token,
                           int width, int hidden_above,
                           const EmbeddedStatusSpec& status_spec,
                           std::string_view spinner_frame) {
  if (width <= 0) {
    return {};
  }
  if (!status_spec.active) {
    return BuildIdleTopBorder(theme, border_token, width, hidden_above);
  }

  const std::string spinner_only = TruncateToWidth(
      theme.Fg(status_spec.spinner_token, spinner_frame), width, "");
  const std::string full_msg =
      TruncateToWidth(status_spec.text, std::max(1, width - 7), "");
  std::string status = theme.Fg(status_spec.spinner_token, spinner_frame) +
                       " " + theme.Fg(ThemeToken::kMuted, full_msg);
  status = TruncateToWidth(status, std::max(1, width - 5), "");
  int status_w = VisibleWidth(status);
  if (status_w == 0) {
    return BuildIdleTopBorder(theme, border_token, width, hidden_above);
  }

  const std::string overflow_label =
      hidden_above > 0 ? (" ↑ " + std::to_string(hidden_above) + " more ")
                       : std::string{};
  const int overflow_w =
      overflow_label.empty() ? 0 : VisibleWidth(overflow_label);
  const int overflow_start = (width - overflow_w) / 2;
  const auto can_fit_overflow = [&](int cur_status_w) {
    return !overflow_label.empty() && overflow_w + 2 <= width &&
           overflow_start - (3 + cur_status_w + 1) >= 1;
  };

  if (!overflow_label.empty() && !can_fit_overflow(status_w)) {
    status = spinner_only;
    status_w = VisibleWidth(status);
  }

  if (!overflow_label.empty() && can_fit_overflow(status_w)) {
    const int left_block_w = 3 + status_w + 1;
    return theme.Fg(border_token, "── ") + status +
           theme.Fg(border_token,
                    " " + RepeatRule(overflow_start - left_block_w) +
                        overflow_label +
                        RepeatRule(width - overflow_start - overflow_w));
  }

  if (width >= status_w + 5) {
    return theme.Fg(border_token, "── ") + status +
           theme.Fg(border_token, " " + RepeatRule(width - status_w - 4));
  }

  status = spinner_only;
  status_w = VisibleWidth(status);
  const int prefix_w = std::min(3, std::max(0, width - status_w));
  const int suffix_w = std::max(0, width - prefix_w - status_w);
  return theme.Fg(border_token, RepeatRule(prefix_w)) + status +
         theme.Fg(border_token, RepeatRule(suffix_w));
}

std::string BuildBottomBorder(const Theme& theme, ThemeToken border_token,
                              int width, int hidden_below,
                              std::string_view status_message) {
  if (width <= 0) {
    return {};
  }
  const std::string clean_status = OneLine(status_message);
  if (clean_status.empty()) {
    const std::string border =
        hidden_below > 0 ? CreateScrollBorderText("↓", hidden_below, width)
                         : RepeatRule(width);
    return theme.Fg(border_token, border);
  }

  const std::string overflow_label =
      hidden_below > 0 ? (" ↓ " + std::to_string(hidden_below) + " more ")
                       : std::string{};
  const int overflow_w =
      overflow_label.empty() ? 0 : VisibleWidth(overflow_label);
  const int overflow_start = (width - overflow_w) / 2;

  if (!overflow_label.empty() && overflow_w + 2 <= width) {
    const int max_left_status_w = overflow_start - 5;
    if (max_left_status_w >= 8) {
      const std::string fit_msg =
          TruncateToWidth(clean_status, max_left_status_w, "...");
      const int status_w = VisibleWidth(fit_msg);
      const int left_block_w = 3 + status_w + 1;
      if (status_w > 0 && overflow_start - left_block_w >= 1) {
        return theme.Fg(border_token, "── ") +
               theme.Fg(ThemeToken::kDim, fit_msg) +
               theme.Fg(border_token,
                        " " + RepeatRule(overflow_start - left_block_w) +
                            overflow_label +
                            RepeatRule(width - overflow_start - overflow_w));
      }
    }
  }

  if (width >= 6) {
    const std::string fit_msg = TruncateToWidth(clean_status, width - 5, "...");
    const int status_w = VisibleWidth(fit_msg);
    if (status_w > 0 && width >= status_w + 5) {
      return theme.Fg(border_token, "── ") +
             theme.Fg(ThemeToken::kDim, fit_msg) +
             theme.Fg(border_token, " " + RepeatRule(width - status_w - 4));
    }
  }

  return theme.Fg(ThemeToken::kDim, TruncateToWidth(clean_status, width));
}

std::string BuildFooterLine1(const pike::session::ReadModelBase& base,
                             const std::optional<GitStatusWatcher>& git_watcher,
                             int width, const Theme& theme) {
  std::string pwd =
      base.cwd.empty() ? std::string{} : ShortenHomePath(base.cwd);
  if (git_watcher.has_value() && git_watcher->Branch().has_value() &&
      !git_watcher->Branch()->empty()) {
    const std::string safe_branch =
        SanitizeUntrustedOneLine(*git_watcher->Branch());
    pwd += pwd.empty() ? ("(" + safe_branch + ")") : (" (" + safe_branch + ")");
  }
  if (!base.session_name.empty()) {
    const std::string safe_name = SanitizeUntrustedOneLine(base.session_name);
    if (!pwd.empty()) {
      pwd += " • ";
    }
    pwd += safe_name;
  }
  if (!base.active_background_jobs.empty()) {
    if (!pwd.empty()) {
      pwd += " • ";
    }
    pwd += "bg: " + std::to_string(base.active_background_jobs.size()) +
           " running";
  }
  return theme.Fg(ThemeToken::kDim,
                  TruncateToWidth(OneLine(pwd), width, "..."));
}

std::string BuildFooterPreContextStats(
    const pike::session::ReadModelBase& base,
    const pike::session::SessionStats& usage) {
  const std::optional<double> latest_cache_hit =
      ComputeLatestCacheHitRate(base);
  std::vector<std::string> parts;
  if (usage.input_tokens > 0) {
    parts.push_back("↑" + FormatFooterTokens(usage.input_tokens));
  }
  if (usage.output_tokens > 0) {
    parts.push_back("↓" + FormatFooterTokens(usage.output_tokens));
  }
  if (usage.cache_read_tokens > 0) {
    parts.push_back("R" + FormatFooterTokens(usage.cache_read_tokens));
  }
  if (usage.cache_write_tokens > 0) {
    parts.push_back("W" + FormatFooterTokens(usage.cache_write_tokens));
  }
  if ((usage.cache_read_tokens > 0 || usage.cache_write_tokens > 0) &&
      latest_cache_hit.has_value()) {
    std::array<char, 32> ch_buf{};
    std::snprintf(ch_buf.data(), ch_buf.size(), "CH%.1f%%", *latest_cache_hit);
    parts.emplace_back(ch_buf.data());
  }
  if (usage.has_known_cost && usage.total_cost_usd > 0.0) {
    std::array<char, 32> cost_buf{};
    std::snprintf(cost_buf.data(), cost_buf.size(), "$%.3f",
                  usage.total_cost_usd);
    parts.emplace_back(cost_buf.data());
  }

  std::string joined;
  for (std::size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) {
      joined.push_back(' ');
    }
    joined += parts[i];
  }
  return joined;
}

std::string BuildFooterLeftStats(const pike::session::ReadModelBase& base,
                                 const pike::session::SessionStats& usage,
                                 int width, const Theme& theme) {
  const std::string pre_ctx = BuildFooterPreContextStats(base, usage);
  std::string ctx_display;
  ThemeToken ctx_token = ThemeToken::kDim;
  if (usage.context_window > 0) {
    const std::string auto_suffix =
        base.auto_compaction_enabled ? " (auto)" : "";
    if (usage.context_tokens.has_value()) {
      const double pct = (static_cast<double>(*usage.context_tokens) * 100.0) /
                         static_cast<double>(usage.context_window);
      std::array<char, 32> pct_buf{};
      std::snprintf(pct_buf.data(), pct_buf.size(), "%.1f%%", pct);
      ctx_display = std::string{pct_buf.data()} + "/" +
                    FormatFooterTokens(usage.context_window) + auto_suffix;
      if (pct > 90.0) {
        ctx_token = ThemeToken::kError;
      } else if (pct > 70.0) {
        ctx_token = ThemeToken::kWarning;
      }
    } else {
      ctx_display =
          "?/" + FormatFooterTokens(usage.context_window) + auto_suffix;
    }
  } else if (usage.context_tokens.has_value()) {
    ctx_display = FormatFooterTokens(*usage.context_tokens) + " ctx";
  }

  std::string styled_left;
  if (!pre_ctx.empty() && !ctx_display.empty()) {
    if (ctx_token == ThemeToken::kDim) {
      styled_left = theme.Fg(ThemeToken::kDim, pre_ctx + " " + ctx_display);
    } else {
      styled_left = theme.Fg(ThemeToken::kDim, pre_ctx + " ") +
                    theme.Fg(ctx_token, ctx_display);
    }
  } else if (!pre_ctx.empty()) {
    styled_left = theme.Fg(ThemeToken::kDim, pre_ctx);
  } else if (!ctx_display.empty()) {
    styled_left = theme.Fg(ctx_token, ctx_display);
  }

  if (VisibleWidth(styled_left) > width) {
    styled_left =
        TruncateToWidth(styled_left, width, theme.Fg(ThemeToken::kDim, "..."));
  }
  return styled_left;
}

std::string BuildFooterRightModelText(
    const pike::session::ReadModelBase& base,
    const pike::frontend::SessionChannel& channel,
    const std::optional<pike::ai::ModelInfo>& model_info) {
  std::string model_name;
  const std::string& active_model =
      !base.model.empty() ? base.model : channel.Snapshot().model;
  if (model_info.has_value() && !model_info->id.empty()) {
    model_name = model_info->id;
  } else if (!active_model.empty()) {
    model_name = active_model;
  } else if (channel.Models().Inference().IsMock() || base.provider == "mock") {
    model_name = "mock";
  } else {
    const bool any_ready = channel.Models().Catalog().HasReadyProvider();
    model_name =
        (!any_ready && channel.Models().Catalog().AvailableModels().empty())
            ? "no provider (/provider)"
            : "no-model";
  }

  const bool show_thinking =
      (model_info.has_value() && model_info->SupportsReasoning()) ||
      (!base.thinking_level.empty() && base.thinking_level != "off");
  if (!show_thinking) {
    return model_name;
  }
  const std::string level =
      base.thinking_level.empty() ? std::string{"off"} : base.thinking_level;
  return model_name + (level == "off" ? " • thinking off" : (" • " + level));
}

bool HasMultipleProviders(const pike::frontend::SessionChannel& channel) {
  std::set<std::string> distinct_providers;
  for (const pike::ai::ModelInfo& m :
       channel.Models().Catalog().AvailableModels()) {
    if (m.kind == pike::ai::ModelKind::kChat && !m.provider.empty()) {
      distinct_providers.insert(m.provider);
    }
  }
  return distinct_providers.size() > 1;
}

std::string_view ResolveFooterProvider(
    const pike::session::ReadModelBase& base,
    const pike::frontend::SessionChannel& channel,
    const std::optional<pike::ai::ModelInfo>& model_info) {
  if (model_info.has_value() && !model_info->provider.empty()) {
    return model_info->provider;
  }
  if (!base.provider.empty()) {
    return base.provider;
  }
  if (!channel.Snapshot().provider.empty()) {
    return channel.Snapshot().provider;
  }
  if (channel.Models().Inference().IsMock()) {
    return "mock";
  }
  return {};
}

std::string ComposeFooterLine2(std::string styled_left,
                               const std::string& right_no_provider,
                               std::string_view current_provider,
                               bool multi_provider, int width,
                               const Theme& theme) {
  const int left_w = VisibleWidth(styled_left);
  const int min_padding = left_w > 0 ? 2 : 0;
  std::string right_side = right_no_provider;
  if (multi_provider && !current_provider.empty()) {
    const std::string with_provider =
        "(" + std::string{current_provider} + ") " + right_no_provider;
    if (left_w + min_padding + VisibleWidth(with_provider) <= width) {
      right_side = with_provider;
    }
  }

  const int right_w = VisibleWidth(right_side);
  if (left_w + min_padding + right_w <= width) {
    const int pad = std::max(0, width - left_w - right_w);
    return styled_left + std::string(static_cast<std::size_t>(pad), ' ') +
           theme.Fg(ThemeToken::kDim, right_side);
  }
  const int available_for_right = width - left_w - min_padding;
  if (available_for_right > 0) {
    const std::string trunc_right =
        TruncateToWidth(right_side, available_for_right, "");
    const int trunc_w = VisibleWidth(trunc_right);
    const int pad = std::max(0, width - left_w - trunc_w);
    return styled_left + std::string(static_cast<std::size_t>(pad), ' ') +
           theme.Fg(ThemeToken::kDim, trunc_right);
  }
  return styled_left;
}

std::string ShortImageFormatLabel(std::string_view mime_type) {
  constexpr std::string_view kPrefix = "image/";
  if (mime_type.starts_with(kPrefix)) {
    return std::string{mime_type.substr(kPrefix.size())};
  }
  return mime_type.empty() ? std::string{"image"} : std::string{mime_type};
}

std::string FormatByteSizeCompact(std::size_t bytes) {
  std::array<char, 32> buf{};
  if (bytes < 1024) {
    std::snprintf(buf.data(), buf.size(), "%zuB", bytes);
    return buf.data();
  }
  if (bytes < 1024ULL * 1024ULL) {
    std::snprintf(buf.data(), buf.size(), "%.1fKB",
                  static_cast<double>(bytes) / 1024.0);
    return buf.data();
  }
  std::snprintf(buf.data(), buf.size(), "%.1fMB",
                static_cast<double>(bytes) / (1024.0 * 1024.0));
  return buf.data();
}

}  // namespace

std::string TuiController::FormatPendingImageChips() const {
  std::string out;
  for (std::size_t i = 0; i < pending_images_.size(); ++i) {
    if (i > 0) {
      out += "  ";
    }
    std::string chip = "[image #" + std::to_string(i + 1) + " " +
                       ShortImageFormatLabel(pending_images_[i].mime_type);
    if (i < pending_image_meta_.size()) {
      const PendingImageMeta& meta = pending_image_meta_[i];
      if (meta.width > 0 && meta.height > 0) {
        chip += " " + std::to_string(meta.width) + "x" +
                std::to_string(meta.height);
      } else if (meta.byte_size > 0) {
        chip += " " + FormatByteSizeCompact(meta.byte_size);
      }
    }
    chip.push_back(']');
    out += theme_.Fg(ThemeToken::kAccent, chip);
  }
  const std::string backspace_key = FormatActionKeyLabel(
      keybindings_, "tui.editor.delete_char_backward", "Backspace",
      /*capitalize=*/true);
  const std::string clear_key = FormatActionKeyLabel(
      keybindings_, "app.clear", "Ctrl+C", /*capitalize=*/true);
  out += theme_.Fg(ThemeToken::kDim, "  (" + backspace_key +
                                         " on empty removes last, " +
                                         clear_key + " clears)");
  return out;
}

void TuiController::OnLiveStateStart() {
  git_watcher_.emplace(channel_.Loop());
  const auto weak = lifetime_.Weak();
  git_watcher_->Start(base_.cwd, [weak]() {
    if (TuiController* self = weak.Get();
        self != nullptr && !self->exit_requested_) {
      self->RequestCoalescedRender();
    }
  });
  SyncSpinnerTimer();
}

void TuiController::OnLiveStateStop() noexcept {
  if (spinner_timer_.has_value()) {
    (void)channel_.Loop().CancelTimer(*spinner_timer_);
    spinner_timer_.reset();
  }
  spinner_frame_index_ = 0;
  live_user_bash_ = {};
  compaction_reason_.clear();
  git_watcher_.reset();
}

void TuiController::OnLiveStateSessionChanged() {
  live_user_bash_ = {};
  compaction_reason_.clear();
  if (git_watcher_.has_value()) {
    git_watcher_->SetCwd(base_.cwd);
  }
  SyncSpinnerTimer();
}

void TuiController::OnUserBashStarted(std::string command,
                                      bool exclude_from_context) {
  live_user_bash_ = LiveUserBashState{
      .active = true,
      .command = std::move(command),
      .exclude_from_context = exclude_from_context,
      .output = {},
  };
  SyncSpinnerTimer();
}

void TuiController::OnLiveStateEvent(
    const pike::session::ReadModelPatch& patch) {
  if (const auto* delta =
          std::get_if<pike::session::UserBashOutputDelta>(&patch.payload)) {
    live_user_bash_.active = true;
    AppendBoundedUserBashTail(live_user_bash_.output, delta->text);
  } else if (const auto* appended =
                 std::get_if<pike::session::RecordAppended>(&patch.payload)) {
    if (std::holds_alternative<pike::session::UserBashRecord>(
            appended->record)) {
      live_user_bash_ = {};
    } else if (std::holds_alternative<pike::session::CompactionBoundaryRecord>(
                   appended->record)) {
      compaction_reason_.clear();
    }
  } else if (const auto* started =
                 std::get_if<pike::session::CompactionStarted>(
                     &patch.payload)) {
    compaction_reason_ = started->reason;
  } else if (std::holds_alternative<pike::session::CompactionFinished>(
                 patch.payload) ||
             std::holds_alternative<pike::session::RunFinished>(
                 patch.payload)) {
    compaction_reason_.clear();
  } else if (std::holds_alternative<pike::session::SessionClosed>(
                 patch.payload)) {
    live_user_bash_ = {};
    compaction_reason_.clear();
  }
  SyncSpinnerTimer();
}

bool TuiController::HasActiveSpinnerWork() const noexcept {
  return base_.status == pike::session::SessionStatus::kRunning ||
         base_.recovery.phase != pike::session::RecoveryPhase::kIdle ||
         live_user_bash_.active;
}

void TuiController::SyncSpinnerTimer() {
  if (!HasActiveSpinnerWork() || exit_requested_ || !lifetime_.Alive()) {
    if (spinner_timer_.has_value()) {
      (void)channel_.Loop().CancelTimer(*spinner_timer_);
      spinner_timer_.reset();
    }
    spinner_frame_index_ = 0;
    return;
  }
  if (!spinner_timer_.has_value()) {
    ScheduleNextSpinnerTick();
  }
}

void TuiController::ScheduleNextSpinnerTick() {
  const auto weak = lifetime_.Weak();
  spinner_timer_ =
      channel_.Loop().ScheduleTimerAfter(kSpinnerInterval, [weak]() {
        TuiController* self = weak.Get();
        if (self == nullptr) {
          return;
        }
        self->spinner_timer_.reset();
        if (!self->HasActiveSpinnerWork() || self->exit_requested_) {
          self->spinner_frame_index_ = 0;
          return;
        }
        self->spinner_frame_index_ =
            (self->spinner_frame_index_ + 1) % kSpinnerFrames.size();
        self->RequestCoalescedRender();
        if (self->HasActiveSpinnerWork() && !self->exit_requested_ &&
            !self->spinner_timer_.has_value()) {
          self->ScheduleNextSpinnerTick();
        }
      });
}

void TuiController::Render() { render_scheduler_.FlushNow(); }

void TuiController::RequestCoalescedRender() { render_scheduler_.Schedule(); }

void TuiController::RequestResizeRender() {
  render_scheduler_.ScheduleResize();
}

void TuiController::RenderFrameNow() {
  ++render_generation_;
  const int width = renderer_.columns();
  const int rows = renderer_.rows();
  const int content_w =
      renderer_.mode() == TuiMode::kRegular ? std::max(1, width - 1) : width;

  if (live_user_bash_.active) {
    live_user_bash_.spinner_frame =
        std::string{kSpinnerFrames[spinner_frame_index_]};
    live_user_bash_.cancel_key = FormatActionKeyLabel(
        keybindings_, "app.interrupt", "esc", /*capitalize=*/false);
  }

  const pike::config::Settings& s = EffectiveSettings();
  const TranscriptRenderOptions t_opts{
      .expand_tools = expand_tools_,
      .hide_thinking = hide_thinking_,
      .show_images = s.tui.terminal.show_images,
      .image_width_cells = static_cast<int>(s.tui.terminal.image_width_cells),
      .output_pad = static_cast<int>(s.tui.output_pad),
      .code_block_indent = s.tui.markdown.code_block_indent,
      .caps = caps_,
      .live_user_bash = live_user_bash_.active ? &live_user_bash_ : nullptr,
  };

  FrameInput frame;
  frame.theme = &theme_;
  BuildDock(frame.dock_lines, frame.dock_cursor, content_w, rows);
  frame.overlay = overlays_.BuildModalOverlay(base_, theme_, content_w, rows,
                                              &keybindings_);

  renderer_.RenderFrame(
      std::move(frame),
      [this, &t_opts](int transcript_w) -> std::vector<std::string> {
        return transcript_.Render(base_, transcript_w, theme_, t_opts);
      });
}

void TuiController::AppendQueuedDock(std::vector<std::string>& dock,
                                     int width) {
  if (base_.queued_prompts.empty()) {
    return;
  }
  for (const pike::session::QueuedPrompt& qp : base_.queued_prompts) {
    if (qp.delivery == pike::session::PromptDelivery::kSteer) {
      const std::string line =
          " Steering: " + OneLine(StripTerminalControls(qp.text));
      dock.push_back(theme_.Fg(ThemeToken::kDim, TruncateToWidth(line, width)));
    }
  }
  for (const pike::session::QueuedPrompt& qp : base_.queued_prompts) {
    if (qp.delivery == pike::session::PromptDelivery::kFollowUp) {
      const std::string prefix =
          qp.synthetic ? " Background: " : " Follow-up: ";
      const std::string line = prefix + OneLine(StripTerminalControls(qp.text));
      dock.push_back(theme_.Fg(ThemeToken::kDim, TruncateToWidth(line, width)));
    }
  }
  const std::string dequeue_key = FormatActionKeyLabel(
      keybindings_, "app.message.dequeue", "Alt+Up", /*capitalize=*/true);
  dock.push_back(theme_.Fg(
      ThemeToken::kDim,
      TruncateToWidth(" ↳ " + dequeue_key + " to edit all queued messages",
                      width)));
}

int TuiController::AppendEditorDock(std::vector<std::string>& dock,
                                    CursorPosition& cursor_out, int width,
                                    int rows, bool bash_mode, int padding_x,
                                    int layout_width) {
  const EditorLayout layout =
      LayoutEditor(editor_.text(), editor_.cursor(), layout_width);
  const int total_lines = std::max(1, static_cast<int>(layout.lines.size()));
  const int visible_lines = std::min(total_lines, EditorVisibleLineCap(rows));
  editor_scroll_ =
      AdjustEditorScroll(editor_scroll_, static_cast<int>(layout.cursor_line),
                         visible_lines, total_lines);

  const ThemeToken border_token =
      bash_mode ? ThemeToken::kBashMode
                : theme_.ThinkingBorderToken(base_.thinking_level);
  const int hidden_above = editor_scroll_;
  const std::string interrupt_key = FormatActionKeyLabel(
      keybindings_, "app.interrupt", "esc", /*capitalize=*/false);
  const EmbeddedStatusSpec status_spec =
      BuildEmbeddedStatusSpec(base_, compaction_reason_, interrupt_key);
  dock.push_back(BuildTopBorder(theme_, border_token, width, hidden_above,
                                status_spec,
                                kSpinnerFrames[spinner_frame_index_]));

  const std::string& text = editor_.text();
  const std::size_t caret = editor_.cursor();
  const std::string left_pad(static_cast<std::size_t>(padding_x), ' ');

  int chip_lines = 0;
  if (!pending_images_.empty()) {
    const std::string chip_line = FormatPendingImageChips();
    for (const std::string& wline : WrapAnsiText(chip_line, layout_width)) {
      dock.push_back(left_pad + wline);
      ++chip_lines;
    }
  }

  int rendered_count = 0;
  for (int i = 0; i < visible_lines; ++i) {
    const int idx = editor_scroll_ + i;
    if (idx >= static_cast<int>(layout.lines.size())) {
      break;
    }
    ++rendered_count;
    const EditorLine& line = layout.lines[static_cast<std::size_t>(idx)];
    const bool caret_here = static_cast<std::size_t>(idx) == layout.cursor_line;
    std::string row_str = left_pad;
    if (caret_here) {
      const std::string before = text.substr(line.begin, caret - line.begin);
      row_str += before;
      cursor_out.visible = true;
      cursor_out.row = static_cast<int>(dock.size());
      cursor_out.col = padding_x + VisibleWidth(before);

      std::size_t next = caret;
      std::string at = " ";
      if (caret < text.size() && text[caret] != '\n') {
        next = NextCodepoint(text, caret);
        at = text.substr(caret, next - caret);
      }
      row_str += caps_.hardware_cursor ? at : theme_.Inverse(at);
      if (next < line.end) {
        row_str += text.substr(next, line.end - next);
      }
    } else {
      row_str += text.substr(line.begin, line.end - line.begin);
    }
    dock.push_back(std::move(row_str));
  }

  const int hidden_below =
      std::max(0, total_lines - (editor_scroll_ + rendered_count));
  dock.push_back(BuildBottomBorder(theme_, border_token, width, hidden_below,
                                   status_message_));
  return visible_lines + chip_lines;
}

void TuiController::BuildDock(std::vector<std::string>& dock,
                              CursorPosition& cursor_out, int width, int rows) {
  const int requested_pad =
      static_cast<int>(EffectiveSettings().tui.editor_padding_x);
  const int padding_x =
      std::clamp(requested_pad, 0, std::max(0, (width - 1) / 2));
  const int content_width = std::max(1, width - padding_x * 2);
  const int layout_width = std::max(1, content_width - (padding_x > 0 ? 0 : 1));
  editor_wrap_width_ = layout_width;

  AppendQueuedDock(dock, width);

  const bool bash_mode =
      !editor_.text().empty() && editor_.text().front() == '!';
  const int visible_lines = AppendEditorDock(
      dock, cursor_out, width, rows, bash_mode, padding_x, layout_width);

  std::vector<std::string> completion_lines;
  overlays_.AppendCompletionDock(completion_lines, theme_, content_width, rows,
                                 visible_lines);
  if (!completion_lines.empty()) {
    const std::string left_pad(static_cast<std::size_t>(padding_x), ' ');
    for (std::string& cline : completion_lines) {
      dock.push_back(left_pad + std::move(cline));
    }
  }

  for (std::string& fline : BuildFooterLines(width)) {
    dock.push_back(std::move(fline));
  }
}

std::vector<std::string> TuiController::BuildFooterLines(int width) const {
  if (width < 1) {
    width = 1;
  }

  // Line 1: <cwd> (<git branch>) • <sessionName>
  const std::string line1 =
      BuildFooterLine1(base_, git_watcher_, width, theme_);

  // Line 2: stats left, (<provider>) <model> • <thinking> right
  const auto model_info = CurrentModelInfo();
  const pike::session::SessionStats usage =
      pike::session::ComputeSessionStats(base_, model_info);
  std::string styled_left = BuildFooterLeftStats(base_, usage, width, theme_);
  const std::string right_no_provider =
      BuildFooterRightModelText(base_, channel_, model_info);
  const bool multi_provider = HasMultipleProviders(channel_);
  const std::string_view current_provider =
      ResolveFooterProvider(base_, channel_, model_info);
  std::string line2 =
      ComposeFooterLine2(std::move(styled_left), right_no_provider,
                         current_provider, multi_provider, width, theme_);
  return {line1, line2};
}

}  // namespace pike::tui::detail
