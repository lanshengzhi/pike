#include "CodemodeHostBindings.hpp"

#include "ToolSearchRanker.hpp"
#include "ToolWireSchemas.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::tools::detail {
namespace {

bool MatchesNamespaceQuery(const CodemodeToolDescriptor& tool,
                           std::string_view query) {
  if (tool.namespace_name.empty()) {
    return false;
  }
  const std::string qid = ToCodemodeIdentifier(query);
  if (tool.namespace_name == query ||
      ToCodemodeIdentifier(tool.namespace_name) == qid) {
    return true;
  }
  for (const std::string& alias : tool.namespace_aliases) {
    if (alias == query || ToCodemodeIdentifier(alias) == qid) {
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
  std::size_t limit = kDefaultToolSearchLimit;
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

  std::vector<ToolSearchDocument> docs;
  std::unordered_map<std::string, const CodemodeToolDescriptor*> by_name;
  for (const CodemodeToolDescriptor& tool : state->tools) {
    if (ns_filter.has_value() && !MatchesNamespaceQuery(tool, *ns_filter)) {
      continue;
    }
    docs.push_back(CreateToolSearchDocument(
        tool.name, tool.description, tool.parameters_json, tool.namespace_name,
        tool.namespace_description, tool.namespace_instructions));
    by_name.emplace(tool.name, &tool);
  }
  const std::vector<ToolSearchMatch> matches =
      RankToolSearch(query, docs, limit);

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
        ToCodemodeIdentifier(tool.name) == name) {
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
    names.push_back(tool.js_name.empty() ? ToCodemodeIdentifier(tool.name)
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

}  // namespace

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

}  // namespace pike::tools::detail
