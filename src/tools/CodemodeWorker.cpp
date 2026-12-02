#include "pike/tools/CodemodeWorker.hpp"

#include "CodemodeProtocol.hpp"

#include <fcntl.h>
#include <quickjs.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <glaze/glaze.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {

namespace {

using namespace codemode;

constexpr const char* kPreludeFilename = "<pike-prelude>";
constexpr const char* kScriptFilename = "codemode.js";
constexpr std::size_t kJobsPerPoll = 50U;
constexpr std::size_t kReadChunkBytes = 4096U;

#if defined(__SANITIZE_ADDRESS__)
constexpr bool kAddressSanitizerActive = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
constexpr bool kAddressSanitizerActive = true;
#else
constexpr bool kAddressSanitizerActive = false;
#endif
#else
constexpr bool kAddressSanitizerActive = false;
#endif

// Locked pure-JS prelude compiled once per worker and executed with private
// native host callbacks (never exposed on globalThis).
constexpr std::string_view kPreludeSource = R"JS(
(function(__emitText, __emitConsole, __triggerExit) {
  "use strict";
  const defineProperty = Object.defineProperty;
  const getOwnPropertyDescriptor = Object.getOwnPropertyDescriptor;
  const getOwnPropertyNames = Object.getOwnPropertyNames;
  const getPrototypeOf = Object.getPrototypeOf;
  const freeze = Object.freeze;
  const stringify = JSON.stringify;
  const ErrorCtor = Error;
  const TypeErrorCtor = TypeError;
  const StringCtor = String;
  const SetCtor = Set;

  function safeStringify(value, space) {
    try {
      const fast = stringify(
        value,
        function(_key, val) {
          return typeof val === "bigint" ? val.toString() + "n" : val;
        },
        space
      );
      if (typeof fast === "string") {
        return fast;
      }
    } catch (_err) {
      // Retry below with cycle tracking for circular graphs.
    }
    const seen = new SetCtor();
    try {
      const out = stringify(
        value,
        function(_key, val) {
          if (typeof val === "bigint") {
            return val.toString() + "n";
          }
          if (typeof val === "object" && val !== null) {
            if (seen.has(val)) {
              return "[Circular]";
            }
            seen.add(val);
          }
          return val;
        },
        space
      );
      if (typeof out === "string") {
        return out;
      }
    } catch (_err) {
      // Fall back to String coercion below.
    }
    try {
      return StringCtor(value);
    } catch (_err) {
      return "[Unprintable]";
    }
  }

  function formatValue(value, pretty) {
    if (typeof value === "string") {
      return value;
    }
    if (value === undefined) {
      return "undefined";
    }
    if (value === null) {
      return "null";
    }
    const t = typeof value;
    if (t === "number" || t === "boolean" || t === "bigint" ||
        t === "symbol" || t === "function") {
      return StringCtor(value);
    }
    if (value instanceof ErrorCtor) {
      return value.stack ? StringCtor(value.stack) : StringCtor(value);
    }
    return safeStringify(value, pretty ? 2 : 0);
  }

  function text(value) {
    __emitText(formatValue(value, true));
  }

  function exit() {
    __triggerExit();
  }

  function makeConsoleMethod(level) {
    return freeze(function(...args) {
      const parts = [];
      for (let i = 0; i < args.length; ++i) {
        parts.push(formatValue(args[i], false));
      }
      __emitConsole(level, parts.join(" "));
    });
  }

  const consoleObj = freeze({
    log: makeConsoleMethod("log"),
    info: makeConsoleMethod("info"),
    warn: makeConsoleMethod("warn"),
    error: makeConsoleMethod("error"),
    debug: makeConsoleMethod("debug"),
  });

  delete globalThis.eval;

  const roDesc = (value) => ({
    value,
    writable: false,
    enumerable: false,
    configurable: false,
  });
  defineProperty(globalThis, "text", roDesc(freeze(text)));
  defineProperty(globalThis, "exit", roDesc(freeze(exit)));
  defineProperty(globalThis, "console", roDesc(consoleObj));

  // Override-mistake-safe prototype hardening: convert commonly assigned data
  // properties to accessors that reject mutation on the prototype itself while
  // allowing normal own-property assignment on user instances.
  const overrideProps = [
    "constructor",
    "toString",
    "valueOf",
    "toLocaleString",
    "hasOwnProperty",
    "isPrototypeOf",
    "propertyIsEnumerable",
    "name",
    "message",
    "stack",
    "toJSON",
  ];

  function hardenPrototype(proto) {
    if (!proto || (typeof proto !== "object" && typeof proto !== "function")) {
      return;
    }
    for (let i = 0; i < overrideProps.length; ++i) {
      const key = overrideProps[i];
      const desc = getOwnPropertyDescriptor(proto, key);
      if (!desc || !desc.configurable || !("value" in desc)) {
        continue;
      }
      const originalValue = desc.value;
      defineProperty(proto, key, {
        get() {
          return originalValue;
        },
        set(v) {
          if (this === proto) {
            throw new TypeErrorCtor(
              "Cannot assign to read only property '" + key + "'"
            );
          }
          defineProperty(this, key, {
            value: v,
            writable: true,
            enumerable: true,
            configurable: true,
          });
        },
        enumerable: desc.enumerable,
        configurable: false,
      });
    }
    freeze(proto);
  }

  const asyncFnProto = getPrototypeOf(async function() {});
  const genFnProto = getPrototypeOf(function*() {});
  const asyncGenFnProto = getPrototypeOf(async function*() {});
  const typedArrayProto = getPrototypeOf(Uint8Array.prototype);

  const protosToHarden = [
    Object.prototype,
    Function.prototype,
    Array.prototype,
    String.prototype,
    Number.prototype,
    Boolean.prototype,
    Symbol.prototype,
    BigInt.prototype,
    Date.prototype,
    RegExp.prototype,
    Error.prototype,
    TypeError.prototype,
    RangeError.prototype,
    SyntaxError.prototype,
    ReferenceError.prototype,
    URIError.prototype,
    EvalError.prototype,
    Map.prototype,
    Set.prototype,
    Promise.prototype,
    ArrayBuffer.prototype,
    DataView.prototype,
    typedArrayProto,
    Int8Array.prototype,
    Uint8Array.prototype,
    Uint8ClampedArray.prototype,
    Int16Array.prototype,
    Uint16Array.prototype,
    Int32Array.prototype,
    Uint32Array.prototype,
    Float32Array.prototype,
    Float64Array.prototype,
    BigInt64Array.prototype,
    BigUint64Array.prototype,
    asyncFnProto,
    genFnProto,
    asyncGenFnProto,
  ];
  for (let i = 0; i < protosToHarden.length; ++i) {
    hardenPrototype(protosToHarden[i]);
  }

  const globalNames = getOwnPropertyNames(globalThis);
  for (let i = 0; i < globalNames.length; ++i) {
    const name = globalNames[i];
    if (name === "globalThis") {
      continue;
    }
    const desc = getOwnPropertyDescriptor(globalThis, name);
    if (desc && "value" in desc) {
      const val = desc.value;
      if (val && (typeof val === "object" || typeof val === "function")) {
        freeze(val);
      }
    }
  }
  freeze(asyncFnProto.constructor);
  freeze(genFnProto.constructor);
  freeze(asyncGenFnProto.constructor);
  freeze(globalThis);

  return freeze({
    formatReturn(value) {
      if (value === undefined) {
        return undefined;
      }
      return formatValue(value, true);
    },
  });
})
)JS";

struct JsRuntimeDeleter {
  void operator()(JSRuntime* rt) const noexcept {
    if (rt != nullptr) {
      JS_FreeRuntime(rt);
    }
  }
};
using UniqueJsRuntime = std::unique_ptr<JSRuntime, JsRuntimeDeleter>;

struct JsContextDeleter {
  void operator()(JSContext* ctx) const noexcept {
    if (ctx != nullptr) {
      JS_FreeContext(ctx);
    }
  }
};
using UniqueJsContext = std::unique_ptr<JSContext, JsContextDeleter>;

class JsVal {
 public:
  JsVal() noexcept = default;
  JsVal(JSContext* ctx, JSValue val) noexcept : ctx_(ctx), val_(val) {}
  ~JsVal() noexcept { Reset(); }

  JsVal(const JsVal&) = delete;
  JsVal& operator=(const JsVal&) = delete;

  JsVal(JsVal&& other) noexcept
      : ctx_(std::exchange(other.ctx_, nullptr)),
        val_(std::exchange(other.val_, JS_UNDEFINED)) {}

  JsVal& operator=(JsVal&& other) noexcept {
    if (this != &other) {
      Reset();
      ctx_ = std::exchange(other.ctx_, nullptr);
      val_ = std::exchange(other.val_, JS_UNDEFINED);
    }
    return *this;
  }

  void Reset() noexcept {
    if (ctx_ != nullptr) {
      JS_FreeValue(ctx_, val_);
      ctx_ = nullptr;
      val_ = JS_UNDEFINED;
    }
  }

  [[nodiscard]] JSValueConst Get() const noexcept { return val_; }

  [[nodiscard]] JSValue Release() noexcept {
    ctx_ = nullptr;
    return std::exchange(val_, JS_UNDEFINED);
  }

 private:
  JSContext* ctx_{nullptr};
  JSValue val_{JS_UNDEFINED};
};

class JsCString {
 public:
  JsCString(JSContext* ctx, JSValueConst val) noexcept : ctx_(ctx) {
    if (ctx_ != nullptr) {
      ptr_ = JS_ToCStringLen(ctx_, &len_, val);
    }
  }
  ~JsCString() noexcept {
    if (ctx_ != nullptr && ptr_ != nullptr) {
      JS_FreeCString(ctx_, ptr_);
    }
  }

  JsCString(const JsCString&) = delete;
  JsCString& operator=(const JsCString&) = delete;
  JsCString(JsCString&&) = delete;
  JsCString& operator=(JsCString&&) = delete;

  [[nodiscard]] bool Valid() const noexcept { return ptr_ != nullptr; }
  [[nodiscard]] std::string_view View() const noexcept {
    return ptr_ != nullptr ? std::string_view{ptr_, len_} : std::string_view{};
  }
  [[nodiscard]] std::string Copy() const { return std::string{View()}; }

 private:
  JSContext* ctx_{nullptr};
  const char* ptr_{nullptr};
  std::size_t len_{0};
};

class JsBytecodeBuf {
 public:
  JsBytecodeBuf(JSContext* ctx, std::uint8_t* data, std::size_t len) noexcept
      : ctx_(ctx), data_(data), len_(len) {}
  ~JsBytecodeBuf() noexcept {
    if (ctx_ != nullptr && data_ != nullptr) {
      js_free(ctx_, data_);
    }
  }

  JsBytecodeBuf(const JsBytecodeBuf&) = delete;
  JsBytecodeBuf& operator=(const JsBytecodeBuf&) = delete;
  JsBytecodeBuf(JsBytecodeBuf&&) = delete;
  JsBytecodeBuf& operator=(JsBytecodeBuf&&) = delete;

  [[nodiscard]] const std::uint8_t* Data() const noexcept { return data_; }
  [[nodiscard]] std::size_t Size() const noexcept { return len_; }

 private:
  JSContext* ctx_{nullptr};
  std::uint8_t* data_{nullptr};
  std::size_t len_{0};
};

struct WorkerState {
  std::chrono::steady_clock::time_point deadline{};
  std::uint64_t max_output_chars{kDefaultWorkerMaxOutputChars};
  std::uint64_t max_output_items{kDefaultWorkerMaxOutputItems};
  std::uint64_t total_output_chars{0};
  std::uint64_t total_output_items{0};
  std::vector<std::string> text_items{};
  std::vector<ConsoleEntryWire> console_entries{};
  std::string stdin_buffer{};
  bool stdin_nonblocking{false};
  bool output_truncated{false};
  bool exited_early{false};
  bool timed_out{false};
  bool cancelled{false};
};

void ApplyWorkerHardening() noexcept {
  (void)std::signal(SIGPIPE, SIG_IGN);
  (void)::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);

  const struct rlimit zero_core{.rlim_cur = 0, .rlim_max = 0};
  (void)::setrlimit(RLIMIT_CORE, &zero_core);

  struct rlimit nofile{};
  if (::getrlimit(RLIMIT_NOFILE, &nofile) == 0) {
    constexpr rlim_t kMaxWorkerFds = 64;
    if (nofile.rlim_cur > kMaxWorkerFds) {
      nofile.rlim_cur = kMaxWorkerFds;
    }
    if (nofile.rlim_max > kMaxWorkerFds) {
      nofile.rlim_max = kMaxWorkerFds;
    }
    (void)::setrlimit(RLIMIT_NOFILE, &nofile);
  }

  // LeakSanitizer spawns a stopper clone at process exit; skip RLIMIT_NPROC=0
  // under ASan builds so leak checks complete cleanly.
  if constexpr (!kAddressSanitizerActive) {
    const struct rlimit zero_nproc{.rlim_cur = 0, .rlim_max = 0};
    (void)::setrlimit(RLIMIT_NPROC, &zero_nproc);
  }
}

bool SetStdinNonBlocking(bool enable) noexcept {
  const int flags = ::fcntl(STDIN_FILENO, F_GETFL, 0);
  if (flags < 0) {
    return false;
  }
  const int next = enable ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
  return ::fcntl(STDIN_FILENO, F_SETFL, next) == 0;
}

std::optional<std::string> ReadLineBlocking(std::string& buffer,
                                            std::size_t max_bytes) {
  std::array<char, kReadChunkBytes> chunk{};
  for (;;) {
    if (const std::size_t nl = buffer.find('\n'); nl != std::string::npos) {
      std::size_t end = nl;
      if (end > 0U && buffer[end - 1U] == '\r') {
        --end;
      }
      std::string line = buffer.substr(0, end);
      buffer.erase(0, nl + 1U);
      return line;
    }
    if (buffer.size() >= max_bytes) {
      return std::nullopt;
    }
    const ssize_t n = ::read(STDIN_FILENO, chunk.data(), chunk.size());
    if (n > 0) {
      const auto count = static_cast<std::size_t>(n);
      if (buffer.size() + count > max_bytes) {
        return std::nullopt;
      }
      buffer.append(chunk.data(), count);
      continue;
    }
    if (n == 0) {
      return std::nullopt;
    }
    if (errno == EINTR) {
      continue;
    }
    return std::nullopt;
  }
}

bool WriteAll(int fd, std::string_view data) noexcept {
  std::size_t offset = 0U;
  while (offset < data.size()) {
    const ssize_t n = ::write(fd, data.data() + offset, data.size() - offset);
    if (n > 0) {
      offset += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    return false;
  }
  return true;
}

void EmitCompleteFrame(const WorkerCompleteWire& msg) {
  std::string payload;
  constexpr glz::opts kOpts{.skip_null_members = true};
  if (glz::write<kOpts>(msg, payload)) {
    return;
  }
  payload.push_back('\n');
  (void)WriteAll(STDOUT_FILENO, payload);
}

void PollCancelFromStdin(WorkerState& state) {
  if (!state.stdin_nonblocking || state.cancelled) {
    return;
  }
  std::array<char, kReadChunkBytes> chunk{};
  for (;;) {
    const ssize_t n = ::read(STDIN_FILENO, chunk.data(), chunk.size());
    if (n > 0) {
      const auto count = static_cast<std::size_t>(n);
      if (state.stdin_buffer.size() + count <= kMaxIpcFrameBytes) {
        state.stdin_buffer.append(chunk.data(), count);
      }
      continue;
    }
    if (n == 0) {
      state.cancelled = true;
      return;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      break;
    }
    state.cancelled = true;
    return;
  }
  std::size_t pos = 0U;
  while (pos < state.stdin_buffer.size()) {
    const std::size_t nl = state.stdin_buffer.find('\n', pos);
    if (nl == std::string::npos) {
      break;
    }
    const std::string_view line =
        std::string_view{state.stdin_buffer}.substr(pos, nl - pos);
    pos = nl + 1U;
    IpcEnvelopeHeaderWire header{};
    if (!glz::read<glz::opts{.error_on_unknown_keys = false}>(header, line) &&
        header.type == "cancel") {
      state.cancelled = true;
      break;
    }
  }
  if (pos > 0U) {
    state.stdin_buffer.erase(0, pos);
  }
}

bool ShouldInterrupt(WorkerState& state) {
  if (state.exited_early || state.cancelled || state.timed_out) {
    return true;
  }
  if (std::chrono::steady_clock::now() >= state.deadline) {
    state.timed_out = true;
    return true;
  }
  PollCancelFromStdin(state);
  return state.cancelled;
}

int JsInterruptHandler(JSContext* /*ctx*/, void* opaque) {
  auto* state = static_cast<WorkerState*>(opaque);
  if (state == nullptr) {
    return 0;
  }
  return ShouldInterrupt(*state) ? 1 : 0;
}

bool TryRecordOutput(WorkerState& state, std::string_view text) {
  if (state.total_output_items >= state.max_output_items) {
    state.output_truncated = true;
    return false;
  }
  if (state.total_output_chars >= state.max_output_chars) {
    state.output_truncated = true;
    return false;
  }
  ++state.total_output_items;
  state.total_output_chars += text.size();
  return true;
}

std::string ClampOutputChunk(WorkerState& state, std::string_view raw) {
  const std::uint64_t remaining =
      state.max_output_chars > state.total_output_chars
          ? (state.max_output_chars - state.total_output_chars)
          : 0U;
  if (raw.size() <= remaining) {
    return std::string{raw};
  }
  state.output_truncated = true;
  return std::string{raw.substr(0, static_cast<std::size_t>(remaining))};
}

JSValue NativeEmitText(JSContext* ctx, JSValueConst /*this_val*/, int argc,
                       JSValueConst* argv) {
  auto* state = static_cast<WorkerState*>(JS_GetContextOpaque(ctx));
  if (state == nullptr || argc < 1) {
    return JS_UNDEFINED;
  }
  const JsCString str{ctx, argv[0]};
  if (!str.Valid()) {
    return JS_EXCEPTION;
  }
  std::string piece = ClampOutputChunk(*state, str.View());
  if (TryRecordOutput(*state, piece)) {
    state->text_items.push_back(std::move(piece));
  }
  return JS_UNDEFINED;
}

JSValue NativeEmitConsole(JSContext* ctx, JSValueConst /*this_val*/, int argc,
                          JSValueConst* argv) {
  auto* state = static_cast<WorkerState*>(JS_GetContextOpaque(ctx));
  if (state == nullptr || argc < 2) {
    return JS_UNDEFINED;
  }
  const JsCString level{ctx, argv[0]};
  const JsCString body{ctx, argv[1]};
  if (!level.Valid() || !body.Valid()) {
    return JS_EXCEPTION;
  }
  std::string piece = ClampOutputChunk(*state, body.View());
  if (TryRecordOutput(*state, piece)) {
    state->console_entries.push_back(
        ConsoleEntryWire{.level = level.Copy(), .text = std::move(piece)});
  }
  return JS_UNDEFINED;
}

JSValue NativeTriggerExit(JSContext* ctx, JSValueConst /*this_val*/,
                          int /*argc*/, JSValueConst* /*argv*/) {
  auto* state = static_cast<WorkerState*>(JS_GetContextOpaque(ctx));
  if (state != nullptr) {
    state->exited_early = true;
  }
  JSValue err = JS_NewError(ctx);
  if (!JS_IsException(err)) {
    JS_SetUncatchableError(ctx, err);
    return JS_Throw(ctx, err);
  }
  return JS_EXCEPTION;
}

std::string FilterStackTrace(std::string_view raw_stack) {
  std::string out;
  std::size_t pos = 0U;
  while (pos < raw_stack.size()) {
    const std::size_t nl = raw_stack.find('\n', pos);
    std::string_view line = nl == std::string_view::npos
                                ? raw_stack.substr(pos)
                                : raw_stack.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? raw_stack.size() : nl + 1U;
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1U);
    }
    if (line.empty() || line.find(kPreludeFilename) != std::string_view::npos) {
      continue;
    }
    if (!out.empty()) {
      out.push_back('\n');
    }
    out.append(line);
  }
  return out;
}

void ExtractErrorDetails(JSContext* ctx, JSValueConst exc,
                         std::string& out_message, std::string& out_stack) {
  {
    const JsCString msg{ctx, exc};
    out_message = msg.Valid() ? msg.Copy() : "Uncaught JavaScript exception";
  }
  if (!JS_IsObject(exc)) {
    return;
  }
  const JsVal stack_val{ctx, JS_GetPropertyStr(ctx, exc, "stack")};
  if (!JS_IsUndefined(stack_val.Get()) && !JS_IsNull(stack_val.Get()) &&
      !JS_IsException(stack_val.Get())) {
    const JsCString stack_str{ctx, stack_val.Get()};
    if (stack_str.Valid()) {
      out_stack = FilterStackTrace(stack_str.View());
    }
  }
  if (out_stack.empty()) {
    const JsVal file_val{ctx, JS_GetPropertyStr(ctx, exc, "fileName")};
    const JsVal line_val{ctx, JS_GetPropertyStr(ctx, exc, "lineNumber")};
    std::int32_t line_no = 0;
    if (!JS_IsUndefined(line_val.Get()) &&
        JS_ToInt32(ctx, &line_no, line_val.Get()) == 0 && line_no > 0) {
      std::string fname = kScriptFilename;
      if (JS_IsString(file_val.Get())) {
        const JsCString fstr{ctx, file_val.Get()};
        if (fstr.Valid() && !fstr.View().empty()) {
          fname = fstr.Copy();
        }
      }
      out_stack = "    at " + fname + ":" + std::to_string(line_no);
    }
  }
}

bool LooksLikeOom(std::string_view message) noexcept {
  return message.find("out of memory") != std::string_view::npos ||
         message.find("Out of memory") != std::string_view::npos;
}

// Compiles JS source to QuickJS bytecode in a temporary compile-only context
// so the actual execution context omits JS_AddIntrinsicEval completely.
std::optional<std::vector<std::uint8_t>> CompileToBytecode(
    JSRuntime* rt, std::string_view source, const char* filename,
    std::string& err_message, std::string& err_stack) {
  UniqueJsContext compile_ctx{JS_NewContextRaw(rt)};
  if (!compile_ctx) {
    err_message = "failed to allocate QuickJS compiler context";
    return std::nullopt;
  }
  if (JS_AddIntrinsicBaseObjects(compile_ctx.get()) < 0 ||
      JS_AddIntrinsicEval(compile_ctx.get()) < 0 ||
      JS_AddIntrinsicBigInt(compile_ctx.get()) < 0) {
    err_message = "failed to initialize QuickJS compiler context";
    return std::nullopt;
  }
  JS_AddIntrinsicRegExpCompiler(compile_ctx.get());

  JsVal compiled{
      compile_ctx.get(),
      JS_Eval(compile_ctx.get(), source.data(), source.size(), filename,
              JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY)};
  if (JS_IsException(compiled.Get())) {
    const JsVal exc{compile_ctx.get(), JS_GetException(compile_ctx.get())};
    ExtractErrorDetails(compile_ctx.get(), exc.Get(), err_message, err_stack);
    return std::nullopt;
  }

  std::size_t bc_len = 0U;
  std::uint8_t* raw_bc = JS_WriteObject(compile_ctx.get(), &bc_len,
                                        compiled.Get(), JS_WRITE_OBJ_BYTECODE);
  if (raw_bc == nullptr) {
    const JsVal exc{compile_ctx.get(), JS_GetException(compile_ctx.get())};
    ExtractErrorDetails(compile_ctx.get(), exc.Get(), err_message, err_stack);
    return std::nullopt;
  }
  const JsBytecodeBuf guard{compile_ctx.get(), raw_bc, bc_len};
  return std::vector<std::uint8_t>(guard.Data(), guard.Data() + guard.Size());
}

UniqueJsContext CreateLockedExecutionContext(JSRuntime* rt) {
  UniqueJsContext ctx{JS_NewContextRaw(rt)};
  if (!ctx) {
    return {};
  }
  // Explicitly allowlist pure-JS intrinsics only (ADR-0012):
  // Omit JS_AddIntrinsicEval, JS_AddIntrinsicWeakRef, quickjs-libc, and any
  // module loader.
  if (JS_AddIntrinsicBaseObjects(ctx.get()) < 0 ||
      JS_AddIntrinsicDate(ctx.get()) < 0 ||
      JS_AddIntrinsicRegExp(ctx.get()) < 0 ||
      JS_AddIntrinsicJSON(ctx.get()) < 0 ||
      JS_AddIntrinsicProxy(ctx.get()) < 0 ||
      JS_AddIntrinsicMapSet(ctx.get()) < 0 ||
      JS_AddIntrinsicTypedArrays(ctx.get()) < 0 ||
      JS_AddIntrinsicPromise(ctx.get()) < 0 ||
      JS_AddIntrinsicBigInt(ctx.get()) < 0) {
    return {};
  }
  return ctx;
}

void SetWorkerError(WorkerCompleteWire& reply, std::string message,
                    std::string stack = {}) {
  reply.script_stop = std::string{ScriptStopName(ScriptStop::kWorkerFailed)};
  reply.error_message = std::move(message);
  if (!stack.empty()) {
    reply.error_stack = std::move(stack);
  }
}

void SetScriptError(WorkerCompleteWire& reply, std::string message,
                    std::string stack = {}) {
  reply.script_stop = std::string{
      ScriptStopName(LooksLikeOom(message) ? ScriptStop::kMemoryLimit
                                           : ScriptStop::kScriptError)};
  reply.error_message = std::move(message);
  if (!stack.empty()) {
    reply.error_stack = std::move(stack);
  }
}

void PopulateCommonReply(WorkerCompleteWire& reply, WorkerState& state) {
  reply.text_items = std::move(state.text_items);
  reply.console_entries = std::move(state.console_entries);
  reply.exited_early = state.exited_early;
  reply.output_truncated_in_worker = state.output_truncated;
}

bool ApplyInterruptStop(WorkerCompleteWire& reply, const WorkerState& state,
                        std::uint64_t timeout_ms) {
  if (state.exited_early) {
    reply.script_stop = std::string{ScriptStopName(ScriptStop::kCompleted)};
    return true;
  }
  if (state.cancelled) {
    reply.script_stop = std::string{ScriptStopName(ScriptStop::kAborted)};
    reply.error_message = "Script execution was interrupted";
    return true;
  }
  if (state.timed_out) {
    reply.script_stop = std::string{ScriptStopName(ScriptStop::kTimedOut)};
    reply.error_message =
        "Script execution timed out after " + std::to_string(timeout_ms) + "ms";
    return true;
  }
  return false;
}

std::optional<JsVal> InstallPrelude(JSContext* ctx,
                                    const std::vector<std::uint8_t>& prelude_bc,
                                    WorkerCompleteWire& err_reply) {
  auto fail = [&](std::string_view prefix) -> std::optional<JsVal> {
    const JsVal exc{ctx, JS_GetException(ctx)};
    std::string msg;
    std::string stack;
    ExtractErrorDetails(ctx, exc.Get(), msg, stack);
    SetWorkerError(err_reply, std::string{prefix} + msg);
    return std::nullopt;
  };

  JsVal prelude_obj{ctx,
                    JS_ReadObject(ctx, prelude_bc.data(), prelude_bc.size(),
                                  JS_READ_OBJ_BYTECODE)};
  if (JS_IsException(prelude_obj.Get())) {
    return fail("failed to load codemode prelude: ");
  }
  JsVal prelude_fn{ctx, JS_EvalFunction(ctx, prelude_obj.Release())};
  if (JS_IsException(prelude_fn.Get())) {
    return fail("failed to evaluate codemode prelude: ");
  }

  const JsVal emit_text_fn{
      ctx, JS_NewCFunction(ctx, NativeEmitText, "__emitText", 1)};
  const JsVal emit_console_fn{
      ctx, JS_NewCFunction(ctx, NativeEmitConsole, "__emitConsole", 2)};
  const JsVal trigger_exit_fn{
      ctx, JS_NewCFunction(ctx, NativeTriggerExit, "__triggerExit", 0)};
  std::array<JSValueConst, 3> prelude_args{
      emit_text_fn.Get(),
      emit_console_fn.Get(),
      trigger_exit_fn.Get(),
  };
  JsVal prelude_api{
      ctx, JS_Call(ctx, prelude_fn.Get(), JS_UNDEFINED,
                   static_cast<int>(prelude_args.size()), prelude_args.data())};
  if (JS_IsException(prelude_api.Get())) {
    return fail("failed to initialize codemode prelude: ");
  }
  return prelude_api;
}

struct JobDrainError {
  std::optional<std::string> message{};
  std::optional<std::string> stack{};
};

JobDrainError DrainMicrotasks(JSRuntime* rt, WorkerState& state) {
  JobDrainError err{};
  std::size_t jobs_since_poll = 0U;
  while (JS_IsJobPending(rt)) {
    if (jobs_since_poll >= kJobsPerPoll) {
      jobs_since_poll = 0U;
      if (ShouldInterrupt(state)) {
        break;
      }
    }
    JSContext* job_ctx = nullptr;
    const int rc = JS_ExecutePendingJob(rt, &job_ctx);
    if (rc < 0) {
      if (job_ctx != nullptr) {
        const JsVal exc{job_ctx, JS_GetException(job_ctx)};
        std::string msg;
        std::string stack;
        ExtractErrorDetails(job_ctx, exc.Get(), msg, stack);
        err.message = std::move(msg);
        if (!stack.empty()) {
          err.stack = std::move(stack);
        }
      }
      break;
    }
    if (rc == 0) {
      break;
    }
    ++jobs_since_poll;
  }
  return err;
}

void FinalizeFulfilledPromise(JSContext* ctx, JSValueConst root_promise,
                              JSValueConst format_return_fn, WorkerState& state,
                              WorkerCompleteWire& reply) {
  const JsVal result_val{ctx, JS_PromiseResult(ctx, root_promise)};
  if (!JS_IsUndefined(result_val.Get()) &&
      JS_IsFunction(ctx, format_return_fn)) {
    JSValueConst arg = result_val.Get();
    const JsVal formatted{
        ctx, JS_Call(ctx, format_return_fn, JS_UNDEFINED, 1, &arg)};
    if (JS_IsException(formatted.Get())) {
      const JsVal exc{ctx, JS_GetException(ctx)};
      std::string msg;
      std::string stack;
      ExtractErrorDetails(ctx, exc.Get(), msg, stack);
      SetScriptError(reply, std::move(msg), std::move(stack));
      return;
    }
    if (JS_IsString(formatted.Get())) {
      const JsCString ret_str{ctx, formatted.Get()};
      if (ret_str.Valid()) {
        reply.return_value = ClampOutputChunk(state, ret_str.View());
        reply.output_truncated_in_worker =
            reply.output_truncated_in_worker || state.output_truncated;
      }
    }
  }
  reply.script_stop = std::string{ScriptStopName(ScriptStop::kCompleted)};
}

void FinalizeRootPromise(JSContext* ctx, JSValueConst root_promise,
                         JSValueConst format_return_fn,
                         const JobDrainError& job_err, WorkerState& state,
                         std::uint64_t timeout_ms, WorkerCompleteWire& reply) {
  PopulateCommonReply(reply, state);
  if (ApplyInterruptStop(reply, state, timeout_ms)) {
    return;
  }
  const JSPromiseStateEnum pstate = JS_PromiseState(ctx, root_promise);
  if (pstate == JS_PROMISE_FULFILLED) {
    FinalizeFulfilledPromise(ctx, root_promise, format_return_fn, state, reply);
    return;
  }
  if (pstate == JS_PROMISE_REJECTED) {
    const JsVal reason{ctx, JS_PromiseResult(ctx, root_promise)};
    JS_PromiseMarkAsHandled(ctx, root_promise);
    std::string msg;
    std::string stack;
    ExtractErrorDetails(ctx, reason.Get(), msg, stack);
    SetScriptError(reply, std::move(msg), std::move(stack));
    return;
  }
  if (job_err.message.has_value()) {
    SetScriptError(reply, *job_err.message, job_err.stack.value_or(""));
    return;
  }
  // Microtask queue drained with an unsettled root promise and zero pending
  // host calls -> immediate Stalled classification (ADR-0012).
  reply.script_stop = std::string{ScriptStopName(ScriptStop::kStalled)};
  reply.error_message =
      "Script stalled: top-level promise remained unsettled with no pending "
      "tool calls";
}

WorkerCompleteWire ExecuteScript(const HostStartScriptWire& start) {
  WorkerCompleteWire reply{};
  WorkerState state{};
  state.deadline = std::chrono::steady_clock::now() +
                   std::chrono::milliseconds{start.timeout_ms};
  state.max_output_chars = start.max_output_chars;
  state.max_output_items = start.max_output_items;
  state.stdin_nonblocking = SetStdinNonBlocking(true);

  UniqueJsRuntime rt{JS_NewRuntime()};
  if (!rt) {
    SetWorkerError(reply, "failed to create QuickJS runtime");
    return reply;
  }
  JS_SetMemoryLimit(rt.get(),
                    static_cast<std::size_t>(start.memory_limit_bytes));
  JS_SetMaxStackSize(rt.get(), static_cast<std::size_t>(start.max_stack_bytes));
  JS_SetInterruptHandler(rt.get(), JsInterruptHandler, &state);

  // 1. Compile prelude and line-1-preserving wrapped user script to bytecode
  //    using temporary compiler contexts before instantiating the locked VM.
  std::string compile_err;
  std::string compile_stack;
  const auto prelude_bc = CompileToBytecode(
      rt.get(), kPreludeSource, kPreludeFilename, compile_err, compile_stack);
  if (!prelude_bc.has_value()) {
    SetWorkerError(reply, "failed to compile codemode prelude: " + compile_err,
                   std::move(compile_stack));
    return reply;
  }

  // Place wrapper prefix on line 1 with no leading newline so 1-based line
  // numbers match the caller's script verbatim (ADR-0012).
  std::string wrapped_code;
  wrapped_code.reserve(start.code.size() + 40U);
  wrapped_code.append("(async () => {\"use strict\";");
  wrapped_code.append(start.code);
  wrapped_code.append("\n})");

  const auto user_bc = CompileToBytecode(
      rt.get(), wrapped_code, kScriptFilename, compile_err, compile_stack);
  if (!user_bc.has_value()) {
    SetScriptError(reply, std::move(compile_err), std::move(compile_stack));
    return reply;
  }

  // 2. Construct locked execution context (zero eval/WeakRef/libc/modules).
  UniqueJsContext exec_ctx = CreateLockedExecutionContext(rt.get());
  if (!exec_ctx) {
    SetWorkerError(reply, "failed to create locked QuickJS context");
    return reply;
  }
  JS_SetContextOpaque(exec_ctx.get(), &state);

  {
    // 3. Load and execute locked prelude with private native host callbacks.
    const auto prelude_api = InstallPrelude(exec_ctx.get(), *prelude_bc, reply);
    if (!prelude_api.has_value()) {
      return reply;
    }
    const JsVal format_return_fn{
        exec_ctx.get(),
        JS_GetPropertyStr(exec_ctx.get(), prelude_api->Get(), "formatReturn")};

    // 4. Load and invoke user async function.
    JsVal user_obj{exec_ctx.get(),
                   JS_ReadObject(exec_ctx.get(), user_bc->data(),
                                 user_bc->size(), JS_READ_OBJ_BYTECODE)};
    if (JS_IsException(user_obj.Get())) {
      const JsVal exc{exec_ctx.get(), JS_GetException(exec_ctx.get())};
      std::string msg;
      std::string stack;
      ExtractErrorDetails(exec_ctx.get(), exc.Get(), msg, stack);
      SetWorkerError(reply, "failed to load script bytecode: " + msg);
      return reply;
    }

    const JsVal user_fn{exec_ctx.get(),
                        JS_EvalFunction(exec_ctx.get(), user_obj.Release())};
    if (JS_IsException(user_fn.Get())) {
      const JsVal exc{exec_ctx.get(), JS_GetException(exec_ctx.get())};
      std::string msg;
      std::string stack;
      ExtractErrorDetails(exec_ctx.get(), exc.Get(), msg, stack);
      PopulateCommonReply(reply, state);
      SetScriptError(reply, std::move(msg), std::move(stack));
      return reply;
    }

    const JsVal root_promise{
        exec_ctx.get(),
        JS_Call(exec_ctx.get(), user_fn.Get(), JS_UNDEFINED, 0, nullptr)};
    if (JS_IsException(root_promise.Get())) {
      const JsVal exc{exec_ctx.get(), JS_GetException(exec_ctx.get())};
      std::string msg;
      std::string stack;
      ExtractErrorDetails(exec_ctx.get(), exc.Get(), msg, stack);
      PopulateCommonReply(reply, state);
      if (!ApplyInterruptStop(reply, state, start.timeout_ms)) {
        SetScriptError(reply, std::move(msg), std::move(stack));
      }
      return reply;
    }

    // 5. Drain microtask queue and finalize root promise outcome.
    const JobDrainError job_err = DrainMicrotasks(rt.get(), state);
    FinalizeRootPromise(exec_ctx.get(), root_promise.Get(),
                        format_return_fn.Get(), job_err, state,
                        start.timeout_ms, reply);
  }
  return reply;
}

}  // namespace

int RunCodemodeWorkerProcess() noexcept {
  ApplyWorkerHardening();

  std::string stdin_buffer;
  const auto first_line = ReadLineBlocking(stdin_buffer, kMaxIpcFrameBytes);
  if (!first_line.has_value()) {
    return 1;
  }

  HostStartScriptWire start{};
  if (glz::read<glz::opts{.error_on_unknown_keys = false}>(start,
                                                           *first_line) ||
      start.type != "start") {
    WorkerCompleteWire err{};
    err.script_stop = std::string{ScriptStopName(ScriptStop::kWorkerFailed)};
    err.error_message = "codemode worker received invalid start frame";
    EmitCompleteFrame(err);
    return 2;
  }

  const WorkerCompleteWire reply = ExecuteScript(start);
  EmitCompleteFrame(reply);
  return 0;
}

}  // namespace pike::tools
