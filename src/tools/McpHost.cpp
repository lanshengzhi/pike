#include "pike/tools/McpHost.hpp"

#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHttpClient.hpp"
#include "pike/tools/McpStdioClient.hpp"
#include "pike/tools/McpToolSource.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {

struct McpHost::Impl {
  // Declared in safe destruction order: owned_http outlives clients, and
  // Stop() unregisters all tools from pipeline before clients stop.
  std::unique_ptr<pike::HttpClient> owned_http{};
  std::vector<std::unique_ptr<McpToolSource>> clients{};
  ToolPipeline* pipeline{nullptr};
  std::vector<std::string> registered_tools{};

  void Stop() noexcept {
    if (pipeline != nullptr) {
      for (const std::string& name : registered_tools) {
        (void)pipeline->UnregisterTool(name);
      }
      registered_tools.clear();
      pipeline = nullptr;
    }
    clients.clear();
    owned_http.reset();
  }

  ~Impl() { Stop(); }
};

McpHost::McpHost() noexcept = default;

McpHost::McpHost(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

McpHost::~McpHost() = default;

McpHost::McpHost(McpHost&&) noexcept = default;

McpHost& McpHost::operator=(McpHost&& other) noexcept {
  if (this != &other) {
    Stop();
    impl_ = std::move(other.impl_);
  }
  return *this;
}

Result<McpHost> McpHost::Start(pike::EventLoop& loop, ToolPipeline& pipeline,
                               const McpConfig& config,
                               pike::HttpClient* shared_http,
                               OAuthPromptCallback on_oauth) {
  auto impl = std::make_unique<Impl>();
  impl->pipeline = &pipeline;

  for (const McpServerDefinition& server : config.servers) {
    if (server.transport == McpTransport::kStdio) {
      auto client = std::make_unique<McpStdioClient>(loop);
      auto started = client->Start(server.stdio);
      if (!started.has_value()) {
        return std::unexpected(started.error().ToError());
      }
      impl->clients.push_back(std::move(client));
      continue;
    }

    pike::HttpClient* http = shared_http;
    if (http == nullptr) {
      if (!impl->owned_http) {
        PIKE_ASSIGN_OR_RETURN(pike::HttpClient created,
                              pike::HttpClient::Create(loop));
        impl->owned_http =
            std::make_unique<pike::HttpClient>(std::move(created));
      }
      http = impl->owned_http.get();
    }

    const std::string server_name = server.http.name;
    auto client = std::make_unique<McpHttpClient>(
        loop, *http, [server_name, on_oauth](std::string_view url) {
          if (on_oauth) {
            on_oauth(server_name, url);
          }
        });
    auto started = client->Start(server.http);
    if (!started.has_value()) {
      return std::unexpected(started.error().ToError());
    }
    impl->clients.push_back(std::move(client));
  }

  for (const std::unique_ptr<McpToolSource>& client : impl->clients) {
    PIKE_TRY(RegisterMcpTools(pipeline, *client));
    const std::string& server = client->ServerName();
    for (const McpToolDescriptor& tool : client->Tools()) {
      impl->registered_tools.push_back(McpQualifiedToolName(server, tool.name));
    }
  }

  return McpHost{std::move(impl)};
}

Result<McpHost> McpHost::StartFromEnv(pike::EventLoop& loop,
                                      ToolPipeline& pipeline,
                                      pike::HttpClient* shared_http,
                                      OAuthPromptCallback on_oauth) {
  PIKE_ASSIGN_OR_RETURN(McpConfig config, LoadMcpConfig());
  return Start(loop, pipeline, config, shared_http, std::move(on_oauth));
}

void McpHost::Stop() noexcept {
  if (impl_) {
    impl_->Stop();
  }
}

std::size_t McpHost::ServerCount() const noexcept {
  return impl_ ? impl_->clients.size() : 0;
}

std::size_t McpHost::ToolCount() const noexcept {
  return impl_ ? impl_->registered_tools.size() : 0;
}

}  // namespace pike::tools
