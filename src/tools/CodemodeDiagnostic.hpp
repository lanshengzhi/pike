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
// up to 16 KiB internally, bounded separately by the executor.
inline constexpr std::size_t kMaxScriptErrorDiagnosticBytes =
    std::size_t{4} * 1024U;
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

// Bounds message and stack into one shared `max_bytes` budget. `message` is
// bounded on its own; `stack` carries the bounded stack lines plus the cut
// notice at its end (or just the notice when stack did not fit). When both
// are non-empty, `message + '\n' + stack` is valid UTF-8, within `max_bytes`,
// and keeps cause, position, and the omission notice.
[[nodiscard]] inline BoundedScriptErrorParts BoundScriptErrorParts(
    std::string_view message, std::string_view stack,
    std::size_t max_bytes = kMaxScriptErrorDiagnosticBytes,
    bool already_truncated = false) {
  if (!already_truncated) {
    BoundedUtf8Text m = BoundUtf8Prefix(message, max_bytes);
    BoundedUtf8Text s = BoundUtf8Prefix(stack, max_bytes);
    const std::size_t total =
        m.text.size() + (s.text.empty() ? 0U : s.text.size() + 1U);
    if (!m.truncated && !s.truncated && total <= max_bytes) {
      return {.message = std::move(m.text),
              .stack = std::move(s.text),
              .truncated = false};
    }
  }

  const std::string_view notice = kScriptErrorCutNotice;
  const std::size_t reserve = notice.size() + 2U;
  const std::size_t content_budget =
      max_bytes > reserve ? max_bytes - reserve : 0U;
  // Reserve up to 1 KiB for stack frames so position survives huge messages.
  const std::size_t stack_budget =
      std::min(stack.size(), std::min(max_bytes / 4U, content_budget));
  std::string stack_part = BoundUtf8Prefix(stack, stack_budget).text;
  if (stack.size() > stack_budget && !stack_part.empty()) {
    const std::size_t nl = stack_part.rfind('\n');
    if (nl != std::string::npos && nl >= stack_budget / 2U) {
      stack_part.resize(nl);
    }
  }

  const std::size_t stack_with_sep =
      stack_part.empty() ? 0U : stack_part.size() + 1U;
  const std::size_t message_budget =
      content_budget > stack_with_sep ? content_budget - stack_with_sep : 0U;
  std::string message_part = BoundUtf8Prefix(message, message_budget).text;

  if (!stack_part.empty()) {
    stack_part.push_back('\n');
  }
  stack_part.append(notice);
  return {.message = std::move(message_part),
          .stack = std::move(stack_part),
          .truncated = true};
}

namespace diagnostic_detail {

[[nodiscard]] inline std::string BoundJoinedDiagnostic(std::string_view diag,
                                                       std::size_t max_bytes) {
  if (diag.size() <= max_bytes) {
    BoundedUtf8Text clean = BoundUtf8Prefix(diag, max_bytes);
    if (!clean.truncated) {
      return std::move(clean.text);
    }
  }
  if (max_bytes <= kScriptErrorCutNotice.size()) {
    return BoundUtf8Prefix(kScriptErrorCutNotice, max_bytes).text;
  }
  std::string out =
      BoundUtf8Prefix(diag, max_bytes - kScriptErrorCutNotice.size() - 1U).text;
  if (!out.empty()) {
    out.push_back('\n');
  }
  out.append(kScriptErrorCutNotice);
  return out;
}

}  // namespace diagnostic_detail

struct PublicScriptErrorDiagnostic {
  std::string diagnostic{};  // Joined diagnostic for body, within max_bytes.
  std::string message{};     // Bounded message summary, within max_bytes.
};

// Joins worker/host message and stack (or stderr/status fallback) into one
// bounded public diagnostic and one bounded summary field. Text that already
// fits clean UTF-8 within budget passes through unchanged with no notice.
[[nodiscard]] inline PublicScriptErrorDiagnostic
BuildPublicScriptErrorDiagnostic(
    std::string_view message, std::string_view stack,
    std::string_view stderr_text, std::string_view status_fallback,
    std::size_t max_bytes = kMaxScriptErrorDiagnosticBytes) {
  BoundedScriptErrorParts parts =
      BoundScriptErrorParts(message, stack, max_bytes);
  std::string joined = std::move(parts.message);
  if (!parts.stack.empty()) {
    if (!joined.empty()) {
      joined.push_back('\n');
    }
    joined.append(parts.stack);
  }
  if (joined.empty()) {
    joined = diagnostic_detail::BoundJoinedDiagnostic(
        stderr_text.empty() ? status_fallback : stderr_text, max_bytes);
  }
  return {.diagnostic = std::move(joined),
          .message = BoundUtf8Prefix(message, max_bytes).text};
}

}  // namespace pike::tools::codemode
