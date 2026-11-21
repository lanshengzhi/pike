#include "pike/ai/MagpieGateway.hpp"

#include "pike/ai/OpenAiStreamDecoder.hpp"
#include "pike/ai/SseParser.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::ai {

// Wire shapes for magpie discovery and OpenAI-compatible Chat Completions.
// Named (not anonymous): glaze reflection requires external linkage under
// Clang.
namespace magpie_gateway_wire {

struct SettingsWire {
  std::optional<int> port{};
};

struct HelloWire {
  std::string name{};
};

struct CatalogModelWire {
  std::string id{};
  std::optional<std::int64_t> context_window{};
  std::optional<std::int64_t> max_output_tokens{};
  std::optional<std::vector<std::string>> reasoning_levels{};
};

struct CatalogWire {
  std::vector<CatalogModelWire> data{};
};

struct WireToolCallFunction {
  std::string name{};
  std::string arguments{};
};

struct WireToolCall {
  std::string id{};
  std::string type{"function"};
  WireToolCallFunction function{};
};

struct WireMessage {
  std::string role{};
  std::optional<std::string> content{};
  std::optional<std::string> reasoning_content{};
  std::optional<std::vector<WireToolCall>> tool_calls{};
  std::optional<std::string> tool_call_id{};
};

struct WireToolFunction {
  std::string name{};
  std::string description{};
  glz::raw_json parameters{};
};

struct WireTool {
  std::string type{"function"};
  WireToolFunction function{};
};

struct WireStreamOptions {
  bool include_usage{true};
};

struct WireRequestBody {
  std::string model{};
  std::vector<WireMessage> messages{};
  bool stream{true};
  WireStreamOptions stream_options{};
  std::optional<double> temperature{};
  std::optional<std::int32_t> max_tokens{};
  std::optional<std::string> reasoning_effort{};
  std::optional<std::vector<WireTool>> tools{};
};

}  // namespace magpie_gateway_wire

namespace {

using namespace magpie_gateway_wire;

constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};

// Session Affinity correlation header understood by Magpie (yetone/magpie):
// the router scopes upstream caches and routing-group picks to it and returns
// it unchanged on responses.
constexpr std::string_view kSessionAffinityHeader = "X-Magpie-Session";

std::string_view ReasoningEffortName(ThinkingLevel level) noexcept {
  switch (level) {
    case ThinkingLevel::kOff:
      return {};
    case ThinkingLevel::kMinimal:
      return "minimal";
    case ThinkingLevel::kLow:
      return "low";
    case ThinkingLevel::kMedium:
      return "medium";
    case ThinkingLevel::kHigh:
    case ThinkingLevel::kXHigh:
    case ThinkingLevel::kMax:
      return "high";
  }
  return {};
}

std::string_view RoleName(MessageRole role) noexcept {
  switch (role) {
    case MessageRole::kSystem:
      return "system";
    case MessageRole::kUser:
      return "user";
    case MessageRole::kAssistant:
      return "assistant";
    case MessageRole::kTool:
      return "tool";
  }
  return "user";
}

// ---- Discovery helpers ----

Result<std::string> ResolveGatewayBaseUrl() {
  if (const char* url = std::getenv("PIKE_MAGPIE_URL");
      url != nullptr && *url != '\0') {
    std::string result{url};
    while (!result.empty() && result.back() == '/') {
      result.pop_back();
    }
    return result;
  }
  std::string home;
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME");
      xdg != nullptr && *xdg != '\0') {
    home = xdg;
  } else if (const char* user_home = std::getenv("HOME");
             user_home != nullptr && *user_home != '\0') {
    home = std::string{user_home} + "/.config";
  }
  int port = 3425;
  if (!home.empty()) {
    std::ifstream file(home + "/magpie/settings.json");
    if (file) {
      const std::string text{std::istreambuf_iterator<char>{file}, {}};
      SettingsWire settings;
      if (const auto ec = glz::read<kReadOpts>(settings, text); ec) {
        return Fail(ErrorCode::kParseError, "Invalid magpie settings.json: " +
                                                glz::format_error(ec, text));
      }
      if (settings.port.has_value()) {
        port = *settings.port;
      }
    }
  }
  if (port < 1 || port > 65535) {
    return Fail(ErrorCode::kInvalidArgument,
                "Invalid port in magpie settings.json");
  }
  return "http://127.0.0.1:" + std::to_string(port);
}

Result<std::string> GetFromGateway(pike::HttpClient& http, std::string url,
                                   std::string_view api_key) {
  pike::HttpRequest request{
      .method = "GET",
      .url = std::move(url),
      .connect_timeout = std::chrono::seconds{3},
      .total_timeout = std::chrono::seconds{5},
  };
  request.headers.push_back(
      {.name = "Authorization", .value = "Bearer " + std::string{api_key}});
  request.headers.push_back({.name = "User-Agent", .value = "pike/0.1"});

  auto response = http.Send(std::move(request));
  if (!response.has_value()) {
    return Fail(response.error().code,
                "Cannot reach magpie gateway: " + response.error().message +
                    "; start magpie serve");
  }
  if (response->http_status < 200 || response->http_status >= 300) {
    return Fail(ErrorCode::kNetworkError,
                "Magpie gateway returned HTTP " +
                    std::to_string(response->http_status));
  }
  return std::move(response->body);
}

// ---- Chat Completions wire helpers ----

Result<std::string> BuildRequestBody(const InferenceRequest& request) {
  WireRequestBody body{.model = request.model};
  if (!request.system.empty()) {
    body.messages.push_back(
        WireMessage{.role = "system", .content = request.system});
  }
  body.messages.reserve(body.messages.size() + request.messages.size());
  for (const ModelMessage& message : request.messages) {
    std::optional<std::string> content = message.content;
    if (message.role == MessageRole::kAssistant &&
        !message.tool_calls.empty() && message.content.empty()) {
      content.reset();
    }
    WireMessage wire{.role = std::string{RoleName(message.role)},
                     .content = std::move(content)};
    if (message.role == MessageRole::kAssistant) {
      for (const auto& block : message.blocks) {
        if (const auto* thinking = std::get_if<ThinkingBlock>(&block)) {
          if (!wire.reasoning_content.has_value()) {
            wire.reasoning_content.emplace();
          }
          *wire.reasoning_content += thinking->thinking;
        }
      }
    }
    if (!message.tool_calls.empty()) {
      std::vector<WireToolCall> calls;
      calls.reserve(message.tool_calls.size());
      for (const ToolCallRef& call : message.tool_calls) {
        calls.push_back(WireToolCall{
            .id = call.id,
            .function = WireToolCallFunction{.name = call.name,
                                             .arguments = call.arguments},
        });
      }
      wire.tool_calls = std::move(calls);
    }
    if (!message.tool_call_id.empty()) {
      wire.tool_call_id = message.tool_call_id;
    } else if (!message.tool_use_id.empty()) {
      wire.tool_call_id = message.tool_use_id;
    }
    body.messages.push_back(std::move(wire));
  }
  body.temperature = request.sampling.temperature;
  body.max_tokens = request.sampling.max_tokens;
  const std::string_view effort = ReasoningEffortName(request.thinking);
  if (!effort.empty()) {
    body.reasoning_effort = std::string{effort};
  }

  if (!request.tools.empty()) {
    body.tools.emplace();
    body.tools->reserve(request.tools.size());
    for (const ToolSchema& schema : request.tools) {
      glz::generic parameters;
      if (const auto ec = glz::read_json(parameters, schema.parameters_json);
          ec) {
        return Fail(ErrorCode::kInternal,
                    "Tool '" + schema.name +
                        "' parameters_json is not valid JSON: " +
                        glz::format_error(ec, schema.parameters_json));
      }
      body.tools->push_back(WireTool{
          .function =
              WireToolFunction{
                  .name = schema.name,
                  .description = schema.description,
                  .parameters = glz::raw_json{schema.parameters_json},
              },
      });
    }
  }

  const auto text = glz::write_json(body);
  if (!text.has_value()) {
    return Fail(ErrorCode::kInternal,
                "Failed to encode OpenAI chat completions request: " +
                    glz::format_error(text.error(), ""));
  }
  return *text;
}

std::string_view Trim(std::string_view value) {
  while (!value.empty() &&
         std::isspace(static_cast<unsigned char>(value.front())) != 0) {
    value.remove_prefix(1);
  }
  while (!value.empty() &&
         std::isspace(static_cast<unsigned char>(value.back())) != 0) {
    value.remove_suffix(1);
  }
  return value;
}

std::uint64_t ParseRetryAfterMs(std::string_view value) {
  value = Trim(value);
  if (!value.empty() && std::all_of(value.begin(), value.end(), [](char c) {
        return std::isdigit(static_cast<unsigned char>(c)) != 0;
      })) {
    constexpr std::uint64_t kMaxSeconds =
        std::numeric_limits<std::uint64_t>::max() / 1000;
    const std::uint64_t seconds = std::min<std::uint64_t>(
        std::strtoull(std::string{value}.c_str(), nullptr, 10), kMaxSeconds);
    return seconds * 1000;
  }
  std::tm tm{};
  const std::string copy{value};
  if (::strptime(copy.c_str(), "%a, %d %b %Y %H:%M:%S", &tm) != nullptr) {
    const std::time_t at = ::timegm(&tm);
    const std::time_t now = std::time(nullptr);
    if (at > now) {
      return static_cast<std::uint64_t>(at - now) * 1000;
    }
  }
  return 0;
}

std::uint64_t RetryAfterFromHeaders(std::span<const pike::HttpHeader> headers) {
  if (const auto ms = pike::FindHttpHeader(headers, "retry-after-ms");
      ms.has_value()) {
    const std::string trimmed{Trim(*ms)};
    if (!trimmed.empty()) {
      return std::strtoull(trimmed.c_str(), nullptr, 10);
    }
  }
  if (const auto seconds = pike::FindHttpHeader(headers, "retry-after");
      seconds.has_value()) {
    return ParseRetryAfterMs(*seconds);
  }
  return 0;
}

Error ClassifyHttpFailure(long http_status,
                          std::span<const pike::HttpHeader> headers) {
  ErrorCode code = ErrorCode::kUpstreamBadRequest;
  if (http_status == 401 || http_status == 403) {
    code = ErrorCode::kAuthError;
  } else if (http_status == 429) {
    code = ErrorCode::kRateLimited;
  } else if (http_status >= 500) {
    code = ErrorCode::kUpstreamServerError;
  }
  Error err = MakeError(
      code, "Magpie gateway returned HTTP " + std::to_string(http_status));
  err.sys_or_http_code = http_status;
  err.retry_after_ms = RetryAfterFromHeaders(headers);
  return err;
}

struct StreamState {
  StreamState(ProviderAdapter::EventCallback event_cb,
              ProviderAdapter::CompletionCallback complete_cb)
      : on_event(std::move(event_cb)), on_complete(std::move(complete_cb)) {}

  void OnSseEvent(const SseParser::Event& event) {
    if (decode_error.has_value()) {
      return;
    }
    if (const auto st = decoder.FeedSseEvent(event); !st.has_value()) {
      decode_error = st.error();
    }
  }

  void OnStreamEvent(const StreamEvent& event) {
    ++emitted;
    if (on_event) {
      on_event(event);
    }
  }

  Result<void> Finalize() {
    if (event_stream) {
      parser.Complete();
    } else if (!raw_body.empty()) {
      OnSseEvent(SseParser::Event{.name = "message", .data = raw_body});
    }

    if (transfer.error.code != ErrorCode::kUnknown) {
      Error err = transfer.error;
      if (emitted > 0) {
        err.partial_output_emitted = true;
      }
      return std::unexpected(std::move(err));
    }

    if (const std::optional<Error>& err_opt = decode_error;
        err_opt.has_value()) {
      Error err = *err_opt;
      if (err.sys_or_http_code == 0) {
        err.sys_or_http_code = http_status;
      }
      if (err.retry_after_ms == 0) {
        err.retry_after_ms = RetryAfterFromHeaders(headers);
      }
      if (emitted > 0) {
        err.partial_output_emitted = true;
      }
      return std::unexpected(std::move(err));
    }

    if (http_status >= 400) {
      Error err = ClassifyHttpFailure(http_status, headers);
      if (emitted > 0) {
        err.partial_output_emitted = true;
      }
      return std::unexpected(std::move(err));
    }

    return Ok();
  }

  ProviderAdapter::EventCallback on_event;
  ProviderAdapter::CompletionCallback on_complete;
  long http_status{0};
  std::vector<pike::HttpHeader> headers{};
  bool event_stream{false};
  std::string raw_body{};
  std::size_t emitted{0};
  std::optional<Error> decode_error{};
  pike::HttpTransferResult transfer{
      .error = MakeError(ErrorCode::kInternal, "transfer did not complete")};
  SseParser parser{
      [this](const SseParser::Event& event) { OnSseEvent(event); }};
  OpenAiStreamDecoder decoder{
      [this](const StreamEvent& event) { OnStreamEvent(event); }};
};

}  // namespace

const ModelInfo* MagpieCatalog::FindModel(
    std::string_view model) const noexcept {
  const std::string_view wanted =
      model.empty() ? std::string_view{default_model} : model;
  if (!wanted.empty()) {
    for (const ModelInfo& endpoint : models) {
      if (endpoint.id == wanted) {
        return &endpoint;
      }
    }
    return nullptr;
  }
  return models.empty() ? nullptr : &models.front();
}

struct MagpieGateway::Impl {
  Impl(EventLoop& loop_ref, pike::HttpClient& http_ref, Config cfg)
      : loop(loop_ref), http(http_ref), config(std::move(cfg)) {}

  ~Impl() {
    *alive = false;
    const std::vector<OpId> ops = active_ops;
    active_ops.clear();
    for (const OpId op : ops) {
      (void)http.Cancel(op);
    }
  }

  [[nodiscard]] bool ManagedCatalog() const noexcept {
    return !config.models.empty();
  }

  [[nodiscard]] const ModelInfo* FindModel(std::string_view id) const noexcept {
    for (const ModelInfo& model : config.models) {
      if (model.id == id) {
        return &model;
      }
    }
    return nullptr;
  }

  void EraseActiveOp(OpId op) {
    const auto it = std::find(active_ops.begin(), active_ops.end(), op);
    if (it != active_ops.end()) {
      active_ops.erase(it);
    }
  }

  EventLoop& loop;
  pike::HttpClient& http;
  Config config;
  std::string active_model{};
  std::vector<OpId> active_ops{};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
};

Result<MagpieCatalog> MagpieGateway::DiscoverCatalog(pike::HttpClient& http) {
  PIKE_ASSIGN_OR_RETURN(std::string base, ResolveGatewayBaseUrl());
  const char* env_key = std::getenv("PIKE_MAGPIE_KEY");
  const std::string key =
      (env_key != nullptr && *env_key != '\0') ? env_key : "magpie-pike";

  PIKE_ASSIGN_OR_RETURN(std::string hello_text,
                        GetFromGateway(http, base + "/api/hello", key));
  HelloWire hello;
  if (glz::read<kReadOpts>(hello, hello_text) || hello.name != "magpie") {
    return Fail(ErrorCode::kParseError,
                "Gateway at " + base + " is not magpie");
  }

  PIKE_ASSIGN_OR_RETURN(std::string models_text,
                        GetFromGateway(http, base + "/v1/models", key));
  CatalogWire wire;
  if (const auto ec = glz::read<kReadOpts>(wire, models_text); ec) {
    return Fail(ErrorCode::kParseError, "Invalid magpie model catalog: " +
                                            glz::format_error(ec, models_text));
  }

  MagpieCatalog catalog;
  catalog.base_url = base + "/v1";
  catalog.api_key = key;
  for (const CatalogModelWire& model : wire.data) {
    if (model.id.empty()) {
      return Fail(ErrorCode::kParseError,
                  "Magpie returned a model without an id");
    }
    ModelInfo endpoint{
        .id = model.id,
        .context_window = model.context_window.value_or(0),
        .max_output = model.max_output_tokens.value_or(0),
    };
    if (model.reasoning_levels.has_value()) {
      for (const std::string& name : *model.reasoning_levels) {
        if (auto level = ParseThinkingLevel(name);
            level.has_value() && *level > endpoint.thinking.max_level) {
          endpoint.thinking.max_level = *level;
        }
      }
    }
    catalog.models.push_back(std::move(endpoint));
  }

  if (const char* model = std::getenv("PIKE_MODEL");
      model != nullptr && *model != '\0') {
    catalog.default_model = model;
  } else if (!catalog.models.empty()) {
    catalog.default_model = catalog.models.front().id;
  }
  return catalog;
}

Result<MagpieCatalog> MagpieGateway::DiscoverCatalog(EventLoop& loop) {
  PIKE_ASSIGN_OR_RETURN(pike::HttpClient http, pike::HttpClient::Create(loop));
  return DiscoverCatalog(http);
}

Result<MagpieGateway> MagpieGateway::Connect(EventLoop& loop,
                                             pike::HttpClient& http) {
  PIKE_ASSIGN_OR_RETURN(MagpieCatalog catalog, DiscoverCatalog(http));
  if (catalog.models.empty()) {
    return Fail(ErrorCode::kNotFound,
                "Magpie has no chat models; add a provider in magpie");
  }
  if (catalog.FindModel(catalog.default_model) == nullptr) {
    return Fail(ErrorCode::kNotFound,
                "Model '" + catalog.default_model +
                    "' is not available in magpie; run pike models");
  }
  return FromCatalog(loop, http, catalog);
}

Result<MagpieGateway> MagpieGateway::Create(EventLoop& loop,
                                            pike::HttpClient& http,
                                            Config config) {
  if (config.base_url.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MagpieGateway requires a non-empty base_url");
  }

  std::vector<ModelInfo> validated;
  validated.reserve(config.models.size());
  for (const ModelInfo& model : config.models) {
    if (model.id.empty()) {
      return Fail(ErrorCode::kInvalidArgument, "magpie model id is empty");
    }
    for (const ModelInfo& existing : validated) {
      if (existing.id == model.id) {
        return Fail(ErrorCode::kAlreadyExists,
                    "duplicate magpie model id '" + model.id + "'");
      }
    }
    validated.push_back(model);
  }
  config.models = std::move(validated);

  MagpieGateway gateway;
  gateway.impl_ = std::make_unique<Impl>(loop, http, std::move(config));
  if (gateway.impl_->ManagedCatalog()) {
    gateway.impl_->active_model = gateway.impl_->config.default_model.empty()
                                      ? gateway.impl_->config.models.front().id
                                      : gateway.impl_->config.default_model;
    PIKE_TRY(gateway.ValidateModel(gateway.impl_->active_model));
  } else {
    gateway.impl_->active_model = gateway.impl_->config.default_model;
  }
  return gateway;
}

Result<MagpieGateway> MagpieGateway::FromCatalog(EventLoop& loop,
                                                 pike::HttpClient& http,
                                                 const MagpieCatalog& catalog) {
  if (catalog.models.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "magpie catalog is empty");
  }
  if (catalog.base_url.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "magpie gateway URL is empty");
  }
  return Create(loop, http,
                Config{
                    .base_url = catalog.base_url,
                    .api_key = catalog.api_key,
                    .models = catalog.models,
                    .default_model = catalog.default_model,
                });
}

MagpieGateway::~MagpieGateway() = default;
MagpieGateway::MagpieGateway(MagpieGateway&& other) noexcept = default;
MagpieGateway& MagpieGateway::operator=(MagpieGateway&& other) noexcept =
    default;

Result<pike::OpId> MagpieGateway::StartStream(const InferenceRequest& request,
                                              EventCallback on_event,
                                              CompletionCallback on_complete) {
  Impl& impl = *impl_;

  InferenceRequest effective = request;
  if (impl.ManagedCatalog()) {
    const std::string_view id = request.model.empty()
                                    ? std::string_view{impl.active_model}
                                    : std::string_view{request.model};
    const ModelInfo* model = impl.FindModel(id);
    if (model == nullptr) {
      return Fail(ErrorCode::kNotFound,
                  "unknown model id '" + std::string{id} + "'");
    }
    effective.model = model->id;
    effective.thinking =
        ClampThinkingLevel(request.thinking, model->thinking.max_level);
  } else if (effective.model.empty() && !impl.active_model.empty()) {
    effective.model = impl.active_model;
  }

  PIKE_ASSIGN_OR_RETURN(std::string body_text, BuildRequestBody(effective));

  std::string url = impl.config.base_url;
  while (!url.empty() && url.back() == '/') {
    url.pop_back();
  }
  url += "/chat/completions";

  pike::HttpRequest http_req{
      .method = "POST",
      .url = std::move(url),
      .body = std::move(body_text),
      .total_timeout = impl.config.total_timeout,
      .idle_timeout = impl.config.idle_timeout,
  };
  http_req.headers.push_back(
      pike::HttpHeader{.name = "User-Agent", .value = "pike/0.1"});
  http_req.headers.push_back(
      pike::HttpHeader{.name = "Content-Type", .value = "application/json"});
  http_req.headers.push_back(
      pike::HttpHeader{.name = "Accept", .value = "text/event-stream"});
  if (!impl.config.api_key.empty()) {
    http_req.headers.push_back(pike::HttpHeader{
        .name = "Authorization",
        .value = "Bearer " + impl.config.api_key,
    });
  }
  if (!impl.config.session_affinity.empty()) {
    http_req.headers.push_back(pike::HttpHeader{
        .name = std::string{kSessionAffinityHeader},
        .value = impl.config.session_affinity,
    });
  }

  auto state = std::make_shared<StreamState>(std::move(on_event),
                                             std::move(on_complete));
  const std::shared_ptr<bool> alive = impl.alive;
  Impl* raw_impl = &impl;
  pike::HttpClient::Handlers handlers;
  handlers.on_headers = [state](long status,
                                std::span<const pike::HttpHeader> headers) {
    state->http_status = status;
    state->headers.assign(headers.begin(), headers.end());
    if (const auto content_type = pike::FindHttpHeader(headers, "content-type");
        content_type.has_value() &&
        content_type->find("text/event-stream") != std::string_view::npos) {
      state->event_stream = true;
    }
  };
  handlers.on_body = [state](std::string_view chunk) {
    if (state->event_stream) {
      state->parser.Feed(chunk);
    } else {
      state->raw_body += chunk;
    }
  };
  handlers.on_complete = [state, alive, raw_impl](
                             OpId op, const pike::HttpTransferResult& result) {
    if (*alive) {
      raw_impl->EraseActiveOp(op);
    }
    state->transfer = result;
    Result<void> outcome = state->Finalize();
    CompletionCallback complete = std::move(state->on_complete);
    if (complete) {
      complete(std::move(outcome));
    }
  };

  PIKE_ASSIGN_OR_RETURN(
      const OpId op, impl.http.Start(std::move(http_req), std::move(handlers)));
  impl.active_ops.push_back(op);
  return op;
}

bool MagpieGateway::Cancel(pike::OpId op) {
  const auto it =
      std::find(impl_->active_ops.begin(), impl_->active_ops.end(), op);
  if (it == impl_->active_ops.end()) {
    return false;
  }
  return impl_->http.Cancel(op);
}

bool MagpieGateway::CancelActive() {
  if (impl_->active_ops.empty()) {
    return false;
  }
  const std::vector<OpId> ops = impl_->active_ops;
  bool cancelled = false;
  for (const OpId op : ops) {
    cancelled = impl_->http.Cancel(op) || cancelled;
  }
  return cancelled;
}

void MagpieGateway::SetSessionAffinity(std::string_view session_id) {
  impl_->config.session_affinity.assign(session_id.data(), session_id.size());
}

Result<void> MagpieGateway::ValidateModel(std::string_view model) const {
  if (!impl_->ManagedCatalog()) {
    return Ok();
  }
  if (model.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "model id must not be empty");
  }
  if (impl_->FindModel(model) == nullptr) {
    return Fail(ErrorCode::kNotFound,
                "unknown model id '" + std::string{model} + "'");
  }
  return Ok();
}

Result<void> MagpieGateway::SelectModel(std::string_view model) {
  PIKE_TRY(ValidateModel(model));
  impl_->active_model.assign(model.data(), model.size());
  return Ok();
}

std::optional<ModelInfo> MagpieGateway::ResolveModel(
    std::string_view model) const {
  if (!impl_->ManagedCatalog()) {
    return std::nullopt;
  }
  const ModelInfo* info = impl_->FindModel(
      model.empty() ? std::string_view{impl_->active_model} : model);
  return info != nullptr ? std::optional<ModelInfo>{*info} : std::nullopt;
}

const std::vector<ModelInfo>& MagpieGateway::Models() const noexcept {
  return impl_->config.models;
}

std::string_view MagpieGateway::ActiveModel() const noexcept {
  return impl_->active_model;
}

bool MagpieGateway::Tracing() const noexcept { return impl_->http.Tracing(); }

}  // namespace pike::ai
