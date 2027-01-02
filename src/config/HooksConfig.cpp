#include "pike/config/HooksConfig.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/config/ToolNames.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/UniqueFd.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace pike::config {

std::string_view HookSourceName(HookSource source) noexcept {
  switch (source) {
    case HookSource::kUser:
      return "user";
    case HookSource::kProject:
      return "project";
    case HookSource::kExplicit:
      return "explicit";
  }
  return "user";
}

std::string_view HookErrorPolicyName(HookErrorPolicy policy) noexcept {
  switch (policy) {
    case HookErrorPolicy::kWarn:
      return "warn";
    case HookErrorPolicy::kDeny:
      return "deny";
  }
  return "warn";
}

std::optional<HookErrorPolicy> ParseHookErrorPolicy(
    std::string_view value) noexcept {
  if (value == "warn") return HookErrorPolicy::kWarn;
  if (value == "deny") return HookErrorPolicy::kDeny;
  return std::nullopt;
}

namespace hooks_cfg_detail {

constexpr std::string_view kUtf8Bom = "\xEF\xBB\xBF";

std::vector<std::string> SplitAlternation(std::string_view pattern) {
  std::vector<std::string> literals;
  std::size_t start = 0;
  while (start <= pattern.size()) {
    const std::size_t bar = pattern.find('|', start);
    if (bar == std::string_view::npos) {
      literals.emplace_back(pattern.substr(start));
      break;
    }
    literals.emplace_back(pattern.substr(start, bar - start));
    start = bar + 1;
  }
  return literals;
}

}  // namespace hooks_cfg_detail

struct HookMatcher::Impl {
  std::string pattern{};
  std::vector<std::string> literals{};
};

HookMatcher::HookMatcher(std::shared_ptr<const Impl> impl) noexcept
    : impl_(std::move(impl)) {}

pike::Result<HookMatcher> HookMatcher::Compile(std::string_view pattern) {
  if (pattern.empty() || pattern == "*") {
    return HookMatcher{};
  }
  auto impl = std::make_shared<Impl>();
  impl->pattern = std::string{pattern};
  impl->literals = hooks_cfg_detail::SplitAlternation(pattern);
  for (const auto& name : impl->literals) {
    const bool group =
        name == "mcp__*" ||
        (name.starts_with("mcp__") && name.ends_with("__*") && name.size() > 8);
    const auto literal =
        std::string_view{name}.substr(0, name.size() - (group ? 1 : 0));
    if (literal.empty() || !std::ranges::all_of(literal, [](char ch) {
          return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                 (ch >= '0' && ch <= '9') || ch == '_';
        })) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "invalid hook matcher: " + name);
    }
  }
  return HookMatcher{std::move(impl)};
}

bool HookMatcher::Matches(std::string_view value,
                          std::string_view service) const noexcept {
  if (!impl_) {
    return true;
  }
  return std::ranges::any_of(
      impl_->literals, [value, service](const auto& name) {
        if (name == value) return true;
        if (service.empty()) return false;
        if (name == "mcp__*") return true;
        return name.starts_with("mcp__") && name.ends_with("__*") &&
               std::string_view{name}.substr(5, name.size() - 8) == service;
      });
}

bool HookMatcher::operator==(const HookMatcher& other) const noexcept {
  if (!impl_ || !other.impl_) {
    return !impl_ && !other.impl_;
  }
  return impl_->pattern == other.impl_->pattern;
}

namespace hooks_cfg_detail {

void AddHookDiag(std::vector<ResourceDiagnostic>& diags,
                 DiagnosticSeverity severity, const std::string& path,
                 std::string message) {
  diags.push_back({.severity = severity,
                   .scope = "hooks",
                   .path = path,
                   .message = std::move(message)});
}

std::string ResolveCommandArg0(const std::string& raw,
                               const std::string& file_base_dir) {
  // Only relative command[0] containing '/' is path-resolved; bare command
  // names stay intact for PATH lookup and absolute paths are untouched.
  if (!raw.empty() && raw.front() != '/' &&
      raw.find('/') != std::string::npos) {
    return ResolvePath(raw, file_base_dir);
  }
  return raw;
}

std::string BasenameOf(const std::string& path) {
  const std::string base = std::filesystem::path{path}.filename().string();
  return base.empty() ? path : base;
}

struct HooksFileLoad {
  HooksConfig config{};
  std::optional<std::uint64_t> max_stop_continuations{};
};

pike::Result<HookDefinition> DecodeAndNormalizeEntry(
    pike::json::View elem, const HookEventSlot& slot, const std::string& path,
    HookSource source, std::size_t index,
    std::span<const std::string> registered) {
  const auto reject = [&](const std::string& detail) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "invalid hook entry in '" + path + "' (" +
                          std::string{slot.name} + "[" + std::to_string(index) +
                          "]): " + detail);
  };
  HookDefinition def{};
  def.timeout_ms = slot.default_timeout_ms;
  def.source = source;
  def.source_path = path;
  if (auto unique = elem.RejectDuplicateKeys(); !unique)
    return reject(unique.error().message);
  for (auto key : {"sandbox", "env"}) {
    if (auto object = elem.Find(key); object) {
      if (auto unique = object.RejectDuplicateKeys(); !unique)
        return reject(unique.error().message);
    }
  }
  const pike::Status st = pike::json::FromJson(
      elem, def,
      {.unknown_keys = pike::json::UnknownKeyPolicy::kReject,
       .invalid_fields = pike::json::InvalidFieldPolicy::kFail});
  if (!st.has_value()) {
    return reject(st.error().message);
  }
  if (def.command.empty() || def.command[0].empty()) {
    return reject(
        "command must be a non-empty string array with non-empty command[0]");
  }
  if (std::ranges::any_of(def.command,
                          [](const auto& arg) { return arg.contains('\0'); })) {
    return reject("command contains NUL");
  }
  if (def.name.size() > 128 || def.env.size() > 128)
    return reject("Hook name or environment exceeds its limit");
  std::size_t bytes = 0;
  for (const auto& arg : def.command) bytes += arg.size() + 1;
  for (const auto& [key, value] : def.env) {
    bytes += key.size() + value.size() + 2;
    if (key.empty() || key.contains('=') || key.contains('\0') ||
        value.contains('\0') || key.starts_with("PIKE_")) {
      return reject("invalid or reserved Hook environment variable");
    }
  }
  if (bytes > std::size_t{128} * 1024U || def.command[0].size() > 4096)
    return reject("Hook command or environment exceeds its limit");
  if (def.sandbox && std::ranges::any_of(def.sandbox->writable_paths,
                                         [](const auto& path_value) {
                                           return path_value.empty() ||
                                                  path_value.size() > 4096 ||
                                                  path_value.contains('\0');
                                         })) {
    return reject("invalid sandbox writable path");
  }
  if (elem.Contains("match") && slot.name != "pre_tool_use" &&
      slot.name != "post_tool_use") {
    return reject("match is only available on tool events");
  }
  std::string pattern;
  for (const auto& name : def.match) {
    if (name == "*" && def.match.size() > 1)
      return reject("all tools cannot be combined with other names");
    if (name.starts_with("mcp__") && name != "mcp__*") {
      const auto suffix = std::string_view{name}.substr(5);
      const auto separator = suffix.find("__");
      if (separator == std::string_view::npos || separator == 0 ||
          separator + 2 == suffix.size()) {
        return reject("invalid MCP Hook selection: " + name);
      }
    }
    if (name.empty() || name.contains('|'))
      return reject("expected an exact name or whole group");
    if (name != "*" && !std::ranges::contains(tool_names::kKnown, name) &&
        !std::ranges::contains(registered, name) &&
        !name.starts_with("mcp__")) {
      return reject("unknown Hook tool: " + name);
    }
    if (!pattern.empty()) pattern += '|';
    pattern += name;
  }
  auto matcher = HookMatcher::Compile(pattern);
  if (!matcher.has_value()) {
    return reject(matcher.error().message);
  }

  const std::string file_dir =
      std::filesystem::path{path}.parent_path().string();
  def.command[0] = ResolveCommandArg0(def.command[0], file_dir);
  if (def.name.empty()) {
    def.name = BasenameOf(def.command[0]);
  }
  if (def.name.size() > 128) return reject("Hook name exceeds 128 bytes");
  def.compiled_matcher = std::move(*matcher);

  const bool advisory = def.is_async || !slot.allow_deny_on_error;
  if (elem.Contains("on_error") &&
      (def.is_async ||
       (slot.name != "user_prompt_submit" && slot.name != "stop"))) {
    return reject(
        "on_error is only available for synchronous prompt and stop checks");
  }
  if (!elem.Contains("on_error")) {
    def.on_error = advisory ? HookErrorPolicy::kWarn : HookErrorPolicy::kDeny;
  }
  return def;
}

pike::Result<std::optional<std::uint64_t>> DecodeMaxStopContinuations(
    pike::json::View root) {
  const pike::json::View ms = root.Find("max_stop_continuations");
  if (!ms) {
    return std::optional<std::uint64_t>{};
  }
  const auto value = ms.AsUint64();
  if (!value.has_value() || *value > 32) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "max_stop_continuations must be between 0 and 32");
  }
  return value;
}

pike::Result<HooksFileLoad> ReadHooksFile(
    const std::string& path, HookSource source,
    std::span<const std::string> registered,
    const std::string& project_root = {}) {
  const auto reject = [&](pike::ErrorCode code, const std::string& detail) {
    return pike::Fail(code, "hooks config file '" + path + "': " + detail);
  };
  if (path.size() > 4096 || path.contains('\0'))
    return reject(pike::ErrorCode::kInvalidArgument,
                  "invalid Hook config path");
  std::error_code ec;
  const auto status = std::filesystem::symlink_status(path, ec);
  if (status.type() == std::filesystem::file_type::not_found &&
      source != HookSource::kExplicit) {
    return HooksFileLoad{};
  }
  if (project_root.empty()) {
    if (ec || !std::filesystem::is_regular_file(path, ec)) {
      return reject(status.type() == std::filesystem::file_type::not_found
                        ? pike::ErrorCode::kNotFound
                        : pike::ErrorCode::kIoError,
                    "file not found, unreadable or not a regular file");
    }
  }
  auto raw = project_root.empty() ? pike::ReadFileToString(path, 1U << 20)
                                  : pike::ReadFileWithin(project_root, path,
                                                         std::size_t{1} << 20);
  if (!raw) return reject(raw.error().code, raw.error().message);
  std::string text = std::move(*raw);
  if (text.starts_with(kUtf8Bom)) {
    text.erase(0, kUtf8Bom.size());
  }

  auto doc = pike::json::ParseDoc(text);
  if (!doc.has_value()) {
    return reject(pike::ErrorCode::kParseError, doc.error().message);
  }
  const auto root = doc->Root();
  if (!root.IsObject())
    return reject(pike::ErrorCode::kInvalidArgument,
                  "expected a top-level JSON object");
  auto ms_res = DecodeMaxStopContinuations(root);
  if (!ms_res) return reject(ms_res.error().code, ms_res.error().message);
  const auto hooks_obj = root.Find("hooks");
  const auto events_view = hooks_obj;
  if (hooks_obj && !events_view.IsObject())
    return reject(pike::ErrorCode::kInvalidArgument,
                  "'hooks' must be an object");
  if (auto unique = root.RejectDuplicateKeys(); !unique)
    return reject(unique.error().code, unique.error().message);
  for (auto it = root.ObjectIter(); it.Next();) {
    const auto key = it.Key();
    if (key != "max_stop_continuations" && key != "hooks") {
      return reject(pike::ErrorCode::kInvalidArgument,
                    "unknown field '" + std::string{key} + "'");
    }
  }
  if (hooks_obj) {
    if (auto unique = events_view.RejectDuplicateKeys(); !unique)
      return reject(unique.error().code, unique.error().message);
    for (auto it = events_view.ObjectIter(); it.Next();) {
      if (!FindHookEventSlot(it.Key()))
        return reject(pike::ErrorCode::kInvalidArgument,
                      "unknown hook event '" + std::string{it.Key()} + "'");
    }
  }
  HooksFileLoad out{};
  out.config.max_stop_continuations = 3;
  for (const auto& slot : HookEventSlots()) {
    if (!events_view) break;
    const pike::json::View arr = events_view.Find(slot.name);
    if (!arr) {
      continue;
    }
    if (!arr.IsArray() || arr.Size() > 64) {
      return reject(pike::ErrorCode::kInvalidArgument,
                    "hook event '" + std::string{slot.name} +
                        "' must be an array of at most 64 entries");
    }
    auto& dest = out.config.*(slot.member);
    for (std::size_t i = 0; i < arr.Size(); ++i) {
      PIKE_ASSIGN_OR_RETURN(
          auto def, DecodeAndNormalizeEntry(arr.At(i), slot, path, source, i,
                                            registered));
      dest.push_back(std::move(def));
    }
  }
  out.max_stop_continuations = std::move(*ms_res);
  return out;
}

pike::Status MergeHooksFile(HooksConfig& dst, HooksFileLoad src,
                            HookSource source) {
  std::size_t total = 0;
  for (const auto& slot : HookEventSlots()) {
    auto& from = src.config.*(slot.member);
    auto& to = dst.*(slot.member);
    total += from.size() + to.size();
    if (total > 128 || from.size() + to.size() > 64) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "too many Hook definitions");
    }
    to.insert(to.end(), std::make_move_iterator(from.begin()),
              std::make_move_iterator(from.end()));
  }
  if (src.max_stop_continuations.has_value()) {
    const auto limit = *src.max_stop_continuations;
    dst.max_stop_continuations =
        source == HookSource::kProject
            ? std::min(dst.max_stop_continuations, limit)
            : limit;
  }
  return pike::Ok();
}

}  // namespace hooks_cfg_detail

const std::array<HookEventSlot, 5>& HookEventSlots() noexcept {
  static constexpr std::array<HookEventSlot, 5> kSlots{{
      {"pre_tool_use", &HooksConfig::pre_tool_use, 2000, true},
      {"post_tool_use", &HooksConfig::post_tool_use, 5000, false},
      {"user_prompt_submit", &HooksConfig::user_prompt_submit, 2000, true},
      {"pre_compact", &HooksConfig::pre_compact, 2000, false},
      {"stop", &HooksConfig::stop, 30000, true},
  }};
  return kSlots;
}

const HookEventSlot* FindHookEventSlot(std::string_view name) noexcept {
  for (const auto& slot : HookEventSlots()) {
    if (slot.name == name) return &slot;
  }
  return nullptr;
}

pike::Result<LoadedHooksConfig> LoadHooksConfig(
    const LoadHooksConfigOptions& options) {
  LoadedHooksConfig out{};
  if (options.no_hooks && !options.explicit_path.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "--hooks cannot be combined with --no-hooks");
  }
  if (options.no_hooks) {
    return out;
  }

  const std::string cwd = ResolvePath(options.cwd);
  const auto merge = [&](const std::string& path,
                         HookSource source) -> pike::Status {
    PIKE_ASSIGN_OR_RETURN(
        auto file, hooks_cfg_detail::ReadHooksFile(
                       path, source, options.registered_tool_names,
                       source == HookSource::kProject ? cwd : std::string{}));
    return hooks_cfg_detail::MergeHooksFile(out.config, std::move(file),
                                            source);
  };
  if (!options.explicit_path.empty()) {
    PIKE_TRY(
        merge(ResolvePath(options.explicit_path, cwd), HookSource::kExplicit));
    return out;
  }
  std::string user_path;
  if (auto config_dir = ResolveConfigDir(options.config_dir); config_dir) {
    user_path = UserHooksConfigPath(*config_dir);
    PIKE_TRY(merge(user_path, HookSource::kUser));
  } else if (config_dir.error().code != pike::ErrorCode::kNotFound) {
    return std::unexpected(config_dir.error());
  }
  const std::string project_path = ProjectHooksConfigPath(cwd);
  if (project_path != user_path) {
    if (options.project_trusted) {
      PIKE_TRY(merge(project_path, HookSource::kProject));
    } else {
      std::error_code ec;
      if (std::filesystem::exists(project_path, ec)) {
        hooks_cfg_detail::AddHookDiag(
            out.diagnostics, DiagnosticSeverity::kWarning, project_path,
            "skipped project hooks.json because project is not trusted "
            "(Project Trust not granted): " +
                project_path);
      }
    }
  }
  return out;
}

}  // namespace pike::config

namespace pike::json {

pike::Status JsonValueCodec<pike::config::HookErrorPolicy>::Decode(
    View val, pike::config::HookErrorPolicy& out) {
  const auto s = val.AsString();
  if (!s.has_value()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "on_error must be one of 'warn' or 'deny'");
  }
  const auto parsed = pike::config::ParseHookErrorPolicy(*s);
  if (!parsed.has_value()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "invalid on_error value '" + std::string{*s} +
                          "' (expected 'warn' or 'deny')");
  }
  out = *parsed;
  return pike::Ok();
}

void JsonValueCodec<pike::config::HookErrorPolicy>::Encode(
    Writer& writer, const pike::config::HookErrorPolicy& val) {
  writer.Elem(pike::config::HookErrorPolicyName(val));
}

void JsonValueCodec<pike::config::HookErrorPolicy>::WriteSchema(
    Writer& writer, const FieldOptions& /*opts*/) {
  writer.BeginObject();
  writer.Field("type", "string");
  writer.BeginArray("enum");
  writer.Elem("warn");
  writer.Elem("deny");
  writer.EndArray();
  writer.EndObject();
}

}  // namespace pike::json
