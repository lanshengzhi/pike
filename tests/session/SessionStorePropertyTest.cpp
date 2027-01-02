#include "PropertyTest.hpp"
#include "TestDsl.hpp"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace session_store_property {

using namespace pike;
using namespace pike::session;
using pike::test::property::Property;
using pike::test::property::Rng;

struct Op {
  enum class Kind : std::uint8_t {
    kAppend,
    kRewind,        // Switch the branch head to an earlier record or the root.
    kFork,          // Fork at a record and continue in the fork.
    kForkSnapshot,  // Fork at a record and stay.
    kOpen,          // Continue in another of the sessions.
    kReload,
    kContest,  // A second writer tries the live Session ID.
    kTear,     // Crash halfway through writing a record, then reload.
    kLabel,
    kRename,
  };
  Kind kind{Kind::kAppend};
  std::uint32_t target{0};
};

std::string Print(const Op& op) {
  const std::string at = std::to_string(op.target) + " (mod count)";
  switch (op.kind) {
    case Op::Kind::kAppend:
      return "append a record";
    case Op::Kind::kRewind:
      return "rewind to record " + at + "; the last index means the root";
    case Op::Kind::kFork:
      return "fork at record " + at + " and switch to the fork";
    case Op::Kind::kForkSnapshot:
      return "snapshot-fork at record " + at + " without switching";
    case Op::Kind::kOpen:
      return "open session " + at;
    case Op::Kind::kReload:
      return "close and reload the session";
    case Op::Kind::kContest:
      return "open a second writer for the live ID";
    case Op::Kind::kTear:
      return "crash while writing a record, cut at " + at + ", and reload";
    case Op::Kind::kLabel:
      return "label record " + at;
    case Op::Kind::kRename:
      return "rename session";
  }
  return {};
}

Op Generate(Rng& rng) {
  constexpr Op::Kind kKinds[] = {
      Op::Kind::kAppend,       Op::Kind::kAppend, Op::Kind::kAppend,
      Op::Kind::kAppend,       Op::Kind::kRewind, Op::Kind::kFork,
      Op::Kind::kForkSnapshot, Op::Kind::kOpen,   Op::Kind::kReload,
      Op::Kind::kTear,         Op::Kind::kLabel,  Op::Kind::kRename,
      Op::Kind::kContest};
  return {.kind = kKinds[rng.Below(std::size(kKinds))],
          .target = rng.Below(16)};
}

// A rename is a node in the tree and sets the name for the entire session.
struct Session {
  struct Node {
    std::string parent{};  // Empty at the root.
    std::string label{};
    bool rename{false};
    bool operator==(const Node&) const = default;
  };
  std::map<std::string, Node> nodes{};
  std::vector<std::string> order{};
  std::string name{};
  std::string head{};
  std::string locator{};
  std::string file{};  // Bytes on disk when it was last left.

  std::vector<std::string> Path(const std::string& leaf) const {
    std::vector<std::string> path;
    for (std::string at = leaf; !at.empty(); at = nodes.at(at).parent) {
      path.insert(path.begin(), at);
    }
    return path;
  }
  std::vector<std::string> Records(const std::string& leaf) const {
    std::vector<std::string> out = Path(leaf);
    std::erase_if(out, [&](const auto& t) { return nodes.at(t).rename; });
    return out;
  }
  Session ForkAt(const std::string& leaf) const {
    Session fork;
    for (const auto& text : Path(leaf)) {
      fork.nodes[text] = nodes.at(text);
      if (nodes.at(text).rename) {
        fork.name = text;
      } else {
        fork.order.push_back(text);
      }
    }
    fork.head = leaf;
    return fork;
  }
};

std::string TextOf(const ReadRecord& record) {
  const auto* summary = std::get_if<BranchSummaryRecord>(record.record.get());
  return summary ? summary->summary : std::string{};
}

std::string IdOf(const ReadModelBase& snapshot, const std::string& text) {
  for (const auto& r : snapshot.records) {
    if (TextOf(r) == text) return r.id;
  }
  return "missing-" + text;
}

std::string Join(const std::vector<std::string>& items) {
  std::string out = "[";
  for (const auto& item : items) out += (out.size() > 1 ? " " : "") + item;
  return out + "]";
}

// What the Read Model shows of one session, in the model's terms.
std::optional<std::string> Differs(const ReadModelBase& snapshot,
                                   const Session& model) {
  std::map<std::string, std::string> text_by_id;
  for (const auto& r : snapshot.records) {
    if (const auto text = TextOf(r); !text.empty()) text_by_id[r.id] = text;
  }
  std::vector<std::string> path;
  for (const auto& id : snapshot.lineage) {
    if (text_by_id.contains(id)) path.push_back(text_by_id[id]);
  }
  const auto expected = model.Records(model.head);
  if (path != expected) {
    return "branch is " + Join(path) + ", expected " + Join(expected);
  }
  // Every branch, not only the active one.
  if (text_by_id.size() != model.order.size()) {
    return "holds " + std::to_string(text_by_id.size()) +
           " records, expected " + std::to_string(model.order.size());
  }
  std::map<std::string, std::string> parent_by_id;
  for (const auto& r : snapshot.records) parent_by_id[r.id] = r.parent_id;
  for (const auto& text : model.order) {
    const std::string id = IdOf(snapshot, text);
    if (!parent_by_id.contains(id)) return "lost record " + text;
    std::string at = parent_by_id[id];
    while (!at.empty() && !text_by_id.contains(at)) at = parent_by_id[at];
    const auto ancestors = model.Records(model.nodes.at(text).parent);
    if (text_by_id[at] != (ancestors.empty() ? "" : ancestors.back())) {
      return "wrong parent of " + text;
    }
    std::string label;
    for (const auto& l : snapshot.labels) {
      if (l.target_id == id) label = l.label;
    }
    if (label != model.nodes.at(text).label) {
      return "label of " + text + " is '" + label + "'";
    }
  }
  if (snapshot.session_name != model.name) {
    return "session name is '" + snapshot.session_name + "', expected '" +
           model.name + "'";
  }
  return std::nullopt;
}

class Run {
 public:
  Run(EventLoop& loop, tools::ToolPipeline& pipeline)
      : loop_(loop), pipeline_(pipeline) {}

  std::optional<std::string> Apply(const std::vector<Op>& ops) {
    if (!Open(SessionOpenSpec::New("", dir_.Path()))) return "open failed";
    sessions_.emplace_back();
    for (std::size_t i = 0; i < ops.size(); ++i) {
      auto failure = Step(ops[i]);
      if (!failure) failure = Verify();
      if (failure) {
        return "after op " + std::to_string(i + 1) + ": " + *failure;
      }
    }
    // Every session, the active one included, reloads to what the model holds.
    for (std::size_t s = 0; s < sessions_.size(); ++s) {
      if (sessions_[s].locator.empty()) continue;
      auto failure = Enter(s);
      if (!failure) failure = Verify();
      if (failure) {
        return "reopening session " + std::to_string(s) + ": " + *failure;
      }
    }
    return std::nullopt;
  }

 private:
  Session& Current() { return sessions_[current_]; }

  bool Open(SessionOpenSpec spec) {
    if (spec.cwd.empty()) spec.cwd = pipeline_.WorkspaceRoot();
    coordinator_.reset();  // Releases the session file lock first.
    auto opened = SessionCoordinator::Open(
        loop_, models_, pipeline_, {.model = "mock-model"}, std::move(spec));
    if (!opened) return false;
    coordinator_ = std::move(*opened);
    return true;
  }

  static std::string Bytes(const std::string& path) {
    return pike::ReadFileToString(path).value_or("<unreadable>");
  }

  void Leave() {
    if (!Current().locator.empty()) Current().file = Bytes(Current().locator);
  }

  std::optional<std::string> Enter(std::size_t session) {
    Leave();
    current_ = session;
    if (!Open(SessionOpenSpec::Open(Current().locator, dir_.Path()))) {
      return "cannot reopen";
    }
    return std::nullopt;
  }

  std::optional<std::string> Submit(const SessionCommand& command) {
    const auto result = coordinator_->Submit(command);
    if (result) return std::nullopt;
    return "command failed: " + result.error().message;
  }

  std::optional<std::string> Step(const Op& op) {
    Session& s = Current();
    const auto pick = [&] { return s.order[op.target % s.order.size()]; };
    switch (op.kind) {
      case Op::Kind::kAppend: {
        const std::string text = "n" + std::to_string(++records_);
        if (auto f = Submit(AppendBranchSummary{.summary = text})) return f;
        s.nodes[text] = {.parent = s.head};
        s.order.push_back(text);
        s.head = text;
        s.locator = coordinator_->Snapshot().session_locator;
        break;
      }
      case Op::Kind::kRewind: {
        if (s.order.empty()) break;
        const std::size_t at = op.target % (s.order.size() + 1);
        const std::string leaf = at < s.order.size() ? s.order[at] : "";
        if (auto f = Submit(SwitchBranch{
                .record_id = leaf.empty()
                                 ? std::string{}
                                 : IdOf(coordinator_->Snapshot(), leaf)})) {
          return f;
        }
        s.head = leaf;
        break;
      }
      case Op::Kind::kFork:
      case Op::Kind::kForkSnapshot: {
        if (s.order.empty()) break;
        const std::string leaf = pick();
        const std::string id = IdOf(coordinator_->Snapshot(), leaf);
        Session fork = s.ForkAt(leaf);
        if (op.kind == Op::Kind::kForkSnapshot) {
          const auto made = coordinator_->ForkSnapshot({.up_to_entry_id = id});
          if (!made) return "fork failed: " + made.error().message;
          fork.locator = made->session_locator;
          fork.file = Bytes(fork.locator);
          sessions_.push_back(std::move(fork));
          break;
        }
        Leave();
        if (auto f = Submit(ForkSession{.entry_id = id, .at_entry = true})) {
          return f;
        }
        fork.locator = coordinator_->Snapshot().session_locator;
        sessions_.push_back(std::move(fork));
        current_ = sessions_.size() - 1;
        break;
      }
      case Op::Kind::kOpen: {
        const std::size_t to = op.target % sessions_.size();
        if (to != current_ && !sessions_[to].locator.empty()) return Enter(to);
        break;
      }
      case Op::Kind::kReload:
        if (!s.locator.empty()) return Enter(current_);
        break;
      case Op::Kind::kContest: {
        auto other = pike::ai::ModelRuntime::CreateMock({});
        const auto opened = SessionCoordinator::Open(
            loop_, other, pipeline_, {.model = "mock-model"},
            SessionOpenSpec::WithSessionId(coordinator_->Snapshot().session_id,
                                           dir_.Path()));
        if (opened || opened.error().code != ErrorCode::kBusy) {
          return "a second writer did not get Busy";
        }
        break;
      }
      case Op::Kind::kTear: {
        if (s.locator.empty()) break;
        const auto prefix = Bytes(s.locator);
        coordinator_.reset();
        constexpr std::string_view kRecord =
            R"({"type":"branch_summary","id":"torn","summary":"torn"})";
        std::ofstream{s.locator, std::ios::app}
            << kRecord.substr(0, 1 + (op.target * 7) % (kRecord.size() - 1));
        if (auto failure = Enter(current_)) return failure;
        if (Bytes(s.locator) != prefix)
          return "recovery changed the committed prefix";
        break;
      }
      case Op::Kind::kLabel: {
        if (s.order.empty()) break;
        const std::string text = pick();
        const std::string label = "l" + std::to_string(++records_);
        if (auto f = Submit(
                SetEntryLabel{.target_id = IdOf(coordinator_->Snapshot(), text),
                              .label = label})) {
          return f;
        }
        s.nodes[text].label = label;
        break;
      }
      case Op::Kind::kRename: {
        if (s.order.empty()) break;
        const std::string name = "s" + std::to_string(++records_);
        if (auto f = Submit(SetSessionName{name})) return f;
        s.nodes[name] = {.parent = s.head, .rename = true};
        s.name = name;
        s.head = name;
        break;
      }
    }
    return std::nullopt;
  }

  std::optional<std::string> Verify() {
    if (auto f = Differs(coordinator_->Snapshot(), Current())) return f;
    for (std::size_t s = 0; s < sessions_.size(); ++s) {
      if (s != current_ && !sessions_[s].locator.empty() &&
          Bytes(sessions_[s].locator) != sessions_[s].file) {
        return "session " + std::to_string(s) +
               " changed on disk while session " + std::to_string(current_) +
               " was active";
      }
    }
    return std::nullopt;
  }

  EventLoop& loop_;
  tools::ToolPipeline& pipeline_;
  ai::ModelRuntime models_{ai::ModelRuntime::CreateMock({})};
  test::TempDir dir_{};
  std::unique_ptr<SessionCoordinator> coordinator_{};
  std::vector<Session> sessions_{};
  std::size_t current_{0};
  int records_{0};
};

TEST_CASE(
    "Property: Session Store reloads what it holds and forks in isolation") {
  EventLoop loop;
  test::TempDir workspace;
  tools::ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
  const Property<Op> property{
      .generate = Generate,
      .run =
          [&](const std::vector<Op>& ops) {
            return Run{loop, pipeline}.Apply(ops);
          },
      .print = Print,
      .simplify =
          [](const Op& op) {
            std::vector<Op> out;
            for (std::uint32_t t = 0; t < op.target; ++t) {
              out.push_back({.kind = op.kind, .target = t});
            }
            return out;
          }};
  pike::test::property::Check(property, {.runs = 100, .max_ops = 25});
  pike::test::property::CheckExhaustive(
      property,
      {{.kind = Op::Kind::kRename},
       {.kind = Op::Kind::kRewind},
       {.kind = Op::Kind::kRewind, .target = 1},
       {.kind = Op::Kind::kReload},
       {.kind = Op::Kind::kContest},
       {.kind = Op::Kind::kTear}},
      {.depth = 3}, {{.kind = Op::Kind::kAppend}});
}

}  // namespace session_store_property
