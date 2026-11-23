#include "CodemodeJsMarshalling.hpp"

#include "ToolSearchRanker.hpp"
#include "ToolWireSchemas.hpp"

#include <glaze/glaze.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {
namespace {

constexpr std::string_view kOptionsPrefix = "// @options:";
constexpr std::uint64_t kMaxTimeoutMs = 2'147'483'647ULL;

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

}  // namespace

namespace detail {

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

std::string BuildToolsJson(const std::vector<CodemodeToolDescriptor>& tools) {
  std::string json = "[";
  for (std::size_t i = 0; i < tools.size(); ++i) {
    if (i > 0) json.push_back(',');
    const auto& t = tools[i];
    const std::string js_name =
        t.js_name.empty() ? ToCodemodeIdentifier(t.name) : t.js_name;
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

}  // namespace detail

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

}  // namespace pike::tools
