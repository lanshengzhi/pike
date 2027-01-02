#include "pike/config/HooksConfig.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/Regex.hpp"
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
    case HookErrorPolicy::kIgnore:
      return "ignore";
  }
  return "warn";
}

std::optional<HookErrorPolicy> ParseHookErrorPolicy(
    std::string_view value) noexcept {
  if (value == "warn") return HookErrorPolicy::kWarn;
  if (value == "deny") return HookErrorPolicy::kDeny;
  if (value == "ignore") return HookErrorPolicy::kIgnore;
  return std::nullopt;
}

namespace hooks_cfg_detail {

constexpr std::string_view kUtf8Bom = "\xEF\xBB\xBF";

// Character set allowed for tier-2 exact literal alternation.
bool IsExactAlternationChars(std::string_view pattern) noexcept {
  return std::ranges::all_of(pattern, [](char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
           (ch >= '0' && ch <= '9') || ch == '_' || ch == '|';
  });
}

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
  enum class Tier : std::uint8_t { kExact = 0, kRegex };

  Tier tier{Tier::kExact};
  std::string pattern{};
  std::vector<std::string> literals{};
  std::optional<pike::Regex> regex{};
};

HookMatcher::HookMatcher(std::shared_ptr<const Impl> impl) noexcept
    : impl_(std::move(impl)) {}

pike::Result<HookMatcher> HookMatcher::Compile(std::string_view pattern) {
  if (pattern.empty() || pattern == "*") {
    return HookMatcher{};
  }
  auto impl = std::make_shared<Impl>();
  impl->pattern = std::string{pattern};
  if (hooks_cfg_detail::IsExactAlternationChars(pattern)) {
    impl->tier = Impl::Tier::kExact;
    impl->literals = hooks_cfg_detail::SplitAlternation(pattern);
  } else {
    impl->tier = Impl::Tier::kRegex;
    auto compiled = pike::Regex::Compile(pattern, {});
    if (!compiled.has_value()) {
      return pike::Fail(compiled.error().code, compiled.error().message);
    }
    impl->regex.emplace(std::move(*compiled));
  }
  return HookMatcher{std::move(impl)};
}

bool HookMatcher::Matches(std::string_view value) const noexcept {
  if (!impl_) {
    return true;
  }
  if (impl_->tier == Impl::Tier::kExact) {
    for (const std::string& lit : impl_->literals) {
      if (lit == value) {
        return true;
      }
    }
    return false;
  }
  return impl_->regex.has_value() && impl_->regex->IsMatch(value);
}

bool HookMatcher::operator==(const HookMatcher& other) const noexcept {
  if (!impl_ || !other.impl_) {
    return !impl_ && !other.impl_;
  }
  return impl_->tier == other.impl_->tier &&
         impl_->pattern == other.impl_->pattern;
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
  bool valid{false};
  HooksConfig config{};
  std::optional<std::uint64_t> max_stop_continuations{};
};

pike::Result<HooksFileLoad> RejectFile(bool fail_fast, pike::ErrorCode code,
                                       const std::string& path,
                                       const std::string& detail,
                                       std::vector<ResourceDiagnostic>& diags) {
  if (fail_fast) {
    return pike::Fail(code, "hooks config file '" + path + "': " + detail);
  }
  AddHookDiag(diags, DiagnosticSeverity::kError, path, detail);
  return HooksFileLoad{};
}

struct EntryDecodeResult {
  bool keep{false};
  HookDefinition def{};
};

pike::Result<EntryDecodeResult> RejectEntry(
    bool fail_fast, const std::string& path, const std::string& label,
    const std::string& detail, std::vector<ResourceDiagnostic>& diags) {
  if (fail_fast) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "invalid hook entry in '" + path + "' (" + label + "): " + detail);
  }
  AddHookDiag(diags, DiagnosticSeverity::kWarning, path,
              "skipping invalid hook entry " + label + ": " + detail);
  return EntryDecodeResult{};
}

pike::Result<EntryDecodeResult> DecodeAndNormalizeEntry(
    pike::json::View elem, const HookEventSlot& slot, const std::string& path,
    HookSource source, std::size_t index, bool fail_fast,
    std::vector<ResourceDiagnostic>& diags) {
  HookDefinition def{};
  def.timeout_ms = slot.default_timeout_ms;
  def.source = source;
  def.source_path = path;
  const std::string label =
      std::string{slot.name} + "[" + std::to_string(index) + "]";

  const pike::Status st = pike::json::FromJson(
      elem, def,
      {.unknown_keys = pike::json::UnknownKeyPolicy::kReject,
       .invalid_fields = pike::json::InvalidFieldPolicy::kFail});
  if (!st.has_value()) {
    return RejectEntry(fail_fast, path, label, st.error().message, diags);
  }
  if (def.command.empty() || def.command[0].empty()) {
    return RejectEntry(
        fail_fast, path, label,
        "command must be a non-empty string array with non-empty command[0]",
        diags);
  }
  auto matcher = HookMatcher::Compile(def.matcher);
  if (!matcher.has_value()) {
    return RejectEntry(fail_fast, path, label, matcher.error().message, diags);
  }

  const std::string file_dir =
      std::filesystem::path{path}.parent_path().string();
  def.command[0] = ResolveCommandArg0(def.command[0], file_dir);
  if (def.name.empty()) {
    def.name = BasenameOf(def.command[0]);
  }
  def.compiled_matcher = std::move(*matcher);

  if (!slot.allow_deny_on_error && def.on_error == HookErrorPolicy::kDeny) {
    AddHookDiag(
        diags, DiagnosticSeverity::kWarning, path,
        "hook '" + def.name + "' on " + std::string{slot.name} +
            " specifies on_error 'deny', which is not supported on this "
            "event; downgraded to 'warn'");
    def.on_error = HookErrorPolicy::kWarn;
  }

  return EntryDecodeResult{.keep = true, .def = std::move(def)};
}

pike::Result<std::optional<std::uint64_t>> DecodeMaxStopContinuations(
    pike::json::View root) {
  const pike::json::View ms = root.Find("max_stop_continuations");
  if (!ms) {
    return std::optional<std::uint64_t>{};
  }
  const auto value = ms.AsUint64();
  if (!value.has_value()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "max_stop_continuations must be a non-negative integer "
                      "(0 = unlimited)");
  }
  return value;
}

pike::Result<std::optional<HookSandboxConfig>> DecodeTopLevelSandbox(
    pike::json::View root) {
  const pike::json::View sandbox_view = root.Find("sandbox");
  if (!sandbox_view) {
    return std::optional<HookSandboxConfig>{};
  }
  HookSandboxConfig sandbox{};
  const pike::Status st = pike::json::FromJson(
      sandbox_view, sandbox,
      {.unknown_keys = pike::json::UnknownKeyPolicy::kReject,
       .invalid_fields = pike::json::InvalidFieldPolicy::kFail});
  if (!st.has_value()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "invalid top-level 'sandbox': " + st.error().message);
  }
  return sandbox;
}

// Loads one hooks.json file. In `fail_fast` mode any missing/unreadable or
// invalid file/entry returns an error immediately. Otherwise returns a
// non-`valid` `HooksFileLoad` for missing or file-invalid files after recording
// diagnostics, skipping only invalid entries within a valid file.
pike::Result<HooksFileLoad> ReadHooksFile(
    const std::string& path, HookSource source, bool fail_fast,
    std::vector<ResourceDiagnostic>& diags) {
  std::error_code ec;
  const bool exists = std::filesystem::exists(std::filesystem::path{path}, ec);
  if (!exists || ec) {
    if (fail_fast) {
      return RejectFile(true, pike::ErrorCode::kNotFound, path,
                        "file not found or unreadable", diags);
    }
    return HooksFileLoad{};
  }

  auto raw = source == HookSource::kProject
                 ? pike::ReadFileWithin(std::filesystem::path{path}
                                            .parent_path()
                                            .parent_path()
                                            .string(),
                                        path, 1024U * 1024U)
                 : pike::ReadFileToString(path);
  if (!raw.has_value()) {
    return RejectFile(fail_fast, pike::ErrorCode::kNotFound, path,
                      "failed to read hooks file: " + raw.error().message,
                      diags);
  }
  std::string text = std::move(*raw);
  if (text.starts_with(kUtf8Bom)) {
    text.erase(0, kUtf8Bom.size());
  }

  auto doc = pike::json::ParseDoc(text);
  if (!doc.has_value()) {
    return RejectFile(fail_fast, pike::ErrorCode::kParseError, path,
                      "failed to parse hooks JSON: " + doc.error().message,
                      diags);
  }
  const pike::json::View root = doc->Root();
  if (!root.IsObject()) {
    return RejectFile(fail_fast, pike::ErrorCode::kInvalidArgument, path,
                      "expected a top-level JSON object", diags);
  }

  auto ms_res = DecodeMaxStopContinuations(root);
  if (!ms_res.has_value()) {
    const std::string detail = ms_res.error().message;
    return RejectFile(fail_fast, pike::ErrorCode::kInvalidArgument, path,
                      detail, diags);
  }
  auto sandbox_res = DecodeTopLevelSandbox(root);
  if (!sandbox_res.has_value()) {
    const std::string detail = sandbox_res.error().message;
    return RejectFile(fail_fast, pike::ErrorCode::kInvalidArgument, path,
                      detail, diags);
  }

  pike::json::View events_view = root;
  const pike::json::View hooks_obj = root.Find("hooks");
  if (hooks_obj) {
    if (!hooks_obj.IsObject()) {
      return RejectFile(fail_fast, pike::ErrorCode::kInvalidArgument, path,
                        "'hooks' must be a JSON object", diags);
    }
    events_view = hooks_obj;
  }

  HooksFileLoad out{};
  out.config.max_stop_continuations = 3;
  for (const auto& slot : HookEventSlots()) {
    const pike::json::View arr = events_view.Find(slot.name);
    if (!arr) {
      continue;
    }
    if (!arr.IsArray()) {
      return RejectFile(
          fail_fast, pike::ErrorCode::kInvalidArgument, path,
          "hook event '" + std::string{slot.name} + "' must be an array",
          diags);
    }
    auto& dest = out.config.*(slot.member);
    for (std::size_t i = 0; i < arr.Size(); ++i) {
      auto item = DecodeAndNormalizeEntry(arr.At(i), slot, path, source, i,
                                          fail_fast, diags);
      if (!item.has_value()) {
        return std::unexpected(std::move(item).error());
      }
      if (item->keep) {
        dest.push_back(std::move(item->def));
      }
    }
  }

  out.max_stop_continuations = std::move(*ms_res);
  out.config.sandbox = std::move(*sandbox_res);
  out.valid = true;
  return out;
}

void MergeHooksFile(HooksConfig& dst, HooksFileLoad src) {
  for (const auto& slot : HookEventSlots()) {
    auto& from = src.config.*(slot.member);
    auto& to = dst.*(slot.member);
    to.insert(to.end(), std::make_move_iterator(from.begin()),
              std::make_move_iterator(from.end()));
  }
  if (src.max_stop_continuations.has_value()) {
    dst.max_stop_continuations = *src.max_stop_continuations;
  }
  if (src.config.sandbox.has_value()) {
    dst.sandbox = std::move(src.config.sandbox);
  }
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

HookSandboxConfig EffectiveHookSandbox(
    const HookDefinition& def,
    const std::optional<HookSandboxConfig>& top_default) {
  if (def.sandbox.has_value()) {
    return *def.sandbox;
  }
  if (top_default.has_value()) {
    return *top_default;
  }
  return HookSandboxConfig{};
}

pike::Result<LoadedHooksConfig> LoadHooksConfig(
    const LoadHooksConfigOptions& options) {
  LoadedHooksConfig out{};
  if (options.no_hooks) {
    return out;
  }

  const std::string cwd = ResolvePath(options.cwd);
  std::string config_dir;
  if (!options.config_dir.empty()) {
    config_dir = ResolvePath(options.config_dir);
  } else if (auto cfg_dir = ResolveConfigDir({}); cfg_dir.has_value()) {
    config_dir = std::move(*cfg_dir);
  } else {
    hooks_cfg_detail::AddHookDiag(
        out.diagnostics, DiagnosticSeverity::kWarning, "",
        "failed to resolve config directory for hooks.json: " +
            cfg_dir.error().message);
  }

  if (!options.explicit_path.empty()) {
    const std::string explicit_path = ResolvePath(options.explicit_path, cwd);
    PIKE_ASSIGN_OR_RETURN(auto file, hooks_cfg_detail::ReadHooksFile(
                                         explicit_path, HookSource::kExplicit,
                                         true, out.diagnostics));
    if (file.valid) {
      hooks_cfg_detail::MergeHooksFile(out.config, std::move(file));
    }
    return out;
  }

  if (!config_dir.empty()) {
    const std::string user_path = UserHooksConfigPath(config_dir);
    PIKE_ASSIGN_OR_RETURN(auto user_file, hooks_cfg_detail::ReadHooksFile(
                                              user_path, HookSource::kUser,
                                              false, out.diagnostics));
    if (user_file.valid) {
      hooks_cfg_detail::MergeHooksFile(out.config, std::move(user_file));
    }
  }

  const std::string project_path = ProjectHooksConfigPath(cwd);
  const std::string user_path =
      config_dir.empty() ? std::string{} : UserHooksConfigPath(config_dir);
  if (project_path != user_path) {
    std::error_code ec;
    const bool proj_exists =
        std::filesystem::exists(std::filesystem::path{project_path}, ec) && !ec;
    if (proj_exists) {
      if (!options.project_trusted) {
        hooks_cfg_detail::AddHookDiag(
            out.diagnostics, DiagnosticSeverity::kWarning, project_path,
            "skipped project hooks.json because project is not trusted "
            "(Project Trust not granted): " +
                project_path);
      } else {
        PIKE_ASSIGN_OR_RETURN(
            auto proj_file,
            hooks_cfg_detail::ReadHooksFile(project_path, HookSource::kProject,
                                            false, out.diagnostics));
        if (proj_file.valid) {
          hooks_cfg_detail::MergeHooksFile(out.config, std::move(proj_file));
        }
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
                      "on_error must be one of 'warn', 'deny', or 'ignore'");
  }
  const auto parsed = pike::config::ParseHookErrorPolicy(*s);
  if (!parsed.has_value()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "invalid on_error value '" + std::string{*s} +
                          "' (expected 'warn', 'deny', or 'ignore')");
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
  writer.Elem("ignore");
  writer.EndArray();
  writer.EndObject();
}

}  // namespace pike::json
