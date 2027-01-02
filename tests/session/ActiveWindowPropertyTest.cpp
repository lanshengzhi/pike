#include "PropertyTest.hpp"
#include "TestDsl.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace active_window_property {

using namespace pike;
using namespace pike::session;
using pike::test::property::Property;
using pike::test::property::Rng;

struct Op {
  enum class Kind : std::uint8_t {
    kPrompt,
    kToolPrompt,  // The model calls a tool before it answers.
    kOverflow,    // The first request is too long, so the run compacts.
    kCompact,
    kRename,
    kThinking,
    kLabel,
    kRewind,  // Switch the branch head to an earlier turn, boundary or root.
    kFork,
    kReload,
  };
  enum class During : std::uint8_t { kNothing, kRename, kThinking };
  Kind kind{Kind::kPrompt};
  std::uint32_t target{0};          // Text length, or which record.
  During during{During::kNothing};  // Committed while a summary streams.
};

std::string Print(const Op& op) {
  const std::string at = " " + std::to_string(op.target);
  std::string during;
  if (op.during == Op::During::kRename) during = ", renamed meanwhile";
  if (op.during == Op::During::kThinking) {
    during = ", thinking level changed meanwhile";
  }
  switch (op.kind) {
    case Op::Kind::kPrompt:
      return "prompt of length" + at;
    case Op::Kind::kToolPrompt:
      return "prompt with a tool call, length" + at;
    case Op::Kind::kOverflow:
      return "prompt that overflows, length" + at + during;
    case Op::Kind::kCompact:
      return "compact" + during;
    case Op::Kind::kRename:
      return "rename the session";
    case Op::Kind::kThinking:
      return "change the thinking level";
    case Op::Kind::kLabel:
      return "label stop" + at + " (mod count)";
    case Op::Kind::kRewind:
      return "rewind to stop" + at + " (mod count); the last means the root";
    case Op::Kind::kFork:
      return "fork at stop" + at + " (mod count) and continue there";
    case Op::Kind::kReload:
      return "close and reload the session";
  }
  return {};
}

Op Generate(Rng& rng) {
  constexpr Op::Kind kKinds[] = {
      Op::Kind::kPrompt,     Op::Kind::kPrompt,     Op::Kind::kPrompt,
      Op::Kind::kToolPrompt, Op::Kind::kToolPrompt, Op::Kind::kOverflow,
      Op::Kind::kCompact,    Op::Kind::kCompact,    Op::Kind::kCompact,
      Op::Kind::kRename,     Op::Kind::kThinking,   Op::Kind::kLabel,
      Op::Kind::kRewind,     Op::Kind::kFork,       Op::Kind::kReload};
  return {.kind = kKinds[rng.Below(std::size(kKinds))],
          .target = rng.Below(12),
          .during = static_cast<Op::During>(rng.Below(3))};
}

using Marks = std::vector<std::string>;

// Every text in the session starts with a unique mark such as `p12;`. Returns
// the marks of the given kinds in `text`, in order.
Marks MarksIn(std::string_view text, std::string_view kinds) {
  Marks out;
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (!kinds.contains(text[i])) continue;
    std::size_t end = i + 1;
    while (end < text.size() && text[end] >= '0' && text[end] <= '9') ++end;
    if (end > i + 1 && end < text.size() && text[end] == ';' &&
        (i == 0 || std::string_view{" \n>:"}.contains(text[i - 1]))) {
      out.emplace_back(text.substr(i, end - i));
    }
  }
  return out;
}

constexpr std::string_view kMessages = "pat";  // Prompt, answer, tool result.
constexpr std::string_view kSummary = "s";

Marks MarksIn(const ai::InferenceRequest& request, std::string_view kinds) {
  Marks out;
  for (const auto& message : request.messages) {
    for (auto& mark : MarksIn(message.content, kinds)) {
      out.push_back(std::move(mark));
    }
  }
  return out;
}

std::string Join(const Marks& marks) {
  std::string out = "[";
  for (const auto& mark : marks) out += (out.size() > 1 ? " " : "") + mark;
  return out + "]";
}

// The conversation as a tree of marks. The model knows which marks a summary
// was made from by reading the summary request, and nothing about positions.
struct Node {
  std::string parent{};
  std::string id{};
  bool boundary{false};
  Marks summarized{};  // By this boundary and those before it.
};

struct Session {
  std::map<std::string, Node> nodes{};
  std::vector<std::string> stops{};  // Finished turns and boundaries.
  std::string head{};

  Marks Path() const {
    Marks path;
    for (std::string at = head; !at.empty(); at = nodes.at(at).parent) {
      path.push_back(at);
    }
    std::ranges::reverse(path);
    return path;
  }
  const Node* Boundary() const {
    for (std::string at = head; !at.empty(); at = nodes.at(at).parent) {
      if (nodes.at(at).boundary) return &nodes.at(at);
    }
    return nullptr;
  }
  // Every message on the branch that no summary covers.
  Marks Window() const {
    const Node* boundary = Boundary();
    Marks out;
    for (const auto& mark : Path()) {
      if (nodes.at(mark).boundary) continue;
      if (boundary != nullptr &&
          std::ranges::contains(boundary->summarized, mark)) {
        continue;
      }
      out.push_back(mark);
    }
    return out;
  }
};

class Run {
 public:
  // `long_history` starts from a file big enough that a reload after a
  // compaction defers the records before the Active Window.
  Run(EventLoop& loop, tools::ToolPipeline& pipeline, bool long_history,
      int& deferred_loads)
      : loop_(loop), pipeline_(pipeline), deferred_loads_(deferred_loads) {
    config_.compaction.keep_recent_tokens = 12;
    // The long history must still fit in one summary request.
    config_.compaction.max_record_bytes = 200;
    if (long_history) Seed();
    Open(long_history
             ? SessionOpenSpec::Open(dir_.Path() + "/seed.jsonl", dir_.Path())
             : SessionOpenSpec::New("", dir_.Path()));
  }

  std::optional<std::string> Apply(const std::vector<Op>& ops) {
    for (std::size_t i = 0; i < ops.size() && !violation_; ++i) {
      Step(ops[i]);
      CheckReadModel();
      if (violation_) *violation_ = At(i) + *violation_;
    }
    if (!violation_) {
      Reload();
      CheckReadModel();
      Step({.kind = Op::Kind::kPrompt});
      if (violation_) *violation_ = "after reloading: " + *violation_;
    }
    return violation_;
  }

 private:
  struct Stream {
    ai::InferenceRequest request{};
    ai::MockStreamControl control{};
  };

  static std::string At(std::size_t i) {
    return "after op " + std::to_string(i + 1) + ": ";
  }

  void Fail(std::string violation) {
    if (!violation_) violation_ = std::move(violation);
  }

  std::string NewMark(char kind) {
    return std::string{kind} + std::to_string(++marks_);
  }

  void Seed() {
    std::string file =
        EncodeSessionHeaderJson("seed", "2026-01-01T00:00:00.000Z",
                                pipeline_.WorkspaceRoot()) +
        "\n";
    std::string parent;
    const auto add = [&](const std::string& id, const ConversationRecord& rec) {
      file += EncodeSessionEntryJson(id, parent, "2026-01-01T00:00:01.000Z",
                                     rec, {}) +
              "\n";
      parent = id;
    };
    add("genesis", SessionGenesisRecord{.content = "sys"});
    for (int i = 0; i < 35; ++i) {
      const std::string prompt = NewMark('p');
      const std::string answer = NewMark('a');
      add(prompt, UserPromptRecord{.text = prompt + ";"});
      add(answer,
          AssistantTurnRecord{
              .text = answer + ";" +
                      std::string(i == 0 ? std::size_t{1} << 20U : 0U, 'x'),
              .stop_reason = "stop"});
      for (const auto& mark : {prompt, answer}) {
        model_.nodes[mark] = {.parent = model_.head, .id = mark};
        model_.head = mark;
      }
      model_.stops.push_back(answer);
    }
    test::WriteFile(dir_.Path() + "/seed.jsonl", file);
  }

  void Open(SessionOpenSpec spec) {
    if (spec.cwd.empty()) spec.cwd = pipeline_.WorkspaceRoot();
    subscription_ = {};
    session_.reset();  // Releases the session file lock first.
    auto opened = SessionCoordinator::Open(loop_, models_, pipeline_, config_,
                                           std::move(spec));
    if (!opened) return Fail("open failed: " + opened.error().message);
    session_ = std::move(*opened);
    if (session_->Snapshot().has_deferred_prefix) ++deferred_loads_;
    subscription_ = session_->Subscribe([this](const ReadModelEvent& event) {
      const auto* patch = std::get_if<ReadModelPatch>(&event);
      if (patch == nullptr) return;
      if (const auto* r = std::get_if<RecordAppended>(&patch->payload)) {
        OnRecord(r->record_id, r->record);
      } else if (const auto* t = std::get_if<ToolCompleted>(&patch->payload)) {
        OnRecord(t->record_id, t->record);
      }
    });
  }

  void Reload() {
    // There is no file before the first record.
    if (model_.nodes.empty()) return;
    Open(SessionOpenSpec::Open(session_->Snapshot().session_locator,
                               dir_.Path()));
  }

  void OnRecord(const std::string& id, const ConversationRecord& record) {
    Node node{.parent = model_.head, .id = id};
    std::string mark;
    bool stop = false;
    if (const auto* prompt = std::get_if<UserPromptRecord>(&record)) {
      mark = prompt->text;
      staged_.clear();
    } else if (const auto* answer = std::get_if<AssistantTurnRecord>(&record)) {
      if (answer->stop_reason == "error") return;
      mark = answer->text;
      stop = answer->tool_calls.empty();
    } else if (const auto* tool = std::get_if<ToolExecutionRecord>(&record)) {
      mark = tool->content;
    } else if (const auto* b = std::get_if<CompactionBoundaryRecord>(&record)) {
      const Node* previous = model_.Boundary();
      // The summary before this one is summarized again, or copied into it.
      Marks carried = MarksIn(b->summary, kSummary);
      carried.insert(carried.end(), carried_.begin(), carried_.end());
      carried_.clear();
      if (previous != nullptr) {
        node.summarized = previous->summarized;
        for (const auto& earlier : summaries_[previous->id]) {
          if (!std::ranges::contains(carried, earlier)) {
            Fail("the new summary drops the earlier summary " + earlier);
          }
        }
      }
      const Marks window = model_.Window();
      if (summarized_.size() > window.size() ||
          !std::equal(summarized_.begin(), summarized_.end(), window.begin())) {
        Fail("the summary was made from " + Join(summarized_) +
             ", which does not begin " + Join(window));
      }
      node.summarized.insert(node.summarized.end(), summarized_.begin(),
                             summarized_.end());
      node.boundary = true;
      mark = NewMark('b') + ";";
      stop = true;
      summarized_.clear();
      summaries_[id] = MarksIn(b->summary, kSummary);
    } else {
      return;
    }
    mark = mark.substr(0, mark.find(';'));
    model_.nodes[mark] = std::move(node);
    model_.head = mark;
    if (stop) model_.stops.push_back(mark);
  }

  void Submit(const SessionCommand& command) {
    if (const auto done = session_->Submit(command); !done) {
      if (std::holds_alternative<CompactSession>(command) &&
          done.error().code == ErrorCode::kContextLengthExceeded &&
          done.error().message.contains("no safe cut")) {
        return;
      }
      Fail("command failed: " + done.error().message);
    }
  }

  void Rename() { Submit(SetSessionName{"name" + std::to_string(++names_)}); }
  void ChangeThinking() {
    Submit(SetThinkingLevel{.level = ++names_ % 2 == 0
                                         ? ai::ThinkingLevel::kLow
                                         : ai::ThinkingLevel::kHigh});
  }

  void Reply(Stream& stream, const ai::MockTurn& turn) {
    for (const auto& event : turn.events) stream.control.emit(event);
    stream.control.finish(turn.terminal_error
                              ? Status{std::unexpected(*turn.terminal_error)}
                              : Ok());
  }

  // Answers inference requests until the session is idle.
  void Drive(const Op& op) {
    bool overflow = op.kind == Op::Kind::kOverflow;
    bool call_tool = op.kind == Op::Kind::kToolPrompt;
    Op::During during = op.during;
    const std::string pad(std::size_t{op.target % 4} * 12U, '.');
    while (!violation_) {
      if (!test::PumpUntil(loop_, [&] {
            return !streams_.empty() || !session_->HasActiveWork();
          })) {
        return Fail("the session hangs");
      }
      if (streams_.empty()) return;
      Stream stream = std::move(streams_.front());
      streams_.erase(streams_.begin());
      if (stream.request.system.contains("compaction summarizer")) {
        ReadSummaryRequest(stream.request);
        switch (std::exchange(during, Op::During::kNothing)) {
          case Op::During::kNothing:
            break;
          case Op::During::kRename:
            Rename();
            break;
          case Op::During::kThinking:
            ChangeThinking();
            break;
        }
        Reply(stream, test::TextTurn(NewMark('s') + ";"));
        continue;
      }
      CheckRequest(stream.request);
      if (std::exchange(overflow, false)) {
        Reply(stream,
              test::ErrorTurn(ErrorCode::kContextLengthExceeded, "too long"));
      } else if (std::exchange(call_tool, false)) {
        const std::string id = "call" + std::to_string(++marks_);
        Reply(stream, test::ToolTurn({ai::TextDelta{NewMark('a') + ";" + pad},
                                      test::MakeToolCall(id, "probe", "{}")}));
      } else {
        Reply(stream, test::TextTurn(NewMark('a') + ";" + pad));
      }
    }
  }

  void ReadSummaryRequest(const ai::InferenceRequest& request) {
    for (auto& mark : MarksIn(request, kMessages)) {
      summarized_.push_back(std::move(mark));
    }
    for (auto& mark : MarksIn(request, kSummary)) {
      carried_.push_back(std::move(mark));
    }
  }

  // The request holds the summary, then every message it does not cover.
  void CheckRequest(const ai::InferenceRequest& request) {
    const Marks sent = MarksIn(request, kMessages);
    Marks expected = model_.Window();
    expected.insert(expected.end(), staged_.begin(), staged_.end());
    if (sent != expected) {
      return Fail("the request holds " + Join(sent) + ", expected " +
                  Join(expected));
    }
    if (!sent.empty() && sent.front().starts_with('t')) {
      return Fail("the request starts with tool result " + sent.front());
    }
    const Marks summary =
        request.messages.empty()
            ? Marks{}
            : MarksIn(request.messages.front().content, kSummary);
    const Node* boundary = model_.Boundary();
    const Marks& latest =
        boundary != nullptr ? summaries_[boundary->id] : no_summary_;
    if (summary != latest) {
      Fail("the request holds summary " + Join(summary) + ", expected " +
           Join(latest));
    }
  }

  void CheckReadModel() {
    if (violation_) return;
    Marks shown;
    bool boundary_first = false;
    for (const ReadRecord* r : ActiveWindowRecords(session_->Snapshot())) {
      if (std::holds_alternative<CompactionBoundaryRecord>(*r->record)) {
        boundary_first = shown.empty();
        if (model_.Boundary() == nullptr || r->id != model_.Boundary()->id) {
          return Fail("the Read Model shows the wrong boundary");
        }
      }
      for (const auto& [mark, node] : model_.nodes) {
        if (node.id == r->id && !node.boundary) shown.push_back(mark);
      }
    }
    if (shown != model_.Window()) {
      return Fail("the Read Model shows " + Join(shown) + ", expected " +
                  Join(model_.Window()));
    }
    if (boundary_first != (model_.Boundary() != nullptr)) {
      Fail("the Read Model does not start with the boundary");
    }
  }

  void Step(const Op& op) {
    if (violation_) return;
    const auto stop = [&]() -> const std::string& {
      return model_.stops[op.target % model_.stops.size()];
    };
    switch (op.kind) {
      case Op::Kind::kPrompt:
      case Op::Kind::kToolPrompt:
      case Op::Kind::kOverflow: {
        staged_ = {NewMark('p')};
        Submit(SubmitPrompt{.prompt =
                                staged_.front() + ";" +
                                std::string(std::size_t{op.target} * 4U, '.')});
        Drive(op);
        break;
      }
      case Op::Kind::kCompact:
        Submit(CompactSession{});
        Drive(op);
        break;
      case Op::Kind::kRename:
        if (!model_.nodes.empty()) Rename();
        break;
      case Op::Kind::kThinking:
        ChangeThinking();
        break;
      case Op::Kind::kLabel:
        if (model_.stops.empty()) break;
        Submit(SetEntryLabel{.target_id = model_.nodes.at(stop()).id,
                             .label = "l" + std::to_string(++names_)});
        break;
      case Op::Kind::kRewind: {
        if (model_.stops.empty()) break;
        const std::size_t at = op.target % (model_.stops.size() + 1);
        const std::string to =
            at < model_.stops.size() ? model_.stops[at] : std::string{};
        Submit(SwitchBranch{.record_id = to.empty() ? std::string{}
                                                    : model_.nodes.at(to).id});
        model_.head = to;
        break;
      }
      case Op::Kind::kFork: {
        if (model_.stops.empty()) break;
        const std::string at = stop();
        Submit(
            ForkSession{.entry_id = model_.nodes.at(at).id, .at_entry = true});
        model_.head = at;
        const Marks path = model_.Path();
        std::erase_if(model_.stops, [&](const auto& mark) {
          return !std::ranges::contains(path, mark);
        });
        std::erase_if(model_.nodes, [&](const auto& node) {
          return !std::ranges::contains(path, node.first);
        });
        break;
      }
      case Op::Kind::kReload:
        Reload();
        break;
    }
  }

  EventLoop& loop_;
  tools::ToolPipeline& pipeline_;
  int& deferred_loads_;
  test::TempDir dir_{};
  std::vector<Stream> streams_{};
  ai::ModelRuntime models_{ai::ModelRuntime::CreateMock(
      {.hook = [this](const ai::InferenceRequest& request,
                      ai::MockStreamControl control) -> ai::MockCancelCallback {
        streams_.push_back({.request = request, .control = std::move(control)});
        return {};
      }})};
  SessionCoordinator::Config config_{.model = "mock-model"};
  std::unique_ptr<SessionCoordinator> session_{};
  ReadModelSubscription subscription_{};
  Session model_{};
  Marks staged_{};      // The prompt, until it is committed.
  Marks summarized_{};  // What the summary being written is made from.
  Marks carried_{};     // Earlier summaries it is made from.
  const Marks no_summary_{};
  std::map<std::string, Marks> summaries_{};  // By boundary id.
  std::optional<std::string> violation_{};
  int marks_{0};
  int names_{0};
};

struct Fixture {
  EventLoop loop{};
  test::TempDir workspace{};
  tools::ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
  int results{0};
  int deferred_loads{0};

  Fixture() {
    auto probe = test::MakeStaticDynamicTool("probe");
    probe.start = [this](const tools::ToolCallRequest&,
                         tools::DynamicTool::CompletionCallback done) {
      done(tools::DynamicToolResult{.content =
                                        "t" + std::to_string(++results) + ";"});
      return AsyncOp{};
    };
    REQUIRE(pipeline.RegisterTool(std::move(probe)).has_value());
  }

  Property<Op> Window(bool long_history) {
    return {
        .generate = Generate,
        .run =
            [this, long_history](const std::vector<Op>& ops) {
              return Run{loop, pipeline, long_history, deferred_loads}.Apply(
                  ops);
            },
        .print = Print,
        .simplify =
            [](const Op& op) {
              std::vector<Op> out;
              if (op.during != Op::During::kNothing) {
                out.push_back({.kind = op.kind, .target = op.target});
              }
              for (std::uint32_t t = 0; t < op.target; ++t) {
                out.push_back(
                    {.kind = op.kind, .target = t, .during = op.during});
              }
              return out;
            }};
  }
};

TEST_CASE(
    "Property: every message is summarized or in the Active Window, once") {
  Fixture f;
  pike::test::property::Check(f.Window(false), {.runs = 150, .max_ops = 20});
}

TEST_CASE("Property: the Active Window survives a deferred load") {
  Fixture f;
  pike::test::property::Check(f.Window(true), {.runs = 25, .max_ops = 8});
  CHECK(f.deferred_loads > 0);
}

TEST_CASE("Exhaustive: the Active Window over short sessions") {
  Fixture f;
  pike::test::property::CheckExhaustive(
      f.Window(false),
      {{.kind = Op::Kind::kPrompt, .target = 5},
       {.kind = Op::Kind::kToolPrompt, .target = 1},
       {.kind = Op::Kind::kCompact, .during = Op::During::kRename},
       {.kind = Op::Kind::kOverflow, .target = 2},
       {.kind = Op::Kind::kLabel},
       {.kind = Op::Kind::kFork, .target = 1}},
      {.depth = 3}, {{.kind = Op::Kind::kPrompt, .target = 5}});
}

}  // namespace active_window_property
