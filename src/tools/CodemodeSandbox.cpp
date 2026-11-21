#include "pike/tools/CodemodeSandbox.hpp"

#include <quickjs.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {
namespace {

using pike::EventLoop;

constexpr const char* kScriptFilename = "codemode.js";

enum class HostTool : int {
  kRead = 0,
  kWrite = 1,
  kEdit = 2,
  kBash = 3,
};

constexpr std::string_view HostToolName(HostTool tool) {
  switch (tool) {
    case HostTool::kRead:
      return "read";
    case HostTool::kWrite:
      return "write";
    case HostTool::kEdit:
      return "edit";
    case HostTool::kBash:
      return "bash";
  }
  return "unknown";
}

struct RunState;

struct PendingCall {
  std::string name{};
  std::string arguments{};
  JSValue resolve{JS_UNDEFINED};
  JSValue reject{JS_UNDEFINED};
  CodemodeHostOperation operation{};
  CodemodeHostOutcome outcome{};
  bool done{false};
  bool settled{false};
  bool cancelled{false};
};

// Shared between the guest host functions, async completion callbacks, and the
// run loop. Completion callbacks may fire after Run() has returned (a cancelled
// bash child still reaps later), so pending calls never dereference JS values
// from a destroyed context: those are released before the run unwinds.
struct RunState : std::enable_shared_from_this<RunState> {
  EventLoop* loop{nullptr};
  CodemodeHostInvoker invoker{};
  EventLoop::Deadline deadline{};
  std::chrono::milliseconds budget{0};
  bool timed_out{false};
  bool cancelled{false};
  pike::OpId active_pump_group{0};
  std::size_t host_calls{0};
  std::vector<std::shared_ptr<PendingCall>> pending{};
};

std::string JsValueToString(JSContext* ctx, JSValueConst value) {
  std::size_t len = 0;
  const char* ptr = JS_ToCStringLen2(ctx, &len, value, /*cesu8=*/false);
  if (ptr == nullptr) {
    return {};
  }
  std::string out(ptr, len);
  JS_FreeCString(ctx, ptr);
  return out;
}

std::string ErrorText(JSContext* ctx, JSValueConst reason) {
  std::string text = JsValueToString(ctx, reason);
  JSValue stack = JS_GetPropertyStr(ctx, reason, "stack");
  if (!JS_IsUndefined(stack) && !JS_IsNull(stack)) {
    const std::string stack_text = JsValueToString(ctx, stack);
    if (!stack_text.empty() && stack_text != text) {
      if (!text.empty()) {
        text += '\n';
      }
      text += stack_text;
    }
  }
  JS_FreeValue(ctx, stack);
  return text;
}

bool LooksLikeOutOfMemory(std::string_view text) {
  return text.find("out of memory") != std::string_view::npos;
}

bool LooksLikeIllegalReturn(std::string_view text) {
  return text.find("return") != std::string_view::npos &&
         (text.find("not in a function") != std::string_view::npos ||
          text.find("not in function") != std::string_view::npos);
}

pike::Status CancelledStatus() {
  return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
}

pike::Status TimeoutStatus(const RunState& state) {
  return pike::Fail(pike::ErrorCode::kSandboxTimeout,
                    "codemode: wall-clock deadline exceeded after " +
                        std::to_string(state.budget.count()) +
                        "ms; script interrupted");
}

pike::Status MemoryStatus(const CodemodeSandboxConfig& config) {
  return pike::Fail(pike::ErrorCode::kSandboxMemoryLimit,
                    "codemode: memory limit of " +
                        std::to_string(config.memory_limit_bytes) +
                        " bytes exceeded; script terminated");
}

// Converts an owned JS reason/exception value into a structured Status.
pike::Status StatusFromReason(JSContext* ctx, JSValueConst reason,
                              std::string_view context, bool timed_out) {
  const std::string text = ErrorText(ctx, reason);
  if (timed_out) {
    return pike::Fail(pike::ErrorCode::kSandboxTimeout,
                      "codemode: wall-clock deadline exceeded; script "
                      "interrupted");
  }
  if (LooksLikeOutOfMemory(text)) {
    return pike::Fail(pike::ErrorCode::kSandboxMemoryLimit,
                      "codemode: memory limit exceeded; script terminated");
  }
  std::string message = "codemode: ";
  message += context;
  if (!text.empty()) {
    message += ": ";
    message += text;
  }
  return pike::Fail(pike::ErrorCode::kToolExecutionFailed, std::move(message));
}

pike::Status CurrentExceptionStatus(JSContext* ctx, std::string_view context,
                                    bool timed_out) {
  JSValue exception = JS_GetException(ctx);
  pike::Status status = StatusFromReason(ctx, exception, context, timed_out);
  JS_FreeValue(ctx, exception);
  return status;
}

std::string TakeExceptionText(JSContext* ctx) {
  JSValue exception = JS_GetException(ctx);
  std::string text = ErrorText(ctx, exception);
  JS_FreeValue(ctx, exception);
  return text;
}

void ClearPendingException(JSContext* ctx) {
  if (!JS_HasException(ctx)) {
    return;
  }
  JSValue exception = JS_GetException(ctx);
  JS_FreeValue(ctx, exception);
}

JSValue MakeRejectedPromise(JSContext* ctx, JSValueConst reason) {
  JSValue resolving[2] = {JS_UNDEFINED, JS_UNDEFINED};
  JSValue promise = JS_NewPromiseCapability(ctx, resolving);
  if (JS_IsException(promise)) {
    return promise;
  }
  JSValue ignored = JS_Call(ctx, resolving[1], JS_UNDEFINED, 1, &reason);
  JS_FreeValue(ctx, resolving[0]);
  JS_FreeValue(ctx, resolving[1]);
  if (JS_IsException(ignored)) {
    JS_FreeValue(ctx, ignored);
    JS_FreeValue(ctx, promise);
    return JS_EXCEPTION;
  }
  JS_FreeValue(ctx, ignored);
  return promise;
}

JSValue MakeHostError(JSContext* ctx, const CodemodeHostOutcome& outcome) {
  JSValue error = JS_NewError(ctx);
  if (JS_IsException(error)) {
    return error;
  }
  const std::string message =
      "Error[" + std::string{pike::ErrorCodeName(outcome.error.code)} +
      "]: " + outcome.error.message;
  (void)JS_SetPropertyStr(ctx, error, "name",
                          JS_NewString(ctx, "SandboxToolError"));
  (void)JS_SetPropertyStr(ctx, error, "message",
                          JS_NewStringLen(ctx, message.data(), message.size()));
  const std::string_view code = pike::ErrorCodeName(outcome.error.code);
  (void)JS_SetPropertyStr(ctx, error, "code",
                          JS_NewStringLen(ctx, code.data(), code.size()));
  if (!outcome.content.empty()) {
    (void)JS_SetPropertyStr(
        ctx, error, "content",
        JS_NewStringLen(ctx, outcome.content.data(), outcome.content.size()));
  }
  if (JS_HasException(ctx)) {
    JS_FreeValue(ctx, error);
    return JS_EXCEPTION;
  }
  return error;
}

// Guest `tools.<name>(arguments)` / `tools.call(name, arguments)`.
JSValue HostToolCall(JSContext* ctx, JSValueConst /*this_val*/, int argc,
                     JSValueConst* argv, int magic) {
  auto* raw_state = static_cast<RunState*>(JS_GetContextOpaque(ctx));
  if (raw_state == nullptr) {
    return JS_ThrowInternalError(ctx, "codemode sandbox state is missing");
  }
  const std::shared_ptr<RunState> state = raw_state->shared_from_this();

  std::string name;
  JSValueConst argument = JS_UNDEFINED;
  if (magic >= 0) {
    name = std::string{HostToolName(static_cast<HostTool>(magic))};
    if (argc < 1) {
      return MakeRejectedPromise(
          ctx, JS_NewString(ctx, "host tool expects one object argument"));
    }
    argument = argv[0];
  } else {
    if (argc < 2 || !JS_IsString(argv[0])) {
      return MakeRejectedPromise(
          ctx, JS_NewString(
                   ctx, "tools.call expects a tool name and argument object"));
    }
    name = JsValueToString(ctx, argv[0]);
    argument = argv[1];
  }

  JSValue encoded = JS_JSONStringify(ctx, argument, JS_UNDEFINED, JS_UNDEFINED);
  if (JS_IsException(encoded)) {
    const std::string text = TakeExceptionText(ctx);
    return MakeRejectedPromise(ctx,
                               JS_NewStringLen(ctx, text.data(), text.size()));
  }
  if (JS_IsUndefined(encoded)) {
    JS_FreeValue(ctx, encoded);
    return MakeRejectedPromise(
        ctx,
        JS_NewString(ctx, "host tool arguments must be JSON-serializable"));
  }
  std::string arguments = JsValueToString(ctx, encoded);
  JS_FreeValue(ctx, encoded);

  JSValue resolving[2] = {JS_UNDEFINED, JS_UNDEFINED};
  JSValue promise = JS_NewPromiseCapability(ctx, resolving);
  if (JS_IsException(promise)) {
    return promise;
  }

  auto call = std::make_shared<PendingCall>();
  call->name = std::move(name);
  call->arguments = std::move(arguments);
  call->resolve = resolving[0];
  call->reject = resolving[1];
  state->pending.push_back(call);
  ++state->host_calls;
  return promise;
}

pike::Status RegisterTools(JSContext* ctx) {
  JSValue global = JS_GetGlobalObject(ctx);
  if (JS_IsException(global)) {
    return CurrentExceptionStatus(ctx, "creating the guest global object",
                                  false);
  }
  JSValue tools = JS_NewObject(ctx);
  if (JS_IsException(tools)) {
    JS_FreeValue(ctx, global);
    return CurrentExceptionStatus(ctx, "creating the guest tools object",
                                  false);
  }

  const auto define = [ctx, tools](const char* name, JSCFunctionMagic* fn,
                                   int magic) {
    JSValue callable = JS_NewCFunctionMagic(ctx, fn, name, /*length=*/1,
                                            JS_CFUNC_generic_magic, magic);
    if (JS_IsException(callable)) {
      return false;
    }
    if (JS_SetPropertyStr(ctx, tools, name, callable) < 0) {
      JS_FreeValue(ctx, callable);
      return false;
    }
    return true;
  };

  const bool ok =
      define("read", HostToolCall, static_cast<int>(HostTool::kRead)) &&
      define("write", HostToolCall, static_cast<int>(HostTool::kWrite)) &&
      define("edit", HostToolCall, static_cast<int>(HostTool::kEdit)) &&
      define("bash", HostToolCall, static_cast<int>(HostTool::kBash)) &&
      define("call", HostToolCall, /*magic=*/-1);
  if (!ok) {
    JS_FreeValue(ctx, tools);
    JS_FreeValue(ctx, global);
    return CurrentExceptionStatus(ctx, "registering host tools", false);
  }
  if (JS_SetPropertyStr(ctx, global, "tools", tools) < 0) {
    JS_FreeValue(ctx, tools);
    JS_FreeValue(ctx, global);
    return CurrentExceptionStatus(ctx, "installing host tools", false);
  }
  JS_FreeValue(ctx, global);
  return pike::Ok();
}

void ReleasePending(JSContext* ctx, RunState& state) {
  for (const std::shared_ptr<PendingCall>& call : state.pending) {
    if (!JS_IsUndefined(call->resolve)) {
      JS_FreeValue(ctx, call->resolve);
      call->resolve = JS_UNDEFINED;
    }
    if (!JS_IsUndefined(call->reject)) {
      JS_FreeValue(ctx, call->reject);
      call->reject = JS_UNDEFINED;
    }
  }
  state.pending.clear();
}

// Releases every JS reference the run still owns when it unwinds early
// (timeout, memory limit, script error). QuickJS asserts at JS_FreeRuntime if
// the host left a JSValue reference alive, so this runs before the context
// guard from Impl::Run.
struct JsEvaluationGuard {
  JSContext* ctx{nullptr};
  JSValue* evaluation{nullptr};
  std::shared_ptr<RunState> state{};

  ~JsEvaluationGuard() {
    if (ctx == nullptr) {
      return;
    }
    if (evaluation != nullptr && !JS_IsUndefined(*evaluation)) {
      JS_FreeValue(ctx, *evaluation);
      *evaluation = JS_UNDEFINED;
    }
    if (state) {
      ReleasePending(ctx, *state);
    }
  }
};

pike::Status SettleCall(JSContext* ctx, PendingCall& call) {
  if (call.settled) {
    return pike::Ok();
  }
  JSValue value = call.outcome.success
                      ? JS_NewStringLen(ctx, call.outcome.content.data(),
                                        call.outcome.content.size())
                      : MakeHostError(ctx, call.outcome);
  if (JS_IsException(value)) {
    return CurrentExceptionStatus(ctx, "building a host tool result", false);
  }

  const JSValue resolve = call.outcome.success ? call.resolve : call.reject;
  JSValue ignored = JS_Call(ctx, resolve, JS_UNDEFINED, 1, &value);
  JS_FreeValue(ctx, value);
  JS_FreeValue(ctx, call.resolve);
  JS_FreeValue(ctx, call.reject);
  call.resolve = JS_UNDEFINED;
  call.reject = JS_UNDEFINED;
  call.settled = true;
  if (JS_IsException(ignored)) {
    JS_FreeValue(ctx, ignored);
    return CurrentExceptionStatus(ctx, "settling a host tool promise", false);
  }
  JS_FreeValue(ctx, ignored);
  return pike::Ok();
}

// Dispatches all pending host calls, pumps the reactor until every one
// resolves, then settles their guest promises. This is the nested RunUntil
// bridge from ADR 0001: no threads, and all callbacks run on this thread.
pike::Status PumpHostCalls(JSContext* ctx,
                           const std::shared_ptr<RunState>& state) {
  if (state->pending.empty()) {
    return pike::Ok();
  }

  struct Dispatch {
    std::shared_ptr<RunState> state;
    pike::OpId group{0};
    std::size_t remaining{0};
  };
  auto dispatch = std::make_shared<Dispatch>();
  dispatch->state = state;
  dispatch->group = state->loop->CreateOp();
  dispatch->remaining = state->pending.size();

  for (const std::shared_ptr<PendingCall>& call : state->pending) {
    if (!state->invoker) {
      call->done = true;
      call->outcome = CodemodeHostOutcome{
          .success = false,
          .content = {},
          .error = pike::MakeError(
              pike::ErrorCode::kToolExecutionFailed,
              "codemode: the host tool bridge is not configured"),
      };
      if (--dispatch->remaining == 0) {
        state->loop->Complete(dispatch->group);
      }
      continue;
    }

    CodemodeHostCallback complete = [dispatch,
                                     call](CodemodeHostOutcome outcome) {
      if (call->done) {
        return;
      }
      call->done = true;
      call->outcome = std::move(outcome);
      if (dispatch->remaining > 0) {
        --dispatch->remaining;
        if (dispatch->remaining == 0) {
          dispatch->state->loop->Complete(dispatch->group);
        }
      }
    };
    call->operation = state->invoker(
        CodemodeHostCall{.name = call->name, .arguments = call->arguments},
        std::move(complete));
  }

  state->active_pump_group = dispatch->group;
  const pike::Status pumped =
      state->loop->RunUntil(dispatch->group, state->deadline);
  state->active_pump_group = 0;

  if (state->cancelled) {
    for (const std::shared_ptr<PendingCall>& call : state->pending) {
      if (call->done) {
        continue;
      }
      call->done = true;
      call->cancelled = true;
      if (call->operation.cancel) {
        auto cancel = std::move(call->operation.cancel);
        cancel();
      }
    }
    ReleasePending(ctx, *state);
    return CancelledStatus();
  }
  if (!pumped.has_value()) {
    for (const std::shared_ptr<PendingCall>& call : state->pending) {
      if (call->done) {
        continue;
      }
      call->done = true;
      call->cancelled = true;
      if (call->operation.cancel) {
        auto cancel = std::move(call->operation.cancel);
        cancel();
      }
    }
    ReleasePending(ctx, *state);
    if (pumped.error().code == pike::ErrorCode::kTimeout) {
      state->timed_out = true;
      return TimeoutStatus(*state);
    }
    return pumped;
  }

  for (const std::shared_ptr<PendingCall>& call : state->pending) {
    if (!call->done) {
      ReleasePending(ctx, *state);
      return pike::Fail(pike::ErrorCode::kInternal,
                        "codemode: host tool pump completed without a result");
    }
    if (const pike::Status settled = SettleCall(ctx, *call);
        !settled.has_value()) {
      ReleasePending(ctx, *state);
      return settled;
    }
  }
  state->pending.clear();
  return pike::Ok();
}

pike::Status DrainJobs(JSRuntime* runtime, JSContext* ctx, RunState& state,
                       int* drained) {
  JSContext* job_ctx = nullptr;
  for (;;) {
    const int rc = JS_ExecutePendingJob(runtime, &job_ctx);
    if (rc > 0) {
      ++*drained;
      continue;
    }
    if (rc == 0) {
      return pike::Ok();
    }
    JSContext* error_ctx = job_ctx != nullptr ? job_ctx : ctx;
    if (state.cancelled) {
      (void)CurrentExceptionStatus(error_ctx, "microtask", false);
      return CancelledStatus();
    }
    if (state.timed_out) {
      (void)CurrentExceptionStatus(error_ctx, "microtask", true);
      return TimeoutStatus(state);
    }
    return CurrentExceptionStatus(error_ctx, "running a microtask", false);
  }
}

pike::Result<std::string> SerializeCompletion(JSContext* ctx,
                                              JSValueConst value) {
  if (JS_IsUndefined(value)) {
    return std::string{};
  }
  if (JS_IsString(value)) {
    return JsValueToString(ctx, value);
  }
  JSValue json = JS_JSONStringify(ctx, value, JS_UNDEFINED, JS_UNDEFINED);
  if (JS_IsException(json)) {
    ClearPendingException(ctx);
    return JsValueToString(ctx, value);
  }
  if (JS_IsUndefined(json)) {
    JS_FreeValue(ctx, json);
    return JsValueToString(ctx, value);
  }
  std::string text = JsValueToString(ctx, json);
  JS_FreeValue(ctx, json);
  return text;
}

int OnJsInterrupt(JSContext* /*ctx*/, void* opaque) {
  auto* state = static_cast<RunState*>(opaque);
  if (state->cancelled) {
    return 1;
  }
  if (EventLoop::Now() >= state->deadline) {
    state->timed_out = true;
    return 1;
  }
  return 0;
}

struct QuickJsRuntime {
  JSRuntime* runtime{nullptr};
  JSContext* context{nullptr};
  ~QuickJsRuntime() {
    if (context != nullptr) {
      JS_FreeContext(context);
    }
    if (runtime != nullptr) {
      JS_FreeRuntime(runtime);
    }
  }
};

}  // namespace

struct CodemodeSandbox::Impl {
  Impl(pike::EventLoop& loop_ref, CodemodeSandboxConfig cfg)
      : loop(loop_ref), config(std::move(cfg)) {}

  static pike::Status EvalAsyncScript(JSContext* ctx, const std::string& source,
                                      const RunState& state,
                                      JSValue& evaluation) {
    evaluation = JS_Eval(ctx, source.c_str(), source.size(), kScriptFilename,
                         JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_ASYNC);
    if (!JS_IsException(evaluation)) {
      return pike::Ok();
    }
    JSValue exception = JS_GetException(ctx);
    const std::string text = ErrorText(ctx, exception);
    if (LooksLikeIllegalReturn(text) && !state.timed_out) {
      // Support explicit `return` in guest programs by retrying as an async
      // function body. Scripts using a trailing expression already work
      // through the plain async-script evaluation above.
      JS_FreeValue(ctx, exception);
      std::string wrapped = "async function __pike_main() {\n";
      wrapped += source;
      wrapped += "\n}\n__pike_main();";
      evaluation =
          JS_Eval(ctx, wrapped.c_str(), wrapped.size(), kScriptFilename,
                  JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_ASYNC);
      if (!JS_IsException(evaluation)) {
        return pike::Ok();
      }
      JSValue retry_exception = JS_GetException(ctx);
      const pike::Status status = StatusFromReason(
          ctx, retry_exception, "javascript evaluation", state.timed_out);
      JS_FreeValue(ctx, retry_exception);
      return status;
    }
    const pike::Status status = StatusFromReason(
        ctx, exception, "javascript evaluation", state.timed_out);
    JS_FreeValue(ctx, exception);
    return status;
  }

  static pike::Status PumpUntilSettled(JSRuntime* runtime, JSContext* ctx,
                                       const std::shared_ptr<RunState>& state,
                                       JSValue& evaluation) {
    for (;;) {
      if (state->cancelled) {
        return CancelledStatus();
      }
      if (EventLoop::Now() >= state->deadline) {
        state->timed_out = true;
        return TimeoutStatus(*state);
      }
      if (!state->pending.empty()) {
        PIKE_TRY(PumpHostCalls(ctx, state));
      }

      int drained = 0;
      PIKE_TRY(DrainJobs(runtime, ctx, *state, &drained));
      if (state->cancelled) {
        return CancelledStatus();
      }
      if (state->timed_out) {
        return TimeoutStatus(*state);
      }

      const JSPromiseStateEnum promise_state = JS_PromiseState(ctx, evaluation);
      if (state->pending.empty() && promise_state != JS_PROMISE_PENDING) {
        return pike::Ok();
      }
      if (state->pending.empty() && drained == 0) {
        JSValue reason = JS_PromiseResult(ctx, evaluation);
        const pike::Status status = StatusFromReason(
            ctx, reason, "script awaited a promise that can never settle",
            false);
        JS_FreeValue(ctx, reason);
        JS_FreeValue(ctx, evaluation);
        evaluation = JS_UNDEFINED;
        return status;
      }
    }
  }

  pike::Result<CodemodeResult> Run(std::string_view script,
                                   std::chrono::milliseconds timeout) {
    const std::chrono::milliseconds budget =
        timeout.count() > 0 ? timeout
                            : (config.wall_clock_timeout.count() > 0
                                   ? config.wall_clock_timeout
                                   : std::chrono::milliseconds{30000});

    auto state = std::make_shared<RunState>();
    state->loop = &loop;
    state->invoker = config.host_invoker;
    state->budget = budget;
    state->deadline = EventLoop::Now() + budget;
    active_run = state;
    struct ClearActive {
      std::weak_ptr<RunState>& slot;
      ~ClearActive() { slot.reset(); }
    } clear_active{active_run};

    QuickJsRuntime quickjs;
    quickjs.runtime = JS_NewRuntime();
    if (quickjs.runtime == nullptr) {
      return pike::Fail(pike::ErrorCode::kInternal,
                        "codemode: failed to create the QuickJS runtime");
    }
    JS_SetMemoryLimit(quickjs.runtime, config.memory_limit_bytes);
    JS_SetMaxStackSize(quickjs.runtime, config.max_stack_size_bytes);
    JS_SetCanBlock(quickjs.runtime, false);
    JS_SetInterruptHandler(quickjs.runtime, OnJsInterrupt, state.get());
    quickjs.context = JS_NewContext(quickjs.runtime);
    if (quickjs.context == nullptr) {
      return std::unexpected(MemoryStatus(config).error());
    }
    JS_SetContextOpaque(quickjs.context, state.get());
    JSContext* ctx = quickjs.context;

    PIKE_TRY(RegisterTools(ctx));

    const std::string source{script};
    JSValue evaluation = JS_UNDEFINED;
    JsEvaluationGuard guard{
        .ctx = ctx, .evaluation = &evaluation, .state = state};
    {
      const pike::Status eval_st =
          EvalAsyncScript(ctx, source, *state, evaluation);
      if (state->cancelled) {
        return std::unexpected(CancelledStatus().error());
      }
      PIKE_TRY(eval_st);
    }

    JSValue completion = JS_UNDEFINED;
    bool envelope = true;

    for (;;) {
      // Pump until the current evaluation promise settles. Async JS_Eval
      // resolves to a {value: completion} envelope, so a script whose
      // completion value is itself a Promise is unwrapped and pumped again.
      PIKE_TRY(PumpUntilSettled(quickjs.runtime, ctx, state, evaluation));

      const JSPromiseStateEnum promise_state = JS_PromiseState(ctx, evaluation);
      if (promise_state == JS_PROMISE_REJECTED) {
        JSValue reason = JS_PromiseResult(ctx, evaluation);
        const pike::Status status =
            StatusFromReason(ctx, reason, "script rejected", state->timed_out);
        JS_FreeValue(ctx, reason);
        JS_FreeValue(ctx, evaluation);
        evaluation = JS_UNDEFINED;
        return std::unexpected(status.error());
      }
      if (promise_state == JS_PROMISE_NOT_A_PROMISE) {
        completion = evaluation;
        evaluation = JS_UNDEFINED;
        break;
      }

      JSValue settled = JS_PromiseResult(ctx, evaluation);
      JS_FreeValue(ctx, evaluation);
      evaluation = JS_UNDEFINED;

      if (envelope) {
        JSValue unwrapped = JS_GetPropertyStr(ctx, settled, "value");
        JS_FreeValue(ctx, settled);
        if (JS_IsException(unwrapped)) {
          const pike::Status status = CurrentExceptionStatus(
              ctx, "unwrapping the script completion value", false);
          return std::unexpected(status.error());
        }
        settled = unwrapped;
        envelope = false;
      }

      if (JS_IsPromise(settled)) {
        evaluation = settled;
        continue;
      }
      completion = settled;
      break;
    }

    pike::Result<std::string> serialized = SerializeCompletion(ctx, completion);
    JS_FreeValue(ctx, completion);
    if (!serialized.has_value()) {
      return std::unexpected(serialized.error());
    }
    return CodemodeResult{.value = std::move(*serialized),
                          .host_calls = state->host_calls};
  }

  bool CancelActive() {
    const std::shared_ptr<RunState> state = active_run.lock();
    if (state == nullptr || state->cancelled) {
      return false;
    }
    state->cancelled = true;
    for (const std::shared_ptr<PendingCall>& call : state->pending) {
      if (call->done) {
        continue;
      }
      call->done = true;
      call->cancelled = true;
      if (call->operation.cancel) {
        auto cancel = std::move(call->operation.cancel);
        cancel();
      }
    }
    if (state->active_pump_group != 0) {
      state->loop->Complete(state->active_pump_group);
    }
    return true;
  }

  pike::EventLoop& loop;
  CodemodeSandboxConfig config;
  std::weak_ptr<RunState> active_run{};
};

CodemodeSandbox::CodemodeSandbox(pike::EventLoop& loop,
                                 CodemodeSandboxConfig config)
    : impl_(std::make_unique<Impl>(loop, std::move(config))) {}

CodemodeSandbox::~CodemodeSandbox() = default;

pike::Result<CodemodeResult> CodemodeSandbox::Run(
    std::string_view script, std::chrono::milliseconds timeout) {
  return impl_->Run(script, timeout);
}

bool CodemodeSandbox::CancelActive() { return impl_->CancelActive(); }

}  // namespace pike::tools
