#include "TuiController.hpp"

#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "Unicode.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/Utf8.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tui::detail {

// ---- Shared Value Helpers -------------------------------------------------

std::string TrimAscii(std::string_view text) {
  return std::string{pike::TrimAscii(text)};
}

std::string ShortSessionId(std::string_view id) {
  return std::string{id.size() <= 8 ? id : id.substr(0, 8)};
}

std::string ResultMessage(const pike::Error& error) {
  return std::string{pike::ErrorCodeName(error.code)} + ": " + error.message;
}

FullscreenExitOutput ParseExitOutput(std::string_view value) {
  return value == "resume_hint" ? FullscreenExitOutput::kResumeHint
                                : FullscreenExitOutput::kTranscript;
}

ScrollbarMode ParseScrollbarMode(std::string_view value) {
  if (value == "always") return ScrollbarMode::kAlways;
  if (value == "hidden") return ScrollbarMode::kNever;
  return ScrollbarMode::kAuto;
}

int ParseWheelScrollLines(std::string_view value) {
  const auto v = ParseIntExact<int>(value);
  return (v && *v > 0 && *v <= 100) ? *v : 0;
}

std::optional<pike::session::ProjectTrustAction> ParseProjectTrustAction(
    std::string_view arg) {
  using A = pike::session::ProjectTrustAction;
  constexpr std::array<std::pair<std::string_view, A>, 11> kMap = {{
      {"approve", A::kTrust},
      {"trust", A::kTrust},
      {"yes", A::kTrust},
      {"parent", A::kTrustParent},
      {"session", A::kTrustSessionOnly},
      {"deny", A::kUntrust},
      {"untrust", A::kUntrust},
      {"no", A::kUntrust},
      {"deny_session", A::kUntrustSessionOnly},
      {"clear", A::kClear},
      {"reset", A::kClear},
  }};
  for (const auto& [k, v] : kMap) {
    if (arg == k) return v;
  }
  return std::nullopt;
}

int EditorVisibleLineCap(int terminal_rows) {
  return std::clamp(std::max(5, (terminal_rows * 3) / 10), 1,
                    std::max(1, terminal_rows - 6));
}

namespace {

constexpr pike::EventLoop::Milliseconds kDoublePressWindow{500};
constexpr pike::EventLoop::Milliseconds kMultiClickWindow{400};
constexpr pike::EventLoop::Milliseconds kFlashDuration{1000};
constexpr pike::EventLoop::Milliseconds kProgressKeepaliveInterval{1000};
constexpr pike::EventLoop::Milliseconds kSpinnerInterval{80};
constexpr std::size_t kMaxLiveUserBashOutputBytes = std::size_t{64} * 1024;
constexpr std::array<std::string_view, 10> kSpinnerFrames = {
    "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};

bool IsBashModeText(std::string_view text) noexcept {
  const std::string_view trimmed = pike::TrimAscii(text);
  return !trimmed.empty() && trimmed.front() == '!';
}

bool ShouldAlsoEmitOsc52() noexcept {
  auto has_env = [](const char* k) noexcept {
    const char* v = std::getenv(k);
    return v != nullptr && v[0] != '\0';
  };
  if (has_env("SSH_CONNECTION") || has_env("SSH_CLIENT") ||
      has_env("MOSH_CONNECTION")) {
    return true;
  }
  if (const char* v = std::getenv("PIKE_CLIPBOARD_OSC52");
      v != nullptr && v[0] != '\0') {
    const std::string low = pike::ToLowerAscii(v);
    return low == "1" || low == "true" || low == "yes" || low == "on";
  }
  return false;
}

std::string FirstLineOrError(std::string_view text,
                             std::string_view fallback = {}) {
  if (auto l = FirstLineTrimmed(text); !l.empty()) return l;
  if (auto l = FirstLineTrimmed(fallback); !l.empty()) return l;
  return "Error";
}

bool HasTrailingTerminalAssistantRecord(
    const pike::session::ReadModelBase& base, std::string_view stop_reason) {
  const auto lineage = pike::session::ActiveLineageRecords(base);
  if (lineage.empty()) return false;
  const auto* a = std::get_if<pike::session::AssistantTurnRecord>(
      lineage.back()->record.get());
  return a && a->tool_calls.empty() && a->stop_reason == stop_reason;
}

std::string OverflowTag(std::string_view dir, int hidden) {
  return hidden > 0 ? (" " + std::string{dir} + " " + std::to_string(hidden) +
                       " more ")
                    : std::string{};
}

std::string IdleBorder(const Theme& theme, ThemeToken btok,
                       std::string_view dir, int hidden, int width) {
  if (width <= 0) return {};
  if (hidden <= 0) return theme.Fg(btok, RepeatRule(width));
  const std::string lbl = OverflowTag(dir, hidden);
  const int lw = VisibleWidth(lbl);
  if (lw + 2 <= width) {
    const int left = (width - lw) / 2;
    return theme.Fg(btok,
                    RepeatRule(left) + lbl + RepeatRule(width - left - lw));
  }
  const std::string ind = "───" + lbl;
  const int rem = width - VisibleWidth(ind);
  return theme.Fg(btok, rem >= 0 ? (ind + RepeatRule(rem))
                                 : TruncateToWidth(ind, width, "..."));
}

std::string FrameBorderWithStatus(const Theme& theme, ThemeToken btok,
                                  int width, std::string_view dir, int hidden,
                                  std::string_view styled_status, int sw) {
  const std::string ov = OverflowTag(dir, hidden);
  const int ov_w = ov.empty() ? 0 : VisibleWidth(ov);
  const int ov_start = (width - ov_w) / 2;
  if (!ov.empty() && ov_w + 2 <= width && ov_start - (sw + 4) >= 1) {
    return theme.Fg(btok, "── ") + std::string{styled_status} +
           theme.Fg(btok, " " + RepeatRule(ov_start - (sw + 4)) + ov +
                              RepeatRule(width - ov_start - ov_w));
  }
  if (width >= sw + 5) {
    return theme.Fg(btok, "── ") + std::string{styled_status} +
           theme.Fg(btok, " " + RepeatRule(width - sw - 4));
  }
  return {};
}

std::string FormatActionKeyLabel(const KeybindingsManager& kb,
                                 std::string_view action_id,
                                 std::string_view fallback, bool capitalize) {
  const auto keys = kb.KeysFor(action_id);
  const std::string_view raw = (!keys.empty() && !keys.front().empty())
                                   ? std::string_view{keys.front()}
                                   : fallback;
  if (raw.empty()) return {};
  std::string out;
  for (std::size_t pos = 0; pos <= raw.size();) {
    const auto plus = raw.find('+', pos);
    const auto part = plus == std::string_view::npos
                          ? raw.substr(pos)
                          : raw.substr(pos, plus - pos);
    if (!out.empty()) out.push_back('+');
    std::string low = pike::ToLowerAscii(part);
    if (low == "escape") {
      out += capitalize ? "Esc" : "esc";
    } else {
      if (capitalize && !low.empty()) {
        low[0] =
            static_cast<char>(std::toupper(static_cast<unsigned char>(low[0])));
      }
      out += low;
    }
    if (plus == std::string_view::npos) break;
    pos = plus + 1;
  }
  return out;
}

std::string FormatFooterTokens(std::int64_t n) {
  if (n < 1000) return std::to_string(n);
  std::array<char, 32> b{};
  if (n < 10'000)
    std::snprintf(b.data(), b.size(), "%.1fk", static_cast<double>(n) / 1e3);
  else if (n < 1'000'000)
    std::snprintf(
        b.data(), b.size(), "%lldk",
        static_cast<long long>(std::llround(static_cast<double>(n) / 1e3)));
  else if (n < 10'000'000)
    std::snprintf(b.data(), b.size(), "%.1fM", static_cast<double>(n) / 1e6);
  else
    std::snprintf(
        b.data(), b.size(), "%lldM",
        static_cast<long long>(std::llround(static_cast<double>(n) / 1e6)));
  return b.data();
}

std::string FormatByteSizeCompact(std::size_t bytes) {
  std::array<char, 32> b{};
  if (bytes < 1024)
    std::snprintf(b.data(), b.size(), "%zuB", bytes);
  else if (bytes < 1024ULL * 1024ULL)
    std::snprintf(b.data(), b.size(), "%.1fKB",
                  static_cast<double>(bytes) / 1024.0);
  else
    std::snprintf(b.data(), b.size(), "%.1fMB",
                  static_cast<double>(bytes) / (1024.0 * 1024.0));
  return b.data();
}

void AppendBoundedUserBashTail(std::string& output, std::string_view chunk) {
  if (chunk.empty()) return;
  output.append(chunk);
  if (output.size() <= kMaxLiveUserBashOutputBytes) return;
  std::size_t drop = output.size() - kMaxLiveUserBashOutputBytes;
  if (const auto nl = output.find('\n', drop);
      nl != std::string::npos && nl + 1 < output.size()) {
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

EmbeddedStatusSpec BuildEmbeddedStatus(const pike::session::ReadModelBase& base,
                                       std::string_view compaction_reason,
                                       bool branch_summarizing,
                                       std::string_view interrupt_key) {
  if (base.recovery.phase == pike::session::RecoveryPhase::kRetryScheduled) {
    const auto rem = base.recovery.retry_remaining_ms > 0
                         ? base.recovery.retry_remaining_ms
                         : base.recovery.retry_delay_ms;
    return {true, ThemeToken::kWarning,
            "Retrying (" + std::to_string(base.recovery.retry_attempt) + "/" +
                std::to_string(base.recovery.retry_budget) + ") in " +
                std::to_string((rem + 999) / 1000) + "s... (" +
                std::string{interrupt_key} + " to cancel)"};
  }
  if (base.recovery.phase == pike::session::RecoveryPhase::kCompacting) {
    const std::string_view pfx =
        compaction_reason == "overflow"
            ? "Context overflow detected, Auto-compacting... ("
        : compaction_reason == "threshold" ? "Auto-compacting... ("
                                           : "Compacting context... (";
    return {true, ThemeToken::kAccent,
            std::string{pfx} + std::string{interrupt_key} + " to cancel)"};
  }
  if (branch_summarizing) {
    return {
        true, ThemeToken::kAccent,
        "Summarizing branch... (" + std::string{interrupt_key} + " to cancel)"};
  }
  if (base.status == pike::session::SessionStatus::kRunning) {
    return {true, ThemeToken::kAccent,
            base.interrupt_requested ? "Stopping..." : "Working..."};
  }
  return {};
}

std::string BuildTopBorder(const Theme& theme, ThemeToken btok, int width,
                           int hidden_above, const EmbeddedStatusSpec& spec,
                           std::string_view spinner) {
  if (width <= 0) return {};
  if (!spec.active) return IdleBorder(theme, btok, "↑", hidden_above, width);
  const std::string spin_only =
      TruncateToWidth(theme.Fg(spec.spinner_token, spinner), width, "");
  std::string status = TruncateToWidth(
      theme.Fg(spec.spinner_token, spinner) + " " +
          theme.Fg(ThemeToken::kMuted,
                   TruncateToWidth(spec.text, std::max(1, width - 7), "")),
      std::max(1, width - 5), "");
  int sw = VisibleWidth(status);
  if (sw == 0) return IdleBorder(theme, btok, "↑", hidden_above, width);
  const std::string ov = OverflowTag("↑", hidden_above);
  if (!ov.empty() && ((width - VisibleWidth(ov)) / 2) - (sw + 4) < 1) {
    status = spin_only;
    sw = VisibleWidth(status);
  }
  if (auto f = FrameBorderWithStatus(theme, btok, width, "↑", hidden_above,
                                     status, sw);
      !f.empty()) {
    return f;
  }
  sw = VisibleWidth(spin_only);
  const int pfx = std::min(3, std::max(0, width - sw));
  return theme.Fg(btok, RepeatRule(pfx)) + spin_only +
         theme.Fg(btok, RepeatRule(std::max(0, width - pfx - sw)));
}

std::string BuildBottomBorder(const Theme& theme, ThemeToken btok, int width,
                              int hidden_below, std::string_view status_msg) {
  if (width <= 0) return {};
  const std::string clean = OneLine(status_msg);
  if (clean.empty()) return IdleBorder(theme, btok, "↓", hidden_below, width);
  auto try_fit = [&](int max_w, int hidden) -> std::string {
    const std::string fit = TruncateToWidth(clean, max_w, "...");
    const int sw = VisibleWidth(fit);
    return sw > 0 ? FrameBorderWithStatus(theme, btok, width, "↓", hidden,
                                          theme.Fg(ThemeToken::kDim, fit), sw)
                  : std::string{};
  };
  const std::string ov = OverflowTag("↓", hidden_below);
  const int ov_w = ov.empty() ? 0 : VisibleWidth(ov);
  const int ov_start = (width - ov_w) / 2;
  if (!ov.empty() && ov_w + 2 <= width && ov_start - 5 >= 8) {
    if (auto f = try_fit(ov_start - 5, hidden_below); !f.empty()) return f;
  }
  if (width >= 6) {
    if (auto f = try_fit(width - 5, 0); !f.empty()) return f;
  }
  return theme.Fg(ThemeToken::kDim, TruncateToWidth(clean, width));
}

bool SameSessionFile(std::string_view a, std::string_view b) {
  return !a.empty() && !b.empty() &&
         (a == b || CanonicalPathKey(a) == CanonicalPathKey(b));
}

std::string FormatTrashOutcomeHint(const pike::ProcDriver::Outcome& o) {
  std::string hint;
  if (o.spawn_error && !o.spawn_error->message.empty()) {
    hint = o.spawn_error->message;
  } else if (!o.stderr_data.empty()) {
    hint = FirstLineTrimmed(o.stderr_data);
  } else if (o.reason == pike::ProcDriver::ExitReason::kTimeout) {
    hint = "trash timed out";
  } else if (o.reason == pike::ProcDriver::ExitReason::kSignaled) {
    hint = "trash killed by signal " + std::to_string(o.term_signal);
  } else if (o.exit_code != 0) {
    hint = "trash exited with status " + std::to_string(o.exit_code);
  }
  if (hint.size() > 160) hint.resize(160);
  return hint;
}

struct ScrollOp {
  std::string_view id;
  bool reset_jump;
  void (*run)(DifferentialRenderer&, TuiController&);
};

constexpr std::array<ScrollOp, 10> kScrollOps = {{
    {"tui.alt_screen.page_up", true,
     [](DifferentialRenderer& r, TuiController&) {
       r.viewport().ScrollPage(-1);
     }},
    {"tui.alt_screen.page_down", true,
     [](DifferentialRenderer& r, TuiController&) {
       r.viewport().ScrollPage(1);
     }},
    {"tui.alt_screen.half_page_up", true,
     [](DifferentialRenderer& r, TuiController&) {
       r.viewport().ScrollHalfPage(-1);
     }},
    {"tui.alt_screen.half_page_down", true,
     [](DifferentialRenderer& r, TuiController&) {
       r.viewport().ScrollHalfPage(1);
     }},
    {"tui.alt_screen.line_up", true,
     [](DifferentialRenderer& r, TuiController&) {
       r.viewport().ScrollBy(-1);
     }},
    {"tui.alt_screen.line_down", true,
     [](DifferentialRenderer& r, TuiController&) { r.viewport().ScrollBy(1); }},
    {"tui.alt_screen.top", true,
     [](DifferentialRenderer& r, TuiController&) {
       r.viewport().ScrollToTop();
     }},
    {"tui.alt_screen.bottom", true,
     [](DifferentialRenderer& r, TuiController&) {
       r.viewport().ScrollToBottom();
     }},
    {"tui.alt_screen.previous_prompt", false, nullptr},
    {"tui.alt_screen.next_prompt", false, nullptr},
}};

bool IsScrollActionKey(std::string_view key_id, const KeybindingsManager& kb) {
  return std::any_of(
      kScrollOps.begin(), kScrollOps.end(),
      [&](const ScrollOp& op) { return kb.MatchesKeyId(key_id, op.id); });
}

std::string FormatFooterLeft(const pike::session::ReadModelBase& base,
                             const std::optional<pike::ai::ModelInfo>& info,
                             const Theme& theme, int width) {
  const auto u = pike::session::ComputeSessionStats(base, info);
  std::optional<double> cache_hit;
  for (const auto& rec : base.records) {
    if (const auto* a =
            std::get_if<pike::session::AssistantTurnRecord>(rec.record.get());
        a && a->usage) {
      const auto pt =
          a->usage->input + a->usage->cache_read + a->usage->cache_write;
      if (pt > 0) {
        cache_hit = (static_cast<double>(a->usage->cache_read) /
                     static_cast<double>(pt)) *
                    100.0;
      } else {
        cache_hit.reset();
      }
    }
  }
  std::vector<std::string> parts;
  if (u.input_tokens > 0)
    parts.push_back("↑" + FormatFooterTokens(u.input_tokens));
  if (u.output_tokens > 0)
    parts.push_back("↓" + FormatFooterTokens(u.output_tokens));
  if (u.cache_read_tokens > 0)
    parts.push_back("R" + FormatFooterTokens(u.cache_read_tokens));
  if (u.cache_write_tokens > 0)
    parts.push_back("W" + FormatFooterTokens(u.cache_write_tokens));
  if ((u.cache_read_tokens > 0 || u.cache_write_tokens > 0) && cache_hit) {
    std::array<char, 32> b{};
    std::snprintf(b.data(), b.size(), "CH%.1f%%", *cache_hit);
    parts.emplace_back(b.data());
  }
  if (u.has_known_cost && u.total_cost_usd > 0.0) {
    std::array<char, 32> b{};
    std::snprintf(b.data(), b.size(), "%s$%.3f",
                  u.cost_source == pike::ai::CostSource::kEstimated ? "~" : "",
                  u.total_cost_usd);
    parts.emplace_back(b.data());
  }
  if (u.list_cost_usd && *u.list_cost_usd > 0.0 &&
      *u.list_cost_usd > u.total_cost_usd * 1.01) {
    std::array<char, 32> b{};
    std::snprintf(b.data(), b.size(), "list $%.3f", *u.list_cost_usd);
    parts.emplace_back(b.data());
  }
  const std::string pre = JoinStrings(parts, " ");

  std::string ctx;
  ThemeToken ctok = ThemeToken::kDim;
  if (u.context_window > 0) {
    const std::string suf = base.auto_compaction_enabled ? " (auto)" : "";
    if (u.context_tokens) {
      const double pct = (static_cast<double>(*u.context_tokens) * 100.0) /
                         static_cast<double>(u.context_window);
      std::array<char, 32> b{};
      std::snprintf(b.data(), b.size(), "%.1f%%", pct);
      ctx = std::string{b.data()} + "/" + FormatFooterTokens(u.context_window) +
            suf;
      ctok = pct > 90.0
                 ? ThemeToken::kError
                 : (pct > 70.0 ? ThemeToken::kWarning : ThemeToken::kDim);
    } else {
      ctx = "?/" + FormatFooterTokens(u.context_window) + suf;
    }
  } else if (u.context_tokens) {
    ctx = FormatFooterTokens(*u.context_tokens) + " ctx";
  }

  std::string left;
  if (!pre.empty() && !ctx.empty()) {
    left = ctok == ThemeToken::kDim
               ? theme.Fg(ThemeToken::kDim, pre + " " + ctx)
               : (theme.Fg(ThemeToken::kDim, pre + " ") + theme.Fg(ctok, ctx));
  } else if (!pre.empty()) {
    left = theme.Fg(ThemeToken::kDim, pre);
  } else if (!ctx.empty()) {
    left = theme.Fg(ctok, ctx);
  }
  if (VisibleWidth(left) > width) {
    left = TruncateToWidth(left, width, theme.Fg(ThemeToken::kDim, "..."));
  }
  return left;
}

struct PreparedClipboardImage {
  std::string bytes{};
  std::string mime_type{};
  std::optional<pike::ImageDimensions> dims{};
  std::string status_suffix{};
};

pike::Result<PreparedClipboardImage> PrepareClipboardImage(
    std::span<const std::uint8_t> orig_bytes, bool auto_resize) {
  const auto mime = pike::DetectSupportedImageMimeType(orig_bytes);
  if (!mime.has_value()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "clipboard image format is unsupported or invalid");
  }
  constexpr std::uint32_t kMaxInlineDim = 2000U;
  constexpr std::size_t kMaxInlineBase64Bytes = std::size_t{4500} * 1024U;

  PreparedClipboardImage out{
      .bytes = std::string{reinterpret_cast<const char*>(orig_bytes.data()),
                           orig_bytes.size()},
      .mime_type = *mime,
      .dims = pike::ParseImageDimensions(orig_bytes, *mime),
  };
  std::optional<pike::ImageDimensions> orig_dims = out.dims;
  bool resized = false;
  const std::size_t est_b64 = ((orig_bytes.size() + 2U) / 3U) * 4U;
  const bool exceeds =
      est_b64 >= kMaxInlineBase64Bytes ||
      (out.dims.has_value() &&
       (out.dims->width > kMaxInlineDim || out.dims->height > kMaxInlineDim));

  if (out.mime_type == "image/bmp" && (!auto_resize || !exceeds)) {
    auto transcoded = pike::TranscodeImageToPng(orig_bytes, out.mime_type);
    if (!transcoded.has_value()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "failed to transcode clipboard BMP image: " +
                            transcoded.error().message);
    }
    out.bytes = std::move(*transcoded);
    out.mime_type = "image/png";
    const std::span<const std::uint8_t> png_span{
        reinterpret_cast<const std::uint8_t*>(out.bytes.data()),
        out.bytes.size()};
    out.dims = pike::ParseImageDimensions(png_span, out.mime_type);
    orig_dims = out.dims;
  } else if (auto_resize && (exceeds || out.mime_type == "image/bmp")) {
    auto r = pike::ResizeImageBytes(
        orig_bytes, out.mime_type,
        pike::ImageResizeOptions{.max_width = kMaxInlineDim,
                                 .max_height = kMaxInlineDim,
                                 .max_base64_bytes = kMaxInlineBase64Bytes});
    if (r.has_value()) {
      out.bytes = std::move(r->bytes);
      out.mime_type = std::move(r->mime_type);
      orig_dims = pike::ImageDimensions{r->original_width, r->original_height};
      out.dims = pike::ImageDimensions{r->width, r->height};
      resized = r->was_resized;
    } else if (out.mime_type == "image/bmp") {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "failed to convert clipboard BMP image: " + r.error().message);
    }
  }

  if (resized && orig_dims && out.dims &&
      (orig_dims->width != out.dims->width ||
       orig_dims->height != out.dims->height)) {
    out.status_suffix = pike::FormatResizedImageDimensionNote(
        orig_dims->width, orig_dims->height, out.dims->width, out.dims->height);
  } else {
    const std::string note = pike::FormatImageReadNote(
        out.mime_type, out.dims, out.bytes.size(), auto_resize);
    if (const auto nl = note.find('\n');
        nl != std::string::npos && nl + 1 < note.size()) {
      out.status_suffix = note.substr(nl + 1);
    }
  }
  return out;
}

}  // namespace

// ---- TuiController Lifecycle, Settings & ReadModel ------------------------

TuiController::TuiController(pike::frontend::SessionChannel& channel,
                             DifferentialRenderer& renderer, TerminalPort& port,
                             const TuiOptions& options)
    : channel_(channel),
      renderer_(renderer),
      port_(port),
      cli_tui_mode_(options.tui_mode),
      cli_use_theme_(options.use_theme),
      open_resume_picker_(options.open_resume_picker),
      verbose_startup_(options.verbose),
      prompt_project_trust_on_startup_(options.prompt_project_trust_on_startup),
      has_cli_trust_override_(
          options.runtime.spec.project_trust_override.has_value()),
      session_trash_procs_(channel_.Loop()),
      status_timer_(channel_.Loop()),
      esc_timer_(channel_.Loop()),
      progress_timer_(channel_.Loop()),
      flash_timer_(channel_.Loop()),
      spinner_timer_(channel_.Loop()),
      interrupt_retry_timer_(channel_.Loop()),
      initial_msg_timer_(channel_.Loop()),
      regular_resize_timer_(channel_.Loop()),
      coalesce_regular_resize_(!options.render_frame_interval_ms ||
                               *options.render_frame_interval_ms > 0),
      render_scheduler_(
          RenderScheduler::Callbacks{
              .schedule_timer =
                  [this](pike::EventLoop::Milliseconds delay,
                         pike::EventLoop::TimerCallback cb) {
                    return channel_.Loop().ScheduleTimerAfter(delay,
                                                              std::move(cb));
                  },
              .cancel_timer =
                  [this](pike::OpId id) {
                    (void)channel_.Loop().CancelTimer(id);
                  },
              .on_render = [this]() { RenderFrameNow(); },
          },
          options.render_frame_interval_ms
              ? pike::EventLoop::Milliseconds{*options.render_frame_interval_ms}
              : RenderScheduler::kDefaultFrameInterval) {
  if (!options.initial_prompt.empty()) {
    editor_.SetText(options.initial_prompt, kEditorEnd);
    ResetHistoryCursor(history_cursor_, history_);
  }
  for (const std::string& msg : options.initial_messages) {
    pending_initial_messages_.push_back(msg);
  }
  pending_initial_attachments_ = options.initial_attachments;
}

TuiController::~TuiController() { CancelTimersAndOps(/*include_flash=*/false); }

void TuiController::CancelTimersAndOps(bool include_flash) noexcept {
  render_scheduler_.Cancel();
  OnLiveStateStop();
  lifetime_.Invalidate();
  CancelPendingSessionDeletes();
  CancelActiveOAuthSession();
  active_provider_op_.Cancel();
  active_model_refresh_op_.Cancel();
  InvalidateWorkspaceFileCache();
  if (include_flash)
    CancelFlashTimer();
  else
    flash_timer_.Cancel();
  status_timer_.Cancel();
  esc_timer_.Cancel();
  progress_timer_.Cancel();
  interrupt_retry_timer_.Cancel();
  initial_msg_timer_.Cancel();
  regular_resize_timer_.Cancel();
}

void TuiController::ResetClipboardState() noexcept {
  clipboard_read_in_flight_ = false;
  ++clipboard_paste_generation_;
  ++clipboard_write_generation_;
}

bool TuiController::HasZeroReadyProviders() const noexcept {
  if (channel_.Models().Inference().IsMock() || base_.provider == "mock") {
    return false;
  }
  if (!base_.model.empty() || !channel_.Snapshot().model.empty()) return false;
  return !channel_.Models().Catalog().HasReadyProvider();
}

bool TuiController::WantTerminalProgress() const noexcept {
  return !exit_requested_ &&
         EffectiveSettings().tui.terminal.show_terminal_progress &&
         (base_.status == pike::session::SessionStatus::kRunning ||
          base_.recovery.phase == pike::session::RecoveryPhase::kCompacting ||
          branch_summarizing_);
}

std::string TuiController::EffectiveCwd() const {
  if (session_cwd_override_ && !session_cwd_override_->empty()) {
    return *session_cwd_override_;
  }
  if (!base_.cwd.empty()) return base_.cwd;
  return std::string{channel_.WorkspaceRoot()};
}

void TuiController::RefreshStartupHeader() {
  const auto& eff = EffectiveSettings();
  const int width = renderer_.columns();
  const bool reserve_sb = renderer_.mode() == TuiMode::kRegular ||
                          (renderer_.mode() == TuiMode::kFullscreen &&
                           eff.tui.fullscreen_scrollbar == "always");
  const auto scoped = channel_.Models().Catalog().ScopedModels();
  transcript_.SetStartupHeaderLines(RenderStartupHeaderLines(
      base_, keybindings_, theme_, reserve_sb ? std::max(1, width - 1) : width,
      {.verbose = verbose_startup_,
       .expanded = expand_tools_,
       .output_pad = static_cast<int>(eff.tui.output_pad),
       .startup_diagnostics = &channel_.StartupDiagnostics(),
       .scoped_models = &scoped,
       .no_ready_providers = HasZeroReadyProviders()}));
}

void TuiController::Start() {
  render_scheduler_.Reset();
  if (const std::string ws{channel_.WorkspaceRoot()}; !ws.empty()) {
    std::error_code ec;
    if (std::filesystem::is_directory(std::filesystem::path{ws}, ec) && !ec) {
      launch_workspace_root_ = ws;
    }
  }
  lifetime_.Reset(this);
  progress_timer_.Cancel();
  esc_timer_.Cancel();
  interrupt_retry_timer_.Cancel();
  initial_msg_timer_.Cancel();
  resting_program_status_ = {.state = ProgramStatusState::kIdle};
  last_program_status_report_.reset();
  oauth_blocked_server_.reset();
  oauth_blocked_message_.reset();
  last_ctrl_c_at_.reset();
  last_escape_at_.reset();
  ClearStatus();
  ClearPendingImages();
  ResetClipboardState();
  InvalidateWorkspaceFileCache();
  base_ = channel_.Snapshot();
  history_.SeedFromRecords(base_);
  ResetHistoryCursor(history_cursor_, history_);
  ApplySettingsAndResources(/*is_reload=*/false);
  OnLiveStateStart();
  renderer_.Start();
  input_parser_.SetKittyProtocolActive(renderer_.kitty_keyboard_active());
  UpdateWindowTitle();
  UpdateProgramStatus();
  SyncTerminalProgress();

  if (active_theme_selector_.empty() || active_theme_selector_ == "system" ||
      active_theme_selector_.find('/') != std::string::npos) {
    renderer_.WriteRaw(TerminalColorQuerySequence());
  }

  subscription_ =
      channel_.Subscribe([this, ignore_initial = true](
                             const pike::session::ReadModelEvent& ev) mutable {
        if (ignore_initial) {
          ignore_initial = false;
          if (std::holds_alternative<pike::session::ReadModelBase>(ev)) return;
        }
        OnEvent(ev);
      });
  catalog_subscription_ = channel_.Models().Catalog().SubscribeUpdated(
      [this]() { OnCatalogUpdated(); });

  bool prompt_trust = prompt_project_trust_on_startup_;
  if (!prompt_trust && !has_cli_trust_override_ &&
      !base_.resources.config_dir.empty() &&
      base_.resources.has_trust_requiring_resources &&
      !base_.resources.project_trusted &&
      base_.resources.settings.default_project_trust ==
          pike::config::DefaultProjectTrust::kAsk) {
    const auto saved =
        pike::config::ProjectTrustStore{base_.resources.config_dir}.GetEntry(
            base_.cwd);
    if (!saved)
      SetPersistentStatus(ResultMessage(saved.error()));
    else if (!*saved)
      prompt_trust = true;
  }

  if (prompt_trust) {
    OpenTrustSelector();
  } else if (open_resume_picker_) {
    OpenSessionSelector(/*all_dirs=*/false);
  } else {
    if (status_message_.empty() && HasZeroReadyProviders()) {
      SetPersistentStatus(
          "No providers configured \u2014 run /login to connect a preset or "
          "custom gateway",
          StatusKind::kNoReadyProviders);
    }
    Render();
    DispatchNextInitialMessage();
  }
}

void TuiController::Stop() {
  render_scheduler_.FlushIfDirty();
  CancelTimersAndOps(/*include_flash=*/true);
  pending_model_refresh_after_reload_ = false;
  ResetClipboardState();
  port_.SetKeepAwake(false);
  catalog_subscription_ = {};
  subscription_ = {};
  renderer_.viewport().ResetInteraction();
  last_left_click_.reset();
  left_press_.Reset();
  card_scrollbar_drag_.Reset();
  prompt_jump_cursor_.reset();
  renderer_.Finish(base_.persisted ? base_.session_id : std::string_view{});
  input_parser_.SetKittyProtocolActive(renderer_.kitty_keyboard_active());
}

void TuiController::ShowOAuthPrompt(std::string_view server_name,
                                    std::string_view url) {
  const std::string srv{server_name};
  transcript_.AddNotice({.kind = TranscriptNotice::Kind::kInfo,
                         .title = "MCP OAuth (" + srv + ")",
                         .body = "Open to authorize: " + std::string{url}});
  SetPersistentStatus(
      "MCP OAuth required for '" + srv + "': " + std::string{url},
      StatusKind::kOAuthRequired);
  oauth_blocked_server_ = srv;
  oauth_blocked_message_ = "MCP OAuth (" + srv + ")";
  UpdateProgramStatus();
  Render();
}

ThemeAppearance TuiController::CurrentTerminalAppearance() const noexcept {
  if (terminal_colors_.background) {
    return DetectTerminalAppearance(*terminal_colors_.background,
                                    terminal_colors_.foreground);
  }
  return terminal_appearance_hint_.value_or(ThemeAppearance::kDark);
}

void TuiController::ApplySettingsAndResources(bool is_reload) {
  local_settings_ = base_.resources.settings;
  const auto& s = EffectiveSettings();
  caps_ = DetectTerminalCapabilities(s);
  renderer_.SetCapabilities(caps_);
  if (is_reload ||
      caps_.program_status_override != ProgramStatusOverride::kAuto) {
    renderer_.SetProgramStatusOverride(caps_.program_status_override);
  }
  renderer_.SetExitOutput(ParseExitOutput(s.tui.fullscreen_exit_output));
  auto& vp = renderer_.viewport();
  vp.SetScrollbarMode(ParseScrollbarMode(s.tui.fullscreen_scrollbar));
  vp.SetCopyOnSelect(s.tui.fullscreen_copy_on_select);
  vp.SetWheelScrollLines(
      ParseWheelScrollLines(s.tui.fullscreen_wheel_scroll_lines));
  overlays_.SetAutocompleteMaxVisible(static_cast<int>(
      std::clamp<std::uint32_t>(s.tui.autocomplete_max_visible, 1u, 100u)));

  if (!is_reload) {
    hide_thinking_ = s.tui.hide_thinking_block;
    const auto& mode_str = !cli_tui_mode_.empty() ? cli_tui_mode_ : s.tui.mode;
    renderer_.SetMode(mode_str == "regular" ? TuiMode::kRegular
                                            : TuiMode::kFullscreen);
  } else {
    SyncTerminalProgress();
  }

  std::string kb_err;
  if (base_.resources.keybindings.exists &&
      !base_.resources.keybindings.raw_json.empty()) {
    keybindings_.LoadFromJsonString(base_.resources.keybindings.raw_json,
                                    &kb_err);
  } else if (!base_.resources.keybindings.file_path.empty()) {
    keybindings_.LoadFromFile(base_.resources.keybindings.file_path, &kb_err);
  } else {
    keybindings_.ResetDefaults();
  }

  if (!is_reload) {
    active_theme_selector_ =
        !cli_use_theme_.empty()
            ? cli_use_theme_
            : ((s.tui.theme && !s.tui.theme->empty()) ? *s.tui.theme
                                                      : "system");
  } else if (cli_use_theme_.empty() && s.tui.theme && !s.tui.theme->empty()) {
    active_theme_selector_ = *s.tui.theme;
  }

  if (is_reload) {
    InvalidateWorkspaceFileCache();
  }
  std::string theme_diag;
  ApplyResolvedTheme(active_theme_selector_, /*full_redraw=*/false,
                     &theme_diag);
  if (!kb_err.empty())
    SetPersistentStatus(kb_err);
  else if (!theme_diag.empty() && !is_reload)
    SetPersistentStatus(theme_diag);
}

void TuiController::HandleTerminalColorReply(std::string_view raw_seq) {
  const auto parsed = ParseOscColorResponse(raw_seq);
  if (!parsed || !parsed->rgb) return;
  if (parsed->target == -1)
    terminal_colors_.foreground = *parsed->rgb;
  else if (parsed->target == -2)
    terminal_colors_.background = *parsed->rgb;
  else if (parsed->target >= 0 && parsed->target < 16) {
    pending_palette_[static_cast<std::size_t>(parsed->target)] = *parsed->rgb;
    if (std::all_of(pending_palette_.begin(), pending_palette_.end(),
                    [](const auto& s) { return s.has_value(); })) {
      terminal_colors_.palette.resize(16);
      for (std::size_t i = 0; i < 16; ++i)
        terminal_colors_.palette[i] = pending_palette_[i].value_or(RgbColor{});
    }
  }
  if (active_theme_selector_ == "system" ||
      active_theme_selector_.find('/') != std::string::npos) {
    ApplyResolvedTheme(active_theme_selector_, /*full_redraw=*/true);
    Render();
  }
}

void TuiController::HandleRunFinished(const pike::session::RunFinished& p) {
  port_.SetKeepAwake(false);
  compaction_reason_.clear();
  active_tool_started_at_.clear();
  interrupt_retries_ = 0;
  interrupt_retry_timer_.Cancel();
  switch (p.outcome) {
    case pike::session::RunOutcome::kCompleted:
      ClearStatus();
      resting_program_status_ = {.state = ProgramStatusState::kDone};
      if (!pending_initial_messages_.empty() && !exit_requested_) {
        const auto weak = lifetime_.Weak();
        initial_msg_timer_.ScheduleAfter(pike::EventLoop::Milliseconds{0},
                                         [weak]() {
                                           auto* self = weak.Get();
                                           if (!self || self->exit_requested_)
                                             return;
                                           self->DispatchNextInitialMessage();
                                         });
      }
      break;
    case pike::session::RunOutcome::kAborted:
      pending_initial_messages_.clear();
      pending_initial_attachments_.clear();
      initial_msg_timer_.Cancel();
      SetTransientStatus("aborted");
      resting_program_status_ = {.state = ProgramStatusState::kIdle};
      if (!HasTrailingTerminalAssistantRecord(base_, "aborted")) {
        transcript_.AddNotice({.kind = TranscriptNotice::Kind::kAborted,
                               .body = p.error_message});
      }
      break;
    case pike::session::RunOutcome::kError:
      pending_initial_messages_.clear();
      pending_initial_attachments_.clear();
      initial_msg_timer_.Cancel();
      SetPersistentStatus(p.error_code + ": " + p.error_message);
      resting_program_status_ = {
          .state = ProgramStatusState::kError,
          .message = FirstLineOrError(p.error_message, p.error_code)};
      if (!HasTrailingTerminalAssistantRecord(base_, "error")) {
        transcript_.AddNotice({.kind = TranscriptNotice::Kind::kError,
                               .title = p.error_code,
                               .body = p.error_message});
      }
      break;
  }
  SyncTerminalProgress();
  UpdateProgramStatus();
  if (!exit_requested_) port_.NotifyTurnComplete();
}

void TuiController::HandleSessionReplaced(
    const pike::session::SessionReplaced& p) {
  port_.SetKeepAwake(false);
  pending_prompt_.clear();
  pending_initial_messages_.clear();
  pending_initial_attachments_.clear();
  initial_msg_timer_.Cancel();
  pending_missing_cwd_resume_.reset();
  open_resume_picker_ = false;
  active_tool_started_at_.clear();
  session_cwd_override_ =
      std::exchange(pending_continue_cwd_override_, std::nullopt);
  ClearPendingImages();
  ResetClipboardState();
  InvalidateWorkspaceFileCache();
  interrupt_retries_ = 0;
  interrupt_retry_timer_.Cancel();
  ClearOAuthBlocked();
  resting_program_status_ = {.state = ProgramStatusState::kIdle};
  CancelFlashTimer();
  last_ctrl_c_at_.reset();
  last_escape_at_.reset();
  jump_mode_ = JumpMode::kNone;
  last_left_click_.reset();
  left_press_.Reset();
  card_scrollbar_drag_.Reset();
  prompt_jump_cursor_.reset();
  transcript_.ClearNotices();
  transcript_.ClearRecordOverrides();
  transcript_.InvalidateAll();
  RefreshStartupHeader();
  renderer_.viewport().ResetInteraction();
  renderer_.RequestFullRedraw();
  history_.SeedFromRecords(base_);
  ResetHistoryCursor(history_cursor_, history_);
  if (!p.forked_editor_text.empty()) {
    editor_.SetText(p.forked_editor_text, kEditorEnd);
  }
  OnLiveStateSessionChanged();
  const std::string sid = ShortSessionId(p.session_id);
  SetTransientStatus(p.reason == "new"      ? "new session"
                     : p.reason == "fork"   ? ("forked session " + sid)
                     : p.reason == "clone"  ? ("cloned session " + sid)
                     : p.reason == "import" ? ("imported session " + sid)
                                            : ("session " + sid));
  UpdateWindowTitle();
  SyncTerminalProgress();
  UpdateProgramStatus();
}

void TuiController::HandleSessionHistoryHydrated() {
  footer_left_cache_.valid = false;
  const std::vector<std::string> prior = history_.entries();
  history_.Clear();
  history_.SeedFromRecords(base_);
  for (const std::string& entry : prior) {
    history_.Add(entry);
  }
  if (!history_cursor_.browsing) {
    ResetHistoryCursor(history_cursor_, history_);
  }
  UpdateWindowTitle();
}

bool TuiController::EnsureHistoryHydrated() {
  if (!base_.has_deferred_prefix) return true;
  const auto weak = lifetime_.Weak();
  const auto st = channel_.EnsureFullHistoryLoaded();
  if (!weak.Alive()) return false;
  if (!st) {
    SetTransientStatus("failed to load full history: " + st.error().message);
    Render();
    return false;
  }
  return true;
}

namespace {

std::string PendingPromptFromSnapshot(
    const pike::session::ReadModelBase& base) {
  if (base.status != pike::session::SessionStatus::kRunning ||
      base.prompt.empty()) {
    return {};
  }
  const bool committed = std::any_of(
      base.records.begin(), base.records.end(),
      [&](const pike::session::ReadRecord& r) {
        return r.turn_id == base.active_turn_id && r.record &&
               std::holds_alternative<pike::session::UserPromptRecord>(
                   *r.record);
      });
  return committed ? std::string{} : base.prompt;
}

}  // namespace

void TuiController::HandleHookStartedPatch(
    const pike::session::HookStarted& p) {
  if (!p.status_message.empty()) {
    SetTransientStatus(p.status_message);
  } else {
    SetTransientStatus("hook " + p.name + " running");
  }
}

void TuiController::HandleHookCompletedPatch(
    const pike::session::HookCompleted& p) {
  ClearTransientStatus();
  for (const auto& entry : p.entries) {
    if (entry.kind == "system_message") {
      transcript_.AddNotice({.kind = TranscriptNotice::Kind::kInfo,
                             .title = p.name,
                             .body = entry.text});
    } else if (entry.kind == "warning") {
      transcript_.AddNotice({.kind = TranscriptNotice::Kind::kInfo,
                             .title = "hook warning: " + p.name,
                             .body = entry.text});
    } else if (entry.kind == "error") {
      transcript_.AddNotice({.kind = TranscriptNotice::Kind::kError,
                             .title = "hook error: " + p.name,
                             .body = entry.text});
    } else if (entry.kind == "feedback" && p.status == "blocked") {
      transcript_.AddNotice({.kind = TranscriptNotice::Kind::kInfo,
                             .title = "hook blocked: " + p.name,
                             .body = entry.text});
    }
  }
}

void TuiController::OnEvent(const pike::session::ReadModelEvent& event) {
  if (const auto* base = std::get_if<pike::session::ReadModelBase>(&event)) {
    base_ = *base;
    pending_prompt_ = PendingPromptFromSnapshot(base_);
    active_tool_started_at_.clear();
    const auto now = pike::EventLoop::Now();
    for (const auto& tool : base_.active_tools) {
      if (tool.tool_name == "bash" && !tool.tool_call_id.empty()) {
        active_tool_started_at_.emplace(tool.tool_call_id, now);
      }
    }
    port_.SetKeepAwake(base_.status == pike::session::SessionStatus::kRunning);
    OnLiveStateSessionChanged();
    RefreshStartupHeader();
    UpdateWindowTitle();
    SyncTerminalProgress();
    UpdateProgramStatus();
    return Render();
  }
  const auto* patch = std::get_if<pike::session::ReadModelPatch>(&event);
  if (!patch) return;

  if (const auto* rf =
          std::get_if<pike::session::RunFinished>(&patch->payload)) {
    if (!pending_prompt_.empty()) {
      transcript_.AddNotice({.kind = TranscriptNotice::Kind::kInfo,
                             .body = std::exchange(pending_prompt_, {})});
    }
    if (rf->outcome != pike::session::RunOutcome::kCompleted &&
        !base_.streaming_text.empty()) {
      transcript_.AddNotice({.kind = TranscriptNotice::Kind::kPartialAssistant,
                             .body = base_.streaming_text});
    }
  }

  pike::session::ApplyReadModelPatchInPlace(base_, *patch);

  const bool coalesced = std::visit(
      pike::Overloaded{
          [this](const pike::session::RecordAppended& p) {
            if (std::holds_alternative<pike::session::UserPromptRecord>(
                    p.record)) {
              pending_prompt_.clear();
            } else if (std::holds_alternative<pike::session::UserBashRecord>(
                           p.record)) {
              live_user_bash_ = {};
              SetTransientStatus("shell command finished");
            } else if (std::holds_alternative<
                           pike::session::CompactionBoundaryRecord>(p.record)) {
              compaction_reason_.clear();
              SetTransientStatus("compaction boundary recorded");
              SyncTerminalProgress();
              UpdateProgramStatus();
            } else if (std::holds_alternative<pike::session::SessionInfoRecord>(
                           p.record)) {
              UpdateWindowTitle();
              UpdateProgramStatus();
            }
            return false;
          },
          [this](const pike::session::BranchSwitched& p) {
            branch_summarizing_ = false;
            branch_summary_baseline_err_.reset();
            active_tool_started_at_.clear();
            ClearOAuthBlocked();
            renderer_.viewport().CloseSearch();
            transcript_.ClearNotices();
            transcript_.ClearRecordOverrides();
            transcript_.InvalidateAll();
            renderer_.RequestFullRedraw();
            SetTransientStatus(p.active_cursor.empty()
                                   ? "switched to root"
                                   : "switched to " +
                                         ShortSessionId(p.active_cursor));
            SyncTerminalProgress();
            UpdateProgramStatus();
            return false;
          },
          [this](const pike::session::PromptAdmitted& p) {
            interrupt_retries_ = 0;
            interrupt_retry_timer_.Cancel();
            ClearOAuthBlocked();
            pending_prompt_ = p.prompt;
            ClearStatus();
            port_.SetKeepAwake(true);
            SyncTerminalProgress();
            UpdateProgramStatus();
            return false;
          },
          [this](const pike::session::InterruptRequested&) {
            ClearTransientStatus();
            return false;
          },
          [this](const pike::session::RunFinished& p) {
            HandleRunFinished(p);
            return false;
          },
          [this](const pike::session::SessionReplaced& p) {
            HandleSessionReplaced(p);
            return false;
          },
          [this](const pike::session::SessionHistoryHydrated&) {
            HandleSessionHistoryHydrated();
            return false;
          },
          [this](const pike::session::SessionExported& p) {
            SetTransientStatus("exported " + p.format + ": " + p.output_path);
            return false;
          },
          [this](const pike::session::ResourcesReloaded& p) {
            footer_left_cache_.valid = false;
            ApplySettingsAndResources(/*is_reload=*/true);
            renderer_.RequestFullRedraw();
            SetTransientStatus(
                "reloaded resources (trust=" +
                std::string{p.resources.project_trusted ? "trusted"
                                                        : "untrusted"} +
                ", context=" +
                std::to_string(p.resources.context_files.size()) + ", skills=" +
                std::to_string(p.resources.skills.size()) + ", prompts=" +
                std::to_string(p.resources.prompt_templates.size()) + ")");
            if (std::exchange(pending_model_refresh_after_reload_, false)) {
              RefreshModelsAsync();
            }
            return false;
          },
          [this](const pike::session::McpStateUpdated& p) {
            if (!p.status_message.empty()) SetTransientStatus(p.status_message);
            if (oauth_blocked_server_ &&
                std::none_of(
                    base_.mcp_servers.begin(), base_.mcp_servers.end(),
                    [this](const pike::tools::McpServerSnapshot& s) {
                      return s.name == *oauth_blocked_server_ &&
                             s.state == pike::tools::McpServerState::kNeedsAuth;
                    })) {
              ClearOAuthBlocked();
              UpdateProgramStatus();
            }
            if (overlays_.ActiveKind() == OverlayKind::kMcp)
              overlays_.RefreshMcp(base_.mcp_servers);
            RefreshStartupHeader();
            return false;
          },
          [this](const pike::session::SessionSettingsChanged& p) {
            if (p.model || p.provider) RefreshStartupHeader();
            if (p.user_settings) {
              hide_thinking_ = p.user_settings->tui.hide_thinking_block;
              ApplySettingsAndResources(/*is_reload=*/true);
              RefreshSettingsOverlayIfOpen();
            }
            return false;
          },
          [this](const pike::session::SessionClosed&) {
            port_.SetKeepAwake(false);
            live_user_bash_ = {};
            compaction_reason_.clear();
            branch_summarizing_ = false;
            branch_summary_baseline_err_.reset();
            active_tool_started_at_.clear();
            ClearOAuthBlocked();
            resting_program_status_ = {.state = ProgramStatusState::kIdle};
            SetPersistentStatus("session closed");
            SyncTerminalProgress();
            UpdateProgramStatus();
            return false;
          },
          [this](const pike::session::CompactionStarted& p) {
            compaction_reason_ = p.reason;
            SyncTerminalProgress();
            UpdateProgramStatus();
            return false;
          },
          [](const pike::session::CompactionCompleted&) { return false; },
          [this](const pike::session::CompactionFinished& p) {
            compaction_reason_.clear();
            if (base_.status != pike::session::SessionStatus::kRunning) {
              if (p.aborted) {
                resting_program_status_ = {.state = ProgramStatusState::kIdle};
              } else if (p.reason == "manual") {
                resting_program_status_ =
                    (!p.success || !p.error_message.empty())
                        ? ProgramStatus{.state = ProgramStatusState::kError,
                                        .message =
                                            FirstLineOrError(p.error_message)}
                        : ProgramStatus{.state = ProgramStatusState::kDone};
              }
            }
            SyncTerminalProgress();
            UpdateProgramStatus();
            return false;
          },
          [this](const pike::session::ToolStarted& p) {
            if (p.tool.tool_name == "bash" && !p.tool.tool_call_id.empty()) {
              active_tool_started_at_.try_emplace(p.tool.tool_call_id,
                                                  pike::EventLoop::Now());
            }
            SetTransientStatus("tool " + p.tool.tool_name + " running");
            return false;
          },
          [this](const pike::session::ToolCompleted& p) {
            active_tool_started_at_.erase(p.tool_call_id);
            return false;
          },
          [this](const pike::session::UserBashOutputDelta& p) {
            live_user_bash_.active = true;
            AppendBoundedUserBashTail(live_user_bash_.output, p.text);
            return true;
          },
          [this](const pike::session::InteractionOpened&) {
            UpdateProgramStatus();
            return false;
          },
          [this](const pike::session::InteractionResolved&) {
            UpdateProgramStatus();
            return false;
          },
          [this](const pike::session::HookStarted& p) {
            HandleHookStartedPatch(p);
            return false;
          },
          [this](const pike::session::HookCompleted& p) {
            HandleHookCompletedPatch(p);
            return false;
          },
          [](const auto& p) {
            using T = std::decay_t<decltype(p)>;
            if constexpr (
                std::is_same_v<T, pike::session::AssistantTextDelta> ||
                std::is_same_v<T, pike::session::AssistantReasoningDelta> ||
                std::is_same_v<T, pike::session::AssistantToolCallDelta> ||
                std::is_same_v<T, pike::session::ToolOutputDelta> ||
                std::is_same_v<T, pike::session::ToolProgressUpdated> ||
                std::is_same_v<T, pike::session::ToolPhaseChanged> ||
                std::is_same_v<T, pike::session::RecoveryRetryCountdown>) {
              return true;
            } else if constexpr (
                std::is_same_v<T, pike::session::UserBashStarted> ||
                std::is_same_v<T, pike::session::UserBashFinished> ||
                std::is_same_v<T, pike::session::BranchSummaryStarted> ||
                std::is_same_v<T, pike::session::BranchSummaryFinished> ||
                std::is_same_v<T, pike::session::QueuedPromptsChanged> ||
                std::is_same_v<T, pike::session::RecoveryRetryScheduled> ||
                std::is_same_v<T, pike::session::RecoveryRetryStarted> ||
                std::is_same_v<T, pike::session::TurnTelemetryUpdated> ||
                std::is_same_v<T, pike::session::ExecutionPolicyChanged>) {
              return false;
            } else {
              static_assert(false, "Unhandled ReadModelPatch payload type");
            }
          },
      },
      patch->payload);

  SyncSpinnerTimer();
  coalesced ? render_scheduler_.Schedule() : Render();
}

// ---- Input, Single-Pass Key Dispatch & Navigation -------------------------

void TuiController::HandleResize(int columns, int rows) {
  renderer_.SetSize(columns, rows);
  RefreshStartupHeader();
  // In regular (scrollback) mode with large transcripts, every width change
  // must clear and re-emit the full scrollback buffer. Use leading + trailing
  // burst coalescing so a single resize renders immediately while continuous
  // window-drag storms avoid redundant full-scrollback rewrites.
  if (coalesce_regular_resize_ && renderer_.mode() == TuiMode::kRegular &&
      base_.lineage.size() > 24U) {
    const auto now = pike::EventLoop::Now();
    constexpr auto kBurstWindow = pike::EventLoop::Milliseconds{250};
    constexpr auto kSettleDelay = pike::EventLoop::Milliseconds{120};
    constexpr auto kMaxWait = pike::EventLoop::Milliseconds{400};
    if (!last_regular_resize_render_ ||
        (now - *last_regular_resize_render_) >= kBurstWindow) {
      regular_resize_timer_.Cancel();
      last_regular_resize_render_ = now;
      regular_resize_burst_start_ = now;
      render_scheduler_.ScheduleResize();
      return;
    }
    if (regular_resize_burst_start_ &&
        (now - *regular_resize_burst_start_) >= kMaxWait) {
      regular_resize_timer_.Cancel();
      last_regular_resize_render_ = now;
      regular_resize_burst_start_ = now;
      render_scheduler_.ScheduleResize();
      return;
    }
    const auto weak = lifetime_.Weak();
    regular_resize_timer_.ScheduleAfter(kSettleDelay, [weak]() {
      auto* self = weak.Get();
      if (!self || self->exit_requested_) return;
      self->last_regular_resize_render_ = pike::EventLoop::Now();
      self->regular_resize_burst_start_.reset();
      self->render_scheduler_.ScheduleResize();
    });
    return;
  }
  render_scheduler_.ScheduleResize();
}

void TuiController::HandleSuspendSignal() {
  if (suspending_) return;
  suspending_ = true;
  render_scheduler_.FlushIfDirty();
  render_scheduler_.Cancel();
  renderer_.Suspend();
  port_.SuspendProcess();
  suspending_ = false;
  if (exit_requested_) return;
  ResumeFromTerminalHandoff();
  Render();
}

void TuiController::HandleInputBytes(std::string_view bytes) {
  if (bytes.empty() || exit_requested_) return;
  for (const auto& ev :
       input_parser_.Feed(bytes, caps_.escape_timeout_ms > 0)) {
    HandleInputEvent(ev);
    if (exit_requested_) return;
  }
  if (input_parser_.HasPendingEscape() && !esc_timer_.Active()) {
    const auto weak = lifetime_.Weak();
    esc_timer_.ScheduleAfter(
        pike::EventLoop::Milliseconds{caps_.escape_timeout_ms}, [weak]() {
          auto* self = weak.Get();
          if (!self || self->exit_requested_) return;
          for (const auto& ev : self->input_parser_.FlushPendingEscape()) {
            self->HandleInputEvent(ev);
            if (!weak.Alive() || self->exit_requested_) return;
          }
        });
  }
}

void TuiController::HandleInputEvent(const InputEvent& event) {
  switch (event.key) {
    case Key::kTerminalColorReply:
      return HandleTerminalColorReply(event.text);
    case Key::kTerminalKeyboardProtocol:
      if (const auto flags = ParseKittyKeyboardProtocolReply(event.text)) {
        renderer_.OnKittyKeyboardProtocolReply(*flags);
        input_parser_.SetKittyProtocolActive(renderer_.kitty_keyboard_active());
      }
      return;
    case Key::kTerminalDeviceAttributes:
      renderer_.OnDeviceAttributesReply();
      input_parser_.SetKittyProtocolActive(renderer_.kitty_keyboard_active());
      return;
    case Key::kTerminalProgramStatusReply:
      return renderer_.OnProgramStatusReply();
    case Key::kTerminalCellSize:
      if (const auto dims = ParseCellSizeReply(event.text)) {
        if (cell_dims_.width_px != dims->width_px ||
            cell_dims_.height_px != dims->height_px) {
          cell_dims_ = {.width_px = dims->width_px,
                        .height_px = dims->height_px};
          transcript_.InvalidateAll();
          renderer_.RequestFullRedraw();
          Render();
        }
      }
      return;
    case Key::kTerminalColorScheme: {
      const ThemeAppearance next_hint = event.text == "light"
                                            ? ThemeAppearance::kLight
                                            : ThemeAppearance::kDark;
      const bool appearance_changed =
          !terminal_colors_.background.has_value() ||
          DetectTerminalAppearance(*terminal_colors_.background,
                                   terminal_colors_.foreground) != next_hint;
      const bool hint_changed = terminal_appearance_hint_ != next_hint;
      terminal_appearance_hint_ = next_hint;
      if (appearance_changed) {
        terminal_colors_ = {};
        pending_palette_.fill(std::nullopt);
      }
      if (active_theme_selector_.empty() ||
          active_theme_selector_ == "system" ||
          active_theme_selector_.find('/') != std::string::npos) {
        if (appearance_changed) {
          ApplyResolvedTheme(active_theme_selector_, /*full_redraw=*/true);
          Render();
          renderer_.WriteRaw(
              TerminalColorQuerySequence(/*include_da_sentinel=*/false));
        } else if (hint_changed) {
          renderer_.WriteRaw(
              TerminalColorQuerySequence(/*include_da_sentinel=*/false));
        }
      }
      return;
    }
    case Key::kMouse:
      return HandleMouse(event.mouse);
    default:
      return OnKey(event);
  }
}

bool TuiController::HandleHistoryNavigationKey(std::string_view key_id) {
  const bool prev =
      keybindings_.MatchesKeyId(key_id, "tui.editor.history_previous");
  const bool next =
      !prev && keybindings_.MatchesKeyId(key_id, "tui.editor.history_next");
  if (!prev && !next) return false;
  overlays_.CloseCompletion();
  if (prev && base_.has_deferred_prefix) {
    if (!EnsureHistoryHydrated()) return true;
  }
  if (const auto rec =
          prev ? HistoryPrevious(history_, history_cursor_, editor_.text())
               : HistoryNext(history_, history_cursor_, editor_.text())) {
    editor_.SetText(*rec, kEditorEnd);
  }
  Render();
  return true;
}

bool TuiController::HandleAppShortcutKey(std::string_view key_id) {
  struct Binding {
    std::string_view action;
    void (*run)(TuiController&);
  };
  static constexpr std::array<Binding, 18> kTable = {{
      {"app.interrupt", [](TuiController& c) { c.HandleEscape(); }},
      {"app.suspend", [](TuiController& c) { c.HandleSuspendSignal(); }},
      {"app.thinking.cycle", [](TuiController& c) { c.CycleThinkingLevel(); }},
      {"app.model.cycle_forward", [](TuiController& c) { c.CycleModel(+1); }},
      {"app.model.cycle_backward", [](TuiController& c) { c.CycleModel(-1); }},
      {"app.model.select", [](TuiController& c) { c.OpenModelSelector(); }},
      {"app.tools.expand",
       [](TuiController& c) {
         c.expand_tools_ = !c.expand_tools_;
         c.transcript_.ClearToolOverrides();
         c.transcript_.InvalidateAll();
         c.RefreshStartupHeader();
         c.renderer_.RequestFullRedraw();
         c.SetTransientStatus(c.expand_tools_ ? "tool outputs expanded"
                                              : "tool outputs collapsed");
         c.Render();
       }},
      {"app.thinking.toggle",
       [](TuiController& c) {
         const bool next = !c.hide_thinking_;
         c.hide_thinking_ = next;
         c.transcript_.ClearThinkingOverrides();
         c.transcript_.InvalidateAll();
         c.renderer_.RequestFullRedraw();
         pike::config::UserSettingsPatch patch;
         patch.hide_thinking_block = next;
         if (c.PersistSettings(std::move(patch), [&c, next]() {
               c.local_settings_.tui.hide_thinking_block = next;
             })) {
           c.SetTransientStatus(next ? "thinking blocks hidden"
                                     : "thinking blocks shown");
         }
         c.Render();
       }},
      {"app.editor.external", [](TuiController& c) { c.OpenExternalEditor(); }},
      {"app.message.copy",
       [](TuiController& c) { c.CopySelectionOrLastAssistant(); }},
      {"app.message.follow_up",
       [](TuiController& c) {
         c.SubmitEditorPrompt(pike::session::PromptDelivery::kFollowUp);
       }},
      {"app.message.dequeue",
       [](TuiController& c) { c.DequeuePromptsToEditor(); }},
      {"app.clipboard.paste_image",
       [](TuiController& c) { c.StartClipboardPaste(); }},
      {"app.session.new", [](TuiController& c) { c.StartNewSession(); }},
      {"app.session.tree", [](TuiController& c) { c.OpenTreeSelector(); }},
      {"app.session.fork", [](TuiController& c) { c.OpenForkSelector(); }},
      {"app.session.resume",
       [](TuiController& c) { c.OpenSessionSelector(false); }},
      {"app.exit",
       [](TuiController& c) {
         if (c.editor_.empty() && c.pending_attachments_.empty())
           c.RequestExit(0);
         else {
           c.editor_.DeleteAtCursor();
           c.AfterEditorEdit();
         }
       }},
  }};
  for (const auto& [action, run] : kTable) {
    if (keybindings_.MatchesKeyId(key_id, action)) {
      run(*this);
      return true;
    }
  }
  return false;
}

void TuiController::HandleEditorKey(const InputEvent& event,
                                    std::string_view key_id) {
  if (keybindings_.MatchesKeyId(key_id, "tui.input.submit"))
    return SubmitEditorPrompt(pike::session::PromptDelivery::kSteer);
  if (keybindings_.MatchesKeyId(key_id, "tui.input.tab")) {
    RefreshCompletion(/*allow_exact=*/true);
    return Render();
  }
  if (keybindings_.MatchesKeyId(key_id, "tui.editor.delete_char_backward")) {
    if (editor_.empty() && !pending_attachments_.empty()) {
      pending_attachments_.pop_back();
      if (!pending_image_meta_.empty()) pending_image_meta_.pop_back();
      SetTransientStatus(pending_attachments_.empty()
                             ? "removed draft image"
                             : "removed draft image (" +
                                   std::to_string(pending_attachments_.size()) +
                                   " remaining)");
      return Render();
    }
    editor_.Backspace();
    return AfterEditorEdit();
  }
  if (keybindings_.MatchesKeyId(key_id, "tui.input.new_line")) {
    editor_.InsertNewline();
    return AfterEditorEdit();
  }

  using EdFn = bool (PromptEditor::*)();
  constexpr std::array<std::pair<std::string_view, EdFn>, 14> kEdOps = {{
      {"tui.editor.delete_char_forward", &PromptEditor::DeleteAtCursor},
      {"tui.editor.cursor_left", &PromptEditor::MoveLeft},
      {"tui.editor.cursor_right", &PromptEditor::MoveRight},
      {"tui.editor.cursor_word_left", &PromptEditor::MoveWordLeft},
      {"tui.editor.cursor_word_right", &PromptEditor::MoveWordRight},
      {"tui.editor.cursor_line_start", &PromptEditor::MoveHome},
      {"tui.editor.cursor_line_end", &PromptEditor::MoveEnd},
      {"tui.editor.delete_to_line_start", &PromptEditor::EraseToLineStart},
      {"tui.editor.delete_to_line_end", &PromptEditor::EraseToLineEnd},
      {"tui.editor.delete_word_backward", &PromptEditor::ErasePreviousWord},
      {"tui.editor.delete_word_forward", &PromptEditor::EraseNextWord},
      {"tui.editor.yank", &PromptEditor::Yank},
      {"tui.editor.yank_pop", &PromptEditor::YankPop},
      {"tui.editor.undo", &PromptEditor::Undo},
  }};
  for (const auto& [action, fn] : kEdOps) {
    if (keybindings_.MatchesKeyId(key_id, action)) {
      (editor_.*fn)();
      return AfterEditorEdit();
    }
  }
  if (const bool fwd =
          keybindings_.MatchesKeyId(key_id, "tui.editor.jump_forward");
      fwd || keybindings_.MatchesKeyId(key_id, "tui.editor.jump_backward")) {
    overlays_.CloseCompletion();
    jump_mode_ = fwd ? JumpMode::kForward : JumpMode::kBackward;
    return Render();
  }
  if (const bool up = keybindings_.MatchesKeyId(key_id, "tui.editor.page_up");
      up || keybindings_.MatchesKeyId(key_id, "tui.editor.page_down")) {
    const int cap = EditorVisibleLineCap(renderer_.rows());
    up ? editor_.MovePageUp(editor_wrap_width_, cap)
       : editor_.MovePageDown(editor_wrap_width_, cap);
    return AfterEditorEdit();
  }
  if (const bool up = keybindings_.MatchesKeyId(key_id, "tui.editor.cursor_up");
      up || keybindings_.MatchesKeyId(key_id, "tui.editor.cursor_down")) {
    if (up ? editor_.AtFirstVisualLine(editor_wrap_width_)
           : editor_.AtLastVisualLine(editor_wrap_width_)) {
      if (up && base_.has_deferred_prefix) {
        if (!EnsureHistoryHydrated()) return;
      }
      if (const auto rec =
              up ? HistoryPrevious(history_, history_cursor_, editor_.text())
                 : HistoryNext(history_, history_cursor_, editor_.text())) {
        editor_.SetText(*rec, kEditorEnd);
        Render();
      }
      return;
    }
    up ? editor_.MoveUp(editor_wrap_width_)
       : editor_.MoveDown(editor_wrap_width_);
    return AfterEditorEdit();
  }
  if (event.key == Key::kPaste || event.key == Key::kText) {
    event.key == Key::kPaste ? editor_.InsertPaste(event.text)
                             : editor_.InsertText(event.text);
    AfterEditorEdit();
  }
}

void TuiController::OnKey(const InputEvent& event) {
  if (overlays_.IsModalOpen()) {
    jump_mode_ = JumpMode::kNone;
  } else if (jump_mode_ != JumpMode::kNone) {
    const JumpMode mode = std::exchange(jump_mode_, JumpMode::kNone);
    last_ctrl_c_at_.reset();
    last_escape_at_.reset();
    if (event.key == Key::kText && !event.ctrl && !event.alt && !event.super &&
        !event.text.empty()) {
      const auto cp_end = NextCodepoint(event.text, 0);
      const std::string_view target{event.text.data(), cp_end};
      mode == JumpMode::kForward ? editor_.JumpForward(target)
                                 : editor_.JumpBackward(target);
      if (cp_end < event.text.size()) {
        editor_.InsertText(std::string_view{event.text}.substr(cp_end));
      }
      return AfterEditorEdit();
    }
    return Render();
  }

  const std::string key_id = CanonicalKeyId(event);
  if (!overlays_.IsModalOpen() &&
      keybindings_.MatchesKeyId(key_id, "tui.input.copy")) {
    if (auto sel = renderer_.viewport().SelectedText(); sel && !sel->empty()) {
      last_ctrl_c_at_.reset();
      last_escape_at_.reset();
      const std::string msg =
          "copied selection (" + std::to_string(sel->size()) + " bytes)";
      renderer_.viewport().ClearSelection();
      CopyToClipboard(std::move(*sel), msg);
      return Render();
    }
  }

  const bool is_clear =
      keybindings_.MatchesKeyId(key_id, "app.clear") || event.IsCtrl('c');
  bool cleared_hint = false;
  if (!is_clear && last_ctrl_c_at_) {
    last_ctrl_c_at_.reset();
    if (status_kind_ == StatusKind::kTransient && !status_message_.empty()) {
      ClearTransientStatus();
      cleared_hint = true;
    }
  }
  const auto gen_before = render_generation_;
  DispatchKey(event, key_id);
  if (cleared_hint && !exit_requested_ && render_generation_ == gen_before)
    Render();
}

void TuiController::DispatchKey(const InputEvent& event,
                                std::string_view key_id) {
  const bool is_clear =
      keybindings_.MatchesKeyId(key_id, "app.clear") || event.IsCtrl('c');
  if (is_clear && overlays_.IsModalOpen() &&
      base_.status != pike::session::SessionStatus::kRunning &&
      !HasActiveSpinnerWork() && HandleOverlayKeyEvent(event, key_id)) {
    last_escape_at_.reset();
    last_ctrl_c_at_.reset();
    return;
  }
  if (is_clear) {
    last_escape_at_.reset();
    return HandleCtrlC();
  }
  if (overlays_.IsOpen() && HandleOverlayKeyEvent(event, key_id)) {
    last_escape_at_.reset();
    return;
  }
  if (!keybindings_.MatchesKeyId(key_id, "app.interrupt"))
    last_escape_at_.reset();
  if (HandleFullscreenScrollKey(event, key_id) ||
      HandleHistoryNavigationKey(key_id) || HandleAppShortcutKey(key_id)) {
    return;
  }
  HandleEditorKey(event, key_id);
}

void TuiController::HandleMouseWheel(const MouseEvent& m) {
  auto& vp = renderer_.viewport();
  prompt_jump_cursor_.reset();
  const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          pike::EventLoop::Now().time_since_epoch())
                          .count();
  const int step = vp.NextWheelStep(m.wheel_delta, now_ms);
  const int delta = m.wheel_delta * step * (m.alt ? 5 : 1);
  if (m.wheel_delta < 0 && base_.has_deferred_prefix) {
    if (!EnsureHistoryHydrated()) return;
  }
  vp.ScrollBy(delta);
  Render();
}

void TuiController::HandleMouseLeftPress(const MouseEvent& m) {
  auto& vp = renderer_.viewport();
  auto clear_clicks = [&]() {
    last_left_click_.reset();
    left_press_.Reset();
  };
  if (vp.IsPointOnScrollToEndIndicator(m.x, m.y)) {
    clear_clicks();
    prompt_jump_cursor_.reset();
    vp.ScrollToBottom();
    return Render();
  }
  if (vp.BeginScrollbarDrag(m.x, m.y)) {
    clear_clicks();
    prompt_jump_cursor_.reset();
    if (base_.has_deferred_prefix && !EnsureHistoryHydrated()) return;
    return Render();
  }
  if (BeginCardScrollbarDrag(m.x, m.y)) {
    clear_clicks();
    prompt_jump_cursor_.reset();
    vp.ClearSelection();
    return Render();
  }
  const auto now = pike::EventLoop::Now();
  const int clicks =
      (last_left_click_ &&
       (now - last_left_click_->timestamp) <= kMultiClickWindow &&
       last_left_click_->x == m.x && last_left_click_->y == m.y)
          ? ((last_left_click_->click_count % 3) + 1)
          : 1;
  last_left_click_ = {now, m.x, m.y, clicks};
  left_press_ = {true, m.x, m.y, clicks, false};
  if (clicks == 1)
    vp.BeginSelection(m.x, m.y);
  else if (clicks == 2)
    (void)vp.SelectWordAt(m.x, m.y);
  else
    (void)vp.SelectLineAt(m.y);
  Render();
}

void TuiController::HandleMouse(const MouseEvent& m) {
  if (renderer_.mode() != TuiMode::kFullscreen) return;
  if (m.kind == MouseEventKind::kWheel) return HandleMouseWheel(m);
  if (overlays_.IsModalOpen()) return;
  auto& vp = renderer_.viewport();
  if (card_scrollbar_drag_.active) {
    prompt_jump_cursor_.reset();
    if (m.kind == MouseEventKind::kDrag) {
      UpdateCardScrollbarDrag(m.y);
      Render();
    } else if (m.kind == MouseEventKind::kRelease) {
      card_scrollbar_drag_.Reset();
      Render();
    }
    return;
  }
  if (vp.scrollbar_dragging()) {
    prompt_jump_cursor_.reset();
    if (m.kind == MouseEventKind::kDrag) {
      vp.UpdateScrollbarDrag(m.y);
      Render();
    } else if (m.kind == MouseEventKind::kRelease) {
      vp.EndScrollbarDrag();
      Render();
    }
    return;
  }
  if (vp.search_active() && m.kind == MouseEventKind::kPress && m.button == 0) {
    if (const int nav = vp.SearchNavDirectionAt(m.x, m.y); nav != 0) {
      last_left_click_.reset();
      left_press_.Reset();
      prompt_jump_cursor_.reset();
      nav < 0 ? vp.PreviousSearchMatch() : vp.NextSearchMatch();
      return Render();
    }
    if (vp.IsPointInSearchBox(m.x, m.y)) {
      last_left_click_.reset();
      left_press_.Reset();
      return;
    }
  }
  if (m.button != 0) return;
  if (m.kind == MouseEventKind::kPress) {
    HandleMouseLeftPress(m);
  } else if (m.kind == MouseEventKind::kDrag && left_press_.active) {
    if (m.x != left_press_.x || m.y != left_press_.y) {
      left_press_.dragged = true;
      last_left_click_.reset();
    }
    if (left_press_.click_count == 1) {
      vp.UpdateSelection(m.x, m.y);
      Render();
    }
  } else if (m.kind == MouseEventKind::kRelease && left_press_.active) {
    const auto press = left_press_;
    left_press_.Reset();
    if (press.click_count == 1 && !press.dragged && m.x == press.x &&
        m.y == press.y) {
      vp.ClearSelection();
      if (TryToggleCardAt(m.x, m.y)) last_left_click_.reset();
      return Render();
    }
    CopySelectedTextIfEnabled();
    Render();
  }
}

void TuiController::CopySelectedTextIfEnabled() {
  auto& vp = renderer_.viewport();
  if (const auto sel = vp.FinishSelection();
      sel && !sel->empty() && vp.copy_on_select()) {
    CopyToClipboard(
        *sel, "copied selection (" + std::to_string(sel->size()) + " bytes)");
  }
}

bool TuiController::TryToggleCardAt(int screen_x, int screen_y) {
  const auto& vp = renderer_.viewport();
  if (vp.IsOnScrollbar(screen_x, screen_y) ||
      vp.IsPointInSearchBox(screen_x, screen_y)) {
    return false;
  }
  const auto doc_row = vp.DocumentRowAt(screen_y);
  if (!doc_row) return false;
  for (const auto& span : transcript_.LastLayoutMeta().card_spans) {
    const int hit_end = span.expanded ? span.header_end_row : span.end_row;
    if (*doc_row >= span.start_row && *doc_row < hit_end) {
      transcript_.ToggleRecordExpanded(span.record_id);
      return true;
    }
  }
  return false;
}

bool TuiController::BeginCardScrollbarDrag(int screen_x, int screen_y) {
  const auto& vp = renderer_.viewport();
  if (vp.IsOnScrollbar(screen_x, screen_y) ||
      vp.IsPointInSearchBox(screen_x, screen_y)) {
    return false;
  }
  const auto doc_row = vp.DocumentRowAt(screen_y);
  if (!doc_row) return false;
  for (const auto& span : transcript_.LastLayoutMeta().card_spans) {
    if (!span.is_scrollable() || screen_x != span.scrollbar_col ||
        *doc_row < span.body_start_row || *doc_row >= span.body_end_row) {
      continue;
    }
    const auto thumb = ComputeCardScrollbarThumb(
        span.visible_body_lines, span.total_body_lines, span.scroll_offset);
    const int local_y = *doc_row - span.body_start_row;
    const bool on_thumb =
        local_y >= thumb.top && local_y < thumb.top + thumb.height;
    card_scrollbar_drag_ = {
        .active = true,
        .record_id = span.record_id,
        .grab_offset = on_thumb ? (local_y - thumb.top) : (thumb.height / 2),
    };
    if (!on_thumb) UpdateCardScrollbarDrag(screen_y);
    return true;
  }
  return false;
}

void TuiController::UpdateCardScrollbarDrag(int screen_y) {
  if (!card_scrollbar_drag_.active) return;
  const auto& vp = renderer_.viewport();
  for (const auto& span : transcript_.LastLayoutMeta().card_spans) {
    if (span.record_id != card_scrollbar_drag_.record_id) continue;
    if (!span.is_scrollable()) return;
    const int doc_row = vp.scroll_top() + screen_y;
    const int local_y = doc_row - span.body_start_row;
    const auto thumb = ComputeCardScrollbarThumb(
        span.visible_body_lines, span.total_body_lines, span.scroll_offset);
    const int max_off = std::max(0, span.visible_body_lines - thumb.height);
    const int off =
        std::clamp(local_y - card_scrollbar_drag_.grab_offset, 0, max_off);
    const int max_s = span.max_scroll();
    const int target = max_off == 0
                           ? 0
                           : static_cast<int>(std::lround(
                                 (static_cast<double>(off) / max_off) * max_s));
    (void)transcript_.SetCardScrollOffset(span.record_id, target);
    return;
  }
}

void TuiController::OpenFullscreenSearch() {
  if (!EnsureHistoryHydrated()) return;
  overlays_.CloseCompletion();
  prompt_jump_cursor_.reset();
  const auto p = FormatActionKeyLabel(
      keybindings_, "tui.alt_screen.search_previous", "Unbound", true);
  const auto n = FormatActionKeyLabel(
      keybindings_, "tui.alt_screen.search_next", "Unbound", true);
  renderer_.viewport().OpenSearch(p.empty() ? "Unbound" : p,
                                  n.empty() ? "Unbound" : n);
}

bool TuiController::HandleFullscreenSearchKey(const InputEvent& event,
                                              std::string_view key_id) {
  auto& vp = renderer_.viewport();
  if (const bool next =
          keybindings_.MatchesKeyId(key_id, "tui.alt_screen.search_next");
      next ||
      keybindings_.MatchesKeyId(key_id, "tui.alt_screen.search_previous")) {
    prompt_jump_cursor_.reset();
    next ? vp.NextSearchMatch() : vp.PreviousSearchMatch();
    Render();
    return true;
  }
  if (keybindings_.MatchesKeyId(key_id, "tui.alt_screen.search_close")) {
    last_escape_at_.reset();
    vp.CloseSearch();
    Render();
    return true;
  }
  if (IsScrollActionKey(key_id, keybindings_)) return false;
  auto set_query = [&](std::string q) {
    prompt_jump_cursor_.reset();
    vp.SetSearchQuery(std::move(q));
    Render();
  };
  if (event.key == Key::kBackspace && !event.ctrl && !event.alt &&
      !event.super) {
    const auto& q = vp.search_query();
    set_query(q.substr(0, PreviousCodepoint(q, q.size())));
  } else if (keybindings_.MatchesKeyId(key_id,
                                       "tui.editor.delete_to_line_start") ||
             event.IsCtrl('u')) {
    set_query({});
  } else if (keybindings_.MatchesKeyId(key_id,
                                       "tui.editor.delete_word_backward") ||
             event.IsCtrl('w')) {
    const std::string_view q = vp.search_query();
    std::size_t end = q.size();
    while (end > 0 && q[end - 1] == ' ') --end;
    while (end > 0 && q[end - 1] != ' ') --end;
    set_query(std::string{q.substr(0, end)});
  } else if ((event.key == Key::kText || event.key == Key::kPaste) &&
             !event.text.empty()) {
    set_query(vp.search_query() +
              (event.key == Key::kPaste ? OneLine(event.text) : event.text));
  }
  return true;
}

void TuiController::JumpToPrompt(int direction) {
  const auto& rows = transcript_.LastLayoutMeta().prompt_rows;
  if (rows.empty()) {
    prompt_jump_cursor_.reset();
    return ShowFlash(direction < 0 ? "No previous prompt" : "No next prompt");
  }
  auto& vp = renderer_.viewport();
  const int cur = vp.scroll_top(), max_top = vp.max_scroll_top();
  int found = -1;
  if (prompt_jump_cursor_ && prompt_jump_cursor_->scroll_top == cur &&
      prompt_jump_cursor_->prompt_count == rows.size() &&
      prompt_jump_cursor_->prompt_index < rows.size() &&
      rows[prompt_jump_cursor_->prompt_index] ==
          prompt_jump_cursor_->target_row) {
    const int cand = static_cast<int>(prompt_jump_cursor_->prompt_index) +
                     (direction < 0 ? -1 : 1);
    if (cand >= 0 && cand < static_cast<int>(rows.size())) found = cand;
  } else if (direction < 0) {
    if (cur >= max_top && rows.back() > cur) {
      found = static_cast<int>(rows.size()) - 1;
    } else {
      for (int i = static_cast<int>(rows.size()) - 1; i >= 0; --i) {
        if (rows[static_cast<std::size_t>(i)] < cur) {
          found = i;
          break;
        }
      }
    }
  } else if (!(max_top > 0 && cur >= max_top)) {
    for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
      if (rows[static_cast<std::size_t>(i)] > cur) {
        found = i;
        break;
      }
    }
  }
  if (found < 0)
    return ShowFlash(direction < 0 ? "No previous prompt" : "No next prompt");
  const int target = rows[static_cast<std::size_t>(found)];
  vp.ScrollTo(target);
  prompt_jump_cursor_ = {vp.scroll_top(), static_cast<std::size_t>(found),
                         rows.size(), target};
  ShowFlash("Prompt " + std::to_string(found + 1) + "/" +
            std::to_string(rows.size()));
}

void TuiController::ShowFlash(std::string message) {
  CancelFlashTimer();
  renderer_.viewport().SetFlashMessage(std::move(message));
  const auto weak = lifetime_.Weak();
  flash_timer_.ScheduleAfter(kFlashDuration, [weak]() {
    if (auto* self = weak.Get()) {
      self->renderer_.viewport().ClearFlashMessage();
      if (!self->exit_requested_) self->Render();
    }
  });
}

bool TuiController::HandleFullscreenScrollKey(const InputEvent& event,
                                              std::string_view key_id) {
  if (renderer_.mode() != TuiMode::kFullscreen || overlays_.IsModalOpen()) {
    return false;
  }
  auto& vp = renderer_.viewport();
  if (keybindings_.MatchesKeyId(key_id, "tui.alt_screen.search")) {
    vp.search_active() ? vp.CloseSearch() : OpenFullscreenSearch();
    Render();
    return true;
  }
  if (vp.search_active() && HandleFullscreenSearchKey(event, key_id))
    return true;
  for (const auto& op : kScrollOps) {
    if (keybindings_.MatchesKeyId(key_id, op.id)) {
      if (base_.has_deferred_prefix) {
        if (!EnsureHistoryHydrated()) return true;
        if (!op.run) Render();
      }
      if (op.reset_jump) prompt_jump_cursor_.reset();
      if (op.run)
        op.run(renderer_, *this);
      else
        JumpToPrompt(op.id == "tui.alt_screen.previous_prompt" ? -1 : 1);
      Render();
      return true;
    }
  }
  return false;
}

// ---- Editor, Clipboard, External Editor & Terminal Status -----------------

void TuiController::AfterEditorEdit() {
  ClearTransientStatus();
  RefreshCompletion(/*allow_exact=*/false);
  Render();
}

void TuiController::ClearEditor() {
  jump_mode_ = JumpMode::kNone;
  editor_.Clear();
  ClearPendingImages();
  editor_scroll_ = 0;
  ResetHistoryCursor(history_cursor_, history_);
  overlays_.CloseCompletion();
}

void TuiController::StageInitialImages() {
  if (pending_initial_attachments_.empty()) return;
  auto atts = std::move(pending_initial_attachments_);
  pending_initial_attachments_.clear();
  const bool block_images = EffectiveSettings().tui.images.block_images;
  bool blocked_any = false;
  for (auto& att : atts) {
    const std::string mime = att.mime_type.value_or("");
    const bool is_pdf = (mime == "application/pdf");
    if (!is_pdf && block_images) {
      blocked_any = true;
      continue;
    }
    PendingImageMeta meta{};
    if (!is_pdf) {
      std::optional<std::string> raw;
      if (att.data.has_value() && !att.data->empty()) {
        if (auto dec = pike::Base64Decode(*att.data)) {
          raw = std::move(*dec);
        }
      } else if (att.path.has_value() && !att.path->empty()) {
        if (auto bytes = pike::ReadMediaFileBounded(
                *att.path, pike::kMaxImageAttachmentBytes)) {
          raw = std::move(*bytes);
        }
      }
      if (raw) {
        meta.byte_size = raw->size();
        const std::span<const std::uint8_t> bytes{
            reinterpret_cast<const std::uint8_t*>(raw->data()), raw->size()};
        if (auto validated = pike::ValidateMediaBytes(bytes);
            validated.has_value()) {
          inline_media_blobs_.try_emplace(validated->sha256, *raw);
        }
        const std::string eff_mime =
            !mime.empty()
                ? mime
                : pike::DetectSupportedImageMimeType(bytes).value_or("");
        if (const auto dims = pike::ParseImageDimensions(bytes, eff_mime)) {
          meta.width = dims->width;
          meta.height = dims->height;
        }
      }
    }
    pending_attachments_.push_back(std::move(att));
    pending_image_meta_.push_back(meta);
  }
  if (blocked_any) {
    SetPersistentStatus(
        "initial images blocked by settings (tui.images.block_images=true)");
  }
}

void TuiController::DispatchNextInitialMessage() {
  if (pending_initial_messages_.empty()) {
    if (!pending_initial_attachments_.empty()) {
      StageInitialImages();
      Render();
    }
    return;
  }
  std::string msg = std::move(pending_initial_messages_.front());
  pending_initial_messages_.pop_front();
  StageInitialImages();
  SubmitPromptLine(msg, pike::session::PromptDelivery::kSteer);
}

void TuiController::StartClipboardPaste() {
  const bool closed = overlays_.IsCompletionOpen();
  overlays_.CloseCompletion();
  if (clipboard_read_in_flight_) {
    if (closed) Render();
    return;
  }
  clipboard_read_in_flight_ = true;
  const auto gen = clipboard_paste_generation_;
  const auto weak = lifetime_.Weak();
  port_.ReadClipboardAsync([weak, gen](ClipboardPaste result) {
    auto* self = weak.Get();
    if (!self || self->exit_requested_ ||
        gen != self->clipboard_paste_generation_)
      return;
    self->clipboard_read_in_flight_ = false;
    self->HandleClipboardReadResult(std::move(result));
  });
  if (closed && clipboard_read_in_flight_) Render();
}

void TuiController::HandleClipboardReadResult(ClipboardPaste result) {
  const auto& eff = EffectiveSettings();
  switch (result.kind) {
    case ClipboardPaste::Kind::kImage:
      if (eff.tui.images.block_images) {
        SetPersistentStatus(
            "clipboard image blocked by settings "
            "(tui.images.block_images=true)");
      } else if (auto prepared = PrepareClipboardImage(
                     result.bytes, eff.tui.images.auto_resize);
                 !prepared.has_value()) {
        SetPersistentStatus(prepared.error().message);
      } else {
        const std::span<const std::uint8_t> final_bytes{
            reinterpret_cast<const std::uint8_t*>(prepared->bytes.data()),
            prepared->bytes.size()};
        if (auto validated = pike::ValidateMediaBytes(final_bytes);
            validated.has_value()) {
          inline_media_blobs_.try_emplace(validated->sha256, prepared->bytes);
        }
        pending_attachments_.push_back(pike::AttachmentInput{
            .data = pike::Base64Encode(final_bytes),
            .mime_type = prepared->mime_type,
            .filename =
                "clipboard-" + std::to_string(pending_attachments_.size() + 1U),
        });
        pending_image_meta_.push_back(
            {prepared->dims ? prepared->dims->width : 0,
             prepared->dims ? prepared->dims->height : 0, final_bytes.size()});
        std::string msg = "attached image #" +
                          std::to_string(pending_attachments_.size()) + " (" +
                          prepared->mime_type + ")";
        if (!prepared->status_suffix.empty()) {
          msg += " " + prepared->status_suffix;
        }
        SetTransientStatus(std::move(msg));
      }
      return Render();
    case ClipboardPaste::Kind::kText:
      if (!result.text.empty()) {
        editor_.InsertPaste(result.text);
        return AfterEditorEdit();
      }
      [[fallthrough]];
    case ClipboardPaste::Kind::kEmpty:
      SetTransientStatus("clipboard is empty");
      return Render();
    case ClipboardPaste::Kind::kUnavailable:
      SetTransientStatus(result.error_message.empty()
                             ? "clipboard unavailable"
                             : std::move(result.error_message));
      return Render();
    case ClipboardPaste::Kind::kError:
      SetPersistentStatus(result.error_message.empty()
                              ? "failed to read clipboard"
                              : "failed to read clipboard: " +
                                    result.error_message);
      return Render();
  }
}

void TuiController::CopyToClipboard(std::string text,
                                    std::string success_message) {
  const auto gen = ++clipboard_write_generation_;
  const auto weak = lifetime_.Weak();
  auto in_sync = std::make_shared<bool>(true);
  std::string fallback_text = text;
  port_.WriteClipboardAsync(
      std::move(text),
      [weak, gen, in_sync, fallback_text = std::move(fallback_text),
       success_message =
           std::move(success_message)](pike::Status native_status) mutable {
        auto* self = weak.Get();
        if (!self || self->exit_requested_ ||
            gen != self->clipboard_write_generation_) {
          return;
        }
        if (!native_status &&
            native_status.error().code == pike::ErrorCode::kCancelled) {
          return;
        }
        pike::Status final_status = pike::Ok();
        if (native_status) {
          if (self->caps_.clipboard_osc52 && ShouldAlsoEmitOsc52()) {
            if (auto seq = FormatOsc52Clipboard(fallback_text)) {
              self->renderer_.WriteRaw(*seq);
            }
          }
        } else if (self->caps_.clipboard_osc52) {
          if (auto seq = FormatOsc52Clipboard(fallback_text)) {
            self->renderer_.WriteRaw(*seq);
          } else {
            final_status = std::unexpected(seq.error());
          }
        } else if (native_status.error().code != pike::ErrorCode::kNotFound) {
          final_status = std::move(native_status);
        } else {
          final_status =
              pike::Fail(pike::ErrorCode::kIoError,
                         "Clipboard disabled (PIKE_CLIPBOARD_OSC52=0)");
        }
        self->ReportActionStatus(final_status, std::move(success_message));
        if (!*in_sync) self->Render();
      });
  *in_sync = false;
}

void TuiController::SyncSizeFromPort() {
  const auto sz = port_.QuerySize();
  if (!sz || sz->columns <= 0 || sz->rows <= 0) return;
  const int pc = renderer_.columns(), pr = renderer_.rows();
  renderer_.SetSize(sz->columns, sz->rows);
  if (renderer_.columns() == pc && renderer_.rows() == pr) return;
  transcript_.InvalidateAll();
  RefreshStartupHeader();
}

void TuiController::ResumeFromTerminalHandoff() {
  renderer_.Resume();
  input_parser_.SetKittyProtocolActive(renderer_.kitty_keyboard_active());
  UpdateWindowTitle();
  SyncTerminalProgress();
  SyncSizeFromPort();
}

void TuiController::CopySelectionOrLastAssistant() {
  if (const auto sel = renderer_.viewport().SelectedText();
      sel && !sel->empty()) {
    CopyToClipboard(
        *sel, "copied selection (" + std::to_string(sel->size()) + " bytes)");
    return Render();
  }
  CopyLastAssistantMessage();
}

void TuiController::CopyLastAssistantMessage() {
  auto last = pike::session::ExtractLastAssistantText(base_);
  if (!last && base_.has_deferred_prefix) {
    if (!EnsureHistoryHydrated()) return;
    last = pike::session::ExtractLastAssistantText(base_);
  }
  if (!last) {
    SetTransientStatus("no assistant message to copy");
  } else {
    const std::string msg = "copied last assistant message (" +
                            std::to_string(last->size()) + " bytes)";
    CopyToClipboard(std::move(*last), msg);
  }
  Render();
}

void TuiController::OpenExternalEditor() {
  std::string cmd;
  if (const auto& eff = EffectiveSettings();
      eff.tui.external_editor && !eff.tui.external_editor->empty()) {
    cmd = *eff.tui.external_editor;
  } else if (const char* v = std::getenv("VISUAL"); v && v[0]) {
    cmd = v;
  } else if (const char* e = std::getenv("EDITOR"); e && e[0]) {
    cmd = e;
  } else {
    SetPersistentStatus("no external editor configured ($VISUAL / $EDITOR)");
    return Render();
  }
  render_scheduler_.FlushIfDirty();
  render_scheduler_.Cancel();
  renderer_.Suspend();
  auto edited = port_.EditExternally(cmd, editor_.ExpandedText());
  if (exit_requested_) return;
  ResumeFromTerminalHandoff();
  if (!edited) {
    SetPersistentStatus(ResultMessage(edited.error()));
  } else {
    editor_.SetText(std::move(*edited), kEditorEnd);
    SetTransientStatus("loaded prompt from external editor");
  }
  Render();
}

void TuiController::RequestExit(int code) {
  if (exit_requested_) return;
  exit_requested_ = true;
  exit_code_ = code;
  SyncTerminalProgress();
  port_.SetKeepAwake(false);
  port_.RequestExit(code);
}

void TuiController::UpdateWindowTitle() {
  std::string title = "pike";
  if (!base_.session_name.empty()) title += " - " + base_.session_name;
  if (const auto base = PathBasename(base_.cwd); !base.empty()) {
    title += " - ";
    title += base;
  }
  renderer_.SetWindowTitle(title);
}

void TuiController::SyncTerminalProgress() {
  if (WantTerminalProgress()) {
    if (!renderer_.terminal_progress_active())
      renderer_.SetTerminalProgress(true);
    if (!progress_timer_.Active()) ScheduleTerminalProgressKeepalive();
    return;
  }
  progress_timer_.Cancel();
  if (renderer_.terminal_progress_active())
    renderer_.SetTerminalProgress(false);
}

void TuiController::ScheduleTerminalProgressKeepalive() {
  const auto weak = lifetime_.Weak();
  progress_timer_.ScheduleAfter(kProgressKeepaliveInterval, [weak]() {
    auto* self = weak.Get();
    if (!self) return;
    if (!self->WantTerminalProgress()) {
      if (self->renderer_.terminal_progress_active())
        self->renderer_.SetTerminalProgress(false);
      return;
    }
    self->renderer_.SetTerminalProgress(true);
    self->ScheduleTerminalProgressKeepalive();
  });
}

ProgramStatus TuiController::ComputeProgramStatus() const {
  ProgramStatus st;
  if (oauth_blocked_message_) {
    st = {.state = ProgramStatusState::kBlocked,
          .kind = ProgramStatusBlockedKind::kAuth,
          .message = *oauth_blocked_message_};
  } else if (base_.recovery.phase ==
             pike::session::RecoveryPhase::kCompacting) {
    st = {.state = ProgramStatusState::kWorking,
          .message = "Compacting context"};
  } else if (branch_summarizing_) {
    st = {.state = ProgramStatusState::kWorking,
          .message = "Summarizing branch"};
  } else if (base_.status == pike::session::SessionStatus::kRunning) {
    st = {.state = ProgramStatusState::kWorking, .message = base_.session_name};
  } else {
    st = resting_program_status_;
    if (st.state == ProgramStatusState::kDone) st.message = base_.session_name;
  }
  st.app = "pike";
  return st;
}

void TuiController::UpdateProgramStatus() {
  const ProgramStatus next = ComputeProgramStatus();
  if (last_program_status_report_ && *last_program_status_report_ == next)
    return;
  last_program_status_report_ = next;
  renderer_.SetProgramStatus(next);
}

void TuiController::ClearOAuthBlocked() {
  oauth_blocked_server_.reset();
  oauth_blocked_message_.reset();
  ClearStatusIf(StatusKind::kOAuthRequired);
}
void TuiController::ClearStatus() noexcept {
  status_timer_.Cancel();
  status_message_.clear();
  status_kind_ = StatusKind::kNone;
}
void TuiController::SetPersistentStatus(std::string message, StatusKind kind) {
  status_timer_.Cancel();
  status_message_ = std::move(message);
  status_kind_ = status_message_.empty() ? StatusKind::kNone : kind;
}
void TuiController::ReportActionStatus(const pike::Status& status,
                                       std::string success_message) {
  status ? SetTransientStatus(std::move(success_message))
         : SetPersistentStatus(ResultMessage(status.error()));
}

void TuiController::SetTransientStatus(std::string message,
                                       pike::EventLoop::Milliseconds ttl) {
  status_timer_.Cancel();
  status_message_ = std::move(message);
  status_kind_ =
      status_message_.empty() ? StatusKind::kNone : StatusKind::kTransient;
  if (status_kind_ != StatusKind::kTransient || ttl.count() <= 0 ||
      !lifetime_.Alive() || exit_requested_) {
    return;
  }
  const auto weak = lifetime_.Weak();
  status_timer_.ScheduleAfter(ttl, [weak]() {
    auto* self = weak.Get();
    if (!self || self->status_kind_ != StatusKind::kTransient) return;
    self->status_message_.clear();
    self->status_kind_ = StatusKind::kNone;
    self->last_ctrl_c_at_.reset();
    if (!self->exit_requested_) self->render_scheduler_.Schedule();
  });
}

void TuiController::HandleCtrlC() {
  if (base_.status == pike::session::SessionStatus::kRunning ||
      HasActiveSpinnerWork()) {
    last_ctrl_c_at_.reset();
    return InterruptRun();
  }
  if (overlays_.IsOpen()) {
    last_ctrl_c_at_.reset();
    CancelActiveOAuthSession();
    overlays_.Close();
    return Render();
  }
  const auto now = pike::EventLoop::Now();
  if (last_ctrl_c_at_ && (now - *last_ctrl_c_at_) < kDoublePressWindow) {
    last_ctrl_c_at_.reset();
    ClearTransientStatus();
    return RequestExit(0);
  }
  if (!editor_.empty() || !pending_attachments_.empty()) ClearEditor();
  last_ctrl_c_at_ = now;
  SetTransientStatus("Press Ctrl+C again to exit", kDoublePressWindow);
  Render();
}

void TuiController::HandleEscape() {
  if (base_.status == pike::session::SessionStatus::kRunning ||
      HasActiveSpinnerWork()) {
    last_escape_at_.reset();
    if (!base_.queued_prompts.empty()) {
      RestoreQueuedPromptsToEditor(/*quiet_if_empty=*/true);
    }
    return InterruptRun();
  }
  if (renderer_.viewport().SelectedText()) {
    last_escape_at_.reset();
    renderer_.viewport().ClearSelection();
    return Render();
  }
  if (IsBashModeText(editor_.text())) {
    last_escape_at_.reset();
    ClearEditor();
    return Render();
  }
  if (!TrimAscii(editor_.text()).empty() || !pending_attachments_.empty()) {
    last_escape_at_.reset();
    return;
  }
  const auto& action = EffectiveSettings().tui.double_escape_action;
  if (action == "none") {
    last_escape_at_.reset();
    return;
  }
  const auto now = pike::EventLoop::Now();
  if (last_escape_at_ && (now - *last_escape_at_) < kDoublePressWindow) {
    last_escape_at_.reset();
    if (action == "tree")
      OpenTreeSelector();
    else if (action == "fork")
      OpenForkSelector();
    return;
  }
  last_escape_at_ = now;
}

// ---- Frame, Dock, Footer & Live Spinner Rendering -------------------------

std::string TuiController::FormatPendingImageChips() const {
  std::string out;
  for (std::size_t i = 0; i < pending_attachments_.size(); ++i) {
    if (i > 0) out += "  ";
    const auto& att = pending_attachments_[i];
    const std::string_view mime = att.mime_type.has_value()
                                      ? std::string_view{*att.mime_type}
                                      : std::string_view{};
    std::string chip;
    if (mime == "application/pdf") {
      chip = "[pdf #" + std::to_string(i + 1) +
             (att.filename && !att.filename->empty() ? (" " + *att.filename)
                                                     : std::string{}) +
             "]";
    } else {
      const std::string fmt = mime.starts_with("image/")
                                  ? std::string{mime.substr(6)}
                              : mime.empty() ? "image"
                                             : std::string{mime};
      chip = "[image #" + std::to_string(i + 1) + " " + fmt;
      if (i < pending_image_meta_.size()) {
        const auto& m = pending_image_meta_[i];
        if (m.width > 0 && m.height > 0) {
          chip +=
              " " + std::to_string(m.width) + "x" + std::to_string(m.height);
        } else if (m.byte_size > 0) {
          chip += " " + FormatByteSizeCompact(m.byte_size);
        }
      }
      chip.push_back(']');
    }
    out += theme_.Fg(ThemeToken::kAccent, chip);
  }
  out += theme_.Fg(
      ThemeToken::kDim,
      "  (" +
          FormatActionKeyLabel(keybindings_, "tui.editor.delete_char_backward",
                               "Backspace", true) +
          " on empty removes last, " +
          FormatActionKeyLabel(keybindings_, "app.clear", "Ctrl+C", true) +
          " clears)");
  return out;
}

void TuiController::OnLiveStateStart() {
  git_watcher_.emplace(channel_.Loop());
  const auto weak = lifetime_.Weak();
  git_watcher_->Start(base_.cwd, [weak]() {
    if (auto* self = weak.Get(); self && !self->exit_requested_) {
      self->render_scheduler_.Schedule();
    }
  });
  theme_watcher_.emplace(channel_.Loop());
  SyncThemeWatcher();
  SyncSpinnerTimer();
}

void TuiController::OnLiveStateStop() noexcept {
  spinner_timer_.Cancel();
  spinner_frame_index_ = 0;
  live_user_bash_ = {};
  compaction_reason_.clear();
  branch_summarizing_ = false;
  branch_summary_baseline_err_.reset();
  active_tool_started_at_.clear();
  git_watcher_.reset();
  theme_watcher_.reset();
}

void TuiController::OnLiveStateSessionChanged() {
  live_user_bash_ = {};
  compaction_reason_.clear();
  branch_summarizing_ = false;
  branch_summary_baseline_err_.reset();
  if (git_watcher_) git_watcher_->SetCwd(EffectiveCwd());
  SyncSpinnerTimer();
}

void TuiController::OnUserBashStarted(std::string command,
                                      bool exclude_from_context) {
  live_user_bash_ = {.active = true,
                     .command = std::move(command),
                     .exclude_from_context = exclude_from_context};
  SyncSpinnerTimer();
}

bool TuiController::HasActiveSpinnerWork() const noexcept {
  return base_.status == pike::session::SessionStatus::kRunning ||
         base_.recovery.phase != pike::session::RecoveryPhase::kIdle ||
         live_user_bash_.active || branch_summarizing_ ||
         !active_tool_started_at_.empty();
}

void TuiController::SyncSpinnerTimer() {
  if (!HasActiveSpinnerWork() || exit_requested_ || !lifetime_.Alive()) {
    spinner_timer_.Cancel();
    spinner_frame_index_ = 0;
    return;
  }
  if (!spinner_timer_.Active()) ScheduleNextSpinnerTick();
}

void TuiController::ScheduleNextSpinnerTick() {
  const auto weak = lifetime_.Weak();
  spinner_timer_.ScheduleAfter(kSpinnerInterval, [weak]() {
    auto* self = weak.Get();
    if (!self) return;
    if (self->branch_summarizing_) {
      if (const auto err = self->channel_.LastRunError()) {
        const auto cur = std::pair{err->code, err->message};
        if (!self->branch_summary_baseline_err_ ||
            *self->branch_summary_baseline_err_ != cur) {
          self->branch_summarizing_ = false;
          self->branch_summary_baseline_err_.reset();
          self->SetPersistentStatus("branch summary failed: " +
                                    ResultMessage(*err));
          self->SyncSpinnerTimer();
          self->SyncTerminalProgress();
          self->UpdateProgramStatus();
          self->Render();
          return;
        }
      }
    }
    if (!self->HasActiveSpinnerWork() || self->exit_requested_) {
      self->spinner_frame_index_ = 0;
      return;
    }
    self->spinner_frame_index_ =
        (self->spinner_frame_index_ + 1) % kSpinnerFrames.size();
    self->render_scheduler_.Schedule();
    if (self->HasActiveSpinnerWork() && !self->exit_requested_ &&
        !self->spinner_timer_.Active()) {
      self->ScheduleNextSpinnerTick();
    }
  });
}

void TuiController::RenderFrameNow() {
  ++render_generation_;
  const int width = renderer_.columns(), rows = renderer_.rows();
  const int content_w =
      renderer_.mode() == TuiMode::kRegular ? std::max(1, width - 1) : width;

  if (live_user_bash_.active) {
    live_user_bash_.spinner_frame =
        std::string{kSpinnerFrames[spinner_frame_index_]};
    live_user_bash_.cancel_key =
        FormatActionKeyLabel(keybindings_, "app.interrupt", "esc", false);
  }
  const auto& s = EffectiveSettings();
  const bool use_tail_only = renderer_.mode() == TuiMode::kFullscreen &&
                             renderer_.viewport().follow_end() &&
                             !renderer_.viewport().search_active() &&
                             !renderer_.viewport().has_selection() &&
                             base_.lineage.size() > 24U;
  std::unordered_map<std::string, std::uint64_t> active_tool_elapsed_ms;
  if (!active_tool_started_at_.empty()) {
    const auto now = pike::EventLoop::Now();
    for (const auto& [id, started_at] : active_tool_started_at_) {
      const auto delta =
          now > started_at
              ? std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - started_at)
                    .count()
              : 0;
      active_tool_elapsed_ms.emplace(id, static_cast<std::uint64_t>(delta));
    }
  }
  const TranscriptRenderOptions t_opts{
      .expand_tools = expand_tools_,
      .hide_thinking = hide_thinking_,
      .scrollable_expanded_cards = renderer_.mode() == TuiMode::kFullscreen,
      .expanded_card_max_lines = kExpandedCardVisibleLines,
      .show_images = s.tui.terminal.show_images,
      .image_width_cells = static_cast<int>(s.tui.terminal.image_width_cells),
      .output_pad = static_cast<int>(s.tui.output_pad),
      .code_block_indent = s.tui.markdown.code_block_indent,
      .caps = caps_,
      .cell_dims = cell_dims_,
      .live_user_bash = live_user_bash_.active ? &live_user_bash_ : nullptr,
      .active_tool_elapsed_ms =
          active_tool_elapsed_ms.empty() ? nullptr : &active_tool_elapsed_ms,
      .inline_media_blobs =
          inline_media_blobs_.empty() ? nullptr : &inline_media_blobs_,
      .pending_prompt = pending_prompt_,
      .tail_only_min_rows = use_tail_only ? std::max(rows * 2, 64) : 0};
  FrameInput frame{.theme = &theme_};
  BuildDock(frame.dock_lines, frame.dock_cursor, content_w, rows);
  frame.overlay = overlays_.BuildModalOverlay(base_, theme_, content_w, rows,
                                              &keybindings_, caps_.hyperlinks);
  const std::string jump_key = FormatActionKeyLabel(
      keybindings_, "tui.alt_screen.bottom", "Ctrl+End", true);
  const std::string jump_label =
      " ↓ Jump to latest message" +
      (jump_key.empty() ? std::string{} : " · " + jump_key) + " ";
  renderer_.viewport().SetScrollToEndIndicator(theme_.Bg(
      ThemeToken::kSelectedBg, theme_.Fg(ThemeToken::kText, jump_label)));
  const int approx_transcript_h =
      std::max(1, rows - static_cast<int>(frame.dock_lines.size()));
  bool viewport_underfilled = false;
  renderer_.RenderFrame(std::move(frame), [&](int tw) {
    auto lines = transcript_.Render(base_, tw, theme_, t_opts);
    if (renderer_.mode() == TuiMode::kFullscreen && base_.has_deferred_prefix &&
        static_cast<int>(lines.size()) <= approx_transcript_h) {
      viewport_underfilled = true;
    }
    return lines;
  });
  if (viewport_underfilled && base_.has_deferred_prefix) {
    const auto weak = lifetime_.Weak();
    if (channel_.EnsureFullHistoryLoaded().has_value() && weak.Alive()) {
      RenderFrameNow();
    }
  }
}

void TuiController::BuildDock(std::vector<std::string>& dock,
                              CursorPosition& cursor_out, int width, int rows) {
  const int pad_x =
      std::clamp(static_cast<int>(EffectiveSettings().tui.editor_padding_x), 0,
                 std::max(0, (width - 1) / 2));
  const int content_w = std::max(1, width - pad_x * 2);
  const int layout_w = std::max(1, content_w - (pad_x > 0 ? 0 : 1));
  editor_wrap_width_ = layout_w;

  if (!base_.queued_prompts.empty()) {
    for (const auto d : {pike::session::PromptDelivery::kSteer,
                         pike::session::PromptDelivery::kFollowUp}) {
      for (const auto& qp : base_.queued_prompts) {
        if (qp.delivery != d) continue;
        const std::string_view pfx = d == pike::session::PromptDelivery::kSteer
                                         ? " Steering: "
                                         : " Follow-up: ";
        dock.push_back(theme_.Fg(
            ThemeToken::kDim,
            TruncateToWidth(
                std::string{pfx} + OneLine(StripTerminalControls(qp.text)),
                width)));
      }
    }
    dock.push_back(theme_.Fg(
        ThemeToken::kDim,
        TruncateToWidth(
            " ↳ " +
                FormatActionKeyLabel(keybindings_, "app.message.dequeue",
                                     "Alt+Up", true) +
                " to edit all queued messages",
            width)));
  }

  const bool bash_mode = IsBashModeText(editor_.text());
  const auto layout = LayoutEditor(editor_.text(), editor_.cursor(), layout_w);
  const int total_lines = std::max(1, static_cast<int>(layout.lines.size()));
  const int visible_lines = std::min(total_lines, EditorVisibleLineCap(rows));
  editor_scroll_ =
      AdjustEditorScroll(editor_scroll_, static_cast<int>(layout.cursor_line),
                         visible_lines, total_lines);

  const ThemeToken btok =
      bash_mode ? ThemeToken::kBashMode
                : theme_.ThinkingBorderToken(base_.thinking_level);
  dock.push_back(BuildTopBorder(
      theme_, btok, width, editor_scroll_,
      BuildEmbeddedStatus(
          base_, compaction_reason_, branch_summarizing_,
          FormatActionKeyLabel(keybindings_, "app.interrupt", "esc", false)),
      kSpinnerFrames[spinner_frame_index_]));

  const auto& text = editor_.text();
  const auto caret = editor_.cursor();
  const std::string lpad(static_cast<std::size_t>(pad_x), ' ');
  int chip_lines = 0;
  if (!pending_attachments_.empty()) {
    for (const auto& wl : WrapAnsiText(FormatPendingImageChips(), layout_w)) {
      dock.push_back(lpad + wl);
      ++chip_lines;
    }
  }
  int rendered = 0;
  for (int i = 0; i < visible_lines; ++i) {
    const int idx = editor_scroll_ + i;
    if (idx >= static_cast<int>(layout.lines.size())) break;
    ++rendered;
    const auto& line = layout.lines[static_cast<std::size_t>(idx)];
    std::string row = lpad;
    if (static_cast<std::size_t>(idx) == layout.cursor_line) {
      const std::string before = text.substr(line.begin, caret - line.begin);
      row += before;
      cursor_out = {.visible = true,
                    .row = static_cast<int>(dock.size()),
                    .col = pad_x + VisibleWidth(before)};
      std::size_t next = caret;
      std::string at = " ";
      if (caret < text.size() && text[caret] != '\n') {
        next = NextGrapheme(text, caret).end;
        at = text.substr(caret, next - caret);
      }
      row += caps_.hardware_cursor ? at : theme_.Inverse(at);
      if (next < line.end) row += text.substr(next, line.end - next);
    } else {
      row += text.substr(line.begin, line.end - line.begin);
    }
    dock.push_back(std::move(row));
  }
  dock.push_back(BuildBottomBorder(
      theme_, btok, width,
      std::max(0, total_lines - (editor_scroll_ + rendered)), status_message_));

  std::vector<std::string> comp_lines;
  overlays_.AppendCompletionDock(comp_lines, theme_, content_w, rows,
                                 visible_lines + chip_lines);
  for (auto& cl : comp_lines) dock.push_back(lpad + std::move(cl));
  for (auto& fl : BuildFooterLines(width)) dock.push_back(std::move(fl));
}

std::vector<std::string> TuiController::BuildFooterLines(int width) const {
  width = std::max(1, width);
  const std::string eff_cwd = EffectiveCwd();
  std::string l1 = eff_cwd.empty() ? "" : ShortenHomePath(eff_cwd);
  // Bind a local: clang-tidy-19's bugprone-unchecked-optional-access cannot
  // track optionals across repeated member calls (git_watcher_->Branch()).
  const auto branch = git_watcher_ ? git_watcher_->Branch() : std::nullopt;
  if (branch.has_value() && !branch->empty()) {
    const std::string br = SanitizeUntrustedOneLine(*branch);
    l1 += l1.empty() ? ("(" + br + ")") : (" (" + br + ")");
  }
  if (!base_.session_name.empty()) {
    l1 += (l1.empty() ? "" : " • ") +
          SanitizeUntrustedOneLine(base_.session_name);
  }
  const std::string line1 =
      theme_.Fg(ThemeToken::kDim, TruncateToWidth(OneLine(l1), width, "..."));

  const auto info = CurrentModelInfo();
  const HistoryFingerprint fp = MakeHistoryFingerprint(base_);
  const std::string_view info_id =
      info ? std::string_view{info->id} : std::string_view{};
  const std::int64_t info_ctx = info ? info->context_window : 0;
  const std::string dim_sgr = theme_.FgSgr(ThemeToken::kDim);
  const std::string warning_sgr = theme_.FgSgr(ThemeToken::kWarning);
  const std::string error_sgr = theme_.FgSgr(ThemeToken::kError);
  if (!footer_left_cache_.valid || footer_left_cache_.history != fp ||
      footer_left_cache_.auto_compaction_enabled !=
          base_.auto_compaction_enabled ||
      footer_left_cache_.has_deferred_prefix != base_.has_deferred_prefix ||
      footer_left_cache_.model_id != info_id ||
      footer_left_cache_.context_window != info_ctx ||
      footer_left_cache_.width != width ||
      footer_left_cache_.dim_sgr != dim_sgr ||
      footer_left_cache_.warning_sgr != warning_sgr ||
      footer_left_cache_.error_sgr != error_sgr) {
    footer_left_cache_.history = fp;
    footer_left_cache_.auto_compaction_enabled = base_.auto_compaction_enabled;
    footer_left_cache_.has_deferred_prefix = base_.has_deferred_prefix;
    footer_left_cache_.model_id.assign(info_id.data(), info_id.size());
    footer_left_cache_.context_window = info_ctx;
    footer_left_cache_.width = width;
    footer_left_cache_.dim_sgr = dim_sgr;
    footer_left_cache_.warning_sgr = warning_sgr;
    footer_left_cache_.error_sgr = error_sgr;
    footer_left_cache_.rendered = FormatFooterLeft(base_, info, theme_, width);
    footer_left_cache_.valid = true;
  }
  const std::string& left = footer_left_cache_.rendered;
  const auto& active_m =
      !base_.model.empty() ? base_.model : channel_.Snapshot().model;
  std::string right =
      (info && !info->id.empty()) ? info->id
      : !active_m.empty()         ? active_m
      : (channel_.Models().Inference().IsMock() || base_.provider == "mock")
          ? "mock"
      : (!channel_.Models().Catalog().HasReadyProvider() &&
         channel_.Models().Catalog().AvailableModels().empty())
          ? "no provider (/login)"
          : "no-model";
  if ((info && info->SupportsReasoning()) ||
      (!base_.thinking_level.empty() && base_.thinking_level != "off")) {
    const std::string lvl =
        base_.thinking_level.empty() ? "off" : base_.thinking_level;
    right += lvl == "off" ? " \u2022 thinking off" : (" \u2022 " + lvl);
  }

  std::string_view first_prov;
  bool multi_prov = false;
  for (const auto& m : channel_.Models().Catalog().AvailableModels()) {
    if (m.kind == pike::ai::ModelKind::kChat && !m.provider.empty()) {
      if (first_prov.empty())
        first_prov = m.provider;
      else if (first_prov != m.provider) {
        multi_prov = true;
        break;
      }
    }
  }
  const std::string_view cur_prov = (info && !info->provider.empty())
                                        ? std::string_view{info->provider}
                                        : CurrentProviderName();
  const int lw = VisibleWidth(left), min_pad = lw > 0 ? 2 : 0;
  if (multi_prov && !cur_prov.empty()) {
    const std::string wp = "(" + std::string{cur_prov} + ") " + right;
    if (lw + min_pad + VisibleWidth(wp) <= width) right = wp;
  }
  std::string line2 = left;
  if (const int rw = VisibleWidth(right); lw + min_pad + rw <= width) {
    line2 += std::string(static_cast<std::size_t>(std::max(0, width - lw - rw)),
                         ' ') +
             theme_.Fg(ThemeToken::kDim, right);
  } else if (const int avail = width - lw - min_pad; avail > 0) {
    const std::string tr = TruncateToWidth(right, avail, "");
    line2 += std::string(static_cast<std::size_t>(
                             std::max(0, width - lw - VisibleWidth(tr))),
                         ' ') +
             theme_.Fg(ThemeToken::kDim, tr);
  }
  return {line1, std::move(line2)};
}

// ---- Overlay Intent Dispatch & Action Handlers ----------------------------

bool TuiController::HandleOverlayKeyEvent(const InputEvent& event,
                                          std::string_view key_id) {
  auto res = overlays_.HandleKey(event, key_id, keybindings_, base_);
  if (!res.handled) return false;
  if (res.transient_status) {
    SetTransientStatus(std::move(*res.transient_status));
  }
  if (res.intent) {
    ApplyOverlayIntent(std::move(*res.intent));
  } else if (res.needs_render) {
    Render();
  }
  return true;
}

void TuiController::ApplyOverlayIntent(OverlayIntent intent) {
  std::visit(
      pike::Overloaded{
          [&](AcceptCompletionIntent& i) {
            AcceptCompletion(i.request, i.item, i.submit);
          },
          [&](RefreshCompletionIntent& i) {
            RefreshCompletion(i.allow_exact);
            Render();
          },
          [&](ForkSessionIntent& i) { ForkSession(i.entry_id); },
          [&](SetProjectTrustIntent& i) { SetProjectTrust(i.action); },
          [&](MissingSessionCwdIntent& i) {
            ResolveMissingSessionCwd(i.action);
          },
          [&](ThemeIntent& i) {
            i.commit ? ApplyTheme(i.selector) : PreviewTheme(i.selector);
          },
          [&](SetModelThinkingLevelIntent& i) {
            SetModelThinkingLevel(i.provider, i.model_id, i.level);
          },
          [&](CycleSettingItemIntent& i) { CycleSettingItem(i.key); },
          [&](SelectModelIntent& i) { SelectModel(i.model); },
          [&](SelectDefaultModelIntent& i) {
            SelectDefaultModel(i.provider, i.model_id);
          },
          [&](ApplyScopedModelsIntent& i) {
            ApplyScopedModels(i.enabled_model_ids, i.persist);
          },
          [&](ThinkingLevelIntent& i) {
            i.save_default ? SaveDefaultThinking(i.level)
                           : SetThinkingLevel(i.level);
          },
          [&](McpSubcommandIntent& i) { HandleMcpSubcommand(i.argument); },
          [&](OpenLoginIntent&) { OpenLoginOverlay(); },
          [&](ProviderLoginIntent& i) { ProviderLogin(i.name, i.api_key); },
          [&](ProviderOAuthStartIntent& i) {
            ProviderOAuthStart(i.name, i.device_code);
          },
          [&](ProviderOAuthManualInputIntent& i) {
            ProviderOAuthSubmitManual(i.input);
          },
          [&](ProviderOAuthCancelIntent&) { ProviderOAuthCancel(); },
          [&](ProviderCommandIntent& i) {
            switch (i.op) {
              case ProviderCommandIntent::Op::kTest:
                ProviderTest(i.name);
                break;
              case ProviderCommandIntent::Op::kLogout:
                ProviderLogout(i.name);
                break;
              case ProviderCommandIntent::Op::kRemove:
                ProviderRemove(i.name);
                break;
              case ProviderCommandIntent::Op::kReload:
                ProviderReload();
                break;
            }
          },
          [&](ProviderAddIntent& i) { ProviderAdd(i.draft); },
          [&](CopyTreeNodeIntent& i) { CopyTreeNode(i.text); },
          [&](SwitchBranchIntent& i) { SwitchBranch(i.request); },
          [&](SetEntryLabelIntent& i) { SetEntryLabel(i.target_id, i.label); },
          [&](SelectSessionIntent& i) { SelectSession(i.value); },
          [&](ToggleSessionScopeIntent& i) { ToggleSessionScope(i.all_dirs); },
          [&](RenameSessionIntent& i) {
            RenameSession(i.path, i.new_name, i.all_dirs);
          },
          [&](DeleteSessionIntent& i) { DeleteSession(i.path, i.all_dirs); },
      },
      intent);
}

void TuiController::SwitchBranch(const BranchSwitchRequest& req) {
  if (req.generate_summary) {
    if (const auto err = channel_.LastRunError()) {
      branch_summary_baseline_err_ = std::pair{err->code, err->message};
    } else {
      branch_summary_baseline_err_.reset();
    }
    branch_summarizing_ = true;
    SyncSpinnerTimer();
    SyncTerminalProgress();
    UpdateProgramStatus();
    Render();
  }
  const bool ok = SubmitCmd(pike::session::SwitchBranch{
      .record_id = req.record_id,
      .generate_summary = req.generate_summary,
      .summary_instructions = req.summary_instructions});
  if (!ok && branch_summarizing_) {
    branch_summarizing_ = false;
    branch_summary_baseline_err_.reset();
    SyncSpinnerTimer();
    SyncTerminalProgress();
    UpdateProgramStatus();
  }
  Render();
}

void TuiController::SetEntryLabel(const std::string& target_id,
                                  const std::optional<std::string>& label) {
  ReportActionStatus(channel_.Submit(pike::session::SessionCommand{
                         pike::session::SetEntryLabel{.target_id = target_id,
                                                      .label = label}}),
                     label ? ("label set: " + *label) : "label cleared");
  overlays_.RefreshTree(base_, target_id);
  Render();
}

void TuiController::CopyTreeNode(const std::string& text) {
  if (text.empty()) {
    SetTransientStatus("selected entry has no text to copy");
  } else {
    CopyToClipboard(
        text, "copied tree entry (" + std::to_string(text.size()) + " bytes)");
  }
  Render();
}

void TuiController::ForkSession(const std::string& entry_id) {
  if (!SubmitCmd(pike::session::ForkSession{.entry_id = entry_id,
                                            .at_entry = false})) {
    Render();
  }
}

void TuiController::SetProjectTrust(const std::string& action) {
  SubmitCmdAndRender(pike::session::SetProjectTrust{
      .action = ParseProjectTrustAction(action).value_or(
          pike::session::ProjectTrustAction::kTrust)});
}

void TuiController::SelectSession(const std::string& value) {
  if (value == "@new")
    StartNewSession();
  else if (value != base_.session_locator && value != base_.session_id)
    SwitchSession(value);
  else {
    SetTransientStatus("session unchanged");
    Render();
  }
}

void TuiController::ToggleSessionScope(bool all_dirs) {
  SetTransientStatus(all_dirs ? "showing sessions from all dirs"
                              : "showing current-dir sessions");
  OpenSessionSelector(all_dirs, /*preserve_view=*/true);
}

void TuiController::RefreshSessionOverlayOrRender() {
  if (const auto all_dirs = overlays_.SessionOverlayAllDirs()) {
    OpenSessionSelector(*all_dirs, /*preserve_view=*/true);
  } else {
    Render();
  }
}

void TuiController::CancelPendingSessionDeletes() noexcept {
  ++session_delete_generation_;
  in_flight_delete_paths_.clear();
  std::ignore = session_trash_procs_.CancelAll();
}

void TuiController::FinishDeleteSessionFallback(const std::string& path,
                                                std::string_view trash_hint) {
  if (auto del = pike::session::DeletePersistedSession(path)) {
    SetTransientStatus("deleted session");
  } else {
    std::string msg = ResultMessage(del.error());
    if (!trash_hint.empty()) msg += " (trash: " + std::string{trash_hint} + ")";
    SetPersistentStatus(std::move(msg));
  }
  RefreshSessionOverlayOrRender();
}

void TuiController::RenameSession(const std::string& path,
                                  const std::string& new_name, bool all_dirs) {
  const std::string trimmed = TrimAscii(new_name);
  if (trimmed.empty()) {
    SetTransientStatus("session name cannot be empty");
    return Render();
  }
  Result<void> res = Ok();
  if (SameSessionFile(path, base_.session_locator)) {
    res = channel_.Submit(pike::session::SessionCommand{
        pike::session::SetSessionName{.name = trimmed}});
    if (res) RefreshStartupHeader();
  } else {
    res = pike::session::RenamePersistedSession(path, trimmed);
  }
  ReportActionStatus(res, "session named: " + trimmed);
  if (overlays_.ActiveKind() == OverlayKind::kSession)
    OpenSessionSelector(all_dirs, /*preserve_view=*/true);
  else
    Render();
}

void TuiController::DeleteSession(const std::string& path, bool /*all_dirs*/) {
  if (path.empty() || SameSessionFile(path, base_.session_locator)) {
    SetTransientStatus("cannot delete active session");
    return Render();
  }
  if (in_flight_delete_paths_.contains(path)) {
    SetTransientStatus("delete already in progress");
    return Render();
  }
  std::vector<std::string> argv{"trash"};
  if (path.starts_with('-')) argv.emplace_back("--");
  argv.push_back(path);

  pike::ProcDriver::SpawnConfig cfg{
      .max_output_bytes = 4096,
      .retain_output = true,
      .deadline = pike::EventLoop::Now() + pike::EventLoop::Milliseconds{5000},
      .termination_grace = pike::EventLoop::Milliseconds{250}};

  in_flight_delete_paths_.insert(path);
  const auto gen = session_delete_generation_;
  const auto weak = lifetime_.Weak();
  auto spawned = session_trash_procs_.Spawn(
      std::move(argv), std::move(cfg),
      [](pike::ProcDriver::Stream, std::string_view) {},
      [weak, gen, path](pike::OpId, const pike::ProcDriver::Outcome& o) {
        auto* self = weak.Get();
        if (!self || gen != self->session_delete_generation_) return;
        self->in_flight_delete_paths_.erase(path);
        if (o.reason == pike::ProcDriver::ExitReason::kCancelled) return;
        std::error_code ec;
        if ((o.reason == pike::ProcDriver::ExitReason::kExited &&
             o.exit_code == 0) ||
            (!std::filesystem::exists(std::filesystem::path{path}, ec) &&
             !ec)) {
          self->SetTransientStatus("deleted session (moved to trash)");
          return self->RefreshSessionOverlayOrRender();
        }
        self->FinishDeleteSessionFallback(path, FormatTrashOutcomeHint(o));
      });
  if (!spawned) {
    in_flight_delete_paths_.erase(path);
    FinishDeleteSessionFallback(path, spawned.error().message);
  }
}

void TuiController::AcceptCompletion(const CompletionRequest& request,
                                     const CompletionItem& item, bool submit) {
  const auto ins = FormatCompletionInsertion(request, item);
  editor_.ReplaceRange(request.replace_begin, request.replace_end, ins.text,
                       ins.cursor_offset);
  if (submit) return SubmitEditorPrompt(pike::session::PromptDelivery::kSteer);
  RefreshCompletion(/*allow_exact=*/false);
  Render();
}

}  // namespace pike::tui::detail

// ---- Public TuiSession Pimpl Wrapper --------------------------------------

namespace pike::tui {

struct TuiSession::Impl {
  // Member order: renderer outlives controller (reverse destruction).
  DifferentialRenderer renderer;
  detail::TuiController controller;

  Impl(pike::frontend::SessionChannel& channel, TerminalPort& port,
       const TuiOptions& options, int columns, int rows)
      : renderer([&port](std::string_view bytes) { port.WriteOutput(bytes); },
                 TuiMode::kFullscreen),
        controller(channel, renderer, port, options) {
    renderer.SetSize(columns, rows);
  }
};

TuiSession::TuiSession(pike::frontend::SessionChannel& channel,
                       TerminalPort& port, const TuiOptions& options,
                       int columns, int rows)
    : impl_(std::make_unique<Impl>(channel, port, options, columns, rows)) {}
TuiSession::~TuiSession() = default;
void TuiSession::Start() { impl_->controller.Start(); }
void TuiSession::Stop() { impl_->controller.Stop(); }
void TuiSession::SendInputBytes(std::string_view bytes) {
  impl_->controller.HandleInputBytes(bytes);
}
void TuiSession::Resize(int columns, int rows) {
  impl_->controller.HandleResize(columns, rows);
}
void TuiSession::HandleEof(int exit_code) {
  impl_->controller.HandleEof(exit_code);
}
void TuiSession::HandleSuspendSignal() {
  impl_->controller.HandleSuspendSignal();
}
void TuiSession::ShowOAuthPrompt(std::string_view server_name,
                                 std::string_view url) {
  impl_->controller.ShowOAuthPrompt(server_name, url);
}
bool TuiSession::ExitRequested() const noexcept {
  return impl_->controller.ExitRequested();
}
int TuiSession::ExitCode() const noexcept {
  return impl_->controller.ExitCode();
}

}  // namespace pike::tui
