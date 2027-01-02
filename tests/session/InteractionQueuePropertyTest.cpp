#include "PropertyTest.hpp"
#include "pike/session/internal/InteractionQueue.hpp"
#include "pike/support/EventLoop.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace interaction_queue_property {

using namespace pike;
using namespace pike::session;
using pike::test::property::Bound;
using pike::test::property::Property;
using pike::test::property::Rng;
using pike::tools::McpElicitationAction;
using pike::tools::PolicyDisposition;
using pike::tools::ToolApprovalDecisionKind;
using pike::tools::ToolCategory;
using Log = std::vector<std::string>;

enum class Answer : std::uint8_t {
  kAccept,
  kForSession,
  kDecline,
  kCancel,
  kBadJson,    // Elicitation accept with non-object content.
  kWrongKind,  // Payload of the other interaction kind.
  kUnknownId,
};
constexpr const char* kAnswers[] = {
    "accept",   "accept_for_session", "decline",   "cancel",
    "bad_json", "wrong_kind",         "unknown_id"};

// What a completion callback does to the queue that is calling it.
enum class Then : std::uint8_t {
  kNothing,
  kSubmit,    // Starts one more approval.
  kResolve,   // Accepts whatever is open.
  kWithdraw,  // AsyncOp::Cancel on the request submitted after this one.
  kCancelAll,
  kDestroy,  // The owner goes away: Close(), then CancelAll() unpublished.
};
constexpr const char* kThen[] = {"",
                                 ", callback submits another",
                                 ", callback accepts the open one",
                                 ", callback withdraws the next",
                                 ", callback cancels all",
                                 ", callback destroys the owner"};

struct Op {
  enum class Kind : std::uint8_t {
    kApproval,
    kElicitation,
    kResolve,
    kSetPolicy,
    kReevaluate,
    kWithdraw,       // AsyncOp::Cancel on a pending request.
    kWithdrawStale,  // AsyncOp::Cancel on every settled request.
    kCancelAll,
    kAnswerNextOpen,  // A subscriber that accepts from inside publish.
    kClose,           // Close() alone.
    kDestroyOnNextOpen,
    kDestroyOnNextResolved,
  };
  Kind kind{Kind::kApproval};
  bool bash{false};  // Category: bash, otherwise a dynamic tool.
  bool hook_forced{false};
  Then then{Then::kNothing};
  Answer answer{Answer::kAccept};
  PolicyDisposition disposition{PolicyDisposition::kAsk};
  std::uint32_t target{0};
};

std::string Print(const Op& op) {
  const std::string category = op.bash ? "bash" : "dynamic";
  const std::string then = kThen[static_cast<int>(op.then)];
  switch (op.kind) {
    case Op::Kind::kApproval:
      return "approval(" + category + (op.hook_forced ? ", hook_forced" : "") +
             then + ")";
    case Op::Kind::kElicitation:
      return "elicitation(" + then + ")";
    case Op::Kind::kResolve:
      return std::string{"resolve open: "} +
             kAnswers[static_cast<int>(op.answer)];
    case Op::Kind::kSetPolicy:
      return "policy " + category + "=" +
             std::string{pike::tools::PolicyDispositionName(op.disposition)};
    case Op::Kind::kReevaluate:
      return "reevaluate";
    case Op::Kind::kWithdraw:
      return "withdraw pending request at position " +
             std::to_string(op.target) + " (mod size; 0 is the head)";
    case Op::Kind::kWithdrawStale:
      return "cancel the handles of all settled requests";
    case Op::Kind::kCancelAll:
      return "cancel all";
    case Op::Kind::kAnswerNextOpen:
      return "accept the next open from inside publish";
    case Op::Kind::kClose:
      return "close";
    case Op::Kind::kDestroyOnNextOpen:
      return "destroy the owner from inside the next open publish";
    case Op::Kind::kDestroyOnNextResolved:
      return "destroy the owner from inside the next resolved publish";
  }
  return {};
}

Op Generate(Rng& rng) {
  // Requests and answers dominate so queues actually build up and drain.
  constexpr Op::Kind kKinds[] = {
      Op::Kind::kApproval,     Op::Kind::kApproval,  Op::Kind::kApproval,
      Op::Kind::kApproval,     Op::Kind::kResolve,   Op::Kind::kResolve,
      Op::Kind::kResolve,      Op::Kind::kResolve,   Op::Kind::kElicitation,
      Op::Kind::kElicitation,  Op::Kind::kSetPolicy, Op::Kind::kReevaluate,
      Op::Kind::kWithdraw,     Op::Kind::kCancelAll, Op::Kind::kAnswerNextOpen,
      Op::Kind::kWithdrawStale};
  Op op{.kind = kKinds[rng.Below(std::size(kKinds))]};
  op.bash = rng.Below(2) == 0;
  op.hook_forced = rng.Below(8) == 0;
  if (rng.Below(5) == 0) op.then = static_cast<Then>(1 + rng.Below(5));
  op.answer =
      rng.Below(2) == 0 ? Answer::kAccept : static_cast<Answer>(rng.Below(7));
  op.disposition = static_cast<PolicyDisposition>(rng.Below(3));
  op.target = rng.Below(8);
  // Rare: little of interest happens once the queue is closed.
  if (rng.Below(64) == 0) {
    constexpr Op::Kind kClosing[] = {Op::Kind::kClose,
                                     Op::Kind::kDestroyOnNextOpen,
                                     Op::Kind::kDestroyOnNextResolved};
    op.kind = kClosing[rng.Below(std::size(kClosing))];
  }
  return op;
}

std::vector<Op> Simplify(const Op& op) {
  std::vector<Op> out;
  Op plain = op;
  plain.then = Then::kNothing;
  plain.hook_forced = false;
  plain.answer = Answer::kAccept;
  if (plain.then != op.then || plain.hook_forced != op.hook_forced ||
      plain.answer != op.answer) {
    out.push_back(plain);
  }
  for (std::uint32_t target = 0; target < op.target; ++target) {
    if (op.kind != Op::Kind::kWithdraw) break;
    out.push_back(op);
    out.back().target = target;
  }
  return out;
}

// The specification: one FIFO of unsettled requests, of which only the head
// may be open. Once closed it publishes nothing, opens nothing and accepts no
// answer; what it holds settles as cancelled.
struct Model {
  struct Request {
    int serial{0};
    bool elicitation{false};
    bool bash{false};
    bool hook_forced{false};
    Then then{Then::kNothing};
    bool open{false};
    // The caller got a handle: not when the request settled or the queue
    // closed before the submit returned.
    bool has_handle{false};
  };
  std::deque<Request> pending{};
  // Requests an ongoing CancelAll has taken but not settled yet.
  std::vector<std::deque<Request>*> cancelling{};
  PolicyDisposition policy[2]{PolicyDisposition::kAsk, PolicyDisposition::kAsk};
  bool granted[2]{false, false};
  bool auto_answer{false};
  bool destroy_on_open{false};
  bool destroy_on_resolved{false};
  bool closed{false};
  bool opening{false};
  int next_serial{0};
  Log log{};

  PolicyDisposition Disposition(const Request& r) const {
    const PolicyDisposition base = policy[r.bash ? 1 : 0];
    if (base == PolicyDisposition::kDeny) return base;
    if (r.hook_forced) return PolicyDisposition::kAsk;
    return granted[r.bash ? 1 : 0] ? PolicyDisposition::kAllow : base;
  }
  void Callback(const Request& r, const std::string& outcome) {
    log.push_back("callback " + std::to_string(r.serial) + " " + outcome);
    switch (r.then) {
      case Then::kNothing:
        break;
      case Then::kSubmit:
        Add({});
        break;
      case Then::kResolve: {
        const bool ok = Resolve(Answer::kAccept);
        log.push_back(ok ? "resolved inside" : "rejected inside");
        break;
      }
      case Then::kWithdraw:
        Withdraw(r.serial + 1);
        break;
      case Then::kCancelAll:
        CancelAll("session_closed");
        break;
      case Then::kDestroy:
        Destroy();
        break;
    }
  }
  void Add(Request r) {
    r.serial = next_serial++;
    pending.push_back(r);
    // Behind others it only waits; whoever settles the head advances.
    if (pending.size() == 1) Advance();
    const auto it = std::ranges::find(pending, r.serial, &Request::serial);
    if (it != pending.end()) it->has_handle = !closed;
  }
  void Advance() {
    if (opening) return;
    opening = true;
    while (!closed && !pending.empty() && !pending.front().open) {
      const Request head = pending.front();
      const PolicyDisposition disp =
          head.elicitation ? PolicyDisposition::kAsk : Disposition(head);
      if (disp != PolicyDisposition::kAsk) {
        pending.pop_front();
        Callback(head, disp == PolicyDisposition::kAllow ? "accept" : "denied");
        continue;
      }
      pending.front().open = true;
      log.push_back("open " + std::to_string(head.serial));
      if (std::exchange(destroy_on_open, false)) Destroy();
      if (std::exchange(auto_answer, false)) Resolve(Answer::kAccept);
    }
    opening = false;
  }
  void Resolved(const Request& r, const char* reason) {
    log.push_back("resolved " + std::to_string(r.serial) + " " + reason);
    if (std::exchange(destroy_on_resolved, false)) Destroy();
  }
  // Returns whether the answer settled the open request.
  bool Resolve(Answer answer) {
    if (closed || pending.empty() || !pending.front().open) return false;
    const Request head = pending.front();
    if (answer == Answer::kWrongKind || answer == Answer::kUnknownId ||
        (answer == Answer::kBadJson && head.elicitation)) {
      return false;
    }
    pending.pop_front();
    if (!head.elicitation && answer == Answer::kForSession) {
      granted[head.bash ? 1 : 0] = true;
    }
    const bool cancel = !head.elicitation && answer == Answer::kCancel;
    Resolved(head, cancel ? "interrupted" : "responded");
    if (closed) {  // The subscriber just closed the session.
      Callback(head, "cancelled");
      return true;
    }
    // For an approval, kBadJson is an ordinary accept.
    std::string outcome = "accept";
    if (answer == Answer::kForSession) {
      outcome = head.elicitation ? "decline" : "accept_for_session";
    } else if (answer == Answer::kDecline) {
      outcome = "decline";
    } else if (answer == Answer::kCancel) {
      outcome = "cancel";
    }
    if (cancel) {
      log.push_back("interrupt run");
      CancelAll("interrupted");
      Callback(head, outcome);
      return true;
    }
    Callback(head, outcome);
    Advance();
    return true;
  }
  void Reevaluate() {
    if (closed || pending.empty()) return;
    const Request head = pending.front();
    if (!head.open) return Advance();
    if (head.elicitation) return;
    const PolicyDisposition disp = Disposition(head);
    if (disp == PolicyDisposition::kAsk) return;
    pending.pop_front();
    Resolved(head, "policy_changed");
    Callback(head, closed                              ? "cancelled"
                   : disp == PolicyDisposition::kAllow ? "accept"
                                                       : "denied");
    Advance();
  }
  // The caller no longer wants the callback.
  void Withdraw(int serial) {
    std::vector<std::deque<Request>*> lists = cancelling;
    lists.push_back(&pending);
    for (std::deque<Request>* list : lists) {
      const auto it = std::ranges::find(*list, serial, &Request::serial);
      if (it == list->end() || !it->has_handle) continue;
      const Request r = *it;
      list->erase(it);
      if (closed) return;
      if (r.open) Resolved(r, "interrupted");
      Advance();
      return;
    }
  }
  void CancelAll(const char* reason) {
    std::deque<Request> all = std::exchange(pending, {});
    cancelling.push_back(&all);
    while (!all.empty()) {
      const Request r = all.front();
      all.pop_front();
      if (r.open && !closed) Resolved(r, reason);
      Callback(r, "cancelled");
    }
    cancelling.pop_back();
  }
  void Destroy() {
    closed = true;
    CancelAll("unpublished");
  }
};

// The real queue, logging everything an owner and its callers can observe.
struct System {
  // `shared` serves every run; SetPolicy() resets the policy and grants.
  explicit System(pike::tools::ToolPipeline& shared)
      : pipeline(shared),
        queue(pipeline,
              {.publish = [this](ReadModelPatchPayload p) { Publish(p); },
               .active_turn_id = [] { return std::string{"turn"}; },
               .interrupt_run =
                   [this] {
                     log.push_back("interrupt run");
                     queue.CancelAll(InteractionCloseReason::kInterrupted,
                                     true);
                   }}) {
    SetPolicy();
  }

  pike::tools::ToolPipeline& pipeline;
  PolicyDisposition policy[2]{PolicyDisposition::kAsk, PolicyDisposition::kAsk};
  bool auto_answer{false};
  bool destroy_on_open{false};
  bool destroy_on_resolved{false};
  int next_serial{0};
  std::vector<pike::AsyncOp> handles{};
  std::string open_id{};
  int open_serial{-1};
  bool open_is_elicitation{false};
  Log log{};
  InteractionQueue queue;

  void SetPolicy() {
    auto p = pike::tools::ExecutionPolicy::ApprovalRequired();
    p.other_dynamic = policy[0];
    p.bash = policy[1];
    pipeline.SetExecutionPolicy(std::move(p));
  }

  void Publish(const ReadModelPatchPayload& payload) {
    if (const auto* opened = std::get_if<InteractionOpened>(&payload)) {
      open_id = opened->interaction.interaction_id;
      open_serial = std::stoi(opened->interaction.tool_call_id);
      open_is_elicitation = std::holds_alternative<McpElicitationInteraction>(
          opened->interaction.payload);
      log.push_back("open " + std::to_string(open_serial));
      if (std::exchange(destroy_on_open, false)) Destroy();
      if (std::exchange(auto_answer, false)) (void)Resolve(Answer::kAccept);
    } else if (const auto* done = std::get_if<InteractionResolved>(&payload)) {
      const std::string serial = done->interaction_id == open_id
                                     ? std::to_string(open_serial)
                                     : "unknown " + done->interaction_id;
      log.push_back("resolved " + serial + " " +
                    std::string{InteractionCloseReasonName(done->reason)});
      if (std::exchange(destroy_on_resolved, false)) Destroy();
    } else {
      log.push_back("unexpected patch");
    }
  }

  void Destroy() {
    queue.Close();
    queue.CancelAll(InteractionCloseReason::kSessionClosed, false);
  }

  void Callback(int serial, Then then, const std::string& outcome) {
    log.push_back("callback " + std::to_string(serial) + " " + outcome);
    const auto next = static_cast<std::size_t>(serial) + 1U;
    switch (then) {
      case Then::kNothing:
        break;
      case Then::kSubmit:
        Start({});
        break;
      case Then::kResolve: {
        const bool ok = Resolve(Answer::kAccept);
        log.push_back(ok ? "resolved inside" : "rejected inside");
        break;
      }
      case Then::kWithdraw:
        if (next < handles.size()) handles[next].Cancel();
        break;
      case Then::kCancelAll:
        queue.CancelAll(InteractionCloseReason::kSessionClosed, true);
        break;
      case Then::kDestroy:
        Destroy();
        break;
    }
  }

  static std::string Name(const Error& error) {
    return error.code == ErrorCode::kCancelled          ? "cancelled"
           : error.code == ErrorCode::kPermissionDenied ? "denied"
                                                        : error.message;
  }

  void Start(const Op& op) {
    const int serial = next_serial++;
    handles.emplace_back();
    pike::AsyncOp handle;
    if (op.kind == Op::Kind::kElicitation) {
      handle = queue.StartMcpElicitation(
          {.server_name = "srv", .tool_call_id = std::to_string(serial)},
          [this, serial,
           then = op.then](Result<pike::tools::McpElicitationResponse> r) {
            std::string outcome = r ? "" : Name(r.error());
            if (r) {
              outcome = r->action == McpElicitationAction::kAccept ? "accept"
                        : r->action == McpElicitationAction::kDecline
                            ? "decline"
                            : "cancel";
            }
            Callback(serial, then, outcome);
          });
    } else {
      pike::tools::ToolApprovalRequest request{
          .tool_call_id = std::to_string(serial),
          .tool_name = op.bash ? "bash" : "dyn",
          .category =
              op.bash ? ToolCategory::kBash : ToolCategory::kOtherDynamic,
          .proposed_session_grants =
              {{.kind = op.bash ? pike::tools::SessionGrantKind::kBash
                                : pike::tools::SessionGrantKind::kDynamicTool,
                .tool_name = op.bash ? "" : "dyn"}},
          .hook_forced = op.hook_forced};
      handle = queue.StartToolApproval(
          std::move(request), [this, serial, then = op.then](
                                  Result<pike::tools::ToolApprovalDecision> r) {
            Callback(serial, then,
                     r ? std::string{pike::tools::ToolApprovalDecisionKindName(
                             r->kind)}
                       : Name(r.error()));
          });
    }
    handles[static_cast<std::size_t>(serial)] = std::move(handle);
  }

  bool Resolve(Answer answer) {
    ResolveInteraction command{.interaction_id = open_id};
    const bool elicitation =
        open_is_elicitation != (answer == Answer::kWrongKind);
    if (elicitation) {
      McpElicitationResolution r;
      r.response.action =
          answer == Answer::kCancel ? McpElicitationAction::kCancel
          : answer == Answer::kDecline || answer == Answer::kForSession
              ? McpElicitationAction::kDecline
              : McpElicitationAction::kAccept;
      if (r.response.action == McpElicitationAction::kAccept) {
        r.response.content_json = answer == Answer::kBadJson ? "[1]" : "{}";
      }
      command.resolution = std::move(r);
    } else {
      ToolApprovalResolution r;
      r.decision.kind =
          answer == Answer::kForSession
              ? ToolApprovalDecisionKind::kAcceptForSession
          : answer == Answer::kDecline ? ToolApprovalDecisionKind::kDecline
          : answer == Answer::kCancel  ? ToolApprovalDecisionKind::kCancel
                                       : ToolApprovalDecisionKind::kAccept;
      command.resolution = std::move(r);
    }
    if (answer == Answer::kUnknownId) command.interaction_id = "int_none";
    return queue.Resolve(command).has_value();
  }
};

std::optional<std::string> Diverged(const System& sys, const Model& model,
                                    const std::string& when) {
  if (sys.log == model.log) return std::nullopt;
  std::size_t i = 0;
  while (i < sys.log.size() && i < model.log.size() &&
         sys.log[i] == model.log[i]) {
    ++i;
  }
  return when + ": event " + std::to_string(i + 1) + " expected '" +
         (i < model.log.size() ? model.log[i] : "nothing") + "', got '" +
         (i < sys.log.size() ? sys.log[i] : "nothing") + "'";
}

std::optional<std::string> Run(pike::tools::ToolPipeline& pipeline,
                               const std::vector<Op>& ops) {
  System sys{pipeline};
  Model model;
  for (std::size_t i = 0; i < ops.size(); ++i) {
    const Op& op = ops[i];
    const std::string when = "after op " + std::to_string(i + 1);
    switch (op.kind) {
      case Op::Kind::kApproval:
      case Op::Kind::kElicitation:
        sys.Start(op);
        model.Add({.elicitation = op.kind == Op::Kind::kElicitation,
                   .bash = op.bash,
                   .hook_forced = op.hook_forced,
                   .then = op.then});
        break;
      case Op::Kind::kResolve: {
        const bool real = sys.Resolve(op.answer);
        if (real != model.Resolve(op.answer)) {
          return when + ": resolve " + (real ? "accepted" : "rejected") +
                 " unexpectedly";
        }
        break;
      }
      case Op::Kind::kSetPolicy:
        sys.policy[op.bash ? 1 : 0] = op.disposition;
        sys.SetPolicy();  // Also drops the pipeline's session grants.
        model.policy[op.bash ? 1 : 0] = op.disposition;
        model.granted[0] = model.granted[1] = false;
        break;
      case Op::Kind::kReevaluate:
        sys.queue.ReevaluateOpenApproval();
        model.Reevaluate();
        break;
      case Op::Kind::kWithdraw:
        if (!model.pending.empty()) {
          const int serial =
              model.pending[op.target % model.pending.size()].serial;
          sys.handles[static_cast<std::size_t>(serial)].Cancel();
          model.Withdraw(serial);
        }
        break;
      case Op::Kind::kWithdrawStale:
        // Must change nothing.
        for (std::size_t at = 0; at < sys.handles.size(); ++at) {
          if (std::ranges::find(model.pending, static_cast<int>(at),
                                &Model::Request::serial) ==
              model.pending.end()) {
            sys.handles[at].Cancel();
          }
        }
        break;
      case Op::Kind::kCancelAll:
        sys.queue.CancelAll(InteractionCloseReason::kSessionClosed, true);
        model.CancelAll("session_closed");
        break;
      case Op::Kind::kAnswerNextOpen:
        sys.auto_answer = model.auto_answer = true;
        break;
      case Op::Kind::kClose:
        sys.queue.Close();
        model.closed = true;
        break;
      case Op::Kind::kDestroyOnNextOpen:
        sys.destroy_on_open = model.destroy_on_open = true;
        break;
      case Op::Kind::kDestroyOnNextResolved:
        sys.destroy_on_resolved = model.destroy_on_resolved = true;
        break;
    }
    if (auto diverged = Diverged(sys, model, when)) return diverged;
  }
  // Nothing may be left behind: everything still pending settles now. Twice,
  // because a callback may submit while the first pass runs.
  for (int pass = 0; pass < 2; ++pass) {
    sys.queue.CancelAll(InteractionCloseReason::kSessionClosed, true);
    model.CancelAll("session_closed");
  }
  return Diverged(sys, model, "at teardown");
}

TEST_CASE("Property: InteractionQueue is FIFO and settles each request once") {
  EventLoop loop;
  pike::tools::ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};
  pike::test::property::Check(
      Property<Op>{
          .generate = Generate,
          .run = [&](const std::vector<Op>& ops) { return Run(pipeline, ops); },
          .print = Print,
          .simplify = Simplify},
      {.runs = 1000, .max_ops = 30});
}

TEST_CASE("Property: InteractionQueue matches its model on every short run") {
  using K = Op::Kind;
  const std::vector<Op> alphabet{
      {.kind = K::kApproval},
      {.kind = K::kApproval, .then = Then::kSubmit},
      {.kind = K::kApproval, .then = Then::kResolve},
      {.kind = K::kApproval, .then = Then::kWithdraw},
      {.kind = K::kApproval, .then = Then::kDestroy},
      {.kind = K::kElicitation},
      {.kind = K::kResolve, .answer = Answer::kAccept},
      {.kind = K::kResolve, .answer = Answer::kForSession},
      {.kind = K::kResolve, .answer = Answer::kCancel},
      {.kind = K::kSetPolicy, .disposition = PolicyDisposition::kAllow},
      {.kind = K::kReevaluate},
      {.kind = K::kWithdraw, .target = 0},
      {.kind = K::kWithdraw, .target = 1},
      {.kind = K::kAnswerNextOpen},
      {.kind = K::kClose},
      {.kind = K::kDestroyOnNextOpen},
      {.kind = K::kDestroyOnNextResolved}};
  EventLoop loop;
  pike::tools::ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};
  pike::test::property::CheckExhaustive(
      Property<Op>{
          .run = [&](const std::vector<Op>& ops) { return Run(pipeline, ops); },
          .print = Print},
      alphabet, Bound{.depth = 4});
}

}  // namespace interaction_queue_property
