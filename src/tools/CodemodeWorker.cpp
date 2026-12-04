#include "pike/tools/CodemodeWorker.hpp"

#include "CodemodeProtocol.hpp"
#include "pike/support/Json.hpp"

#include <fcntl.h>
#include <quickjs.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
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
(function(__emitText, __emitConsole, __triggerExit, __callTool, __discover, __callableToolsJson) {
  "use strict";
  const defineProperty = Object.defineProperty;
  const getOwnPropertyDescriptor = Object.getOwnPropertyDescriptor;
  const getOwnPropertyNames = Object.getOwnPropertyNames;
  const getPrototypeOf = Object.getPrototypeOf;
  const createObj = Object.create;
  const hasOwnProp = Object.prototype.hasOwnProperty;
  const freeze = Object.freeze;
  const stringify = JSON.stringify;
  const parseJson = JSON.parse;
  const ErrorCtor = Error;
  const TypeErrorCtor = TypeError;
  const StringCtor = String;
  const SetCtor = Set;
  const ArrayCtor = Array;
  const MathObj = Math;
  const NumberCtor = Number;
  const PromiseCtor = Promise;
  const ProxyCtor = Proxy;
  const ReflectObj = Reflect;

  function hasOwn(obj, key) {
    return hasOwnProp.call(obj, key);
  }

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

  // ---- Frozen `tools` object behind a near-match typo-hinting Proxy --------
  const callableEntries = parseJson(__callableToolsJson || "[]");
  const rawToolsTarget = createObj(null);
  const suggestionNames = [];
  const seenSuggestion = new SetCtor();

  function addSuggestionName(name) {
    if (typeof name === "string" && name.length > 0 &&
        !seenSuggestion.has(name)) {
      seenSuggestion.add(name);
      suggestionNames.push(name);
    }
  }

  function makeToolFn(rawName) {
    return freeze(function(args) {
      let argsJson = "{}";
      if (args !== undefined) {
        const serialized = stringify(args);
        argsJson = typeof serialized === "string" ? serialized : "null";
      }
      return __callTool(rawName, argsJson);
    });
  }

  // Pass 1: mount every exact raw name so tools["<raw>"] always resolves.
  for (let i = 0; i < callableEntries.length; ++i) {
    const entry = callableEntries[i];
    const rawName = entry && entry.raw_name;
    if (typeof rawName !== "string" || rawName.length === 0) {
      continue;
    }
    if (!hasOwn(rawToolsTarget, rawName)) {
      defineProperty(rawToolsTarget, rawName, {
        value: makeToolFn(rawName),
        writable: false,
        enumerable: true,
        configurable: false,
      });
      if (typeof entry.js_name === "string" && entry.js_name.length > 0) {
        addSuggestionName(entry.js_name);
      }
      addSuggestionName(rawName);
    }
  }

  // Pass 2: mount normalized js_name aliases (first-come on collisions).
  for (let i = 0; i < callableEntries.length; ++i) {
    const entry = callableEntries[i];
    const rawName = entry && entry.raw_name;
    const jsName = entry && entry.js_name;
    if (typeof rawName !== "string" || typeof jsName !== "string" ||
        jsName.length === 0 || jsName === rawName) {
      continue;
    }
    if (!hasOwn(rawToolsTarget, jsName) && hasOwn(rawToolsTarget, rawName)) {
      defineProperty(rawToolsTarget, jsName, {
        value: rawToolsTarget[rawName],
        writable: false,
        enumerable: true,
        configurable: false,
      });
      addSuggestionName(jsName);
    }
  }
  freeze(rawToolsTarget);

  function levenshtein(a, b) {
    const m = a.length;
    const n = b.length;
    if (m === 0) return n;
    if (n === 0) return m;
    let prev = new ArrayCtor(n + 1);
    let curr = new ArrayCtor(n + 1);
    for (let j = 0; j <= n; ++j) prev[j] = j;
    for (let i = 1; i <= m; ++i) {
      curr[0] = i;
      const ca = a.charCodeAt(i - 1);
      for (let j = 1; j <= n; ++j) {
        const cost = ca === b.charCodeAt(j - 1) ? 0 : 1;
        const del = prev[j] + 1;
        const ins = curr[j - 1] + 1;
        const sub = prev[j - 1] + cost;
        curr[j] = del < ins ? (del < sub ? del : sub) : (ins < sub ? ins : sub);
      }
      const tmp = prev;
      prev = curr;
      curr = tmp;
    }
    return prev[n];
  }

  function splitTokens(s) {
    const tokens = [];
    let start = -1;
    for (let i = 0; i <= s.length; ++i) {
      const ch = i < s.length ? s.charCodeAt(i) : 0;
      const isAlnum = (ch >= 97 && ch <= 122) || (ch >= 48 && ch <= 57);
      if (isAlnum) {
        if (start < 0) start = i;
      } else if (start >= 0) {
        tokens.push(s.slice(start, i));
        start = -1;
      }
    }
    return tokens;
  }

  function rankNearMatches(query) {
    const q = StringCtor(query).toLowerCase();
    const qTokens = splitTokens(q);
    const scored = [];
    for (let i = 0; i < suggestionNames.length; ++i) {
      const name = suggestionNames[i];
      const cand = name.toLowerCase();
      let score = -1;
      if (cand === q) {
        score = 1000;
      } else if (cand.startsWith(q) || q.startsWith(cand)) {
        score = 800 - MathObj.abs(cand.length - q.length);
      } else if (cand.includes(q) || (q.length >= 3 && q.includes(cand))) {
        score = 650 - MathObj.abs(cand.length - q.length);
      } else {
        const cTokens = splitTokens(cand);
        let shared = 0;
        for (let qi = 0; qi < qTokens.length; ++qi) {
          for (let ci = 0; ci < cTokens.length; ++ci) {
            if (qTokens[qi] === cTokens[ci]) {
              ++shared;
              break;
            }
          }
        }
        const dist = levenshtein(q, cand);
        const maxLen = MathObj.max(q.length, cand.length);
        const maxDist = MathObj.max(2, MathObj.floor(maxLen * 0.45));
        if (shared > 0 || dist <= maxDist) {
          score = shared * 150 + MathObj.max(0, 400 - dist * 60);
        }
      }
      if (score > 0) {
        scored.push({ name, score, idx: i });
      }
    }
    scored.sort((a, b) => (b.score - a.score) || (a.idx - b.idx));
    const top = [];
    for (let i = 0; i < scored.length && top.length < 5; ++i) {
      top.push(scored[i].name);
    }
    return top;
  }

  const toolsProxy = new ProxyCtor(rawToolsTarget, {
    get(target, prop, receiver) {
      if (typeof prop === "symbol") {
        return ReflectObj.get(target, prop, receiver);
      }
      if (hasOwn(target, prop)) {
        return target[prop];
      }
      if (prop === "then" || prop === "toJSON") {
        return undefined;
      }
      const suggestions = rankNearMatches(prop);
      if (suggestions.length > 0) {
        throw new TypeErrorCtor(
          "Unknown tool '" + prop + "'. Did you mean: " +
          suggestions.join(", ") + "?"
        );
      }
      const preview = suggestionNames.slice(0, 10);
      const suffix = preview.length > 0
        ? " Available tools: " + preview.join(", ") +
          (suggestionNames.length > 10 ? ", ..." : "")
        : " No callable tools are available.";
      throw new TypeErrorCtor("Unknown tool '" + prop + "'." + suffix);
    },
    set() {
      return false;
    },
    defineProperty() {
      return false;
    },
    deleteProperty() {
      return false;
    },
    setPrototypeOf() {
      return false;
    },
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
  const arrayIterProto = getPrototypeOf([][Symbol.iterator]());
  const stringIterProto = getPrototypeOf(""[Symbol.iterator]());
  const mapIterProto = getPrototypeOf((new Map())[Symbol.iterator]());
  const setIterProto = getPrototypeOf((new Set())[Symbol.iterator]());
  const regexpIterProto = getPrototypeOf("".matchAll(/a/g));
  const iterProto = getPrototypeOf(arrayIterProto);
  const genProto = genFnProto.prototype;
  const asyncGenProto = asyncGenFnProto.prototype;
  const asyncIterProto = getPrototypeOf(asyncGenProto);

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
    AggregateError.prototype,
    typeof InternalError !== "undefined" ? InternalError.prototype : null,
    typeof SuppressedError !== "undefined" ? SuppressedError.prototype : null,
    Map.prototype,
    Set.prototype,
    WeakMap.prototype,
    WeakSet.prototype,
    Promise.prototype,
    ArrayBuffer.prototype,
    typeof SharedArrayBuffer !== "undefined" ? SharedArrayBuffer.prototype : null,
    DataView.prototype,
    typedArrayProto,
    Int8Array.prototype,
    Uint8Array.prototype,
    Uint8ClampedArray.prototype,
    Int16Array.prototype,
    Uint16Array.prototype,
    Int32Array.prototype,
    Uint32Array.prototype,
    typeof Float16Array !== "undefined" ? Float16Array.prototype : null,
    Float32Array.prototype,
    Float64Array.prototype,
    BigInt64Array.prototype,
    BigUint64Array.prototype,
    typeof Iterator !== "undefined" ? Iterator.prototype : null,
    typeof DisposableStack !== "undefined" ? DisposableStack.prototype : null,
    typeof AsyncDisposableStack !== "undefined" ? AsyncDisposableStack.prototype : null,
    asyncFnProto,
    genFnProto,
    asyncGenFnProto,
    arrayIterProto,
    stringIterProto,
    mapIterProto,
    setIterProto,
    regexpIterProto,
    iterProto,
    genProto,
    asyncGenProto,
    asyncIterProto,
  ];
  for (let i = 0; i < protosToHarden.length; ++i) {
    hardenPrototype(protosToHarden[i]);
  }

  freeze(asyncFnProto.constructor);
  freeze(genFnProto.constructor);
  freeze(asyncGenFnProto.constructor);
  // ---- Frozen discovery globals (`ALL_TOOLS`, `searchTools`, `describeTool`,
  //      `describeNamespace`) (#69) ------------------------------------------
  const allToolsList = [];
  for (let i = 0; i < callableEntries.length; ++i) {
    const entry = callableEntries[i];
    const rawName = entry && entry.raw_name;
    if (typeof rawName !== "string" || rawName.length === 0) {
      continue;
    }
    const jsName = (typeof entry.js_name === "string" && entry.js_name.length > 0)
      ? entry.js_name
      : rawName;
    const nsName = typeof entry.namespace_name === "string"
      ? entry.namespace_name
      : "";
    const desc = typeof entry.description === "string" ? entry.description : "";
    const exposure = typeof entry.exposure === "string" && entry.exposure.length > 0
      ? entry.exposure
      : "direct";
    allToolsList.push(freeze({
      name: rawName,
      js_name: jsName,
      namespace: nsName,
      description: desc,
      exposure,
      read_only: Boolean(entry.read_only),
    }));
  }
  const frozenAllTools = freeze(allToolsList);

  const searchToolsFn = freeze(function searchTools(query, options) {
    if (typeof query !== "string") {
      return PromiseCtor.reject(
        new TypeErrorCtor("searchTools: query must be a string")
      );
    }
    const req = { query };
    if (options !== undefined && options !== null) {
      if (typeof options !== "object" || ArrayCtor.isArray(options)) {
        return PromiseCtor.reject(
          new TypeErrorCtor("searchTools: options must be an object")
        );
      }
      if (options.limit !== undefined) {
        if (typeof options.limit !== "number" ||
            !NumberCtor.isFinite(options.limit) ||
            options.limit < 0 ||
            MathObj.floor(options.limit) !== options.limit) {
          return PromiseCtor.reject(
            new TypeErrorCtor(
              "searchTools: options.limit must be a non-negative integer"
            )
          );
        }
        req.limit = options.limit;
      }
      if (options.namespace !== undefined) {
        if (typeof options.namespace !== "string") {
          return PromiseCtor.reject(
            new TypeErrorCtor("searchTools: options.namespace must be a string")
          );
        }
        req.namespace_filter = options.namespace;
      }
    }
    return __discover("search_tools", stringify(req));
  });

  const describeToolFn = freeze(function describeTool(name) {
    if (typeof name !== "string" || name.length === 0) {
      return PromiseCtor.reject(
        new TypeErrorCtor("describeTool: name must be a non-empty string")
      );
    }
    return __discover("describe_tool", stringify({ name }));
  });

  const describeNamespaceFn = freeze(function describeNamespace(name) {
    if (typeof name !== "string" || name.length === 0) {
      return PromiseCtor.reject(
        new TypeErrorCtor("describeNamespace: name must be a non-empty string")
      );
    }
    return __discover("describe_namespace", stringify({ name }));
  });

  defineProperty(globalThis, "tools", {
    value: toolsProxy,
    writable: false,
    enumerable: true,
    configurable: false,
  });
  defineProperty(globalThis, "ALL_TOOLS", {
    value: frozenAllTools,
    writable: false,
    enumerable: true,
    configurable: false,
  });
  defineProperty(globalThis, "searchTools", {
    value: searchToolsFn,
    writable: false,
    enumerable: true,
    configurable: false,
  });
  defineProperty(globalThis, "describeTool", {
    value: describeToolFn,
    writable: false,
    enumerable: true,
    configurable: false,
  });
  defineProperty(globalThis, "describeNamespace", {
    value: describeNamespaceFn,
    writable: false,
    enumerable: true,
    configurable: false,
  });

  // Harden every installed global constructor/object and its prototype chain
  // (including runtime-installed built-ins and sandbox helper functions).
  const globalNames = getOwnPropertyNames(globalThis);
  for (let i = 0; i < globalNames.length; ++i) {
    const name = globalNames[i];
    if (name === "globalThis" || name === "tools") {
      continue;
    }
    const desc = getOwnPropertyDescriptor(globalThis, name);
    if (desc && "value" in desc) {
      const val = desc.value;
      if (val && (typeof val === "object" || typeof val === "function")) {
        const protoDesc = getOwnPropertyDescriptor(val, "prototype");
        if (protoDesc && "value" in protoDesc) {
          let p = protoDesc.value;
          while (p && (typeof p === "object" || typeof p === "function")) {
            hardenPrototype(p);
            const next = getPrototypeOf(p);
            if (!next || next === p) {
              break;
            }
            p = next;
          }
        }
        freeze(val);
      }
    }
  }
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

struct PendingCallPromise {
  JsVal resolve{};
  JsVal reject{};
};

struct WorkerState {
  std::chrono::steady_clock::time_point deadline{};
  std::uint64_t memory_limit_bytes{kDefaultMemoryLimitBytes};
  std::uint64_t max_output_chars{kDefaultWorkerMaxOutputChars};
  std::uint64_t max_output_items{kDefaultWorkerMaxOutputItems};
  std::uint64_t max_tool_calls{kDefaultMaxToolCalls};
  std::uint64_t total_output_chars{0};
  std::uint64_t total_output_items{0};
  std::uint64_t tool_calls_started{0};
  std::uint64_t next_call_id{1};
  std::uint64_t next_discover_id{1};
  std::unordered_map<std::uint64_t, PendingCallPromise> pending_calls{};
  std::unordered_map<std::uint64_t, PendingCallPromise> pending_discovers{};
  std::deque<std::string> pending_host_frames{};
  std::string stdin_buffer{};
  bool stdin_nonblocking{false};
  bool output_truncated{false};
  bool output_truncated_notified{false};
  bool exited_early{false};
  bool call_limit_exceeded{false};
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

bool WorkerJsonReadString(pike::json::View obj, std::string_view key,
                          std::string& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) {
    return true;
  }
  const auto s = v.AsString();
  if (!s.has_value()) {
    return false;
  }
  out = std::string{*s};
  return true;
}

bool WorkerJsonReadOptString(pike::json::View obj, std::string_view key,
                             std::optional<std::string>& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) {
    return true;
  }
  if (v.IsNull()) {
    out.reset();
    return true;
  }
  const auto s = v.AsString();
  if (!s.has_value()) {
    return false;
  }
  out = std::string{*s};
  return true;
}

bool WorkerJsonReadBool(pike::json::View obj, std::string_view key, bool& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) {
    return true;
  }
  const auto b = v.AsBool();
  if (!b.has_value()) {
    return false;
  }
  out = *b;
  return true;
}

bool WorkerJsonReadUint64(pike::json::View obj, std::string_view key,
                          std::uint64_t& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) {
    return true;
  }
  const auto u = v.AsUint64();
  if (!u.has_value()) {
    return false;
  }
  out = *u;
  return true;
}

bool WorkerJsonReadOptUint64(pike::json::View obj, std::string_view key,
                             std::optional<std::uint64_t>& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) {
    return true;
  }
  if (v.IsNull()) {
    out.reset();
    return true;
  }
  const auto u = v.AsUint64();
  if (!u.has_value()) {
    return false;
  }
  out = u;
  return true;
}

bool ParseWorkerDiscoverPayload(std::string_view raw, WorkerDiscoverWire& out) {
  const auto doc = pike::json::ParseDoc(raw);
  if (!doc.has_value() || !doc->Root().IsObject()) {
    return false;
  }
  const pike::json::View root = doc->Root();
  return WorkerJsonReadString(root, "type", out.type) &&
         WorkerJsonReadUint64(root, "request_id", out.request_id) &&
         WorkerJsonReadString(root, "action", out.action) &&
         WorkerJsonReadString(root, "query", out.query) &&
         WorkerJsonReadOptUint64(root, "limit", out.limit) &&
         WorkerJsonReadOptString(root, "namespace_filter",
                                 out.namespace_filter) &&
         WorkerJsonReadString(root, "name", out.name);
}

bool ParseHostDiscoverResultWire(pike::json::View root,
                                 HostDiscoverResultWire& out) {
  return WorkerJsonReadString(root, "type", out.type) &&
         WorkerJsonReadUint64(root, "request_id", out.request_id) &&
         WorkerJsonReadBool(root, "ok", out.ok) &&
         WorkerJsonReadBool(root, "is_json", out.is_json) &&
         WorkerJsonReadString(root, "value", out.value);
}

bool ParseHostToolResultWire(pike::json::View root, HostToolResultWire& out) {
  return WorkerJsonReadString(root, "type", out.type) &&
         WorkerJsonReadUint64(root, "call_id", out.call_id) &&
         WorkerJsonReadBool(root, "ok", out.ok) &&
         WorkerJsonReadBool(root, "is_json", out.is_json) &&
         WorkerJsonReadString(root, "value", out.value);
}

bool ParseHostStartScriptWire(std::string_view raw, HostStartScriptWire& out) {
  const auto doc = pike::json::ParseDoc(raw);
  if (!doc.has_value() || !doc->Root().IsObject()) {
    return false;
  }
  const pike::json::View root = doc->Root();
  if (!WorkerJsonReadString(root, "type", out.type) ||
      !WorkerJsonReadString(root, "code", out.code) ||
      !WorkerJsonReadUint64(root, "timeout_ms", out.timeout_ms) ||
      !WorkerJsonReadUint64(root, "memory_limit_bytes",
                            out.memory_limit_bytes) ||
      !WorkerJsonReadUint64(root, "max_stack_bytes", out.max_stack_bytes) ||
      !WorkerJsonReadUint64(root, "max_output_chars", out.max_output_chars) ||
      !WorkerJsonReadUint64(root, "max_output_items", out.max_output_items) ||
      !WorkerJsonReadUint64(root, "max_tool_calls", out.max_tool_calls)) {
    return false;
  }
  if (const pike::json::View tools = root.Find("callable_tools")) {
    if (!tools.IsArray()) {
      return false;
    }
    out.callable_tools.clear();
    out.callable_tools.reserve(tools.Size());
    for (auto it = tools.ArrayIter(); it.Next();) {
      const pike::json::View elem = it.Value();
      if (!elem.IsObject()) {
        return false;
      }
      CallableToolEntryWire entry{};
      if (!WorkerJsonReadString(elem, "raw_name", entry.raw_name) ||
          !WorkerJsonReadString(elem, "js_name", entry.js_name) ||
          !WorkerJsonReadString(elem, "namespace_name", entry.namespace_name) ||
          !WorkerJsonReadString(elem, "description", entry.description) ||
          !WorkerJsonReadString(elem, "exposure", entry.exposure) ||
          !WorkerJsonReadBool(elem, "read_only", entry.read_only)) {
        return false;
      }
      out.callable_tools.push_back(std::move(entry));
    }
  }
  return true;
}

std::string WriteCallableToolsJson(
    const std::vector<CallableToolEntryWire>& tools) {
  pike::json::Writer w;
  w.BeginArray();
  for (const CallableToolEntryWire& tool : tools) {
    w.BeginObject();
    w.Field("raw_name", tool.raw_name);
    w.Field("js_name", tool.js_name);
    w.Field("namespace_name", tool.namespace_name);
    w.Field("description", tool.description);
    w.Field("exposure", tool.exposure);
    w.Field("read_only", tool.read_only);
    w.EndObject();
  }
  w.EndArray();
  return w.Finish();
}

void EmitCompleteFrame(const WorkerCompleteWire& msg) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", msg.type);
  w.Field("script_stop", msg.script_stop);
  w.StrArrayField("text_items", msg.text_items);
  w.BeginArray("console_entries");
  for (const ConsoleEntryWire& entry : msg.console_entries) {
    w.BeginObject();
    w.Field("level", entry.level);
    w.Field("text", entry.text);
    w.EndObject();
  }
  w.EndArray();
  w.OptField("return_value", msg.return_value);
  w.Field("exited_early", msg.exited_early);
  w.OptField("error_message", msg.error_message);
  w.OptField("error_stack", msg.error_stack);
  w.Field("output_truncated_in_worker", msg.output_truncated_in_worker);
  w.EndObject();
  std::string payload = w.Finish();
  if (payload.empty()) {
    return;
  }
  payload.push_back('\n');
  (void)WriteAll(STDOUT_FILENO, payload);
}

bool EmitOutputFrame(const WorkerOutputWire& msg) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", msg.type);
  w.Field("channel", msg.channel);
  w.Field("level", msg.level);
  w.Field("text", msg.text);
  w.Field("truncated", msg.truncated);
  w.EndObject();
  std::string payload = w.Finish();
  if (payload.empty()) {
    return true;
  }
  payload.push_back('\n');
  return WriteAll(STDOUT_FILENO, payload);
}

void PollStdinNonBlocking(WorkerState& state) {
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
    std::size_t end = nl;
    if (end > pos && state.stdin_buffer[end - 1U] == '\r') {
      --end;
    }
    const std::string_view line =
        std::string_view{state.stdin_buffer}.substr(pos, end - pos);
    pos = nl + 1U;
    if (line.empty()) {
      continue;
    }
    if (const auto doc = pike::json::ParseDoc(line);
        doc.has_value() && doc->Root().IsObject() &&
        doc->Root().GetString("type") ==
            std::optional<std::string_view>{"cancel"}) {
      state.cancelled = true;
      break;
    }
    state.pending_host_frames.emplace_back(line);
  }
  if (pos > 0U) {
    state.stdin_buffer.erase(0, pos);
  }
}

bool ShouldInterrupt(WorkerState& state) {
  if (state.exited_early || state.call_limit_exceeded || state.cancelled ||
      state.timed_out) {
    return true;
  }
  if (std::chrono::steady_clock::now() >= state.deadline) {
    state.timed_out = true;
    return true;
  }
  PollStdinNonBlocking(state);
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

JSValue ThrowUncatchableCancel(JSContext* ctx, WorkerState& state) {
  state.cancelled = true;
  JSValue err = JS_NewError(ctx);
  if (!JS_IsException(err)) {
    JS_SetUncatchableError(ctx, err);
    return JS_Throw(ctx, err);
  }
  return JS_EXCEPTION;
}

void NotifyOutputTruncatedOnce(WorkerState& state) {
  if (!state.output_truncated || state.output_truncated_notified) {
    return;
  }
  state.output_truncated_notified = true;
  (void)EmitOutputFrame(WorkerOutputWire{
      .type = "output",
      .channel = "truncated",
      .level = {},
      .text = {},
      .truncated = true,
  });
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
    const bool truncated_here = state->output_truncated;
    if (truncated_here) {
      state->output_truncated_notified = true;
    }
    if (!EmitOutputFrame(WorkerOutputWire{
            .type = "output",
            .channel = "text",
            .level = {},
            .text = std::move(piece),
            .truncated = truncated_here,
        })) {
      return ThrowUncatchableCancel(ctx, *state);
    }
  } else {
    NotifyOutputTruncatedOnce(*state);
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
    const bool truncated_here = state->output_truncated;
    if (truncated_here) {
      state->output_truncated_notified = true;
    }
    if (!EmitOutputFrame(WorkerOutputWire{
            .type = "output",
            .channel = "console",
            .level = level.Copy(),
            .text = std::move(piece),
            .truncated = truncated_here,
        })) {
      return ThrowUncatchableCancel(ctx, *state);
    }
  } else {
    NotifyOutputTruncatedOnce(*state);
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

JSValue NativeCallTool(JSContext* ctx, JSValueConst /*this_val*/, int argc,
                       JSValueConst* argv) {
  auto* state = static_cast<WorkerState*>(JS_GetContextOpaque(ctx));
  if (state == nullptr || argc < 2) {
    return JS_ThrowTypeError(ctx, "invalid nested tool call invocation");
  }
  if (state->tool_calls_started >= state->max_tool_calls) {
    state->call_limit_exceeded = true;
    JSValue err = JS_NewError(ctx);
    if (!JS_IsException(err)) {
      JS_SetUncatchableError(ctx, err);
      return JS_Throw(ctx, err);
    }
    return JS_EXCEPTION;
  }
  const JsCString name{ctx, argv[0]};
  const JsCString args_json{ctx, argv[1]};
  if (!name.Valid() || !args_json.Valid()) {
    return JS_EXCEPTION;
  }

  std::array<JSValue, 2> resolving_funcs{JS_UNDEFINED, JS_UNDEFINED};
  JSValue promise = JS_NewPromiseCapability(ctx, resolving_funcs.data());
  if (JS_IsException(promise)) {
    return JS_EXCEPTION;
  }
  JsVal resolve_fn{ctx, resolving_funcs[0]};
  JsVal reject_fn{ctx, resolving_funcs[1]};

  const std::uint64_t call_id = state->next_call_id++;
  ++state->tool_calls_started;

  WorkerToolCallWire wire{
      .type = "tool_call",
      .call_id = call_id,
      .name = name.Copy(),
      .arguments_json = args_json.Copy(),
  };
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", wire.type);
  w.Field("call_id", wire.call_id);
  w.Field("name", wire.name);
  w.Field("arguments_json", wire.arguments_json);
  w.EndObject();
  std::string payload = w.Finish();
  if (payload.empty()) {
    JS_FreeValue(ctx, promise);
    return JS_ThrowInternalError(ctx, "failed to serialize tool_call frame");
  }
  payload.push_back('\n');
  if (!WriteAll(STDOUT_FILENO, payload)) {
    state->cancelled = true;
    JS_FreeValue(ctx, promise);
    JSValue err = JS_NewError(ctx);
    if (!JS_IsException(err)) {
      JS_SetUncatchableError(ctx, err);
      return JS_Throw(ctx, err);
    }
    return JS_EXCEPTION;
  }

  state->pending_calls.emplace(call_id, PendingCallPromise{
                                            .resolve = std::move(resolve_fn),
                                            .reject = std::move(reject_fn),
                                        });
  return promise;
}

JSValue NativeDiscover(JSContext* ctx, JSValueConst /*this_val*/, int argc,
                       JSValueConst* argv) {
  auto* state = static_cast<WorkerState*>(JS_GetContextOpaque(ctx));
  if (state == nullptr || argc < 2) {
    return JS_ThrowTypeError(ctx, "invalid discovery invocation");
  }
  const JsCString action{ctx, argv[0]};
  const JsCString payload_json{ctx, argv[1]};
  if (!action.Valid() || !payload_json.Valid()) {
    return JS_EXCEPTION;
  }

  WorkerDiscoverWire wire{};
  if (!ParseWorkerDiscoverPayload(payload_json.View(), wire)) {
    return JS_ThrowTypeError(ctx, "invalid discovery arguments");
  }

  std::array<JSValue, 2> resolving_funcs{JS_UNDEFINED, JS_UNDEFINED};
  JSValue promise = JS_NewPromiseCapability(ctx, resolving_funcs.data());
  if (JS_IsException(promise)) {
    return JS_EXCEPTION;
  }
  JsVal resolve_fn{ctx, resolving_funcs[0]};
  JsVal reject_fn{ctx, resolving_funcs[1]};

  const std::uint64_t request_id = state->next_discover_id++;
  wire.type = "discover";
  wire.request_id = request_id;
  wire.action = action.Copy();

  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", wire.type);
  w.Field("request_id", wire.request_id);
  w.Field("action", wire.action);
  w.Field("query", wire.query);
  w.OptField("limit", wire.limit);
  w.OptField("namespace_filter", wire.namespace_filter);
  w.Field("name", wire.name);
  w.EndObject();
  std::string payload = w.Finish();
  if (payload.empty()) {
    JS_FreeValue(ctx, promise);
    return JS_ThrowInternalError(ctx, "failed to serialize discover frame");
  }
  payload.push_back('\n');
  if (!WriteAll(STDOUT_FILENO, payload)) {
    state->cancelled = true;
    JS_FreeValue(ctx, promise);
    JSValue err = JS_NewError(ctx);
    if (!JS_IsException(err)) {
      JS_SetUncatchableError(ctx, err);
      return JS_Throw(ctx, err);
    }
    return JS_EXCEPTION;
  }

  state->pending_discovers.emplace(request_id,
                                   PendingCallPromise{
                                       .resolve = std::move(resolve_fn),
                                       .reject = std::move(reject_fn),
                                   });
  return promise;
}

void SettlePendingPromise(JSContext* ctx, PendingCallPromise pending, bool ok,
                          bool is_json, const std::string& value,
                          const char* parse_filename) {
  if (ok) {
    if (is_json) {
      const JsVal parsed{
          ctx, JS_ParseJSON(ctx, value.c_str(), value.size(), parse_filename)};
      if (JS_IsException(parsed.Get())) {
        const JsVal exc{ctx, JS_GetException(ctx)};
        (void)exc;
        const JsVal err_obj{ctx, JS_NewError(ctx)};
        if (!JS_IsException(err_obj.Get())) {
          constexpr std::string_view kParseMsg =
              "Failed to parse structured JSON host response";
          (void)JS_SetPropertyStr(
              ctx, err_obj.Get(), "message",
              JS_NewStringLen(ctx, kParseMsg.data(), kParseMsg.size()));
        }
        JSValueConst arg = err_obj.Get();
        const JsVal ret{
            ctx, JS_Call(ctx, pending.reject.Get(), JS_UNDEFINED, 1, &arg)};
        (void)ret;
        return;
      }
      JSValueConst arg = parsed.Get();
      const JsVal ret{
          ctx, JS_Call(ctx, pending.resolve.Get(), JS_UNDEFINED, 1, &arg)};
      (void)ret;
      return;
    }
    const JsVal str_val{ctx, JS_NewStringLen(ctx, value.data(), value.size())};
    JSValueConst arg = str_val.Get();
    const JsVal ret{ctx,
                    JS_Call(ctx, pending.resolve.Get(), JS_UNDEFINED, 1, &arg)};
    (void)ret;
    return;
  }

  const JsVal err_obj{ctx, JS_NewError(ctx)};
  if (!JS_IsException(err_obj.Get())) {
    (void)JS_SetPropertyStr(ctx, err_obj.Get(), "message",
                            JS_NewStringLen(ctx, value.data(), value.size()));
  }
  JSValueConst arg = err_obj.Get();
  const JsVal ret{ctx,
                  JS_Call(ctx, pending.reject.Get(), JS_UNDEFINED, 1, &arg)};
  (void)ret;
}

void ProcessHostFrame(JSContext* ctx, WorkerState& state,
                      std::string_view line) {
  const auto doc = pike::json::ParseDoc(line);
  if (!doc.has_value() || !doc->Root().IsObject()) {
    return;
  }
  const pike::json::View root = doc->Root();
  IpcEnvelopeHeaderWire header{};
  if (!WorkerJsonReadString(root, "type", header.type)) {
    return;
  }
  if (header.type == "cancel") {
    state.cancelled = true;
    return;
  }
  if (header.type == "discover_result") {
    HostDiscoverResultWire msg{};
    if (!ParseHostDiscoverResultWire(root, msg)) {
      return;
    }
    const auto it = state.pending_discovers.find(msg.request_id);
    if (it == state.pending_discovers.end()) {
      return;
    }
    PendingCallPromise pending = std::move(it->second);
    state.pending_discovers.erase(it);
    SettlePendingPromise(ctx, std::move(pending), msg.ok, msg.is_json,
                         msg.value, "<discover-result>");
    return;
  }
  if (header.type != "tool_result") {
    return;
  }
  HostToolResultWire msg{};
  if (!ParseHostToolResultWire(root, msg)) {
    return;
  }
  const auto it = state.pending_calls.find(msg.call_id);
  if (it == state.pending_calls.end()) {
    return;
  }
  PendingCallPromise pending = std::move(it->second);
  state.pending_calls.erase(it);
  SettlePendingPromise(ctx, std::move(pending), msg.ok, msg.is_json, msg.value,
                       "<tool-result>");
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

struct ExtractedException {
  std::string message{};
  std::string stack{};
  bool is_oom{false};
};

bool LooksLikeOom(std::string_view message) noexcept {
  return message.find("out of memory") != std::string_view::npos ||
         message.find("Out of memory") != std::string_view::npos;
}

ExtractedException ExtractFatalException(JSContext* ctx, JSValueConst exc,
                                         std::uint64_t memory_limit_bytes) {
  ExtractedException out{};
  JSRuntime* rt = JS_GetRuntime(ctx);
  const bool is_null_exc = JS_IsNull(exc);
  const bool is_uncatchable = JS_IsUncatchableError(exc);

  bool near_memory_limit = false;
  if (rt != nullptr && memory_limit_bytes > 0U) {
    JSMemoryUsage usage{};
    JS_ComputeMemoryUsage(rt, &usage);
    const auto used = usage.malloc_size > 0
                          ? static_cast<std::uint64_t>(usage.malloc_size)
                          : 0U;
    near_memory_limit = (used * 10U >= memory_limit_bytes * 7U);
    // Temporarily lift the memory limit while formatting the fatal exception
    // so JS_ToCStringLen and stack extraction succeed even at 100% heap use.
    JS_SetMemoryLimit(rt, 0U);
  }

  ExtractErrorDetails(ctx, exc, out.message, out.stack);

  if (rt != nullptr && memory_limit_bytes > 0U) {
    JS_SetMemoryLimit(rt, static_cast<std::size_t>(memory_limit_bytes));
  }

  if (is_null_exc && near_memory_limit) {
    out.is_oom = true;
    out.message = "InternalError: out of memory";
  } else if (LooksLikeOom(out.message) &&
             (is_uncatchable ||
              out.message.find("InternalError") != std::string::npos ||
              near_memory_limit)) {
    out.is_oom = true;
  }
  return out;
}

// Compiles JS source to QuickJS bytecode in a temporary compile-only context
// so the actual execution context omits JS_AddIntrinsicEval completely.
std::optional<std::vector<std::uint8_t>> CompileToBytecode(
    JSRuntime* rt, std::string_view source, const char* filename,
    std::uint64_t memory_limit_bytes, ExtractedException& err) {
  UniqueJsContext compile_ctx{JS_NewContextRaw(rt)};
  if (!compile_ctx) {
    err.message = "failed to allocate QuickJS compiler context";
    return std::nullopt;
  }
  if (JS_AddIntrinsicBaseObjects(compile_ctx.get()) < 0 ||
      JS_AddIntrinsicEval(compile_ctx.get()) < 0 ||
      JS_AddIntrinsicBigInt(compile_ctx.get()) < 0) {
    err.message = "failed to initialize QuickJS compiler context";
    return std::nullopt;
  }
  JS_AddIntrinsicRegExpCompiler(compile_ctx.get());

  JsVal compiled{
      compile_ctx.get(),
      JS_Eval(compile_ctx.get(), source.data(), source.size(), filename,
              JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY)};
  if (JS_IsException(compiled.Get())) {
    const JsVal exc{compile_ctx.get(), JS_GetException(compile_ctx.get())};
    err =
        ExtractFatalException(compile_ctx.get(), exc.Get(), memory_limit_bytes);
    return std::nullopt;
  }

  std::size_t bc_len = 0U;
  std::uint8_t* raw_bc = JS_WriteObject(compile_ctx.get(), &bc_len,
                                        compiled.Get(), JS_WRITE_OBJ_BYTECODE);
  if (raw_bc == nullptr) {
    const JsVal exc{compile_ctx.get(), JS_GetException(compile_ctx.get())};
    err =
        ExtractFatalException(compile_ctx.get(), exc.Get(), memory_limit_bytes);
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
                    std::string stack = {}, bool is_oom = false) {
  reply.script_stop = std::string{ScriptStopName(
      (is_oom || LooksLikeOom(message)) ? ScriptStop::kMemoryLimit
                                        : ScriptStop::kScriptError)};
  reply.error_message = std::move(message);
  if (!stack.empty()) {
    reply.error_stack = std::move(stack);
  }
}

void PopulateCommonReply(WorkerCompleteWire& reply, const WorkerState& state) {
  reply.exited_early = state.exited_early;
  reply.output_truncated_in_worker = state.output_truncated;
}

bool ApplyInterruptStop(WorkerCompleteWire& reply, const WorkerState& state,
                        std::uint64_t timeout_ms) {
  if (state.exited_early) {
    reply.script_stop = std::string{ScriptStopName(ScriptStop::kCompleted)};
    return true;
  }
  if (state.call_limit_exceeded) {
    reply.script_stop =
        std::string{ScriptStopName(ScriptStop::kCallLimitExceeded)};
    reply.error_message = "Script exceeded maximum nested tool call limit (" +
                          std::to_string(state.max_tool_calls) + ")";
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
                                    std::string_view callable_tools_json,
                                    std::uint64_t memory_limit_bytes,
                                    WorkerCompleteWire& err_reply) {
  auto fail = [&](std::string_view prefix) -> std::optional<JsVal> {
    const JsVal exc{ctx, JS_GetException(ctx)};
    ExtractedException ex =
        ExtractFatalException(ctx, exc.Get(), memory_limit_bytes);
    if (ex.is_oom) {
      SetScriptError(err_reply, std::move(ex.message), std::move(ex.stack),
                     /*is_oom=*/true);
    } else {
      SetWorkerError(err_reply, std::string{prefix} + ex.message);
    }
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
  const JsVal call_tool_fn{
      ctx, JS_NewCFunction(ctx, NativeCallTool, "__callTool", 2)};
  const JsVal discover_fn{
      ctx, JS_NewCFunction(ctx, NativeDiscover, "__discover", 2)};
  const JsVal callable_json_val{ctx,
                                JS_NewStringLen(ctx, callable_tools_json.data(),
                                                callable_tools_json.size())};
  std::array<JSValueConst, 6> prelude_args{
      emit_text_fn.Get(), emit_console_fn.Get(), trigger_exit_fn.Get(),
      call_tool_fn.Get(), discover_fn.Get(),     callable_json_val.Get(),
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
  bool is_oom{false};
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
        ExtractedException ex =
            ExtractFatalException(job_ctx, exc.Get(), state.memory_limit_bytes);
        err.message = std::move(ex.message);
        if (!ex.stack.empty()) {
          err.stack = std::move(ex.stack);
        }
        err.is_oom = ex.is_oom;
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
      ExtractedException ex =
          ExtractFatalException(ctx, exc.Get(), state.memory_limit_bytes);
      SetScriptError(reply, std::move(ex.message), std::move(ex.stack),
                     ex.is_oom);
      return;
    }
    if (JS_IsString(formatted.Get())) {
      const JsCString ret_str{ctx, formatted.Get()};
      if (ret_str.Valid()) {
        std::string piece = ClampOutputChunk(state, ret_str.View());
        if (TryRecordOutput(state, piece)) {
          reply.return_value = std::move(piece);
        }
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
    ExtractedException ex =
        ExtractFatalException(ctx, reason.Get(), state.memory_limit_bytes);
    SetScriptError(reply, std::move(ex.message), std::move(ex.stack),
                   ex.is_oom);
    return;
  }
  if (job_err.message.has_value()) {
    SetScriptError(reply, *job_err.message, job_err.stack.value_or(""),
                   job_err.is_oom);
    return;
  }
  // Microtask queue drained with an unsettled root promise and zero pending
  // host calls -> immediate Stalled classification (ADR-0012).
  reply.script_stop = std::string{ScriptStopName(ScriptStop::kStalled)};
  reply.error_message =
      "Script stalled: top-level promise remained unsettled with no pending "
      "tool calls";
}

WorkerCompleteWire ExecuteScript(const HostStartScriptWire& start,
                                 std::string initial_stdin_buffer) {
  WorkerCompleteWire reply{};
  WorkerState state{};
  state.deadline = std::chrono::steady_clock::now() +
                   std::chrono::milliseconds{start.timeout_ms};
  state.memory_limit_bytes = start.memory_limit_bytes > 0U
                                 ? start.memory_limit_bytes
                                 : kDefaultMemoryLimitBytes;
  state.max_output_chars = start.max_output_chars > 0U
                               ? start.max_output_chars
                               : kDefaultWorkerMaxOutputChars;
  state.max_output_items = start.max_output_items > 0U
                               ? start.max_output_items
                               : kDefaultWorkerMaxOutputItems;
  state.max_tool_calls =
      start.max_tool_calls > 0U ? start.max_tool_calls : kDefaultMaxToolCalls;
  state.stdin_buffer = std::move(initial_stdin_buffer);
  state.stdin_nonblocking = SetStdinNonBlocking(true);

  std::string callable_tools_json =
      WriteCallableToolsJson(start.callable_tools);
  if (callable_tools_json.empty()) {
    SetWorkerError(reply, "failed to serialize callable tools for prelude");
    return reply;
  }

  UniqueJsRuntime rt{JS_NewRuntime()};
  if (!rt) {
    SetWorkerError(reply, "failed to create QuickJS runtime");
    return reply;
  }
  JS_SetMemoryLimit(rt.get(),
                    static_cast<std::size_t>(state.memory_limit_bytes));
  // ASan substantially inflates C stack frames inside QuickJS; keep generous
  // headroom under sanitize builds while preserving normal stack limits.
  const std::uint64_t req_stack = start.max_stack_bytes > 0U
                                      ? start.max_stack_bytes
                                      : kDefaultMaxStackBytes;
  std::size_t effective_stack_bytes =
      kAddressSanitizerActive
          ? std::max<std::size_t>(static_cast<std::size_t>(req_stack),
                                  std::size_t{2} * 1024U * 1024U)
          : static_cast<std::size_t>(req_stack);
  struct rlimit stack_lim{};
  if (::getrlimit(RLIMIT_STACK, &stack_lim) == 0 &&
      stack_lim.rlim_cur != RLIM_INFINITY && stack_lim.rlim_cur > 0U) {
    const auto safe_cap = static_cast<std::size_t>(stack_lim.rlim_cur / 2U);
    if (safe_cap >= std::size_t{64} * 1024U) {
      effective_stack_bytes = std::min(effective_stack_bytes, safe_cap);
    }
  }
  JS_SetMaxStackSize(rt.get(), effective_stack_bytes);
  JS_SetInterruptHandler(rt.get(), JsInterruptHandler, &state);

  // 1. Compile prelude and line-1-preserving wrapped user script to bytecode
  //    using temporary compiler contexts before instantiating the locked VM.
  ExtractedException compile_err{};
  const auto prelude_bc =
      CompileToBytecode(rt.get(), kPreludeSource, kPreludeFilename,
                        state.memory_limit_bytes, compile_err);
  if (!prelude_bc.has_value()) {
    if (compile_err.is_oom) {
      SetScriptError(reply, std::move(compile_err.message),
                     std::move(compile_err.stack), /*is_oom=*/true);
    } else {
      SetWorkerError(
          reply, "failed to compile codemode prelude: " + compile_err.message,
          std::move(compile_err.stack));
    }
    return reply;
  }

  // Place wrapper prefix on line 1 with no leading newline so 1-based line
  // numbers match the caller's script verbatim (ADR-0012).
  std::string wrapped_code;
  wrapped_code.reserve(start.code.size() + 40U);
  wrapped_code.append("(async () => {\"use strict\";");
  wrapped_code.append(start.code);
  wrapped_code.append("\n})");

  compile_err = {};
  const auto user_bc =
      CompileToBytecode(rt.get(), wrapped_code, kScriptFilename,
                        state.memory_limit_bytes, compile_err);
  if (!user_bc.has_value()) {
    SetScriptError(reply, std::move(compile_err.message),
                   std::move(compile_err.stack), compile_err.is_oom);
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
    // Ensure all pending promise resolve/reject handles are freed before
    // `exec_ctx` is destroyed (prevents QuickJS GC/ASan leaks on early exits).
    struct PendingCallsGuard {
      WorkerState& st;
      explicit PendingCallsGuard(WorkerState& state_ref) noexcept
          : st(state_ref) {}
      ~PendingCallsGuard() noexcept {
        st.pending_calls.clear();
        st.pending_discovers.clear();
      }
      PendingCallsGuard(const PendingCallsGuard&) = delete;
      PendingCallsGuard& operator=(const PendingCallsGuard&) = delete;
      PendingCallsGuard(PendingCallsGuard&&) = delete;
      PendingCallsGuard& operator=(PendingCallsGuard&&) = delete;
    };
    const PendingCallsGuard pending_guard{state};

    // 3. Load and execute locked prelude with private native host callbacks.
    const auto prelude_api =
        InstallPrelude(exec_ctx.get(), *prelude_bc, callable_tools_json,
                       state.memory_limit_bytes, reply);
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
      ExtractedException ex = ExtractFatalException(exec_ctx.get(), exc.Get(),
                                                    state.memory_limit_bytes);
      if (ex.is_oom) {
        SetScriptError(reply, std::move(ex.message), std::move(ex.stack),
                       /*is_oom=*/true);
      } else {
        SetWorkerError(reply, "failed to load script bytecode: " + ex.message);
      }
      return reply;
    }

    const JsVal user_fn{exec_ctx.get(),
                        JS_EvalFunction(exec_ctx.get(), user_obj.Release())};
    if (JS_IsException(user_fn.Get())) {
      const JsVal exc{exec_ctx.get(), JS_GetException(exec_ctx.get())};
      ExtractedException ex = ExtractFatalException(exec_ctx.get(), exc.Get(),
                                                    state.memory_limit_bytes);
      PopulateCommonReply(reply, state);
      SetScriptError(reply, std::move(ex.message), std::move(ex.stack),
                     ex.is_oom);
      return reply;
    }

    const JsVal root_promise{
        exec_ctx.get(),
        JS_Call(exec_ctx.get(), user_fn.Get(), JS_UNDEFINED, 0, nullptr)};
    if (JS_IsException(root_promise.Get())) {
      const JsVal exc{exec_ctx.get(), JS_GetException(exec_ctx.get())};
      ExtractedException ex = ExtractFatalException(exec_ctx.get(), exc.Get(),
                                                    state.memory_limit_bytes);
      PopulateCommonReply(reply, state);
      if (!ApplyInterruptStop(reply, state, start.timeout_ms)) {
        SetScriptError(reply, std::move(ex.message), std::move(ex.stack),
                       ex.is_oom);
      }
      return reply;
    }

    // 5. Event loop: drain microtasks, settle incoming host tool_result
    //    frames, and block on stdin only while awaiting pending host calls.
    JobDrainError job_err{};
    for (;;) {
      job_err = DrainMicrotasks(rt.get(), state);
      if (state.exited_early || state.call_limit_exceeded || state.cancelled ||
          state.timed_out) {
        break;
      }
      const JSPromiseStateEnum pstate =
          JS_PromiseState(exec_ctx.get(), root_promise.Get());
      if (pstate == JS_PROMISE_FULFILLED || pstate == JS_PROMISE_REJECTED) {
        break;
      }
      if (job_err.message.has_value()) {
        break;
      }
      if (!state.pending_host_frames.empty()) {
        while (!state.pending_host_frames.empty() && !state.cancelled) {
          std::string frame = std::move(state.pending_host_frames.front());
          state.pending_host_frames.pop_front();
          ProcessHostFrame(exec_ctx.get(), state, frame);
        }
        continue;
      }
      PollStdinNonBlocking(state);
      if (state.cancelled) {
        break;
      }
      if (!state.pending_host_frames.empty()) {
        continue;
      }
      if (state.pending_calls.empty() && state.pending_discovers.empty()) {
        break;
      }
      if (std::chrono::steady_clock::now() >= state.deadline) {
        state.timed_out = true;
        break;
      }
      state.stdin_nonblocking = !SetStdinNonBlocking(false);
      const auto next_line =
          ReadLineBlocking(state.stdin_buffer, kMaxIpcFrameBytes);
      state.stdin_nonblocking = SetStdinNonBlocking(true);
      if (!next_line.has_value()) {
        state.cancelled = true;
        break;
      }
      if (!next_line->empty()) {
        state.pending_host_frames.push_back(*next_line);
      }
    }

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
  if (!ParseHostStartScriptWire(*first_line, start) || start.type != "start") {
    WorkerCompleteWire err{};
    err.script_stop = std::string{ScriptStopName(ScriptStop::kWorkerFailed)};
    err.error_message = "codemode worker received invalid start frame";
    EmitCompleteFrame(err);
    return 2;
  }

  const WorkerCompleteWire reply =
      ExecuteScript(start, std::move(stdin_buffer));
  EmitCompleteFrame(reply);
  return 0;
}

}  // namespace pike::tools
