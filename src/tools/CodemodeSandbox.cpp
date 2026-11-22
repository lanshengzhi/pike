#include "pike/tools/CodemodeSandbox.hpp"

#include "ToolImageUtils.hpp"
#include "ToolSearchRanker.hpp"

#include <glaze/glaze.hpp>
#include <quickjs.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::tools {
namespace {

using pike::EventLoop;

constexpr const char* kScriptFilename = "codemode.js";
constexpr std::string_view kOptionsPrefix = "// @options:";
constexpr std::uint64_t kMaxTimeoutMs = 2'147'483'647ULL;
constexpr std::size_t kMaxStoreValueChars =
    std::size_t{256} * std::size_t{1024};
constexpr std::size_t kMaxStoreTotalChars =
    std::size_t{1024} * std::size_t{1024};
constexpr std::size_t kMaxOutputChars =
    std::size_t{16} * std::size_t{1024} * std::size_t{1024};
constexpr std::size_t kMaxOutputItems = 100'000u;

std::string_view TrimLeftSpaces(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
    s.remove_prefix(1);
  }
  return s;
}

std::string_view TrimWhitespace(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' ||
                        s.front() == '\r' || s.front() == '\n')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' ||
                        s.back() == '\r' || s.back() == '\n')) {
    s.remove_suffix(1);
  }
  return s;
}

void AppendJsonEscaped(std::string& out, std::string_view text) {
  out.push_back('"');
  for (const char raw : text) {
    const auto c = static_cast<unsigned char>(raw);
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\b':
        out += "\\b";
        break;
      case '\f':
        out += "\\f";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (c < 0x20) {
          static constexpr char kHex[] = "0123456789abcdef";
          char buf[6] = {'\\', 'u', '0', '0', kHex[c >> 4], kHex[c & 0xF]};
          out.append(buf, 6);
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  out.push_back('"');
}

std::string ModelInfoToJson(const pike::ai::ModelInfo& m) {
  std::string out = "{\"id\":";
  AppendJsonEscaped(out, m.id);
  out += ",\"name\":";
  AppendJsonEscaped(out, m.name.empty() ? m.id : m.name);
  out += ",\"provider\":";
  AppendJsonEscaped(out, m.provider);
  out += ",\"type\":";
  AppendJsonEscaped(out, pike::ai::ModelKindName(m.kind));
  out += ",\"contextWindow\":";
  out += std::to_string(m.context_window);
  out += ",\"maxTokens\":";
  out += std::to_string(m.max_output_tokens);
  out += ",\"input\":[";
  for (std::size_t i = 0; i < m.input_modalities.size(); ++i) {
    if (i > 0) out.push_back(',');
    AppendJsonEscaped(out, pike::ai::InputModalityName(m.input_modalities[i]));
  }
  out += "]}";
  return out;
}

enum class PendingKind : std::uint8_t {
  kTool = 0,
  kModelClassify,
  kModelGenerateImages,
};

struct PendingCall {
  PendingKind kind{PendingKind::kTool};
  std::string name{};
  std::string provider{};
  std::string model_id{};
  std::string arguments{};
  JSValue resolve{JS_UNDEFINED};
  JSValue reject{JS_UNDEFINED};
  CodemodeHostOperation operation{};
  CodemodeHostOutcome outcome{};
  bool done{false};
  bool settled{false};
  bool cancelled{false};
};

struct RunState : std::enable_shared_from_this<RunState> {
  EventLoop* loop{nullptr};
  CodemodeHostInvoker invoker{};
  std::vector<CodemodeToolDescriptor> tools{};
  std::optional<CodemodeModelBridge> models{};
  EventLoop::Deadline deadline{};
  std::chrono::milliseconds budget{0};
  bool timed_out{false};
  bool cancelled{false};
  bool exited{false};
  bool output_limit_exceeded{false};
  pike::OpId active_pump_group{0};
  std::size_t host_calls{0};
  std::size_t output_chars{0};
  std::size_t output_items{0};
  std::vector<CodemodeOutputItem> output{};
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

bool IsExitSentinel(JSContext* ctx, JSValueConst value) {
  if (!JS_IsObject(value)) {
    return false;
  }
  JSValue marker = JS_GetPropertyStr(ctx, value, "__pike_codemode_exit__");
  const bool is_exit = JS_IsBool(marker) && JS_ToBool(ctx, marker) == 1;
  JS_FreeValue(ctx, marker);
  return is_exit;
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
      outcome.error.message.empty()
          ? (!outcome.content.empty() ? outcome.content : "tool call failed")
          : ("Error[" + std::string{pike::ErrorCodeName(outcome.error.code)} +
             "]: " + outcome.error.message);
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

bool MatchesNamespaceQuery(const CodemodeToolDescriptor& tool,
                           std::string_view query) {
  if (tool.namespace_name.empty()) {
    return false;
  }
  const std::string qid = detail::ToCodemodeIdentifier(query);
  if (tool.namespace_name == query ||
      detail::ToCodemodeIdentifier(tool.namespace_name) == qid) {
    return true;
  }
  for (const std::string& alias : tool.namespace_aliases) {
    if (alias == query || detail::ToCodemodeIdentifier(alias) == qid) {
      return true;
    }
  }
  return false;
}

// Native host callback: __pike_host_call(name, argsJson) -> Promise
JSValue NativeHostCall(JSContext* ctx, JSValueConst /*this_val*/, int argc,
                       JSValueConst* argv) {
  auto* raw_state = static_cast<RunState*>(JS_GetContextOpaque(ctx));
  if (raw_state == nullptr) {
    return JS_ThrowInternalError(ctx, "codemode sandbox state is missing");
  }
  if (argc < 2 || !JS_IsString(argv[0])) {
    return MakeRejectedPromise(
        ctx, JS_NewString(ctx, "host tool call requires tool name and args"));
  }
  const std::string name = JsValueToString(ctx, argv[0]);
  std::string arguments = "{}";
  if (!JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) {
    if (JS_IsString(argv[1])) {
      arguments = JsValueToString(ctx, argv[1]);
    } else {
      JSValue encoded =
          JS_JSONStringify(ctx, argv[1], JS_UNDEFINED, JS_UNDEFINED);
      if (JS_IsException(encoded)) {
        const std::string text = TakeExceptionText(ctx);
        return MakeRejectedPromise(
            ctx, JS_NewStringLen(ctx, text.data(), text.size()));
      }
      if (JS_IsUndefined(encoded)) {
        JS_FreeValue(ctx, encoded);
        return MakeRejectedPromise(
            ctx,
            JS_NewString(ctx, "host tool arguments must be JSON-serializable"));
      }
      arguments = JsValueToString(ctx, encoded);
      JS_FreeValue(ctx, encoded);
    }
  }

  JSValue resolving[2] = {JS_UNDEFINED, JS_UNDEFINED};
  JSValue promise = JS_NewPromiseCapability(ctx, resolving);
  if (JS_IsException(promise)) {
    return promise;
  }
  auto call = std::make_shared<PendingCall>();
  call->kind = PendingKind::kTool;
  call->name = name;
  call->arguments = std::move(arguments);
  call->resolve = resolving[0];
  call->reject = resolving[1];
  raw_state->pending.push_back(call);
  ++raw_state->host_calls;
  return promise;
}

// Native host callback: __pike_emit_output(kind, payload, mimeType)
JSValue NativeEmitOutput(JSContext* ctx, JSValueConst /*this_val*/, int argc,
                         JSValueConst* argv) {
  auto* state = static_cast<RunState*>(JS_GetContextOpaque(ctx));
  if (state == nullptr) {
    return JS_ThrowInternalError(ctx, "codemode sandbox state is missing");
  }
  if (state->exited || state->output_limit_exceeded) {
    return JS_UNDEFINED;
  }
  if (argc < 2 || !JS_IsString(argv[0]) || !JS_IsString(argv[1])) {
    return JS_ThrowTypeError(ctx, "invalid output arguments");
  }
  const std::string kind = JsValueToString(ctx, argv[0]);
  std::string payload = JsValueToString(ctx, argv[1]);
  state->output_chars += payload.size();
  ++state->output_items;
  if (state->output_chars > kMaxOutputChars ||
      state->output_items > kMaxOutputItems) {
    state->output_limit_exceeded = true;
    return JS_ThrowRangeError(
        ctx,
        "script output exceeded the limit of 16777216 characters or 100000 "
        "text(), image(), and console calls. Print a summary instead, or write "
        "large data to a file with a tool.");
  }
  if (kind == "text") {
    state->output.push_back(CodemodeOutputItem{
        .kind = CodemodeOutputItem::Kind::kText,
        .text = std::move(payload),
    });
  } else if (kind == "console") {
    state->output.push_back(CodemodeOutputItem{
        .kind = CodemodeOutputItem::Kind::kConsole,
        .text = std::move(payload),
    });
  } else if (kind == "image") {
    std::string mime = argc >= 3 && JS_IsString(argv[2])
                           ? JsValueToString(ctx, argv[2])
                           : std::string{};
    state->output.push_back(CodemodeOutputItem{
        .kind = CodemodeOutputItem::Kind::kImage,
        .image_data = std::move(payload),
        .image_mime_type = std::move(mime),
    });
  }
  return JS_UNDEFINED;
}

// Native host callback: __pike_mark_exit()
JSValue NativeMarkExit(JSContext* ctx, JSValueConst /*this_val*/, int /*argc*/,
                       JSValueConst* /*argv*/) {
  auto* state = static_cast<RunState*>(JS_GetContextOpaque(ctx));
  if (state != nullptr) {
    state->exited = true;
  }
  return JS_UNDEFINED;
}

// Native host callback: __pike_search_tools(query, limit, namespaceOrNull) ->
// JSON array string
JSValue NativeSearchTools(JSContext* ctx, JSValueConst /*this_val*/, int argc,
                          JSValueConst* argv) {
  auto* state = static_cast<RunState*>(JS_GetContextOpaque(ctx));
  if (state == nullptr) {
    return JS_ThrowInternalError(ctx, "codemode sandbox state is missing");
  }
  if (argc < 1 || !JS_IsString(argv[0])) {
    return JS_ThrowTypeError(ctx, "searchTools() expects a query string");
  }
  const std::string query = JsValueToString(ctx, argv[0]);
  std::size_t limit = detail::kDefaultToolSearchLimit;
  if (argc >= 2 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) {
    double d = 0;
    if (JS_ToFloat64(ctx, &d, argv[1]) < 0 || !std::isfinite(d) ||
        std::trunc(d) != d || d <= 0.0) {
      return JS_ThrowTypeError(
          ctx, "searchTools() limit must be a positive integer");
    }
    constexpr double kMaxSearchLimit = 1000.0;
    limit = static_cast<std::size_t>(std::min(d, kMaxSearchLimit));
  }
  std::optional<std::string> ns_filter;
  if (argc >= 3 && !JS_IsUndefined(argv[2]) && !JS_IsNull(argv[2])) {
    if (!JS_IsString(argv[2])) {
      return JS_ThrowTypeError(ctx, "searchTools() namespace must be a string");
    }
    std::string ns = JsValueToString(ctx, argv[2]);
    if (!ns.empty()) {
      ns_filter = std::move(ns);
    }
  }

  std::vector<detail::ToolSearchDocument> docs;
  std::unordered_map<std::string, const CodemodeToolDescriptor*> by_name;
  for (const CodemodeToolDescriptor& tool : state->tools) {
    if (ns_filter.has_value() && !MatchesNamespaceQuery(tool, *ns_filter)) {
      continue;
    }
    docs.push_back(detail::CreateToolSearchDocument(
        tool.name, tool.description, tool.parameters_json, tool.namespace_name,
        tool.namespace_description, tool.namespace_instructions));
    by_name.emplace(tool.name, &tool);
  }
  const std::vector<detail::ToolSearchMatch> matches =
      detail::RankToolSearch(query, docs, limit);

  std::string json = "[";
  for (std::size_t i = 0; i < matches.size(); ++i) {
    if (i > 0) json.push_back(',');
    const CodemodeToolDescriptor* desc = by_name[matches[i].name];
    const std::string_view js_name = (desc != nullptr && !desc->js_name.empty())
                                         ? std::string_view{desc->js_name}
                                         : std::string_view{matches[i].name};
    const std::string_view decl =
        desc != nullptr
            ? (!desc->declaration.empty() ? std::string_view{desc->declaration}
                                          : std::string_view{desc->description})
            : std::string_view{};
    json += "{\"name\":";
    AppendJsonEscaped(json, js_name);
    json += ",\"description\":";
    AppendJsonEscaped(json, decl);
    json.push_back('}');
  }
  json.push_back(']');
  return JS_NewStringLen(ctx, json.data(), json.size());
}

// Native host callback: __pike_describe_tool(name) -> string or undefined
JSValue NativeDescribeTool(JSContext* ctx, JSValueConst /*this_val*/, int argc,
                           JSValueConst* argv) {
  auto* state = static_cast<RunState*>(JS_GetContextOpaque(ctx));
  if (state == nullptr) {
    return JS_ThrowInternalError(ctx, "codemode sandbox state is missing");
  }
  if (argc < 1 || !JS_IsString(argv[0])) {
    return JS_ThrowTypeError(ctx, "describeTool() expects a tool name");
  }
  const std::string name = JsValueToString(ctx, argv[0]);
  for (const CodemodeToolDescriptor& tool : state->tools) {
    if (tool.name == name || tool.js_name == name ||
        detail::ToCodemodeIdentifier(tool.name) == name) {
      const std::string& decl =
          !tool.declaration.empty() ? tool.declaration : tool.description;
      return JS_NewStringLen(ctx, decl.data(), decl.size());
    }
  }
  return JS_UNDEFINED;
}

// Native host callback: __pike_describe_namespace(name) -> JSON string or
// undefined
JSValue NativeDescribeNamespace(JSContext* ctx, JSValueConst /*this_val*/,
                                int argc, JSValueConst* argv) {
  auto* state = static_cast<RunState*>(JS_GetContextOpaque(ctx));
  if (state == nullptr) {
    return JS_ThrowInternalError(ctx, "codemode sandbox state is missing");
  }
  if (argc < 1 || !JS_IsString(argv[0])) {
    return JS_ThrowTypeError(ctx,
                             "describeNamespace() expects a namespace name");
  }
  const std::string name = JsValueToString(ctx, argv[0]);
  const CodemodeToolDescriptor* first = nullptr;
  std::vector<std::string> names;
  for (const CodemodeToolDescriptor& tool : state->tools) {
    if (!MatchesNamespaceQuery(tool, name)) {
      continue;
    }
    if (first == nullptr) {
      first = &tool;
    }
    names.push_back(tool.js_name.empty()
                        ? detail::ToCodemodeIdentifier(tool.name)
                        : tool.js_name);
  }
  if (first == nullptr) {
    return JS_UNDEFINED;
  }
  std::string json = "{\"name\":";
  AppendJsonEscaped(json, first->namespace_name);
  if (!first->namespace_description.empty()) {
    json += ",\"description\":";
    AppendJsonEscaped(json, first->namespace_description);
  }
  if (!first->namespace_instructions.empty()) {
    json += ",\"instructions\":";
    AppendJsonEscaped(json, first->namespace_instructions);
  }
  json += ",\"tools\":[";
  for (std::size_t i = 0; i < names.size(); ++i) {
    if (i > 0) json.push_back(',');
    AppendJsonEscaped(json, names[i]);
  }
  json += "]}";
  return JS_NewStringLen(ctx, json.data(), json.size());
}

// Native host callback: __pike_model_call(kind, provider, id, contextJson) ->
// Promise
JSValue NativeModelCall(JSContext* ctx, JSValueConst /*this_val*/, int argc,
                        JSValueConst* argv) {
  auto* state = static_cast<RunState*>(JS_GetContextOpaque(ctx));
  if (state == nullptr || !state->models.has_value()) {
    return MakeRejectedPromise(
        ctx, JS_NewString(ctx, "models bridge is not configured"));
  }
  if (argc < 4 || !JS_IsString(argv[0]) || !JS_IsString(argv[1]) ||
      !JS_IsString(argv[2]) || !JS_IsString(argv[3])) {
    return MakeRejectedPromise(
        ctx, JS_NewString(ctx, "invalid models.* host call arguments"));
  }
  const std::string kind = JsValueToString(ctx, argv[0]);
  const std::string provider = JsValueToString(ctx, argv[1]);
  const std::string model_id = JsValueToString(ctx, argv[2]);
  const std::string context_json = JsValueToString(ctx, argv[3]);

  JSValue resolving[2] = {JS_UNDEFINED, JS_UNDEFINED};
  JSValue promise = JS_NewPromiseCapability(ctx, resolving);
  if (JS_IsException(promise)) {
    return promise;
  }
  auto call = std::make_shared<PendingCall>();
  call->kind = (kind == "classify") ? PendingKind::kModelClassify
                                    : PendingKind::kModelGenerateImages;
  call->name = "models." + kind;
  call->provider = provider;
  call->model_id = model_id;
  call->arguments = context_json;
  call->resolve = resolving[0];
  call->reject = resolving[1];
  state->pending.push_back(call);
  ++state->host_calls;
  return promise;
}

constexpr const char* kPreludeJs = R"JS(
(function(toolsJson, storeJson, modelsJson, maxStoreVal, maxStoreTotal) {
  "use strict";
  const stringify = JSON.stringify;
  const parse = JSON.parse;
  const EXIT_SENTINEL = Object.freeze({ __pike_codemode_exit__: true });

  function formatVal(value) {
    if (typeof value === "string") return value;
    if (value instanceof Error) {
      const head = value.message ? value.name + ": " + value.message : String(value.name);
      return value.stack ? head + "\n" + value.stack : head;
    }
    if (typeof value === "number") return String(value);
    try {
      const j = stringify(value);
      return j === undefined ? String(value) : j;
    } catch {
      return String(value);
    }
  }

  // ---- tools & ALL_TOOLS ----
  const toolsMap = Object.create(null);
  const allTools = [];
  for (const entry of parse(toolsJson)) {
    const rawName = entry.name;
    const jsName = entry.jsName || rawName;
    const fn = (args) => {
      if (args === undefined) return __pike_host_call(rawName, "{}");
      let json;
      try {
        json = stringify(args);
      } catch (err) {
        return Promise.reject(err);
      }
      if (json === undefined) {
        return Promise.reject(new TypeError("host tool arguments must be JSON-serializable"));
      }
      return __pike_host_call(rawName, json);
    };
    if (!(jsName in toolsMap)) {
      toolsMap[jsName] = fn;
      allTools.push(Object.freeze({ name: jsName, description: entry.description || "" }));
    }
    if (!(rawName in toolsMap)) {
      toolsMap[rawName] = fn;
    }
  }
  toolsMap.call = (name, args) => {
    if (typeof name !== "string") {
      return Promise.reject(new TypeError("tools.call expects a tool name and argument object"));
    }
    let json = "{}";
    if (args !== undefined) {
      try {
        json = stringify(args);
      } catch (err) {
        return Promise.reject(err);
      }
      if (json === undefined) {
        return Promise.reject(new TypeError("host tool arguments must be JSON-serializable"));
      }
    }
    return __pike_host_call(name, json);
  };
  Object.freeze(toolsMap);
  Object.freeze(allTools);

  const comparable = (name) => name.toLowerCase().replace(/[^a-z0-9]/g, "");
  const toolNames = allTools.map((t) => t.name);
  const toolsProxy = new Proxy(toolsMap, {
    get(target, prop, receiver) {
      if (typeof prop !== "string" || prop in target || prop in Object.prototype || prop === "then" || prop === "toJSON") {
        return Reflect.get(target, prop, receiver);
      }
      const wanted = comparable(prop);
      const exact = toolNames.filter((n) => comparable(n) === wanted);
      const close = exact.length > 0 ? exact : toolNames.filter((n) => wanted && (comparable(n).includes(wanted) || wanted.includes(comparable(n))));
      let message = "tools." + prop + " does not exist.";
      if (close.length > 0) message += " Did you mean " + close.slice(0, 5).map((n) => "tools." + n).join(", ") + "?";
      else if (toolNames.length <= 20) message += " Available: " + toolNames.join(", ") + ".";
      message += " ALL_TOOLS lists every tool; searchTools(query) finds tools by topic.";
      throw new TypeError(message);
    },
  });

  // ---- discovery helpers ----
  async function searchTools(query, options) {
    if (typeof query !== "string") throw new TypeError("searchTools() expects a query string");
    const limit = options && options.limit !== undefined ? options.limit : undefined;
    const ns = options && options.namespace !== undefined ? options.namespace : undefined;
    const raw = __pike_search_tools(query, limit, ns);
    return parse(raw);
  }
  async function describeTool(name) {
    if (typeof name !== "string") throw new TypeError("describeTool() expects a tool name");
    return __pike_describe_tool(name);
  }
  async function describeNamespace(name) {
    if (typeof name !== "string") throw new TypeError("describeNamespace() expects a namespace name");
    const raw = __pike_describe_namespace(name);
    return raw === undefined ? undefined : parse(raw);
  }

  // ---- store() / load() ----
  const stored = new Map();
  const initialStore = parse(storeJson || "{}");
  let storedChars = 0;
  for (const [k, v] of Object.entries(initialStore)) {
    const j = stringify(v);
    if (j !== undefined) {
      stored.set(k, j);
      storedChars += k.length + j.length;
    }
  }
  const writes = new Map();
  const STORE_HINT = "store() is for small state such as IDs or summaries. Show images with image(), keep large data in variables, or write it to a file with a tool.";
  function store(key, value) {
    if (typeof key !== "string") throw new TypeError("store() key must be a string");
    const previous = stored.has(key) ? key.length + stored.get(key).length : 0;
    if (value === undefined) {
      stored.delete(key);
      storedChars -= previous;
      writes.set(key, undefined);
      return;
    }
    let json;
    try {
      json = stringify(value);
    } catch (err) {
      throw new TypeError("store(" + stringify(key) + ") value is not JSON-serializable: " + formatVal(err));
    }
    if (json === undefined) {
      throw new TypeError("store(" + stringify(key) + ") value is not JSON-serializable");
    }
    if (json.length > maxStoreVal) {
      throw new RangeError("store(" + stringify(key) + ") value has " + json.length + " characters of JSON, more than the limit of " + maxStoreVal + ". " + STORE_HINT);
    }
    const next = storedChars - previous + key.length + json.length;
    if (next > maxStoreTotal) {
      throw new RangeError("store is full: stored values would exceed " + maxStoreTotal + " characters of JSON. Delete keys with store(key, undefined). " + STORE_HINT);
    }
    stored.set(key, json);
    storedChars = next;
    writes.set(key, json);
  }
  function load(key) {
    if (typeof key !== "string") throw new TypeError("load() key must be a string");
    const json = stored.get(key);
    return json === undefined ? undefined : parse(json);
  }
  globalThis.__pike_get_store_writes = () => {
    const setEntries = [];
    const deleted = [];
    for (const [k, j] of writes) {
      if (j === undefined) deleted.push(k);
      else setEntries.push([k, j]);
    }
    return stringify({ set: setEntries, del: deleted });
  };

  // ---- output helpers: text(), image(), console, exit() ----
  function text(value) {
    let rendered;
    if (value === undefined || value === null || (typeof value !== "object" && typeof value !== "function")) {
      rendered = String(value);
    } else {
      const j = stringify(value);
      rendered = j === undefined ? String(value) : j;
    }
    __pike_emit_output("text", rendered);
  }

  const IMAGE_EXPECTS = 'image expects a non-empty image URL string, an object with image_url, or an image block { type: "image", data, mimeType }';
  const IMAGE_SIGS = [
    ["image/png", /^iVBORw0KGg/],
    ["image/jpeg", /^[/]9j[/](?!9)/],
    ["image/gif", /^R0lGOD[dl]h/],
    ["image/webp", /^UklG.{8}RUJQ/],
  ];
  function extractImageUrl(value) {
    if (typeof value === "string") return value;
    if (typeof value !== "object" || value === null || Array.isArray(value)) throw new TypeError(IMAGE_EXPECTS);
    if (value.image_url !== undefined) {
      if (typeof value.image_url !== "string") throw new TypeError(IMAGE_EXPECTS);
      return value.image_url;
    }
    if (typeof value.type !== "string") throw new TypeError(IMAGE_EXPECTS);
    if (value.type !== "image") throw new TypeError('image only accepts image blocks, got "' + value.type + '"');
    if (typeof value.data !== "string" || value.data === "") throw new TypeError("image expected image block data");
    if (value.data.toLowerCase().startsWith("data:")) return value.data;
    return "data:;base64," + value.data;
  }
  function image(value) {
    const url = extractImageUrl(value);
    if (url === "") throw new TypeError(IMAGE_EXPECTS);
    const colon = url.indexOf(":");
    const scheme = colon === -1 ? "" : url.slice(0, colon).toLowerCase();
    if (scheme === "http" || scheme === "https") {
      throw new TypeError("remote image URLs are not supported in tool outputs. Pass a base64 data URI instead");
    }
    const comma = url.indexOf(",");
    const header = comma === -1 ? [] : url.slice(colon + 1, comma).split(";");
    if (scheme !== "data" || comma === -1 || header.slice(1).every((p) => p.toLowerCase() !== "base64")) {
      throw new TypeError("invalid image output. Pass a base64 data URI instead");
    }
    const data = url.slice(comma + 1).replace(/\s+/g, "");
    if (data.length === 0 || data.length % 4 !== 0 || !/^[A-Za-z0-9+/]+={0,2}$/.test(data)) {
      throw new TypeError("invalid image output. The image data is not valid base64 (truncated or corrupted?)");
    }
    const head = data.slice(0, 16);
    const sig = IMAGE_SIGS.find(([, re]) => re.test(head));
    if (!sig) {
      throw new TypeError("invalid image output. The image data is not a PNG, JPEG, GIF, or WebP image");
    }
    __pike_emit_output("image", data, sig[0]);
  }

  function exit() {
    __pike_mark_exit();
    throw EXIT_SENTINEL;
  }

  const consoleObj = {};
  for (const level of ["log", "info", "warn", "error", "debug"]) {
    consoleObj[level] = (...args) => {
      __pike_emit_output("console", args.map(formatVal).join(" "));
    };
  }
  Object.freeze(consoleObj);

  Object.defineProperty(globalThis, "tools", { value: toolsProxy, enumerable: true });
  Object.defineProperty(globalThis, "ALL_TOOLS", { value: allTools, enumerable: true });
  Object.defineProperty(globalThis, "searchTools", { value: searchTools, enumerable: true });
  Object.defineProperty(globalThis, "describeTool", { value: describeTool, enumerable: true });
  Object.defineProperty(globalThis, "describeNamespace", { value: describeNamespace, enumerable: true });
  Object.defineProperty(globalThis, "store", { value: store, enumerable: true });
  Object.defineProperty(globalThis, "load", { value: load, enumerable: true });
  Object.defineProperty(globalThis, "text", { value: text, enumerable: true });
  Object.defineProperty(globalThis, "image", { value: image, enumerable: true });
  Object.defineProperty(globalThis, "exit", { value: exit, enumerable: true });
  Object.defineProperty(globalThis, "console", { value: consoleObj, enumerable: true });

  // ---- optional models.* ----
  if (modelsJson) {
    const catalog = parse(modelsJson);
    const validTypes = new Set(["chat", "image", "classifier"]);
    const checkType = (type) => {
      if (typeof type !== "string" || !validTypes.has(type)) {
        throw new Error('Unknown model type ' + stringify(type) + '. Use "chat", "image", or "classifier".');
      }
    };
    const filterModels = (type, provider) => {
      checkType(type);
      if (provider !== undefined && provider !== null && typeof provider !== "string") {
        throw new TypeError("provider must be a string");
      }
      return catalog.filter((m) => m.type === type && (!provider || m.provider === provider)).map((m) => ({ ...m }));
    };
    const modelsObj = Object.freeze({
      getModelsOfType: async (type, provider) => filterModels(type, provider),
      getAvailableOfType: async (type, provider) => filterModels(type, provider),
      getModelOfType: async (type, provider, id) => {
        checkType(type);
        const found = catalog.find((m) => m.type === type && m.provider === provider && m.id === id);
        return found ? { ...found } : undefined;
      },
      classify: async (model, context) => {
        if (!model || typeof model.provider !== "string" || typeof model.id !== "string") {
          throw new TypeError("models.classify() expects a classifier model as its first argument");
        }
        if (!context || typeof context !== "object" || Array.isArray(context) || typeof context.state !== "object" || context.state === null || typeof context.questions !== "object" || context.questions === null) {
          throw new TypeError("models.classify() expects a context object with state and questions");
        }
        return __pike_model_call("classify", model.provider, model.id, stringify(context));
      },
      generateImages: async (model, context) => {
        if (!model || typeof model.provider !== "string" || typeof model.id !== "string") {
          throw new TypeError("models.generateImages() expects an image model as its first argument");
        }
        if (!context || typeof context !== "object" || !Array.isArray(context.input) || context.input.length === 0) {
          throw new TypeError("models.generateImages() expects context.input to be a non-empty array of blocks");
        }
        return __pike_model_call("generateImages", model.provider, model.id, stringify(context));
      },
    });
    Object.defineProperty(globalThis, "models", { value: modelsObj, enumerable: true });
  }
})
)JS";

std::string BuildToolsJson(const std::vector<CodemodeToolDescriptor>& tools) {
  std::string json = "[";
  for (std::size_t i = 0; i < tools.size(); ++i) {
    if (i > 0) json.push_back(',');
    const auto& t = tools[i];
    const std::string js_name =
        t.js_name.empty() ? detail::ToCodemodeIdentifier(t.name) : t.js_name;
    const std::string& desc =
        !t.declaration.empty() ? t.declaration : t.description;
    json += "{\"name\":";
    AppendJsonEscaped(json, t.name);
    json += ",\"jsName\":";
    AppendJsonEscaped(json, js_name);
    json += ",\"description\":";
    AppendJsonEscaped(json, desc);
    json.push_back('}');
  }
  json.push_back(']');
  return json;
}

std::string BuildModelsJson(const CodemodeModelBridge& bridge) {
  std::string json = "[";
  for (std::size_t i = 0; i < bridge.models.size(); ++i) {
    if (i > 0) json.push_back(',');
    json += ModelInfoToJson(bridge.models[i]);
  }
  json.push_back(']');
  return json;
}

pike::Status InstallSandboxPrelude(JSContext* ctx, const RunState& state,
                                   const std::string& initial_store_json) {
  JSValue global = JS_GetGlobalObject(ctx);
  if (JS_IsException(global)) {
    return CurrentExceptionStatus(ctx, "creating the guest global object",
                                  false);
  }
  const auto define_fn = [ctx, global](const char* name, JSCFunction* fn,
                                       int length) {
    JSValue callable = JS_NewCFunction(ctx, fn, name, length);
    if (JS_IsException(callable)) {
      return false;
    }
    if (JS_SetPropertyStr(ctx, global, name, callable) < 0) {
      JS_FreeValue(ctx, callable);
      return false;
    }
    return true;
  };
  const bool native_ok =
      define_fn("__pike_host_call", NativeHostCall, 2) &&
      define_fn("__pike_emit_output", NativeEmitOutput, 3) &&
      define_fn("__pike_mark_exit", NativeMarkExit, 0) &&
      define_fn("__pike_search_tools", NativeSearchTools, 3) &&
      define_fn("__pike_describe_tool", NativeDescribeTool, 1) &&
      define_fn("__pike_describe_namespace", NativeDescribeNamespace, 1) &&
      define_fn("__pike_model_call", NativeModelCall, 4);
  JS_FreeValue(ctx, global);
  if (!native_ok) {
    return CurrentExceptionStatus(ctx, "registering native host bindings",
                                  false);
  }

  JSValue init_fn = JS_Eval(ctx, kPreludeJs, std::strlen(kPreludeJs),
                            "codemode-prelude.js", JS_EVAL_TYPE_GLOBAL);
  if (JS_IsException(init_fn)) {
    return CurrentExceptionStatus(ctx, "evaluating sandbox prelude", false);
  }

  const std::string tools_json = BuildToolsJson(state.tools);
  const std::string& store_json =
      initial_store_json.empty() ? std::string{"{}"} : initial_store_json;
  const std::string models_json =
      state.models.has_value() ? BuildModelsJson(*state.models) : std::string{};

  JSValue args[5];
  args[0] = JS_NewStringLen(ctx, tools_json.data(), tools_json.size());
  args[1] = JS_NewStringLen(ctx, store_json.data(), store_json.size());
  args[2] = state.models.has_value()
                ? JS_NewStringLen(ctx, models_json.data(), models_json.size())
                : JS_UNDEFINED;
  args[3] = JS_NewInt64(ctx, static_cast<std::int64_t>(kMaxStoreValueChars));
  args[4] = JS_NewInt64(ctx, static_cast<std::int64_t>(kMaxStoreTotalChars));

  JSValue res = JS_Call(ctx, init_fn, JS_UNDEFINED, 5, args);
  for (JSValue& a : args) {
    JS_FreeValue(ctx, a);
  }
  JS_FreeValue(ctx, init_fn);
  if (JS_IsException(res)) {
    return CurrentExceptionStatus(ctx, "initializing sandbox prelude", false);
  }
  JS_FreeValue(ctx, res);
  return pike::Ok();
}

CodemodeStoreWrites ReadStoreWrites(JSContext* ctx) {
  CodemodeStoreWrites out;
  JSValue global = JS_GetGlobalObject(ctx);
  if (JS_IsException(global)) {
    ClearPendingException(ctx);
    return out;
  }
  JSValue fn = JS_GetPropertyStr(ctx, global, "__pike_get_store_writes");
  JS_FreeValue(ctx, global);
  if (!JS_IsFunction(ctx, fn)) {
    JS_FreeValue(ctx, fn);
    return out;
  }
  JSValue raw = JS_Call(ctx, fn, JS_UNDEFINED, 0, nullptr);
  JS_FreeValue(ctx, fn);
  if (JS_IsException(raw)) {
    ClearPendingException(ctx);
    return out;
  }
  const std::string json = JsValueToString(ctx, raw);
  JS_FreeValue(ctx, raw);

  glz::generic doc{};
  if (glz::read<glz::opts{.error_on_unknown_keys = false}>(doc, json) ||
      !doc.is_object()) {
    return out;
  }
  const auto& obj = doc.get_object();
  if (const auto it = obj.find("set");
      it != obj.end() && it->second.is_array()) {
    for (const glz::generic& pair : it->second.get_array()) {
      if (pair.is_array() && pair.get_array().size() == 2 &&
          pair.get_array()[0].is_string() && pair.get_array()[1].is_string()) {
        out.set_json.emplace_back(pair.get_array()[0].get_string(),
                                  pair.get_array()[1].get_string());
      }
    }
  }
  if (const auto it = obj.find("del");
      it != obj.end() && it->second.is_array()) {
    for (const glz::generic& k : it->second.get_array()) {
      if (k.is_string()) {
        out.deleted_keys.push_back(k.get_string());
      }
    }
  }
  return out;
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

struct JsEvaluationGuard {
  JsEvaluationGuard(JSContext* ctx_in, JSValue* evaluation_in,
                    std::shared_ptr<RunState> state_in)
      : ctx(ctx_in), evaluation(evaluation_in), state(std::move(state_in)) {}
  JsEvaluationGuard(const JsEvaluationGuard&) = delete;
  JsEvaluationGuard& operator=(const JsEvaluationGuard&) = delete;
  JsEvaluationGuard(JsEvaluationGuard&&) = delete;
  JsEvaluationGuard& operator=(JsEvaluationGuard&&) = delete;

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
  const bool resolve_structured = call.outcome.has_structured_json;
  const bool is_resolve = resolve_structured || call.outcome.success;
  JSValue value = JS_UNDEFINED;
  if (resolve_structured) {
    value = JS_ParseJSON(ctx, call.outcome.structured_json.c_str(),
                         call.outcome.structured_json.size(), "<tool-result>");
    if (JS_IsException(value)) {
      ClearPendingException(ctx);
      value = JS_NewStringLen(ctx, call.outcome.content.data(),
                              call.outcome.content.size());
    }
  } else if (call.outcome.success) {
    value = JS_NewStringLen(ctx, call.outcome.content.data(),
                            call.outcome.content.size());
  } else {
    value = MakeHostError(ctx, call.outcome);
  }
  if (JS_IsException(value)) {
    return CurrentExceptionStatus(ctx, "building a host tool result", false);
  }

  const JSValue settle_fn = is_resolve ? call.resolve : call.reject;
  JSValue ignored = JS_Call(ctx, settle_fn, JS_UNDEFINED, 1, &value);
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

void DispatchPendingCall(RunState& state, PendingCall& call,
                         CodemodeHostCallback complete) {
  if (call.kind == PendingKind::kModelClassify) {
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

  if (call.kind == PendingKind::kModelGenerateImages) {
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

void CancelPendingCalls(std::vector<std::shared_ptr<PendingCall>>& pending) {
  for (const std::shared_ptr<PendingCall>& call : pending) {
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
    return CancelledStatus();
  }
  if (!pumped.has_value()) {
    CancelPendingCalls(state->pending);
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

pike::Result<std::pair<std::string, bool>> SerializeCompletion(
    JSContext* ctx, JSValueConst value) {
  if (JS_IsUndefined(value)) {
    return std::pair<std::string, bool>{std::string{}, false};
  }
  if (JS_IsString(value)) {
    return std::pair<std::string, bool>{JsValueToString(ctx, value), true};
  }
  JSValue json = JS_JSONStringify(ctx, value, JS_UNDEFINED, JS_UNDEFINED);
  if (JS_IsException(json)) {
    ClearPendingException(ctx);
    return std::pair<std::string, bool>{JsValueToString(ctx, value), true};
  }
  if (JS_IsUndefined(json)) {
    JS_FreeValue(ctx, json);
    return std::pair<std::string, bool>{JsValueToString(ctx, value), true};
  }
  std::string text = JsValueToString(ctx, json);
  JS_FreeValue(ctx, json);
  return std::pair<std::string, bool>{std::move(text), true};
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

pike::Result<ParsedCodemodeSource> ParseCodemodeSource(
    std::string_view raw_source) {
  if (TrimWhitespace(raw_source).empty()) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        R"(Expected JavaScript source text (non-empty). Provide JS only, optionally with a first line `// @options: {"max_output_tokens": 1000}`.)");
  }

  // Check for misplaced `// @options:` on lines after line 1.
  std::size_t line_index = 0;
  std::size_t pos = 0;
  while (pos <= raw_source.size()) {
    const std::size_t nl = raw_source.find('\n', pos);
    const std::string_view line = nl == std::string_view::npos
                                      ? raw_source.substr(pos)
                                      : raw_source.substr(pos, nl - pos);
    if (line_index > 0 && TrimLeftSpaces(line).starts_with(kOptionsPrefix)) {
      return pike::Fail(
          pike::ErrorCode::kToolValidationFailed,
          "The // @options: line must be the first line of the input; found "
          "one on line " +
              std::to_string(line_index + 1));
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
    ++line_index;
  }

  const std::size_t first_nl = raw_source.find('\n');
  std::string_view first_line = first_nl == std::string_view::npos
                                    ? raw_source
                                    : raw_source.substr(0, first_nl);
  if (!first_line.empty() && first_line.back() == '\r') {
    first_line.remove_suffix(1);
  }
  const std::string_view trimmed_first = TrimLeftSpaces(first_line);
  if (!trimmed_first.starts_with(kOptionsPrefix)) {
    return ParsedCodemodeSource{.code = std::string{raw_source}, .options = {}};
  }

  const std::string_view body = first_nl == std::string_view::npos
                                    ? std::string_view{}
                                    : raw_source.substr(first_nl);
  if (TrimWhitespace(body).empty()) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        "The @options line must be followed by JavaScript source on subsequent "
        "lines");
  }

  const std::string_view directive =
      TrimWhitespace(trimmed_first.substr(kOptionsPrefix.size()));
  if (directive.empty()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "@options must be a JSON object with supported fields "
                      "`max_output_tokens` and `timeout_ms`");
  }
  glz::generic parsed{};
  if (const auto ec = glz::read<glz::opts{.error_on_unknown_keys = false}>(
          parsed, directive);
      ec) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        "@options must be valid JSON with supported fields `max_output_tokens` "
        "and `timeout_ms`: " +
            glz::format_error(ec, directive));
  }
  if (!parsed.is_object()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "@options must be a JSON object with supported fields "
                      "`max_output_tokens` and `timeout_ms`");
  }

  CodemodeSourceOptions opts;
  for (const auto& [key, val] : parsed.get_object()) {
    if (key == "max_output_tokens") {
      if (!val.is_number()) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "@options field `max_output_tokens` must be a "
                          "non-negative safe integer");
      }
      const double d = val.get_number();
      if (!std::isfinite(d) || std::trunc(d) != d || d < 0.0 ||
          d > 9007199254740991.0) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "@options field `max_output_tokens` must be a "
                          "non-negative safe integer");
      }
      opts.max_output_tokens = static_cast<std::size_t>(d);
    } else if (key == "timeout_ms") {
      if (!val.is_number()) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "@options field `timeout_ms` must be a positive "
                          "integer up to 2147483647");
      }
      const double d = val.get_number();
      if (!std::isfinite(d) || std::trunc(d) != d || d <= 0.0 ||
          d > static_cast<double>(kMaxTimeoutMs)) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "@options field `timeout_ms` must be a positive "
                          "integer up to 2147483647");
      }
      opts.timeout_ms = static_cast<std::uint64_t>(d);
    } else {
      return pike::Fail(
          pike::ErrorCode::kToolValidationFailed,
          "@options only supports `max_output_tokens` and `timeout_ms`; got `" +
              key + "`");
    }
  }

  return ParsedCodemodeSource{.code = std::string{body}, .options = opts};
}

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

  pike::Result<CodemodeResult> Run(const CodemodeRunInput& input) {
    const std::chrono::milliseconds budget =
        input.timeout.count() > 0 ? input.timeout
                                  : (config.wall_clock_timeout.count() > 0
                                         ? config.wall_clock_timeout
                                         : std::chrono::milliseconds{30000});

    auto state = std::make_shared<RunState>();
    state->loop = &loop;
    state->invoker = config.host_invoker;
    state->tools = input.tools.empty() ? DefaultToolDescriptors() : input.tools;
    state->models = input.models;
    state->budget = budget;
    state->deadline = EventLoop::Now() + budget;
    active_run = state;
    struct ClearActive {
      explicit ClearActive(std::weak_ptr<RunState>& s) : slot(s) {}
      ~ClearActive() { slot.reset(); }
      ClearActive(const ClearActive&) = delete;
      ClearActive& operator=(const ClearActive&) = delete;
      ClearActive(ClearActive&&) = delete;
      ClearActive& operator=(ClearActive&&) = delete;
      std::weak_ptr<RunState>& slot;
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

    PIKE_TRY(InstallSandboxPrelude(ctx, *state, input.initial_store_json));

    const std::string source{input.script};
    JSValue evaluation = JS_UNDEFINED;
    JsEvaluationGuard guard{ctx, &evaluation, state};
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
    bool exited_via_exit_fn = false;

    for (;;) {
      PIKE_TRY(PumpUntilSettled(quickjs.runtime, ctx, state, evaluation));

      const JSPromiseStateEnum promise_state = JS_PromiseState(ctx, evaluation);
      if (promise_state == JS_PROMISE_REJECTED) {
        JSValue reason = JS_PromiseResult(ctx, evaluation);
        if (IsExitSentinel(ctx, reason)) {
          JS_FreeValue(ctx, reason);
          JS_FreeValue(ctx, evaluation);
          evaluation = JS_UNDEFINED;
          exited_via_exit_fn = true;
          break;
        }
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

    std::string value_str;
    bool has_value = false;
    if (!exited_via_exit_fn) {
      auto serialized = SerializeCompletion(ctx, completion);
      JS_FreeValue(ctx, completion);
      if (!serialized.has_value()) {
        return std::unexpected(serialized.error());
      }
      value_str = std::move(serialized->first);
      has_value = serialized->second;
    } else if (!JS_IsUndefined(completion)) {
      JS_FreeValue(ctx, completion);
    }

    CodemodeStoreWrites writes = ReadStoreWrites(ctx);
    return CodemodeResult{
        .value = std::move(value_str),
        .has_value = has_value,
        .output = std::move(state->output),
        .store_writes = std::move(writes),
        .host_calls = state->host_calls,
    };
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
    const CodemodeRunInput& input) {
  return impl_->Run(input);
}

pike::Result<CodemodeResult> CodemodeSandbox::Run(
    std::string_view script, std::chrono::milliseconds timeout) {
  return impl_->Run(CodemodeRunInput{.script = script, .timeout = timeout});
}

bool CodemodeSandbox::CancelActive() { return impl_->CancelActive(); }

}  // namespace pike::tools
