#include "CodemodeSandbox.hpp"

#include "CodemodeHostBindings.hpp"
#include "CodemodeJsMarshalling.hpp"

#include <quickjs.h>

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {
namespace {

using pike::EventLoop;

constexpr const char* kScriptFilename = "codemode.js";

void ReleasePending(JSContext* ctx, detail::RunState& state) {
  for (const std::shared_ptr<detail::PendingCall>& call : state.pending) {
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

struct JsEvaluationGuard {
  JsEvaluationGuard(JSContext* ctx_in, JSValue* evaluation_in,
                    std::shared_ptr<detail::RunState> state_in)
      : ctx(ctx_in), evaluation(evaluation_in), state(std::move(state_in)) {}
  JsEvaluationGuard(const JsEvaluationGuard&) = delete;
  JsEvaluationGuard& operator=(const JsEvaluationGuard&) = delete;
  JsEvaluationGuard(JsEvaluationGuard&&) = delete;
  JsEvaluationGuard& operator=(JsEvaluationGuard&&) = delete;

  JSContext* ctx{nullptr};
  JSValue* evaluation{nullptr};
  std::shared_ptr<detail::RunState> state{};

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

void DispatchPendingCall(detail::RunState& state, detail::PendingCall& call,
                         CodemodeHostCallback complete) {
  if (call.kind == detail::PendingKind::kModelClassify) {
    if (!state.models.has_value() || !state.models->classify) {
      complete(CodemodeHostOutcome{
          .success = false,
          .error = pike::MakeError(
              pike::ErrorCode::kToolExecutionFailed,
              "models.classify() is not supported by the active gateway"),
      });
      return;
    }
    call.operation = state.models->classify(
        call.provider, call.model_id, call.arguments, std::move(complete));
    return;
  }

  if (call.kind == detail::PendingKind::kModelGenerateImages) {
    if (!state.models.has_value() || !state.models->generate_images) {
      complete(CodemodeHostOutcome{
          .success = false,
          .error = pike::MakeError(
              pike::ErrorCode::kToolExecutionFailed,
              "models.generateImages() is not supported by the active gateway"),
      });
      return;
    }
    call.operation = state.models->generate_images(
        call.provider, call.model_id, call.arguments, std::move(complete));
    return;
  }

  if (!state.invoker) {
    complete(CodemodeHostOutcome{
        .success = false,
        .content = {},
        .error =
            pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                            "codemode: the host tool bridge is not configured"),
    });
    return;
  }

  call.operation = state.invoker(
      CodemodeHostCall{.name = call.name, .arguments = call.arguments},
      std::move(complete));
}

void CancelPendingCalls(
    std::vector<std::shared_ptr<detail::PendingCall>>& pending) {
  for (const std::shared_ptr<detail::PendingCall>& call : pending) {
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
}

pike::Status PumpHostCalls(JSContext* ctx,
                           const std::shared_ptr<detail::RunState>& state) {
  if (state->pending.empty()) {
    return pike::Ok();
  }

  struct Dispatch {
    std::shared_ptr<detail::RunState> state;
    pike::OpId group{0};
    std::size_t remaining{0};
  };
  auto dispatch = std::make_shared<Dispatch>();
  dispatch->state = state;
  dispatch->group = state->loop->CreateOp();
  dispatch->remaining = state->pending.size();

  for (const std::shared_ptr<detail::PendingCall>& call : state->pending) {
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
    DispatchPendingCall(*state, *call, std::move(complete));
  }

  state->active_pump_group = dispatch->group;
  const pike::Status pumped =
      state->loop->RunUntil(dispatch->group, state->deadline);
  state->active_pump_group = 0;

  if (state->cancelled) {
    CancelPendingCalls(state->pending);
    ReleasePending(ctx, *state);
    return detail::CancelledStatus();
  }
  if (!pumped.has_value()) {
    CancelPendingCalls(state->pending);
    ReleasePending(ctx, *state);
    if (pumped.error().code == pike::ErrorCode::kTimeout) {
      state->timed_out = true;
      return detail::TimeoutStatus(*state);
    }
    return pumped;
  }

  for (const std::shared_ptr<detail::PendingCall>& call : state->pending) {
    if (!call->done) {
      ReleasePending(ctx, *state);
      return pike::Fail(pike::ErrorCode::kInternal,
                        "codemode: host tool pump completed without a result");
    }
    if (const pike::Status settled = detail::SettleCall(ctx, *call);
        !settled.has_value()) {
      ReleasePending(ctx, *state);
      return settled;
    }
  }
  state->pending.clear();
  return pike::Ok();
}

pike::Status DrainJobs(JSRuntime* runtime, JSContext* ctx,
                       detail::RunState& state, int* drained) {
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
      (void)detail::CurrentExceptionStatus(error_ctx, "microtask", false);
      return detail::CancelledStatus();
    }
    if (state.timed_out) {
      (void)detail::CurrentExceptionStatus(error_ctx, "microtask", true);
      return detail::TimeoutStatus(state);
    }
    return detail::CurrentExceptionStatus(error_ctx, "running a microtask",
                                          false);
  }
}

int OnJsInterrupt(JSContext* /*ctx*/, void* opaque) {
  auto* state = static_cast<detail::RunState*>(opaque);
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
  QuickJsRuntime() = default;
  QuickJsRuntime(const QuickJsRuntime&) = delete;
  QuickJsRuntime& operator=(const QuickJsRuntime&) = delete;
  QuickJsRuntime(QuickJsRuntime&&) = delete;
  QuickJsRuntime& operator=(QuickJsRuntime&&) = delete;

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

std::vector<CodemodeToolDescriptor> DefaultToolDescriptors() {
  return {
      CodemodeToolDescriptor{.name = "read", .js_name = "read"},
      CodemodeToolDescriptor{.name = "write", .js_name = "write"},
      CodemodeToolDescriptor{.name = "edit", .js_name = "edit"},
      CodemodeToolDescriptor{.name = "bash", .js_name = "bash"},
      CodemodeToolDescriptor{.name = "grep", .js_name = "grep"},
      CodemodeToolDescriptor{.name = "find", .js_name = "find"},
      CodemodeToolDescriptor{.name = "ls", .js_name = "ls"},
  };
}

}  // namespace

struct CodemodeSandbox::Impl {
  Impl(pike::EventLoop& loop_ref, CodemodeSandboxConfig cfg)
      : loop(loop_ref), config(std::move(cfg)) {}

  static pike::Status EvalAsyncScript(JSContext* ctx, const std::string& source,
                                      const detail::RunState& state,
                                      JSValue& evaluation) {
    evaluation = JS_Eval(ctx, source.c_str(), source.size(), kScriptFilename,
                         JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_ASYNC);
    if (!JS_IsException(evaluation)) {
      return pike::Ok();
    }
    JSValue exception = JS_GetException(ctx);
    const std::string text = detail::ErrorText(ctx, exception);
    if (detail::LooksLikeIllegalReturn(text) && !state.timed_out) {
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
      const pike::Status status = detail::StatusFromReason(
          ctx, retry_exception, "javascript evaluation", state.timed_out);
      JS_FreeValue(ctx, retry_exception);
      return status;
    }
    const pike::Status status = detail::StatusFromReason(
        ctx, exception, "javascript evaluation", state.timed_out);
    JS_FreeValue(ctx, exception);
    return status;
  }

  static pike::Status PumpUntilSettled(
      JSRuntime* runtime, JSContext* ctx,
      const std::shared_ptr<detail::RunState>& state, JSValue& evaluation) {
    for (;;) {
      if (state->cancelled) {
        return detail::CancelledStatus();
      }
      if (EventLoop::Now() >= state->deadline) {
        state->timed_out = true;
        return detail::TimeoutStatus(*state);
      }
      if (!state->pending.empty()) {
        PIKE_TRY(PumpHostCalls(ctx, state));
      }

      int drained = 0;
      PIKE_TRY(DrainJobs(runtime, ctx, *state, &drained));
      if (state->cancelled) {
        return detail::CancelledStatus();
      }
      if (state->timed_out) {
        return detail::TimeoutStatus(*state);
      }

      const JSPromiseStateEnum promise_state = JS_PromiseState(ctx, evaluation);
      if (state->pending.empty() && promise_state != JS_PROMISE_PENDING) {
        return pike::Ok();
      }
      if (state->pending.empty() && drained == 0) {
        JSValue reason = JS_PromiseResult(ctx, evaluation);
        const pike::Status status = detail::StatusFromReason(
            ctx, reason, "script awaited a promise that can never settle",
            false);
        JS_FreeValue(ctx, reason);
        JS_FreeValue(ctx, evaluation);
        evaluation = JS_UNDEFINED;
        return status;
      }
    }
  }

  pike::Result<CodemodeResult> Run(const CodemodeRunInput& input) {
    const std::chrono::milliseconds budget =
        input.timeout.count() > 0 ? input.timeout
                                  : (config.wall_clock_timeout.count() > 0
                                         ? config.wall_clock_timeout
                                         : std::chrono::milliseconds{30000});

    auto state = std::make_shared<detail::RunState>();
    state->loop = &loop;
    state->invoker =
        input.host_invoker ? input.host_invoker : config.host_invoker;
    state->tools = input.tools.empty() ? DefaultToolDescriptors() : input.tools;
    state->models = input.models;
    state->budget = budget;
    state->deadline = EventLoop::Now() + budget;
    active_run = state;
    struct ClearActive {
      explicit ClearActive(std::weak_ptr<detail::RunState>& s) : slot(s) {}
      ~ClearActive() { slot.reset(); }
      ClearActive(const ClearActive&) = delete;
      ClearActive& operator=(const ClearActive&) = delete;
      ClearActive(ClearActive&&) = delete;
      ClearActive& operator=(ClearActive&&) = delete;
      std::weak_ptr<detail::RunState>& slot;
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
      return std::unexpected(detail::MemoryStatus(config).error());
    }
    JS_SetContextOpaque(quickjs.context, state.get());
    JSContext* ctx = quickjs.context;

    PIKE_TRY(
        detail::InstallSandboxPrelude(ctx, *state, input.initial_store_json));

    const std::string source{input.script};
    JSValue evaluation = JS_UNDEFINED;
    JsEvaluationGuard guard{ctx, &evaluation, state};
    {
      const pike::Status eval_st =
          EvalAsyncScript(ctx, source, *state, evaluation);
      if (state->cancelled) {
        return std::unexpected(detail::CancelledStatus().error());
      }
      PIKE_TRY(eval_st);
    }

    JSValue completion = JS_UNDEFINED;
    bool envelope = true;
    bool exited_via_exit_fn = false;

    for (;;) {
      PIKE_TRY(PumpUntilSettled(quickjs.runtime, ctx, state, evaluation));

      const JSPromiseStateEnum promise_state = JS_PromiseState(ctx, evaluation);
      if (promise_state == JS_PROMISE_REJECTED) {
        JSValue reason = JS_PromiseResult(ctx, evaluation);
        if (detail::IsExitSentinel(ctx, reason)) {
          JS_FreeValue(ctx, reason);
          JS_FreeValue(ctx, evaluation);
          evaluation = JS_UNDEFINED;
          exited_via_exit_fn = true;
          break;
        }
        const pike::Status status = detail::StatusFromReason(
            ctx, reason, "script rejected", state->timed_out);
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
          const pike::Status status = detail::CurrentExceptionStatus(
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

    std::string value_str;
    bool has_value = false;
    if (!exited_via_exit_fn) {
      auto serialized = detail::SerializeCompletion(ctx, completion);
      JS_FreeValue(ctx, completion);
      if (!serialized.has_value()) {
        return std::unexpected(serialized.error());
      }
      value_str = std::move(serialized->first);
      has_value = serialized->second;
    } else if (!JS_IsUndefined(completion)) {
      JS_FreeValue(ctx, completion);
    }

    CodemodeStoreWrites writes = detail::ReadStoreWrites(ctx);
    return CodemodeResult{
        .value = std::move(value_str),
        .has_value = has_value,
        .output = std::move(state->output),
        .store_writes = std::move(writes),
        .host_calls = state->host_calls,
    };
  }

  bool CancelActive() {
    const std::shared_ptr<detail::RunState> state = active_run.lock();
    if (state == nullptr || state->cancelled) {
      return false;
    }
    state->cancelled = true;
    for (const std::shared_ptr<detail::PendingCall>& call : state->pending) {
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
  std::weak_ptr<detail::RunState> active_run{};
};

CodemodeSandbox::CodemodeSandbox(pike::EventLoop& loop,
                                 CodemodeSandboxConfig config)
    : impl_(std::make_unique<Impl>(loop, std::move(config))) {}

CodemodeSandbox::~CodemodeSandbox() = default;

pike::Result<CodemodeResult> CodemodeSandbox::Run(
    const CodemodeRunInput& input) {
  return impl_->Run(input);
}

pike::Result<CodemodeResult> CodemodeSandbox::Run(
    std::string_view script, std::chrono::milliseconds timeout) {
  return impl_->Run(CodemodeRunInput{.script = script, .timeout = timeout});
}

bool CodemodeSandbox::CancelActive() { return impl_->CancelActive(); }

}  // namespace pike::tools
