#pragma once

#include "pike/support/Utf8.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace pike::tools::codemode {

// L6 Q129 and L4 Q376: each public script error diagnostic shares 4 KiB of
// UTF-8 across message, stack/location, and omission notices. Kept internal
// (no setting or directive knob per L6 Q131). Worker stderr remains retained
// up to 16 KiB internally; the public error_message summary field is kept to
// its own 1 KiB bound (with cut notice when cut) so it never mirrors 4 KiB.
inline constexpr std::size_t kMaxScriptErrorDiagnosticBytes =
    std::size_t{4} * 1024U;
inline constexpr std::size_t kMaxScriptErrorSummaryBytes =
    std::size_t{1} * 1024U;
inline constexpr std::string_view kScriptErrorCutNotice =
    "[error diagnostic truncated: cut to fit the 4 KiB limit]";

struct BoundedUtf8Text {
  std::string text{};
  bool truncated{false};
};

// Sanitizes only a bounded window of `raw` (never scanning or copying a huge
// error in full beyond `max_bytes` input bytes) and cuts on a valid UTF-8 code
// point boundary within `max_bytes`. Reports whether bytes were omitted or
// dropped by boundary/sanitization trimming.
[[nodiscard]] inline BoundedUtf8Text BoundUtf8Prefix(std::string_view raw,
                                                     std::size_t max_bytes) {
  const std::size_t window = std::min(raw.size(), max_bytes);
  std::string clean = pike::utf8::SanitizePerByte(raw.substr(0U, window));
  const std::size_t cut = pike::utf8::SafeCutHead(clean, max_bytes);
  BoundedUtf8Text out{};
  out.truncated = raw.size() > window || cut < clean.size();
  clean.resize(cut);
  out.text = std::move(clean);
  return out;
}

[[nodiscard]] inline std::string_view ViewOrEmpty(
    const std::optional<std::string>& value) noexcept {
  return value.has_value() ? std::string_view{*value} : std::string_view{};
}

struct BoundedScriptErrorParts {
  std::string message{};
  std::string stack{};
  bool truncated{false};
};

namespace diagnostic_detail {

[[nodiscard]] inline std::string BoundStackLinePrefix(std::string_view stack,
                                                      std::size_t max_bytes) {
  std::string prefix = BoundUtf8Prefix(stack, max_bytes).text;
  if (stack.size() > max_bytes && !prefix.empty()) {
    const std::size_t nl = prefix.rfind('\n');
    if (nl != std::string::npos && nl >= max_bytes / 2U) {
      prefix.resize(nl);
    }
  }
  return prefix;
}

// Appends kScriptErrorCutNotice inside max_bytes (one optional '\n' before it)
// to `text` (already within `prefix_budget` of max_bytes).
[[nodiscard]] inline std::string BoundTextWithNotice(std::string text,
                                                     std::size_t max_bytes) {
  const std::string_view notice = kScriptErrorCutNotice;
  if (!text.empty() && max_bytes > notice.size() &&
      text.size() <= max_bytes - notice.size() - 1U) {
    text.push_back('\n');
    text.append(notice);
    return text;
  }
  if (max_bytes <= notice.size()) {
    return BoundUtf8Prefix(notice, max_bytes).text;
  }
  std::string out = BoundUtf8Prefix(text, max_bytes - notice.size() - 1U).text;
  if (!out.empty()) {
    out.push_back('\n');
  }
  out.append(notice);
  return out;
}

[[nodiscard]] inline std::string BoundJoinedDiagnostic(std::string_view diag) {
  BoundedUtf8Text clean = BoundUtf8Prefix(diag, kMaxScriptErrorDiagnosticBytes);
  if (!clean.truncated) {
    return std::move(clean.text);
  }
  return BoundTextWithNotice(std::move(clean.text),
                             kMaxScriptErrorDiagnosticBytes);
}

[[nodiscard]] inline std::string BoundMessageSummary(std::string_view message) {
  BoundedUtf8Text clean = BoundUtf8Prefix(message, kMaxScriptErrorSummaryBytes);
  if (!clean.truncated) {
    return std::move(clean.text);
  }
  return BoundTextWithNotice(std::move(clean.text),
                             kMaxScriptErrorSummaryBytes);
}

}  // namespace diagnostic_detail

// Bounds message and stack into one shared 4 KiB budget. `message` is bounded
// on its own; `stack` carries bounded stack lines plus the cut notice at its
// end (or just the notice when stack did not fit). Joining non-empty `message`
// and `stack` with '\n' is valid UTF-8, within 4 KiB, and keeps cause,
// position, and exactly one omission notice.
[[nodiscard]] inline BoundedScriptErrorParts BoundScriptErrorParts(
    std::string_view message, std::string_view stack,
    bool already_truncated = false) {
  constexpr std::size_t kMaxBytes = kMaxScriptErrorDiagnosticBytes;
  if (!already_truncated) {
    BoundedUtf8Text m = BoundUtf8Prefix(message, kMaxBytes);
    BoundedUtf8Text s = BoundUtf8Prefix(stack, kMaxBytes);
    const std::size_t sep = (m.text.empty() || s.text.empty()) ? 0U : 1U;
    const std::size_t total = m.text.size() + s.text.size() + sep;
    if (!m.truncated && !s.truncated && total <= kMaxBytes) {
      return {.message = std::move(m.text),
              .stack = std::move(s.text),
              .truncated = false};
    }
  }

  // Reserve notice plus at most two '\n' separators in every arrangement.
  const std::size_t reserve = kScriptErrorCutNotice.size() + 2U;
  const std::size_t content_budget =
      kMaxBytes > reserve ? kMaxBytes - reserve : 0U;
  // Reserve up to 1 KiB of stack so position survives a huge message.
  const std::size_t initial_stack_budget =
      std::min(stack.size(), std::min(kMaxBytes / 4U, content_budget));
  std::string stack_part =
      diagnostic_detail::BoundStackLinePrefix(stack, initial_stack_budget);

  const std::size_t stack_with_sep =
      stack_part.empty() ? 0U : stack_part.size() + 1U;
  const std::size_t message_budget =
      content_budget > stack_with_sep ? content_budget - stack_with_sep : 0U;
  std::string message_part = BoundUtf8Prefix(message, message_budget).text;

  // Give stack whatever budget the message did not use (e.g. stack-only
  // errors) so frames fill the shared budget without exceeding it.
  const std::size_t used_before_stack =
      kScriptErrorCutNotice.size() + 2U + message_part.size();
  const std::size_t final_stack_budget =
      kMaxBytes > used_before_stack ? kMaxBytes - used_before_stack : 0U;
  if (final_stack_budget > stack_part.size()) {
    stack_part =
        diagnostic_detail::BoundStackLinePrefix(stack, final_stack_budget);
  }

  return {.message = std::move(message_part),
          .stack = diagnostic_detail::BoundTextWithNotice(std::move(stack_part),
                                                          kMaxBytes),
          .truncated = true};
}

struct PublicScriptErrorDiagnostic {
  std::string diagnostic{};  // Joined diagnostic for body, <= 4 KiB UTF-8.
  std::string message{};     // Bounded message summary, <= 1 KiB UTF-8.
};

// Joins worker/host message and stack (or stderr/status fallback) into one
// bounded public diagnostic with at most one cut notice, and one bounded
// message summary that also says cut when it was cut. Text that already fits
// clean UTF-8 within budget passes through unchanged with no notice.
[[nodiscard]] inline PublicScriptErrorDiagnostic
BuildPublicScriptErrorDiagnostic(std::string_view message,
                                 std::string_view stack,
                                 std::string_view stderr_text,
                                 std::string_view status_fallback) {
  BoundedScriptErrorParts parts = BoundScriptErrorParts(message, stack);
  std::string joined = parts.message;
  if (!parts.stack.empty()) {
    if (!joined.empty()) {
      joined.push_back('\n');
    }
    joined.append(parts.stack);
  }
  if (joined.empty()) {
    joined = diagnostic_detail::BoundJoinedDiagnostic(
        stderr_text.empty() ? status_fallback : stderr_text);
  }
  return {.diagnostic = std::move(joined),
          .message = diagnostic_detail::BoundMessageSummary(message)};
}

}  // namespace pike::tools::codemode
