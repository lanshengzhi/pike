#pragma once

#include "pike/frontend/TerminalText.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::cli::detail {

inline void WriteForkSnapshotFields(pike::json::Writer& w,
                                    const session::ForkSnapshotResult& result) {
  w.Field("session_id", result.session_id);
  w.Field("session_locator", result.session_locator);
  if (!result.source_notice.empty())
    w.Field("source_notice", result.source_notice);
  if (result.active_cursor && !result.active_cursor->empty()) {
    w.Field("active_cursor", *result.active_cursor);
  } else {
    w.NullField("active_cursor");
  }
}

inline void EmitLine(std::string_view text, FILE* stream = stdout) {
  frontend::WriteOutputLine(stream, text);
}

inline void EmitOut(std::string_view text, std::string* capture = nullptr) {
  if (capture != nullptr) {
    capture->append(text).push_back('\n');
    return;
  }
  EmitLine(text, stdout);
}

inline void EmitErr(std::string_view text, std::string* capture = nullptr) {
  if (capture != nullptr) {
    capture->append(text).push_back('\n');
    return;
  }
  EmitLine(text, stderr);
}

template <typename Range>
[[nodiscard]] inline std::string JoinStrings(const Range& items,
                                             std::string_view sep) {
  std::string out;
  bool first = true;
  for (const auto& item : items) {
    if (!first) out.append(sep);
    first = false;
    out.append(item);
  }
  return out;
}

[[nodiscard]] inline bool IsTruthyEnvFlag(std::string_view value) noexcept {
  return pike::EqualsIgnoreCaseAscii(value, "1") ||
         pike::EqualsIgnoreCaseAscii(value, "true") ||
         pike::EqualsIgnoreCaseAscii(value, "yes");
}

template <typename IntT>
[[nodiscard]] inline std::optional<IntT> ParseUnsignedInt(
    std::string_view text) noexcept {
  if (text.empty()) return std::nullopt;
  IntT value{};
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  return (ec == std::errc{} && ptr == text.data() + text.size())
             ? std::optional<IntT>{value}
             : std::nullopt;
}

[[nodiscard]] inline std::optional<double> ParsePositiveSeconds(
    std::string_view text) noexcept {
  if (text.empty()) return std::nullopt;
  double value = 0.0;
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  return (ec == std::errc{} && ptr == text.data() + text.size() &&
          std::isfinite(value) && value > 0.0)
             ? std::optional<double>{value}
             : std::nullopt;
}

[[nodiscard]] inline std::optional<std::uint16_t> ParsePortNumber(
    std::string_view text) noexcept {
  const auto port = ParseUnsignedInt<std::uint32_t>(text);
  return (port && *port >= 1U && *port <= 65535U)
             ? std::optional<std::uint16_t>{static_cast<std::uint16_t>(*port)}
             : std::nullopt;
}

[[nodiscard]] inline std::chrono::milliseconds SecondsToMs(
    double seconds) noexcept {
  return std::chrono::milliseconds{std::max<std::int64_t>(
      1, static_cast<std::int64_t>(std::llround(seconds * 1000.0)))};
}

[[nodiscard]] inline pike::Result<std::string> ReadAllFromFd(
    int fd, std::string_view label = "stdin") {
  std::string content;
  std::array<char, 8192> buf{};
  while (true) {
    const ssize_t n = ::read(fd, buf.data(), buf.size());
    if (n > 0) {
      content.append(buf.data(), static_cast<std::size_t>(n));
    } else if (n == 0) {
      return content;
    } else if (errno != EINTR) {
      return pike::Fail(
          pike::ErrorCode::kIoError,
          pike::StrCat({"failed to read ", label, ": ", std::strerror(errno)}));
    }
  }
}

[[nodiscard]] inline std::size_t DisplayWidth(std::string_view text) noexcept {
  std::size_t width = 0;
  for (const char ch : text) {
    if ((static_cast<unsigned char>(ch) & 0xC0U) != 0x80U) ++width;
  }
  return width;
}

[[nodiscard]] inline std::vector<std::string> FormatTableLines(
    std::span<const std::vector<std::string>> rows,
    std::string_view indent = {}, bool pad_last_col = false) {
  if (rows.empty()) return {};
  const std::size_t cols = rows.front().size();
  std::vector<std::size_t> widths(cols, 0);
  for (const auto& row : rows) {
    for (std::size_t c = 0; c < cols && c < row.size(); ++c) {
      widths[c] = std::max(widths[c], DisplayWidth(row[c]));
    }
  }
  std::vector<std::string> lines;
  lines.reserve(rows.size());
  for (const auto& row : rows) {
    std::string line{indent};
    for (std::size_t c = 0; c < cols && c < row.size(); ++c) {
      if (c > 0) line += "  ";
      line += row[c];
      if (pad_last_col || c + 1 < cols) {
        if (const std::size_t w = DisplayWidth(row[c]); w < widths[c]) {
          line.append(widths[c] - w, ' ');
        }
      }
    }
    lines.push_back(std::move(line));
  }
  return lines;
}

enum class ArgKind : std::uint8_t {
  kFlag = 0,
  kValue,
  kOptionalValue,
  kOptionalEqualsValue,
  kMultiValue
};
enum class ArgErrorStyle : std::uint8_t { kTopLevel = 0, kSubcommand };

struct ArgSpec {
  using Callback = std::function<pike::Status(std::string_view)>;
  std::string_view long_name{}, short_name{}, alt_name{}, value_name{},
      description{};
  ArgKind kind{ArgKind::kFlag};
  bool* flag_target{nullptr};
  std::optional<std::string>* opt_target{nullptr};
  std::string* str_target{nullptr};
  std::vector<std::string>* multi_target{nullptr};
  Callback callback{};

  static ArgSpec Flag(std::string_view l, bool* target, std::string_view s = {},
                      std::string_view d = {}, std::string_view alt = {}) {
    return {.long_name = l,
            .short_name = s,
            .alt_name = alt,
            .description = d,
            .flag_target = target};
  }
  static ArgSpec FlagCb(std::string_view l, Callback cb,
                        std::string_view s = {}, std::string_view d = {}) {
    return {.long_name = l,
            .short_name = s,
            .description = d,
            .callback = std::move(cb)};
  }
  static ArgSpec Opt(std::string_view l, std::optional<std::string>* target,
                     std::string_view v = {}, std::string_view d = {},
                     std::string_view s = {}) {
    return {.long_name = l,
            .short_name = s,
            .value_name = v,
            .description = d,
            .kind = ArgKind::kValue,
            .opt_target = target};
  }
  static ArgSpec Str(std::string_view l, std::string* target) {
    return {.long_name = l, .kind = ArgKind::kValue, .str_target = target};
  }
  static ArgSpec Multi(std::string_view l, std::vector<std::string>* target,
                       std::string_view v = {}, std::string_view d = {},
                       std::string_view s = {}) {
    return {.long_name = l,
            .short_name = s,
            .value_name = v,
            .description = d,
            .kind = ArgKind::kMultiValue,
            .multi_target = target};
  }
  static ArgSpec ValueCb(std::string_view l, Callback cb,
                         ArgKind k = ArgKind::kValue) {
    return {.long_name = l, .kind = k, .callback = std::move(cb)};
  }
};

struct ParseArgsConfig {
  bool allow_equals{true}, allow_dashdash{false}, stop_on_help{true},
      stop_on_version{false}, allow_positionals{true};
  ArgErrorStyle error_style{ArgErrorStyle::kSubcommand};
};

struct ParseArgsOutcome {
  bool help_requested{false}, version_requested{false};
  std::vector<std::string> positionals{};
};

inline void AppendHelpRow(std::string& out, std::string_view left,
                          std::string_view desc) {
  out += "  ";
  out += left;
  if (left.size() < 26) out.append(26 - left.size(), ' ');
  out += ' ';
  out += desc;
  out += '\n';
}

inline pike::Status ApplyArgValue(const ArgSpec& spec, std::string_view val) {
  if (spec.opt_target) *spec.opt_target = std::string{val};
  if (spec.str_target) *spec.str_target = std::string{val};
  if (spec.multi_target) spec.multi_target->emplace_back(val);
  return spec.callback ? spec.callback(val) : pike::Ok();
}

inline pike::Result<bool> TryMatchArgSpec(
    std::string_view arg, std::span<const std::string_view> args,
    std::size_t& i, std::span<const ArgSpec> specs,
    const ParseArgsConfig& cfg) {
  for (const ArgSpec& spec : specs) {
    const bool exact = (!spec.long_name.empty() && arg == spec.long_name) ||
                       (!spec.short_name.empty() && arg == spec.short_name) ||
                       (!spec.alt_name.empty() && arg == spec.alt_name);
    if (exact) {
      if (spec.flag_target) *spec.flag_target = true;
      if (spec.kind == ArgKind::kFlag) {
        if (spec.callback) PIKE_TRY(spec.callback({}));
      } else if (spec.kind == ArgKind::kOptionalValue) {
        if (i + 1 < args.size() && !args[i + 1].starts_with('-') &&
            !args[i + 1].starts_with('@')) {
          PIKE_TRY(ApplyArgValue(spec, args[++i]));
        } else if (spec.callback) {
          PIKE_TRY(spec.callback({}));
        }
      } else if (spec.kind == ArgKind::kOptionalEqualsValue) {
        if (spec.callback) {
          PIKE_TRY(spec.callback({}));
        }
      } else {
        if (i + 1 >= args.size()) {
          return pike::Fail(
              pike::ErrorCode::kInvalidArgument,
              cfg.error_style == ArgErrorStyle::kTopLevel
                  ? pike::StrCat({"Error: Option '", arg, "' requires a value"})
                  : pike::StrCat({"Error: missing value for ", arg}));
        }
        PIKE_TRY(ApplyArgValue(spec, args[++i]));
      }
      return true;
    }
    if (cfg.allow_equals && spec.kind != ArgKind::kFlag &&
        !spec.long_name.empty() && arg.starts_with(spec.long_name) &&
        arg.size() > spec.long_name.size() &&
        arg[spec.long_name.size()] == '=') {
      const std::string_view val = arg.substr(spec.long_name.size() + 1);
      if (spec.kind == ArgKind::kOptionalEqualsValue && val.empty()) {
        return pike::Fail(
            pike::ErrorCode::kInvalidArgument,
            cfg.error_style == ArgErrorStyle::kTopLevel
                ? pike::StrCat(
                      {"Error: Option '", spec.long_name, "' requires a value"})
                : pike::StrCat({"Error: missing value for ", spec.long_name}));
      }
      if (spec.flag_target) *spec.flag_target = true;
      if (spec.kind != ArgKind::kOptionalValue || !val.empty() ||
          spec.callback) {
        PIKE_TRY(ApplyArgValue(spec, val));
      }
      return true;
    }
  }
  return false;
}

[[nodiscard]] inline pike::Result<ParseArgsOutcome> ParseArgs(
    std::span<const std::string_view> args, std::span<const ArgSpec> specs,
    const ParseArgsConfig& cfg = {}) {
  auto fail_unknown = [&](std::string_view arg) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        cfg.error_style == ArgErrorStyle::kTopLevel
            ? pike::StrCat({"Error: Unknown option: '", arg, "'"})
            : pike::StrCat({"Error: unknown option '", arg, "'"}));
  };
  ParseArgsOutcome outcome;
  bool end_of_flags = false;
  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string_view arg = args[i];
    if (end_of_flags) {
      outcome.positionals.emplace_back(arg);
      continue;
    }
    if (cfg.allow_dashdash && arg == "--") {
      end_of_flags = true;
      continue;
    }
    if (cfg.stop_on_help && (arg == "-h" || arg == "--help")) {
      outcome.help_requested = true;
      return outcome;
    }
    if (cfg.stop_on_version && (arg == "-v" || arg == "--version")) {
      outcome.version_requested = true;
      return outcome;
    }
    if (!arg.starts_with('-')) {
      if (!cfg.allow_positionals) return fail_unknown(arg);
      outcome.positionals.emplace_back(arg);
      continue;
    }
    PIKE_ASSIGN_OR_RETURN(bool matched,
                          TryMatchArgSpec(arg, args, i, specs, cfg));
    if (!matched) return fail_unknown(arg);
  }
  return outcome;
}

}  // namespace pike::cli::detail
