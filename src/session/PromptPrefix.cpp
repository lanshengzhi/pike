#include "pike/session/internal/PromptPrefix.hpp"

#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace prefix_detail {

using pike::ai::ToolSchema;
using pike::config::BuildSystemPromptOptions;
using pike::config::SkillCatalog;
using pike::config::SkillEntry;
using pike::config::SystemPromptSection;
using pike::config::SystemPromptSectionDelta;

constexpr std::string_view kUpdatedSectionPrefix =
    "Updated system prompt section \"";
constexpr std::string_view kRemovedSectionPrefix =
    "Removed system prompt section \"";

std::string JoinCommaSeparated(std::span<const std::string> items) {
  std::string out;
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (i > 0) out += ", ";
    out += items[i];
  }
  return out;
}

bool SortedContains(std::span<const std::string> sorted_names,
                    std::string_view target) noexcept {
  return std::ranges::binary_search(sorted_names, target);
}

std::vector<std::string> SetDifference(
    std::span<const std::string> lhs_sorted,
    std::span<const std::string> rhs_sorted) {
  std::vector<std::string> out;
  for (const std::string& item : lhs_sorted) {
    if (!SortedContains(rhs_sorted, item)) {
      out.push_back(item);
    }
  }
  return out;
}

bool ActiveMatchesFrozenSchemas(std::span<const std::string> active,
                                std::span<const ToolSchema> frozen) noexcept {
  if (active.size() != frozen.size()) return false;
  for (std::size_t i = 0; i < active.size(); ++i) {
    if (active[i] != frozen[i].name) return false;
  }
  return true;
}

struct DerivedToolPromptInfo {
  std::vector<std::string> selected_tools{};
  std::vector<std::string> hidden_tools{};
  std::map<std::string, std::string> tool_snippets{};
  std::map<std::string, std::vector<std::string>> tool_guidelines{};
  bool has_direct_mcp_tools{false};
};

DerivedToolPromptInfo DeriveToolPromptInfo(const PrefixInput& live) {
  DerivedToolPromptInfo info;
  info.selected_tools = live.active_tools;
  std::unordered_set<std::string_view> declared_names;
  declared_names.reserve(live.tool_schemas.size());
  for (const ToolSchema& schema : live.tool_schemas) {
    if (schema.name.starts_with("mcp__")) {
      info.has_direct_mcp_tools = true;
    }
    declared_names.insert(schema.name);
  }
  for (const std::string& name : info.selected_tools) {
    if (!declared_names.contains(name)) {
      info.hidden_tools.push_back(name);
      continue;
    }
    if (const std::string_view snippet =
            pike::tools::BuiltinToolPromptSnippet(name);
        !snippet.empty()) {
      info.tool_snippets.emplace(name, std::string{snippet});
    }
    if (const auto guidelines = pike::tools::BuiltinToolPromptGuidelines(name);
        !guidelines.empty()) {
      std::vector<std::string> bullets;
      bullets.reserve(guidelines.size());
      for (const std::string_view g : guidelines) {
        bullets.emplace_back(g);
      }
      info.tool_guidelines.emplace(name, std::move(bullets));
    }
  }
  return info;
}

BuildSystemPromptOptions SystemPromptOptions(
    const PrefixInput& live, std::span<const std::string> live_disabled) {
  DerivedToolPromptInfo tools = DeriveToolPromptInfo(live);
  BuildSystemPromptOptions opts{
      .custom_prompt = live.custom_prompt,
      .append_system_prompt = live.append_system_prompt,
      .host_instructions = live.host_instructions,
      .selected_tools = std::move(tools.selected_tools),
      .hidden_tools = std::move(tools.hidden_tools),
      .tool_snippets = std::move(tools.tool_snippets),
      .tool_guidelines = std::move(tools.tool_guidelines),
      .has_direct_mcp_tools = tools.has_direct_mcp_tools,
      .codemode_section = live.codemode_section,
      .mcp_servers_section = live.mcp_servers_section,
      .model_name = live.model_name,
      .model_id = live.model_id,
      .model_provider = live.model_provider,
      .cwd = live.cwd,
      .context_files = live.context_files,
      .skills =
          pike::config::EnabledSkills(live.discovered_skills, live_disabled),
  };
  return opts;
}

// The skills a `<skills>` section built from `live` lists.
SkillCatalog LiveSkillCatalog(const PrefixInput& live,
                              std::span<const std::string> live_disabled) {
  if (!live.structured) return {};
  return pike::config::BuildSkillCatalog(
      SystemPromptOptions(live, live_disabled));
}

std::vector<std::string> SortedNames(std::span<const SkillEntry> entries) {
  std::vector<std::string> names;
  names.reserve(entries.size());
  for (const SkillEntry& e : entries) names.push_back(e.name);
  std::ranges::sort(names);
  return names;
}

std::vector<SystemPromptSection> BuildDesiredSections(
    const PrefixInput& live, std::span<const std::string> live_disabled) {
  if (live.structured) {
    return pike::config::BuildSystemPromptSections(
        SystemPromptOptions(live, live_disabled));
  }

  if (const std::string_view host_inst =
          pike::TrimAscii(live.host_instructions);
      !host_inst.empty()) {
    std::vector<SystemPromptSection> sections;
    if (!live.opaque_prompt.empty()) {
      sections.push_back({.name = "preamble", .text = live.opaque_prompt});
    }
    sections.push_back({.name = "host_instructions",
                        .text = "<host_instructions>\n" +
                                std::string{host_inst} +
                                "\n</host_instructions>"});
    return sections;
  }

  return {};
}

std::optional<std::string_view> FindSectionText(
    std::span<const SystemPromptSection> sections,
    std::string_view name) noexcept {
  for (const SystemPromptSection& s : sections) {
    if (s.name == name) return s.text;
  }
  return std::nullopt;
}

void UpsertOrEraseSection(std::vector<SystemPromptSection>& sections,
                          std::string_view name,
                          std::optional<std::string_view> value) {
  const auto it = std::ranges::find(sections, name, &SystemPromptSection::name);
  if (!value.has_value()) {
    if (it != sections.end()) sections.erase(it);
    return;
  }
  if (it != sections.end()) {
    it->text.assign(value->data(), value->size());
  } else {
    sections.push_back(
        {.name = std::string{name}, .text = std::string{*value}});
  }
}

std::string ModelSectionText(std::string_view name, std::string_view id,
                             std::string_view provider) {
  const auto sections = pike::config::BuildSystemPromptSections({
      .custom_prompt = std::string{"x"},
      .model_name = std::string{name},
      .model_id = std::string{id},
      .model_provider = std::string{provider},
  });
  return std::string{FindSectionText(sections, "model").value_or("")};
}

constexpr std::string_view kAnyText = "\x01";

// Matches `text` against `pattern`, where `kAnyText` stands for any run.
bool MatchesPattern(std::string_view text, std::string_view pattern) {
  std::size_t mark = pattern.find(kAnyText);
  if (mark == std::string_view::npos) return text == pattern;
  if (!text.starts_with(pattern.substr(0, mark))) return false;
  text.remove_prefix(mark);
  pattern.remove_prefix(mark + 1);
  while ((mark = pattern.find(kAnyText)) != std::string_view::npos) {
    const std::size_t at = text.find(pattern.substr(0, mark));
    if (at == std::string_view::npos) return false;
    text.remove_prefix(at + mark);
    pattern.remove_prefix(mark + 1);
  }
  return text.ends_with(pattern);
}

// True when the `<model>` text names `model_id`, whatever its display name.
// Names and providers resolve late or not at all offline, so a missing provider
// on either side matches too.
bool NamesSameModel(std::string_view committed_text, std::string_view model_id,
                    std::string_view provider) {
  if (pike::TrimAscii(model_id).empty()) return false;
  const std::string_view known_provider =
      pike::TrimAscii(provider).empty() ? kAnyText : provider;
  for (const std::string_view name : {std::string_view{}, kAnyText}) {
    for (const std::string_view p : {known_provider, std::string_view{}}) {
      if (MatchesPattern(committed_text, ModelSectionText(name, model_id, p))) {
        return true;
      }
    }
  }
  return false;
}

void ApplySectionDeltas(std::vector<SystemPromptSection>& sections,
                        std::span<const SystemPromptSectionDelta> deltas) {
  for (const SystemPromptSectionDelta& d : deltas) {
    if (d.name.empty()) continue;
    if (d.value.has_value()) {
      UpsertOrEraseSection(sections, d.name, std::string_view{*d.value});
    } else {
      UpsertOrEraseSection(sections, d.name, std::nullopt);
    }
  }
}

std::string FormatSectionDeltas(
    std::span<const SystemPromptSectionDelta> deltas) {
  std::string out;
  for (const SystemPromptSectionDelta& d : deltas) {
    if (d.name.empty()) continue;
    if (!out.empty()) out += "\n\n";
    if (!d.value.has_value()) {
      out += std::string{kRemovedSectionPrefix} + d.name + "\".";
      continue;
    }
    const std::string open_prefix = "<" + d.name + ">\n";
    const std::string wrapped =
        d.value->starts_with(open_prefix)
            ? *d.value
            : (open_prefix + *d.value + "\n</" + d.name + ">");
    out += std::string{kUpdatedSectionPrefix} + d.name + "\":\n\n" + wrapped;
  }
  return out;
}

// Keeps the committed `<model>` text while it still names the live model.
void KeepModelSectionIfSame(
    const PrefixInput& live,
    std::span<const SystemPromptSection> committed_sections,
    std::vector<SystemPromptSection>& desired) {
  const auto committed = FindSectionText(committed_sections, "model");
  if (committed && FindSectionText(desired, "model") &&
      NamesSameModel(*committed, live.model_id, live.model_provider)) {
    UpsertOrEraseSection(desired, "model", committed);
  }
}

std::string BuildDisabledSkillsNote(
    std::span<const std::string> newly_disabled,
    std::span<const std::string> newly_enabled) {
  std::string note;
  if (!newly_disabled.empty()) {
    note +=
        "The following skills are now disabled for this session and must "
        "not be used: " +
        JoinCommaSeparated(newly_disabled) + ".";
  }
  if (newly_enabled.empty()) return note;
  if (!note.empty()) note.push_back('\n');
  note += "The following skills have been re-enabled for this session: " +
          JoinCommaSeparated(newly_enabled) + ".";
  return note;
}

std::optional<ToolSelectionDelta> ComputeToolSelectionDelta(
    const std::vector<ToolSchema>& committed_schemas,
    const pike::tools::ToolSelectionState& committed_selection,
    const std::vector<ToolSchema>& live_schemas,
    const std::vector<std::string>& live_active,
    const std::vector<std::string>& live_promoted) {
  if (committed_schemas == live_schemas &&
      committed_selection.active == live_active &&
      committed_selection.promoted == live_promoted) {
    return std::nullopt;
  }
  ToolSelectionDelta td{.active = live_active, .promoted = live_promoted};
  for (const ToolSchema& old : committed_schemas) {
    if (std::ranges::find(live_schemas, old.name, &ToolSchema::name) ==
        live_schemas.end()) {
      td.removed.push_back(old.name);
    }
  }
  for (const ToolSchema& cur : live_schemas) {
    const auto it = std::ranges::find(committed_schemas, cur.name,
                                      &pike::ai::ToolSchema::name);
    if (it == committed_schemas.end() || *it != cur) {
      td.added.push_back(cur);
    }
  }
  return td;
}

}  // namespace prefix_detail

// ---- Delta text -------------------------------------------------------------

std::string FormatContextDeltaNote(const RuntimeContextDeltaRecord& delta) {
  const std::string entries =
      pike::config::FormatSkillEntries(delta.introduced_skills);
  if (entries.empty()) return delta.content;
  if (delta.content.empty()) return entries;
  return delta.content + "\n\n" + entries;
}

std::string FormatContextDelta(const RuntimeContextDeltaRecord& delta) {
  const std::string note = FormatContextDeltaNote(delta);
  const std::string sections =
      prefix_detail::FormatSectionDeltas(delta.sections);
  if (note.empty()) return sections;
  if (sections.empty()) return note;
  return note + "\n\n" + sections;
}

bool HasVisibleText(const RuntimeContextDeltaRecord& delta) noexcept {
  return !delta.content.empty() || !delta.sections.empty() ||
         !delta.introduced_skills.empty();
}

// ---- Core PromptPrefix state & folding --------------------------------------

void PromptPrefix::Reset() noexcept {
  has_genesis_ = false;
  sections_.clear();
  opaque_content_.clear();
  disabled_skills_.clear();
  announced_disabled_.clear();
  listed_skills_.clear();
  introduced_skills_.clear();
  tool_selection_ = {};
  tool_schemas_.clear();
}

void PromptPrefix::BeginGenesis(const SessionGenesisRecord& genesis) {
  Reset();
  has_genesis_ = true;
  sections_ = genesis.sections;
  opaque_content_ = genesis.content;
  disabled_skills_ = pike::config::NormalizeSkillNames(genesis.disabled_skills);
  listed_skills_ = genesis.listed_skills;
  AppendDistinctTools(genesis.frozen_tools);
  if (!genesis.active_tools.empty()) {
    tool_selection_.active = genesis.active_tools;
  }
  tool_selection_.promoted = genesis.promoted_tools;
}

void PromptPrefix::AppendDistinctTools(
    std::span<const pike::ai::ToolSchema> tools) {
  std::unordered_set<std::string_view> seen;
  for (const pike::ai::ToolSchema& schema : tools) {
    if (schema.name.empty() || !seen.insert(schema.name).second) continue;
    tool_schemas_.push_back(schema);
    tool_selection_.active.push_back(schema.name);
  }
}

bool PromptPrefix::ApplyToolSelectionDelta(const ToolSelectionDelta& delta) {
  for (const std::string& name : tool_selection_.active) {
    if (std::ranges::find(delta.active, name) == delta.active.end()) {
      tool_selection_.removed.push_back(name);
    }
  }
  for (const std::string& name : delta.removed) {
    std::erase_if(tool_schemas_, [&](const pike::ai::ToolSchema& s) {
      return s.name == name;
    });
  }
  for (const pike::ai::ToolSchema& schema : delta.added) {
    auto it = std::ranges::find(tool_schemas_, schema.name,
                                &pike::ai::ToolSchema::name);
    if (it == tool_schemas_.end()) {
      tool_schemas_.push_back(schema);
    } else {
      *it = schema;
    }
  }
  tool_selection_.active = delta.active;
  std::unordered_map<std::string_view, std::size_t> order;
  for (const std::string& name : tool_selection_.active) {
    order.emplace(name, order.size());
  }
  const auto rank = [&](const pike::ai::ToolSchema& schema) {
    const auto it = order.find(schema.name);
    return it == order.end() ? order.size() : it->second;
  };
  const bool reordered = !std::ranges::is_sorted(tool_schemas_, {}, rank);
  if (reordered) {
    std::ranges::stable_sort(tool_schemas_, {}, rank);
  }
  tool_selection_.promoted = delta.promoted;
  for (const std::string& name : tool_selection_.active) {
    std::erase(tool_selection_.removed, name);
  }
  return reordered;
}

void PromptPrefix::Fold(const ConversationRecord& record) {
  if (const auto* g = std::get_if<SessionGenesisRecord>(&record)) {
    if (!has_genesis_) {
      BeginGenesis(*g);
    }
    return;
  }
  const auto* d = std::get_if<RuntimeContextDeltaRecord>(&record);
  if (!d || !has_genesis_) {
    return;
  }

  if (d->disabled_skills.has_value()) {
    std::vector<std::string> next =
        pike::config::NormalizeSkillNames(*d->disabled_skills);
    std::vector<std::string> announced =
        prefix_detail::SetDifference(next, disabled_skills_);
    for (std::string& name : announced_disabled_) {
      if (prefix_detail::SortedContains(next, name)) {
        announced.push_back(std::move(name));
      }
    }
    announced_disabled_ = pike::config::NormalizeSkillNames(announced);
    disabled_skills_ = std::move(next);
  }

  prefix_detail::ApplySectionDeltas(sections_, d->sections);
  if (std::ranges::contains(d->sections, "skills",
                            &pike::config::SystemPromptSectionDelta::name)) {
    listed_skills_ = d->listed_skills;
    introduced_skills_.clear();
  }
  for (const pike::config::SkillEntry& entry : d->introduced_skills) {
    std::erase_if(introduced_skills_,
                  [&](const auto& known) { return known.name == entry.name; });
    introduced_skills_.push_back(entry);
  }

  if (d->tool_selection.has_value()) {
    (void)ApplyToolSelectionDelta(*d->tool_selection);
  }
}

void PromptPrefix::SyncBranch(std::span<const ConversationRecord* const> branch,
                              pike::tools::ToolPipeline& pipeline,
                              bool reset_if_no_genesis) {
  Reset();
  for (const ConversationRecord* record : branch) {
    Fold(*record);
  }
  if (has_genesis_) {
    pipeline.RestoreToolSelection(tool_selection_);
  } else if (reset_if_no_genesis) {
    pipeline.ResetToolSelection();
  }
}

PromptPrefixFallback PromptPrefix::MakeFallback(const PrefixInput& live) {
  const auto live_disabled =
      pike::config::NormalizeSkillNames(live.disabled_skills);
  const auto sections =
      prefix_detail::BuildDesiredSections(live, live_disabled);
  return PromptPrefixFallback{
      .system_prompt = !sections.empty()
                           ? pike::config::RenderSystemPromptSections(sections)
                           : live.opaque_prompt,
      .tools = live.tool_schemas,
  };
}

// Compares what the model knows of each skill it may use with `live`. A skill
// it has not seen in its current form is introduced on its own if it is just
// being re-enabled; any other difference makes `<skills>` stale.
PromptPrefix::SkillsChange PromptPrefix::DiffSkills(
    const pike::config::SkillCatalog& live,
    std::span<const std::string> live_disabled) const {
  const std::string_view section =
      prefix_detail::FindSectionText(sections_, "skills").value_or("");
  const std::vector<std::string> live_names =
      prefix_detail::SortedNames(live.entries);
  const auto gone = [&](const std::string& name) {
    return !prefix_detail::SortedContains(live_disabled, name) &&
           !prefix_detail::SortedContains(live_names, name);
  };
  SkillsChange change;
  if (std::ranges::any_of(listed_skills_, gone) ||
      std::ranges::any_of(introduced_skills_, gone,
                          &pike::config::SkillEntry::name) ||
      (!live.entries.empty() &&
       (section.empty() || !section.contains(live.instructions)))) {
    change.section_stale = true;
    return change;
  }
  for (const pike::config::SkillEntry& entry : live.entries) {
    const auto known = std::ranges::find(introduced_skills_, entry.name,
                                         &pike::config::SkillEntry::name);
    const bool current =
        known != introduced_skills_.end()
            ? *known == entry
            : section.contains(pike::config::FormatSkillEntry(entry));
    if (current) continue;
    if (!prefix_detail::SortedContains(disabled_skills_, entry.name)) {
      return {.section_stale = true};
    }
    change.introduced.push_back(entry);
  }
  return change;
}

void PromptPrefix::StageSections(const PrefixInput& live,
                                 std::span<const std::string> live_disabled,
                                 RuntimeContextDeltaRecord& delta) const {
  auto desired = prefix_detail::BuildDesiredSections(live, live_disabled);
  if (desired.empty()) {
    if (sections_.empty()) {
      if (!live.opaque_prompt.empty() &&
          live.opaque_prompt != opaque_content_) {
        delta.sections = {{.name = "preamble", .value = live.opaque_prompt}};
      }
      return;
    }
    if (!live.opaque_prompt.empty()) {
      desired.push_back({.name = "preamble", .text = live.opaque_prompt});
    }
  }
  if (!live.structured) {
    delta.sections = pike::config::DiffSystemPromptSections(sections_, desired);
    return;
  }

  prefix_detail::KeepModelSectionIfSame(live, sections_, desired);
  if (live.mcp_reconnecting) {
    for (const std::string_view name : {"tools", "rules", "codemode"}) {
      prefix_detail::UpsertOrEraseSection(
          desired, name, prefix_detail::FindSectionText(sections_, name));
    }
  }
  const pike::config::SkillCatalog catalog =
      prefix_detail::LiveSkillCatalog(live, live_disabled);
  SkillsChange skills = DiffSkills(catalog, live_disabled);
  if (!skills.section_stale) {
    prefix_detail::UpsertOrEraseSection(
        desired, "skills", prefix_detail::FindSectionText(sections_, "skills"));
    delta.sections = pike::config::DiffSystemPromptSections(sections_, desired);
    delta.introduced_skills = std::move(skills.introduced);
    return;
  }
  delta.sections = pike::config::DiffSystemPromptSections(sections_, desired);
  delta.listed_skills = prefix_detail::SortedNames(catalog.entries);
  // The text can equal the committed section while a later introduced entry
  // still overrides it.
  const auto text = prefix_detail::FindSectionText(desired, "skills");
  if (text &&
      !std::ranges::contains(delta.sections, "skills",
                             &pike::config::SystemPromptSectionDelta::name)) {
    delta.sections.push_back({.name = "skills", .value = std::string{*text}});
  }
}

std::optional<ConversationRecord> PromptPrefix::ComputeNextRecord(
    const PrefixInput& live, std::int64_t timestamp_ms) const {
  const std::vector<std::string> live_disabled =
      pike::config::NormalizeSkillNames(live.disabled_skills);

  if (!has_genesis_) {
    SessionGenesisRecord genesis{
        .sections = prefix_detail::BuildDesiredSections(live, live_disabled),
        .frozen_tools = live.tool_schemas,
        .timestamp_ms = timestamp_ms,
        .promoted_tools = live.promoted_tools,
        .disabled_skills = live_disabled,
        .listed_skills = prefix_detail::SortedNames(
            prefix_detail::LiveSkillCatalog(live, live_disabled).entries),
    };
    if (genesis.sections.empty()) {
      genesis.content = live.opaque_prompt;
    }
    if (!prefix_detail::ActiveMatchesFrozenSchemas(live.active_tools,
                                                   genesis.frozen_tools)) {
      genesis.active_tools = live.active_tools;
    }
    return ConversationRecord{std::move(genesis)};
  }

  RuntimeContextDeltaRecord delta{.kind = "prefix_update",
                                  .timestamp_ms = timestamp_ms};
  StageSections(live, live_disabled, delta);
  if (live_disabled != disabled_skills_) {
    delta.disabled_skills = live_disabled;
    delta.content = prefix_detail::BuildDisabledSkillsNote(
        prefix_detail::SetDifference(live_disabled, disabled_skills_),
        prefix_detail::SetDifference(disabled_skills_, live_disabled));
  }
  delta.tool_selection = prefix_detail::ComputeToolSelectionDelta(
      tool_schemas_, tool_selection_, live.tool_schemas, live.active_tools,
      live.promoted_tools);

  if (delta.sections.empty() && !delta.disabled_skills.has_value()) {
    if (!delta.tool_selection.has_value()) return std::nullopt;
    delta.kind = "tool_selection";
  }
  return ConversationRecord{std::move(delta)};
}

std::optional<ConversationRecord> PromptPrefix::ComputePromotions(
    const PrefixInput& live, std::int64_t timestamp_ms) const {
  ToolSelectionDelta selection{.active = tool_selection_.active,
                               .promoted = tool_selection_.promoted};
  for (const std::string& name : live.promoted_tools) {
    if (std::ranges::contains(selection.promoted, name)) continue;
    const auto schema =
        std::ranges::find(live.tool_schemas, name, &pike::ai::ToolSchema::name);
    if (schema == live.tool_schemas.end()) continue;
    selection.promoted.push_back(name);
    if (!std::ranges::contains(selection.active, name)) {
      selection.active.push_back(name);
      selection.added.push_back(*schema);
    }
  }
  if (selection.promoted == tool_selection_.promoted) return std::nullopt;
  return ConversationRecord{
      RuntimeContextDeltaRecord{.kind = "tool_selection",
                                .timestamp_ms = timestamp_ms,
                                .tool_selection = std::move(selection)}};
}

bool PromptPrefix::DropsActiveTool(const ConversationRecord& record) const {
  const auto* delta = std::get_if<RuntimeContextDeltaRecord>(&record);
  return delta != nullptr && delta->tool_selection.has_value() &&
         !std::ranges::all_of(tool_selection_.active,
                              [&](const std::string& name) {
                                return std::ranges::contains(
                                    delta->tool_selection->active, name);
                              });
}

// ---- TurnStage --------------------------------------------------------------

void PromptPrefix::TurnStage::Stage(const PromptPrefix& committed,
                                    const PrefixInput& live,
                                    std::int64_t timestamp_ms) {
  staged_ = committed.ComputeNextRecord(live, timestamp_ms);
}

void PromptPrefix::TurnStage::StageForStop(const PromptPrefix& committed,
                                           const PrefixInput& live,
                                           std::int64_t timestamp_ms) {
  if (!committed.has_genesis_) return;
  if (!staged_.has_value() || committed.DropsActiveTool(*staged_)) {
    staged_ = committed.ComputePromotions(live, timestamp_ms);
  }
}

std::span<const ConversationRecord> PromptPrefix::TurnStage::StagedRecord()
    const noexcept {
  if (!staged_.has_value()) return {};
  return std::span<const ConversationRecord>{&*staged_, 1U};
}

// ---- Replay -----------------------------------------------------------------

PromptPrefix::Replay::Replay(PromptPrefixFallback fallback)
    : fallback_(std::move(fallback)) {}

void PromptPrefix::Replay::EnsureFallbackToolsInitialized() {
  if (state_.has_genesis_ || fallback_tools_initialized_) return;
  fallback_tools_initialized_ = true;
  state_.AppendDistinctTools(fallback_.tools);
}

void PromptPrefix::Replay::FoldPreWindow(const ConversationRecord& record) {
  const auto* d = std::get_if<RuntimeContextDeltaRecord>(&record);
  if (d == nullptr || state_.has_genesis_) {
    state_.Fold(record);
    return;
  }
  if (d->tool_selection.has_value()) {
    EnsureFallbackToolsInitialized();
    (void)state_.ApplyToolSelectionDelta(*d->tool_selection);
  }
}

void PromptPrefix::Replay::StepInWindow(const ConversationRecord& record,
                                        std::size_t message_index,
                                        pike::ai::InferenceRequest& req) {
  if (const auto* g = std::get_if<SessionGenesisRecord>(&record)) {
    if (!state_.has_genesis_) {
      state_.BeginGenesis(*g);
    }
    return;
  }
  const auto* d = std::get_if<RuntimeContextDeltaRecord>(&record);
  if (!d || !d->tool_selection.has_value()) {
    return;
  }

  EnsureFallbackToolsInitialized();
  const std::size_t before = state_.tool_schemas_.size();
  const ToolSelectionDelta& change = *d->tool_selection;
  if (!change.added.empty() || !change.removed.empty()) {
    if (req.tool_changes.empty()) {
      req.initial_tools = state_.tool_schemas_;
    }
    req.tool_changes.push_back({.message_index = message_index,
                                .added = change.added,
                                .removed = change.removed});
  }
  const bool reordered = state_.ApplyToolSelectionDelta(change);
  // Native append events cannot insert declarations before a retained tool.
  if (reordered) {
    req.initial_tools.clear();
    req.tool_changes.clear();
  }
  if (reordered || !change.removed.empty() ||
      before + change.added.size() != state_.tool_schemas_.size()) {
    req.tool_additions.clear();
  } else if (state_.tool_schemas_.size() > before) {
    req.tool_additions.push_back(
        {.message_index = message_index, .first_tool = before});
  }
}

std::string PromptPrefix::Replay::RenderSystem() const {
  if (!state_.has_genesis_) {
    return fallback_.system_prompt;
  }
  if (!state_.sections_.empty()) {
    return pike::config::RenderSystemPromptSections(state_.sections_);
  }
  return state_.opaque_content_;
}

std::string PromptPrefix::Replay::PostCompactionReminder() const {
  std::string out;
  if (!state_.introduced_skills_.empty()) {
    out +=
        "The following skill entries add to or replace those in the system "
        "prompt:\n" +
        pike::config::FormatSkillEntries(state_.introduced_skills_);
  }
  if (!state_.announced_disabled_.empty()) {
    if (!out.empty()) out += "\n\n";
    out +=
        "The following skills are disabled for this session and must not be "
        "used: " +
        prefix_detail::JoinCommaSeparated(state_.announced_disabled_) + ".";
  }
  return out;
}

std::vector<pike::ai::ToolSchema> PromptPrefix::Replay::TakeTools() {
  if (state_.has_genesis_ || fallback_tools_initialized_) {
    return std::move(state_.tool_schemas_);
  }
  return std::move(fallback_.tools);
}

}  // namespace pike::session
