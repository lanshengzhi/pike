#include "PropertyTest.hpp"
#include "TestDsl.hpp"
#include "pike/session/internal/PromptPrefix.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace prompt_prefix_property {

using namespace pike;
using namespace pike::ai;
using namespace pike::config;
using namespace pike::session;
using pike::test::property::Bound;
using pike::test::property::Property;
using pike::test::property::Rng;

constexpr std::size_t kSkills = 3;

struct Op {
  enum class Kind : std::uint8_t {
    kToggleDisabled,
    kEdit,            // Flips the description on disk between two texts.
    kToggleOnDisk,    // Deletes or restores the skill.
    kToggleReader,    // Removes or restores the only file reading tool.
    kTogglePromoted,  // Promotes a deferred tool, or takes it away.
    kInfer,           // Stages and commits, as before one inference.
    kFailedCommit,
    kStop,  // Ends the run without a finished inference.
    kStopMidInference,
    kReopen,
  };
  Kind kind{Kind::kInfer};
  std::size_t skill{0};
};

std::string Name(std::size_t skill) {
  return std::string(1, static_cast<char>('a' + skill)) + "-skill";
}

std::string Print(const Op& op) {
  switch (op.kind) {
    case Op::Kind::kToggleDisabled:
      return "toggle disabled " + Name(op.skill);
    case Op::Kind::kEdit:
      return "edit " + Name(op.skill);
    case Op::Kind::kToggleOnDisk:
      return "delete or restore " + Name(op.skill);
    case Op::Kind::kToggleReader:
      return "toggle the read tool";
    case Op::Kind::kTogglePromoted:
      return "promote or drop the tool of " + Name(op.skill);
    case Op::Kind::kStop:
      return "stop";
    case Op::Kind::kStopMidInference:
      return "stop mid-inference";
    case Op::Kind::kInfer:
      return "infer";
    case Op::Kind::kFailedCommit:
      return "failed commit";
    case Op::Kind::kReopen:
      return "reopen";
  }
  return {};
}

Op Generate(Rng& rng) {
  constexpr std::array kKinds = {Op::Kind::kToggleDisabled,
                                 Op::Kind::kToggleDisabled,
                                 Op::Kind::kEdit,
                                 Op::Kind::kToggleOnDisk,
                                 Op::Kind::kToggleReader,
                                 Op::Kind::kInfer,
                                 Op::Kind::kInfer,
                                 Op::Kind::kInfer,
                                 Op::Kind::kFailedCommit,
                                 Op::Kind::kReopen,
                                 Op::Kind::kTogglePromoted,
                                 Op::Kind::kStop,
                                 Op::Kind::kStopMidInference};
  return {.kind = kKinds[rng.Below(kKinds.size())],
          .skill = rng.Below(kSkills)};
}

using Catalog = std::map<std::string, std::string>;

// The live configuration, independent of PromptPrefix.
struct World {
  std::array<bool, kSkills> disabled{};
  std::array<bool, kSkills> edited{};
  std::array<bool, kSkills> on_disk{true, true, true};
  bool reader{true};
  std::vector<std::string> promoted{};  // In order of promotion.

  // What the model should believe it can use.
  [[nodiscard]] Catalog Usable() const {
    Catalog out;
    for (std::size_t i = 0; i < kSkills; ++i) {
      if (reader && on_disk[i] && !disabled[i]) {
        out.emplace(Name(i), edited[i] ? "new text" : "old text");
      }
    }
    return out;
  }

  [[nodiscard]] PrefixInput Input() const {
    PrefixInput input;
    input.structured = true;
    input.cwd = "/ws";
    for (std::size_t i = 0; i < kSkills; ++i) {
      if (disabled[i]) input.disabled_skills.push_back(Name(i));
      if (!on_disk[i]) continue;
      input.discovered_skills.push_back(
          {.name = Name(i),
           .description = edited[i] ? "new text" : "old text",
           .file_path = "/ws/.pike/skills/" + Name(i) + "/SKILL.md"});
    }
    const std::string tool = reader ? "read" : "other";
    input.tool_schemas = {{.name = tool, .parameters_json = "{}"}};
    input.active_tools = {tool};
    for (const std::string& name : promoted) {
      input.tool_schemas.push_back({.name = name, .parameters_json = "{}"});
      input.active_tools.push_back(name);
    }
    input.promoted_tools = promoted;
    return input;
  }
};

std::string Between(std::string_view text, std::string_view open,
                    std::string_view close) {
  const auto from = text.find(open);
  if (from == std::string_view::npos) return {};
  const auto start = from + open.size();
  return std::string{text.substr(start, text.find(close, start) - start)};
}

// Reads the text a model receives and tracks the skills it would believe in.
struct Reader {
  Catalog listed{};
  std::set<std::string> disabled{};

  void Entries(std::string_view text) {
    constexpr std::string_view kOpen = "<skill>";
    for (auto at = text.find(kOpen); at != std::string_view::npos;
         at = text.find(kOpen, at + 1)) {
      const auto entry = text.substr(at);
      listed[Between(entry, "<name>", "</name>")] =
          Between(entry, "<description>", "</description>");
    }
  }

  void Names(std::string_view text, std::string_view sentence, bool off) {
    const std::string names = Between(text, sentence, ".");
    for (std::size_t i = 0; i < kSkills; ++i) {
      if (names.find(Name(i)) == std::string::npos) continue;
      if (off) {
        disabled.insert(Name(i));
      } else {
        disabled.erase(Name(i));
      }
    }
  }

  void Read(std::string_view text) {
    Names(text, "must not be used: ", true);
    Names(text, "re-enabled for this session: ", false);
    if (text.find("Removed system prompt section \"skills\"") !=
        std::string_view::npos) {
      listed.clear();
    }
    if (text.find("<skills>") != std::string_view::npos) {
      listed.clear();
      Entries(Between(text, "<skills>", "</skills>"));
      return;
    }
    Entries(text);
  }

  [[nodiscard]] Catalog Usable() const {
    Catalog out = listed;
    std::erase_if(out,
                  [&](const auto& e) { return disabled.contains(e.first); });
    return out;
  }
};

// The model's view when everything before `cut` was compacted away.
Catalog ViewAfterCompactionAt(std::span<const ConversationRecord> history,
                              std::size_t cut, std::vector<ToolSchema>& tools) {
  PromptPrefix::Replay replay;
  InferenceRequest request;
  for (std::size_t i = 0; i < history.size(); ++i) {
    if (i < cut) {
      replay.FoldPreWindow(history[i]);
    } else {
      replay.StepInWindow(history[i], i, request);
    }
  }
  // Only pre-window records may shape the reminder.
  PromptPrefix::Replay before;
  for (const auto& record : history.first(cut)) before.FoldPreWindow(record);

  tools = replay.TakeTools();
  Reader reader;
  reader.Read(replay.RenderSystem());
  reader.Read(before.PostCompactionReminder());
  for (const auto& record : history.subspan(cut)) {
    if (const auto* d = std::get_if<RuntimeContextDeltaRecord>(&record)) {
      reader.Read(FormatContextDelta(*d));
    }
  }
  return reader.Usable();
}

std::set<std::string> DeclaredTools(
    std::span<const ConversationRecord> history) {
  std::vector<ToolSchema> tools;
  (void)ViewAfterCompactionAt(history, history.size(), tools);
  std::set<std::string> names;
  for (const ToolSchema& tool : tools) names.insert(tool.name);
  return names;
}

std::string Show(const Catalog& catalog) {
  std::string out = "{";
  for (const auto& [name, text] : catalog) out += name + "=" + text + ";";
  return out + "}";
}

std::optional<std::string> Run(const std::vector<Op>& ops) {
  static EventLoop loop{};
  static pike::tools::ToolPipeline pipeline{loop, {}};
  World world;
  PromptPrefix prefix;
  std::vector<ConversationRecord> history;
  std::optional<World> told;
  bool only_toggled = true;  // No skill or tool ever changed.

  const auto reopen = [&] {
    std::vector<const ConversationRecord*> branch;
    for (const auto& record : history) branch.push_back(&record);
    PromptPrefix fresh;
    fresh.SyncBranch(branch, pipeline);
    return fresh;
  };

  const auto append = [&](std::span<const ConversationRecord> batch) -> Status {
    history.insert(history.end(), batch.begin(), batch.end());
    return Ok();
  };

  for (const Op& op : ops) {
    switch (op.kind) {
      case Op::Kind::kToggleDisabled:
        world.disabled[op.skill] = !world.disabled[op.skill];
        break;
      case Op::Kind::kEdit:
        world.edited[op.skill] = !world.edited[op.skill];
        only_toggled = false;
        break;
      case Op::Kind::kToggleOnDisk:
        world.on_disk[op.skill] = !world.on_disk[op.skill];
        only_toggled = false;
        break;
      case Op::Kind::kToggleReader:
        world.reader = !world.reader;
        only_toggled = false;
        break;
      case Op::Kind::kTogglePromoted:
        if (const std::string name = Name(op.skill) + "-tool";
            std::erase(world.promoted, name) == 0) {
          world.promoted.push_back(name);
        }
        break;
      case Op::Kind::kReopen:
        prefix = reopen();
        break;
      case Op::Kind::kStop:
      case Op::Kind::kStopMidInference: {
        if (history.empty()) break;
        const auto declared = DeclaredTools(history);
        const std::size_t recorded = history.size();
        PromptPrefix::TurnStage pending;
        pending.Stage(prefix, world.Input(), 1);
        const bool stopped_at_rest = pending.StagedRecord().empty();
        PromptPrefix::TurnStage stage;
        if (op.kind == Op::Kind::kStopMidInference) {
          stage.Stage(prefix, world.Input(), 1);
        }
        stage.StageForStop(prefix, world.Input(), 1);
        if (!stage.Commit(prefix, {}, append)) return "commit failed";
        const auto kept = DeclaredTools(history);
        if (!std::ranges::includes(kept, declared)) {
          return "stopping recorded the loss of a tool";
        }
        if (!std::ranges::all_of(world.promoted, [&](const std::string& name) {
              return kept.contains(name);
            })) {
          return "stopping lost a promoted tool";
        }
        if (stopped_at_rest && history.size() != recorded) {
          return "stopping recorded something although nothing changed";
        }
        told.reset();  // The model may have been told only part of `world`.
        break;
      }
      case Op::Kind::kFailedCommit: {
        PromptPrefix::TurnStage stage;
        stage.Stage(prefix, world.Input(), 1);
        (void)stage.Commit(prefix, {},
                           [](std::span<const ConversationRecord>) -> Status {
                             return Fail(ErrorCode::kIoError, "disk full");
                           });
        break;
      }
      case Op::Kind::kInfer: {
        PromptPrefix::TurnStage live;
        live.Stage(prefix, world.Input(), 1);
        PromptPrefix::TurnStage reopened;
        reopened.Stage(reopen(), world.Input(), 1);
        const auto staged = live.StagedRecord();
        const auto other = reopened.StagedRecord();
        if (!std::ranges::equal(staged, other)) {
          return "a reopened session stages a different record";
        }
        if (told && told->Usable() == world.Usable() &&
            told->disabled == world.disabled && told->reader == world.reader &&
            told->promoted == world.promoted && !staged.empty()) {
          return "a delta although nothing the model can use changed";
        }
        if (told && only_toggled && !told->Usable().empty() &&
            !staged.empty()) {
          const auto& d = std::get<RuntimeContextDeltaRecord>(staged[0]);
          if (std::ranges::contains(d.sections, "skills",
                                    &SystemPromptSectionDelta::name)) {
            return "toggling disabled skills sent <skills> again";
          }
        }
        const auto committed = live.Commit(prefix, {}, append);
        if (!committed) return "commit failed";
        told = world;
        for (std::size_t cut = 0; cut <= history.size(); ++cut) {
          std::vector<ToolSchema> tools;
          const Catalog view = ViewAfterCompactionAt(history, cut, tools);
          if (tools != world.Input().tool_schemas) {
            return "compacting " + std::to_string(cut) +
                   " records, the request declares the wrong tools";
          }
          if (view != world.Usable()) {
            return "compacting " + std::to_string(cut) + " of " +
                   std::to_string(history.size()) +
                   " records, the model sees " + Show(view) + " but can use " +
                   Show(world.Usable());
          }
        }
        live.Stage(prefix, world.Input(), 2);
        if (!live.StagedRecord().empty()) return "staging twice gives a delta";
        break;
      }
    }
  }
  return std::nullopt;
}

Property<Op> SkillsProperty() {
  return {.generate = Generate, .run = Run, .print = Print};
}

}  // namespace prompt_prefix_property

TEST_CASE("PromptPrefix property: the model always knows its usable skills") {
  using namespace prompt_prefix_property;
  pike::test::property::Check(SkillsProperty(), {.runs = 400, .max_ops = 24});
}

TEST_CASE("PromptPrefix exhaustive: short skill histories") {
  using namespace prompt_prefix_property;
  // Every letter is followed by an inference inside `run`.
  Property<Op> stepped = SkillsProperty();
  stepped.run = [](const std::vector<Op>& letters) {
    std::vector<Op> ops{{.kind = Op::Kind::kInfer}};
    for (const Op& letter : letters) {
      ops.push_back(letter);
      ops.push_back({.kind = Op::Kind::kInfer});
    }
    return Run(ops);
  };
  pike::test::property::CheckExhaustive(
      stepped,
      {{.kind = Op::Kind::kToggleDisabled, .skill = 0},
       {.kind = Op::Kind::kToggleDisabled, .skill = 1},
       {.kind = Op::Kind::kEdit, .skill = 0},
       {.kind = Op::Kind::kToggleOnDisk, .skill = 0},
       {.kind = Op::Kind::kToggleReader},
       {.kind = Op::Kind::kTogglePromoted, .skill = 0}},
      Bound{.depth = 5});
}
