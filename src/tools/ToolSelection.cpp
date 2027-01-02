#include "ToolSelection.hpp"

#include "McpInternal.hpp"
#include "ToolSearchRanker.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/config/Settings.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>

namespace pike::tools {
std::vector<std::string> DefaultToolNames(
    const std::optional<std::vector<std::string>>& settings) {
  std::vector<std::string> base;
  if (settings) {
    for (const auto& entry : *settings) {
      const auto name = TrimAscii(entry);
      if (!name.empty() && !config::IsToolModifier(name))
        base.emplace_back(name);
    }
    if (settings->empty()) return {};
  }
  if (base.empty()) {
    const auto defaults = detail::DefaultActiveToolNames();
    base.assign(defaults.begin(), defaults.end());
  }
  return settings ? config::ApplyToolModifiers(base, *settings) : base;
}

Status ValidateToolList(std::span<const std::string> entries) {
  bool names = false, modifiers = false;
  for (const auto& raw : entries) {
    std::string_view rest = raw;
    while (!rest.empty()) {
      const auto sep = rest.find(',');
      const auto e = TrimAscii(rest.substr(0, sep));
      rest = sep == std::string_view::npos ? std::string_view{}
                                           : rest.substr(sep + 1);
      if (e.empty()) continue;
      if (e.starts_with('+') || e.starts_with('-')) {
        if (e.size() == 1 || e.contains('*'))
          return Fail(
              ErrorCode::kInvalidArgument,
              "--tools modifiers require an exact name: " + std::string{e});
        modifiers = true;
      } else {
        names = true;
      }
    }
  }
  if (names && modifiers)
    return Fail(
        ErrorCode::kInvalidArgument,
        "--tools cannot mix names or patterns with +name or -name entries");
  return Ok();
}

namespace detail {
namespace {
using Names = ToolSelection::Names;
bool Contains(const Names& names, std::string_view name) {
  return std::ranges::find(names, name) != names.end();
}
bool IsServicePattern(std::string_view pattern) {
  constexpr std::string_view kPrefix = "mcp__";
  constexpr std::string_view kSuffix = "__*";
  return pattern.starts_with(kPrefix) && pattern.ends_with(kSuffix) &&
         pattern.size() > kPrefix.size() + kSuffix.size() &&
         pattern.find('*') == pattern.size() - 1;
}
bool MatchesAny(const Names& patterns, std::string_view name,
                const DynamicTool* tool = nullptr) {
  return std::ranges::any_of(patterns, [&](const auto& pattern) {
    if (tool && tool->mcp_server && IsServicePattern(pattern))
      return pattern == McpNamespace(*tool->mcp_server) + "__*";
    return MatchesToolPattern(pattern, name);
  });
}
bool Indirect(ToolExposure e) {
  return e == ToolExposure::kDeferred || e == ToolExposure::kCodemode;
}
bool Modified(const Names& entries, std::string_view name, bool value) {
  for (const auto& entry : entries) {
    if (const auto modifier = config::ParseToolModifier(entry);
        modifier && modifier->name == name)
      value = modifier->enable;
  }
  return value;
}
}  // namespace

ToolSelection::ToolSelection(ToolSelectionOptions options, CodemodeMode mode)
    : options_(std::move(options)), mode_(mode) {
  allow_.reset();
  if (options_.cli_tools && !options_.cli_tools->empty() &&
      !config::IsToolModifier(options_.cli_tools->front())) {
    allow_ = options_.cli_tools;
  } else if (options_.no_tools || options_.cli_tools == Names{}) {
    allow_ =
        config::ApplyToolModifiers({}, options_.cli_tools.value_or(Names{}));
  }
  if (options_.cli_tools && !ValidateToolList(*options_.cli_tools))
    allow_ = Names{};
  explicit_additions_ =
      options_.cli_tools ? config::ApplyToolModifiers({}, *options_.cli_tools)
                         : Names{};
  Reset();
}
void ToolSelection::Reset() {
  active_.clear();
  pending_promotions_.clear();
  positions_.clear();
  next_position_ = 0;
  removed_.clear();
  Activate(Defaults());
}
bool ToolSelection::Matches(std::string_view name) const {
  return !allow_ || MatchesAny(*allow_, name, Find(name));
}
bool ToolSelection::MayDeclareMcpTools(
    const McpServerDefinition& server) const {
  if (!server.enabled || ScriptOnlyMode()) return false;
  const auto prefix = McpNamespace(server.Name()) + "__";
  // Resource declarations are shared by all visible resource providers.
  // They have no server prefix, including when suspended for a reconnect.
  const auto selected = [&](std::string_view name, bool promoted) {
    if (Active(name)) return false;
    if (name.starts_with(prefix)) {
      const auto exposure = ResolveMcpToolExposure(
          server.exposure, server.tool_exposure, name.substr(prefix.size()));
      return SelectOnRegistration(name, exposure, promoted);
    }
    return !name.starts_with("mcp__") && IsMcpToolName(name) &&
           SelectOnRegistration(name, server.exposure, promoted);
  };
  for (const auto& name : pending_promotions_)
    if (selected(name, true)) return true;
  for (const auto& name : explicit_additions_)
    if (selected(name, false)) return true;

  // Exact overrides are known before tools/list. Use the same wire name and
  // selection as registration, even when the server default is hidden.
  bool open_ended = server.exposure == ToolExposure::kDirect;
  for (const auto& [pattern, exposure] : server.tool_exposure) {
    if (exposure != ToolExposure::kDirect) continue;
    if (pattern.contains('*')) {
      open_ended = true;
    } else if (SelectOnRegistration(
                   McpQualifiedToolName(server.Name(), pattern), exposure,
                   false)) {
      return true;
    }
  }
  if (!open_ended) return false;
  if (MayMatchNamespacePattern(prefix)) return true;
  if (!allow_) return false;
  for (const auto& entry : *allow_)
    if (!entry.contains('*') && selected(entry, false)) return true;
  return server.exposure == ToolExposure::kDirect && MaySelectMcpResources();
}
bool ToolSelection::MaySelectMcpResources() const {
  return Registered("list_mcp_resources") ||
         Registered("list_mcp_resource_templates") ||
         Registered("read_mcp_resource");
}
bool ToolSelection::MaySelectMcpNamespace(std::string_view server) const {
  const auto prefix = McpNamespace(server) + "__";
  if (MayMatchNamespacePattern(prefix)) return true;
  return allow_ && std::ranges::any_of(*allow_, [&](const auto& name) {
           return !name.contains('*') && name.starts_with(prefix) &&
                  Registered(name);
         });
}
bool ToolSelection::MayMatchNamespacePattern(std::string_view prefix) const {
  if (std::ranges::any_of(options_.exclude_tools, [&](const auto& p) {
        if (IsServicePattern(p)) return p == std::string{prefix} + "*";
        return p.ends_with('*') && MatchesToolPattern(p, prefix);
      }))
    return false;
  if (!allow_) return true;
  return std::ranges::any_of(*allow_, [&](const auto& p) {
    if (!p.contains('*')) return false;
    const auto literal = std::string_view{p}.substr(0, p.find('*'));
    if (IsServicePattern(p)) return literal == prefix;
    return literal.starts_with(prefix) || prefix.starts_with(literal);
  });
}
bool ToolSelection::Excluded(std::string_view name) const {
  return MatchesAny(options_.exclude_tools, name, Find(name)) ||
         (options_.cli_tools && !Modified(*options_.cli_tools, name, true));
}
bool ToolSelection::Registered(std::string_view name) const {
  if (Excluded(name) || !Matches(name)) return false;
  if (allow_ || !options_.settings_default_tools || FindTool(name) ||
      Contains(explicit_additions_, name))
    return true;
  // Settings supply built-in defaults. Dynamic tools arrive later, so apply
  // their name modifiers here, including to deferred tools and promotions.
  return Modified(*options_.settings_default_tools, name, true);
}
bool ToolSelection::Eligible(std::string_view name,
                             ToolExposure exposure) const {
  return exposure != ToolExposure::kHidden && Registered(name);
}
bool ToolSelection::Active(std::string_view name) const {
  return Contains(active_, name);
}
bool ToolSelection::CanDeclareDirectly(std::string_view name,
                                       ToolExposure exposure) const {
  return Eligible(name, exposure) && Active(name) &&
         (exposure == ToolExposure::kModelOnly || !ScriptOnlyMode());
}
bool ToolSelection::Searchable(const DynamicTool& tool) const {
  return Indirect(tool.exposure) && Eligible(tool.schema.name, tool.exposure) &&
         !Active(tool.schema.name);
}
Status ToolSelection::Check(std::string_view name, ToolExposure exposure,
                            CallRoute route) const {
  auto fail = [&](std::string_view why) {
    return Fail(ErrorCode::kToolValidationFailed,
                "tool '" + std::string{name} + "' " + std::string{why});
  };
  if (!Registered(name)) return fail("is excluded by tool selection");
  if (exposure == ToolExposure::kHidden) return fail("is hidden");
  if (route == CallRoute::kDirect) {
    if (CanDeclareDirectly(name, exposure)) return Ok();
    std::string message = "is not active for direct calls";
    const auto no_hint = message.size();
    if (Indirect(exposure) && Active("tool_search") && !Active(name) &&
        !ScriptOnlyMode())
      message += ". Use tool_search to discover it";
    if ((Indirect(exposure) || Active(name)) && Active("codemode") &&
        exposure != ToolExposure::kModelOnly)
      message += ". Available through codemode";
    if (Indirect(exposure) && Active("tool_call"))
      message += ". Available through tool_call";
    if (message.size() == no_hint) message += ". No call route is available";
    return fail(message);
  }
  const auto entry = route == CallRoute::kToolCall ? "tool_call" : "codemode";
  if (!Active(entry)) return fail("requires an active " + std::string{entry});
  if (exposure == ToolExposure::kModelOnly)
    return fail(route == CallRoute::kToolCall
                    ? "is model-only and cannot be invoked via tool_call"
                    : "is model-only and cannot be called from codemode");
  if (!Indirect(exposure) && !Active(name)) return fail("is not active");
  return Ok();
}
const DynamicTool* ToolSelection::Find(std::string_view name) const {
  const auto it = index_.find(name);
  return it == index_.end() ? nullptr : it->second.get();
}
std::shared_ptr<const DynamicTool> ToolSelection::Pin(
    std::string_view name) const {
  const auto it = index_.find(name);
  return it == index_.end() ? nullptr : it->second;
}
bool ToolSelection::DefaultDynamic(std::string_view name,
                                   ToolExposure exposure) const {
  return Eligible(name, exposure) &&
         (!Indirect(exposure) || Contains(explicit_additions_, name));
}
Names ToolSelection::Defaults() const {
  Names names;
  if (allow_) {
    names = *allow_;
    for (const auto& spec : BuiltinToolSpecs())
      if (Matches(spec.name)) names.emplace_back(spec.name);
  } else {
    if (!options_.no_builtin_tools) {
      names = DefaultToolNames(options_.settings_default_tools);
      if (options_.implicit_activate_codemode) names.emplace_back("codemode");
    }
    if (options_.cli_tools)
      names = config::ApplyToolModifiers(names, *options_.cli_tools);
  }
  std::erase_if(names, [](const auto& name) { return !FindTool(name); });
  for (const auto& tool : catalog_)
    if (DefaultDynamic(tool->schema.name, tool->exposure))
      names.push_back(tool->schema.name);
  if (codemode_) names.emplace_back("codemode");
  if (search_) names.emplace_back("tool_search");
  return names;
}
void ToolSelection::Reload(std::optional<Names> defaults) {
  const auto old = Defaults();
  options_.settings_default_tools = std::move(defaults);
  std::erase_if(pending_promotions_,
                [&](const auto& n) { return !Registered(n); });
  for (const auto& tool : catalog_)
    if (!Registered(tool->schema.name)) Deactivate(tool->schema.name);
  auto added = Defaults();
  std::erase_if(added, [&](const auto& n) { return Contains(old, n); });
  Activate(added);
}
void ToolSelection::Helpers(bool search, bool codemode) {
  const bool old_search = search_, old_codemode = codemode_;
  search_ = search;
  codemode_ = codemode;
  if ((old_search && !search) || (old_codemode && !codemode)) {
    const auto defaults = Defaults();
    if (old_search && !search && !Contains(defaults, "tool_search"))
      Deactivate("tool_search");
    if (old_codemode && !codemode && !Contains(defaults, "codemode"))
      Deactivate("codemode");
  }
  Names helpers;
  if (codemode) helpers.emplace_back("codemode");
  if (search) helpers.emplace_back("tool_search");
  Activate(helpers);
}
void ToolSelection::Deactivate(std::string_view name) {
  std::erase(active_, name);
  if (auto it = positions_.find(name); it != positions_.end())
    positions_.erase(it);
}
void ToolSelection::Activate(std::span<const std::string> names) {
  for (const auto& name : names) {
    if (Active(name)) continue;
    const auto* spec = FindTool(name);
    const auto* dyn = spec ? nullptr : Find(name);
    if (!spec && !dyn) continue;
    const auto exposure = spec ? spec->exposure : dyn->exposure;
    if (!Eligible(name, exposure)) continue;
    positions_.insert_or_assign(name, next_position_++);
    active_.push_back(name);
  }
}
Names ToolSelection::Promoted() const {
  Names names;
  for (const auto& name : active_)
    if (const auto* d = Find(name); d && Indirect(d->exposure))
      names.push_back(name);
  return names;
}
void ToolSelection::Restore(const ToolSelectionState& state) {
  pending_promotions_.clear();
  positions_.clear();
  next_position_ = 0;
  active_.clear();
  removed_ = state.removed;
  const auto defaults = Defaults();
  Names next;
  for (const auto& n : state.active) {
    if (!Registered(n)) continue;
    const bool promoted =
        Contains(state.promoted, n) && Eligible(n, ToolExposure::kDeferred);
    if (!FindTool(n) && !Find(n)) {
      positions_.try_emplace(n, next_position_++);
      if (promoted) pending_promotions_.push_back(n);
      continue;
    }
    const auto* tool = Find(n);
    if (Contains(defaults, n) || (tool && Indirect(tool->exposure) && promoted))
      Activate(std::span{&n, 1U});
  }
  for (const auto& n : defaults) {
    if (FindTool(n) || !Contains(removed_, n) ||
        Contains(explicit_additions_, n))
      next.push_back(n);
  }
  Activate(next);
}
bool ToolSelection::SelectOnRegistration(std::string_view name,
                                         ToolExposure exposure,
                                         bool promoted) const {
  if (promoted && Indirect(exposure) && Eligible(name, exposure)) return true;
  return (!Contains(removed_, name) || Contains(explicit_additions_, name)) &&
         DefaultDynamic(name, exposure);
}
void ToolSelection::OnRegistered(const DynamicTool& tool) {
  const auto& name = tool.schema.name;
  const bool promoted = std::erase(pending_promotions_, name) != 0;
  if (!SelectOnRegistration(name, tool.exposure, promoted)) {
    Deactivate(name);
    return;
  }
  const auto [position, inserted] =
      positions_.try_emplace(name, next_position_);
  if (inserted) {
    ++next_position_;
    active_.push_back(name);
    return;
  }
  const auto slot =
      std::ranges::lower_bound(active_, position->second, {},
                               [&](const auto& n) { return positions_.at(n); });
  active_.insert(slot, name);
}
void ToolSelection::Register(DynamicTool tool) {
  catalog_.push_back(std::make_shared<DynamicTool>(std::move(tool)));
  index_.emplace(catalog_.back()->schema.name, catalog_.back());
  OnRegistered(*catalog_.back());
}
bool ToolSelection::Remove(std::string_view name, bool suspend) {
  if (!suspend && !FindTool(name)) {
    Deactivate(name);
    std::erase(pending_promotions_, name);
  }
  const auto it = std::ranges::find_if(
      catalog_, [&](const auto& t) { return t->schema.name == name; });
  if (it == catalog_.end()) return false;
  if (suspend && Active(name)) {
    if (Indirect((*it)->exposure)) pending_promotions_.emplace_back(name);
    std::erase(active_, name);
  }
  index_.erase(name);
  catalog_.erase(it);
  return true;
}
bool ToolSelection::Update(std::string_view name, ToolExposure exposure) {
  auto it = index_.find(name);
  if (it == index_.end()) return false;
  auto& tool = *it->second;
  if (tool.exposure == exposure) return true;
  const bool promoted = Active(name) && Indirect(tool.exposure);
  tool.exposure = exposure;
  if (Active(name) &&
      (DefaultDynamic(name, exposure) ||
       (promoted && Indirect(exposure) && Eligible(name, exposure))))
    return true;
  Deactivate(name);
  OnRegistered(tool);
  return true;
}
}  // namespace detail
}  // namespace pike::tools
