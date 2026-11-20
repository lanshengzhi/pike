#include "pike/ai/MagpieCatalog.hpp"

#include "pike/support/CurlDriver.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

namespace pike::ai {
namespace magpie_wire {
// Glaze reflection requires types with external linkage under Clang.
struct Settings {
  std::optional<int> port{};
};
struct Hello {
  std::string name{};
};
struct WireModel {
  std::string id{};
  std::optional<std::int64_t> context_window{};
  std::optional<std::int64_t> max_output_tokens{};
  std::optional<std::vector<std::string>> reasoning_levels{};
};
struct WireCatalog {
  std::vector<WireModel> data{};
};
}  // namespace magpie_wire

namespace {
using magpie_wire::Hello;
using magpie_wire::Settings;
using magpie_wire::WireCatalog;
using magpie_wire::WireModel;
constexpr auto kJson = glz::opts{.error_on_unknown_keys = false};

Result<std::string> GatewayUrl() {
  if (const char* url = std::getenv("PIKE_MAGPIE_URL"); url && *url) {
    std::string result{url};
    while (!result.empty() && result.back() == '/') result.pop_back();
    return result;
  }
  std::string home;
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg)
    home = xdg;
  else if (const char* user_home = std::getenv("HOME"); user_home && *user_home)
    home = std::string{user_home} + "/.config";
  int port = 3425;
  if (!home.empty()) {
    std::ifstream file(home + "/magpie/settings.json");
    if (file) {
      const std::string text{std::istreambuf_iterator<char>{file}, {}};
      Settings settings;
      if (const auto ec = glz::read<kJson>(settings, text); ec)
        return Fail(ErrorCode::kParseError, "Invalid magpie settings.json: " +
                                                glz::format_error(ec, text));
      if (settings.port) port = *settings.port;
    }
  }
  if (port < 1 || port > 65535)
    return Fail(ErrorCode::kInvalidArgument,
                "Invalid port in magpie settings.json");
  return "http://127.0.0.1:" + std::to_string(port);
}

Result<std::string> Get(EventLoop& loop, CurlDriver& driver, std::string url,
                        std::string_view key) {
  HttpRequest request{.method = "GET",
                      .url = std::move(url),
                      .connect_timeout = std::chrono::seconds{3},
                      .total_timeout = std::chrono::seconds{5}};
  request.headers.push_back(
      {.name = "Authorization", .value = "Bearer " + std::string{key}});
  request.headers.push_back({.name = "User-Agent", .value = "pike/0.1"});
  std::string body;
  HttpTransferResult result;
  CurlDriver::Handlers handlers;
  handlers.on_body = [&body](std::string_view chunk) { body.append(chunk); };
  handlers.on_complete = [&result](OpId, const HttpTransferResult& transfer) {
    result = transfer;
  };
  PIKE_ASSIGN_OR_RETURN(OpId op,
                        driver.Start(std::move(request), std::move(handlers)));
  auto status = loop.RunUntil(op, EventLoop::Now() + std::chrono::seconds{6});
  if (!status) {
    (void)driver.Cancel(op);
    return std::unexpected(status.error());
  }
  if (!result.ok())
    return Fail(result.error.code,
                "Cannot reach magpie gateway: " + result.error.message +
                    "; start magpie serve");
  if (result.http_status < 200 || result.http_status >= 300)
    return Fail(
        ErrorCode::kNetworkError,
        "Magpie gateway returned HTTP " + std::to_string(result.http_status));
  return body;
}
}  // namespace

Result<Catalog> LoadMagpieCatalog(EventLoop& loop) {
  PIKE_ASSIGN_OR_RETURN(std::string base, GatewayUrl());
  const char* env_key = std::getenv("PIKE_MAGPIE_KEY");
  const std::string key = env_key && *env_key ? env_key : "magpie-pike";
  CurlDriver driver(loop);
  PIKE_ASSIGN_OR_RETURN(std::string hello_text,
                        Get(loop, driver, base + "/api/hello", key));
  Hello hello;
  if (glz::read<kJson>(hello, hello_text) || hello.name != "magpie")
    return Fail(ErrorCode::kParseError,
                "Gateway at " + base + " is not magpie");
  PIKE_ASSIGN_OR_RETURN(std::string text,
                        Get(loop, driver, base + "/v1/models", key));
  WireCatalog wire;
  if (const auto ec = glz::read<kJson>(wire, text); ec)
    return Fail(ErrorCode::kParseError,
                "Invalid magpie model catalog: " + glz::format_error(ec, text));
  Catalog catalog;
  catalog.base_url = base + "/v1";
  catalog.api_key = key;
  for (const auto& model : wire.data) {
    if (model.id.empty())
      return Fail(ErrorCode::kParseError,
                  "Magpie returned a model without an id");
    ModelInfo endpoint{.id = model.id,
                       .context_window = model.context_window.value_or(0),
                       .max_output = model.max_output_tokens.value_or(0)};
    if (model.reasoning_levels) {
      for (const auto& name : *model.reasoning_levels) {
        if (auto level = ParseThinkingLevel(name);
            level && *level > endpoint.thinking.max_level)
          endpoint.thinking.max_level = *level;
      }
    }
    catalog.models.push_back(std::move(endpoint));
  }
  if (const char* model = std::getenv("PIKE_MODEL"); model && *model)
    catalog.default_model = model;
  else if (!catalog.models.empty())
    catalog.default_model = catalog.models.front().id;
  return catalog;
}
}  // namespace pike::ai
