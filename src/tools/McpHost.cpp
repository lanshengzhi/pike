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

McpOperation McpHost::Start(pike::EventLoop& loop, ToolPipeline& pipeline,
                            const McpConfig& config, StartCallback on_complete,
                            pike::HttpClient* shared_http,
                            OAuthPromptCallback on_oauth) {
  const pike::OpId op = loop.CreateOp();

  struct HostStartState : std::enable_shared_from_this<HostStartState> {
    pike::EventLoop& loop;
    ToolPipeline& pipeline;
    McpConfig config;
    pike::HttpClient* shared_http{nullptr};
    OAuthPromptCallback on_oauth{};
    StartCallback on_complete{};
    pike::OpId op{0};
    std::unique_ptr<Impl> impl{std::make_unique<Impl>()};
    std::size_t index{0};
    McpOperation active{};
    bool done{false};

    HostStartState(pike::EventLoop& loop_ref, ToolPipeline& pipeline_ref,
                   McpConfig cfg)
        : loop(loop_ref), pipeline(pipeline_ref), config(std::move(cfg)) {
      impl->pipeline = &pipeline_ref;
    }

    void Finish(Result<McpHost> result) {
      if (done) {
        return;
      }
      done = true;
      active = {};
      if (!result.has_value() && impl != nullptr) {
        impl->Stop();
        impl.reset();
      }
      StartCallback cb = std::move(on_complete);
      if (cb) {
        cb(std::move(result));
      }
      loop.Complete(op);
    }

    void StartNext() {
      if (done) {
        return;
      }
      if (index >= config.servers.size()) {
        for (const std::unique_ptr<McpToolSource>& client : impl->clients) {
          const Status registered = RegisterMcpTools(pipeline, *client);
          if (!registered.has_value()) {
            Finish(std::unexpected(registered.error()));
            return;
          }
          const std::string& server = client->ServerName();
          for (const McpToolDescriptor& tool : client->Tools()) {
            impl->registered_tools.push_back(
                McpQualifiedToolName(server, tool.name));
          }
        }
        Finish(McpHost{std::move(impl)});
        return;
      }

      const McpServerDefinition& server = config.servers[index++];
      auto self = shared_from_this();

      if (server.transport == McpTransport::kStdio) {
        auto client = std::make_unique<McpStdioClient>(loop);
        McpStdioClient* raw = client.get();
        impl->clients.push_back(std::move(client));
        active = raw->Start(server.stdio, [self](McpResult<void> started) {
          if (self->done) {
            return;
          }
          if (!started.has_value()) {
            (void)self->loop.ScheduleTimerAfter(
                pike::EventLoop::Milliseconds{0},
                [self, err = started.error().ToError()]() mutable {
                  self->Finish(std::unexpected(std::move(err)));
                });
            return;
          }
          (void)self->loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{0},
                                              [self]() { self->StartNext(); });
        });
        return;
      }

      pike::HttpClient* http = shared_http;
      if (http == nullptr) {
        if (!impl->owned_http) {
          auto created = pike::HttpClient::Create(loop);
          if (!created.has_value()) {
            Finish(std::unexpected(std::move(created.error())));
            return;
          }
          impl->owned_http =
              std::make_unique<pike::HttpClient>(std::move(*created));
        }
        http = impl->owned_http.get();
      }

      const std::string server_name = server.http.name;
      auto client = std::make_unique<McpHttpClient>(
          loop, *http, [server_name, cb = on_oauth](std::string_view url) {
            if (cb) {
              cb(server_name, url);
            }
          });
      McpHttpClient* raw = client.get();
      impl->clients.push_back(std::move(client));
      active = raw->Start(server.http, [self](McpResult<void> started) {
        if (self->done) {
          return;
        }
        if (!started.has_value()) {
          (void)self->loop.ScheduleTimerAfter(
              pike::EventLoop::Milliseconds{0},
              [self, err = started.error().ToError()]() mutable {
                self->Finish(std::unexpected(std::move(err)));
              });
          return;
        }
        (void)self->loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{0},
                                            [self]() { self->StartNext(); });
      });
    }
  };

  auto state = std::make_shared<HostStartState>(loop, pipeline, config);
  state->shared_http = shared_http;
  state->on_oauth = std::move(on_oauth);
  state->on_complete = std::move(on_complete);
  state->op = op;
  state->StartNext();

  return McpOperation{
      .op = op,
      .cancel =
          [state]() {
            if (state->done) {
              return;
            }
            auto cancel = std::move(state->active.cancel);
            state->active = {};
            if (cancel) {
              cancel();
            }
            state->Finish(Fail(ErrorCode::kCancelled, "Operation aborted"));
          },
  };
}

McpOperation McpHost::StartFromEnv(pike::EventLoop& loop,
                                   ToolPipeline& pipeline,
                                   StartCallback on_complete,
                                   pike::HttpClient* shared_http,
                                   OAuthPromptCallback on_oauth,
                                   const LoadMcpConfigOptions* config_options) {
  auto config = config_options != nullptr ? LoadMcpConfig(*config_options)
                                          : LoadMcpConfig();
  if (!config.has_value()) {
    const pike::OpId op = loop.CreateOp();
    if (on_complete) {
      on_complete(std::unexpected(std::move(config.error())));
    }
    loop.Complete(op);
    return McpOperation{.op = op};
  }
  return Start(loop, pipeline, *config, std::move(on_complete), shared_http,
               std::move(on_oauth));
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
