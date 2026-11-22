#include "pike/tools/McpHost.hpp"

#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHttpClient.hpp"
#include "pike/tools/McpStdioClient.hpp"
#include "pike/tools/McpToolSource.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {
namespace {

int ExposureRank(ToolExposure exposure) noexcept {
  switch (exposure) {
    case ToolExposure::kDirect:
      return 3;
    case ToolExposure::kCodemode:
      return 2;
    case ToolExposure::kDeferred:
      return 1;
    case ToolExposure::kHidden:
    case ToolExposure::kModelOnly:
      return 0;
  }
  return 0;
}

}  // namespace

struct McpHost::Impl {
  struct ServerEntry {
    McpServerDefinition def{};
    std::unique_ptr<McpToolSource> client{};
    McpServerSnapshot snapshot{};
    std::vector<std::string> registered_tools{};
  };

  // Declared in safe destruction order: owned_http outlives clients, and
  // Stop() unregisters all tools from pipeline before clients stop.
  std::unique_ptr<pike::HttpClient> owned_http{};
  pike::HttpClient* shared_http{nullptr};
  OAuthPromptCallback on_oauth{};
  bool auto_enable_codemode{true};
  std::vector<ServerEntry> entries{};
  ToolPipeline* pipeline{nullptr};
  std::vector<std::string> resource_tools{};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
  std::vector<std::pair<std::uint64_t, std::function<void()>>>
      active_reconnects{};
  std::uint64_t next_reconnect_id{1};

  void UnregisterResourceTools() noexcept {
    if (pipeline != nullptr) {
      for (const std::string& name : resource_tools) {
        (void)pipeline->UnregisterTool(name);
      }
    }
    resource_tools.clear();
  }

  void UnregisterServerTools(ServerEntry& entry) noexcept {
    if (pipeline != nullptr) {
      for (const std::string& name : entry.registered_tools) {
        (void)pipeline->UnregisterTool(name);
      }
    }
    entry.registered_tools.clear();
    entry.snapshot.tool_names.clear();
    entry.snapshot.tool_count = 0;
  }

  void RebuildResourceToolsAndAutoActivation() noexcept {
    UnregisterResourceTools();
    if (pipeline == nullptr) {
      return;
    }

    bool has_codemode = false;
    bool has_deferred = false;
    std::vector<McpToolSource*> resource_sources;
    ToolExposure widest_resource_exposure = ToolExposure::kHidden;

    for (const ServerEntry& entry : entries) {
      if (entry.snapshot.state != McpServerState::kConnected ||
          entry.client == nullptr || !entry.client->Running()) {
        continue;
      }
      if (entry.def.exposure != ToolExposure::kHidden &&
          entry.client->HasResources()) {
        resource_sources.push_back(entry.client.get());
        if (ExposureRank(entry.def.exposure) >
            ExposureRank(widest_resource_exposure)) {
          widest_resource_exposure = entry.def.exposure;
        }
      }
      for (const McpToolDescriptor& tool : entry.client->Tools()) {
        const ToolExposure eff = ResolveMcpToolExposure(
            entry.def.exposure, entry.def.tool_exposure, tool.name);
        if (eff == ToolExposure::kCodemode) {
          has_codemode = true;
        } else if (eff == ToolExposure::kDeferred) {
          has_deferred = true;
        }
      }
    }

    if (!resource_sources.empty() &&
        widest_resource_exposure != ToolExposure::kHidden) {
      auto reg = RegisterMcpResourceTools(
          *pipeline, std::move(resource_sources), widest_resource_exposure);
      if (reg.has_value()) {
        resource_tools = std::move(*reg);
        if (widest_resource_exposure == ToolExposure::kCodemode) {
          has_codemode = true;
        } else if (widest_resource_exposure == ToolExposure::kDeferred) {
          has_deferred = true;
        }
      }
    }

    pipeline->ApplyMcpAutoActivation(has_codemode, has_deferred,
                                     auto_enable_codemode);
  }

  void Stop() noexcept {
    *alive = false;
    auto cancels = std::move(active_reconnects);
    active_reconnects.clear();
    for (auto& [id, cancel] : cancels) {
      (void)id;
      if (cancel) {
        cancel();
      }
    }
    UnregisterResourceTools();
    if (pipeline != nullptr) {
      for (ServerEntry& entry : entries) {
        for (const std::string& name : entry.registered_tools) {
          (void)pipeline->UnregisterTool(name);
        }
        entry.registered_tools.clear();
      }
      pipeline = nullptr;
    }
    entries.clear();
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
                            OAuthPromptCallback on_oauth, bool fail_fast) {
  const pike::OpId op = loop.CreateOp();

  struct HostStartState : std::enable_shared_from_this<HostStartState> {
    pike::EventLoop& loop;
    ToolPipeline& pipeline;
    McpConfig config;
    bool fail_fast{true};
    StartCallback on_complete{};
    pike::OpId op{0};
    std::unique_ptr<Impl> impl{std::make_unique<Impl>()};
    std::size_t index{0};
    McpOperation active{};
    bool done{false};

    HostStartState(pike::EventLoop& loop_ref, ToolPipeline& pipeline_ref,
                   McpConfig cfg, pike::HttpClient* http,
                   OAuthPromptCallback oauth, bool fast)
        : loop(loop_ref),
          pipeline(pipeline_ref),
          config(std::move(cfg)),
          fail_fast(fast) {
      impl->pipeline = &pipeline_ref;
      impl->shared_http = http;
      impl->on_oauth = std::move(oauth);
      impl->auto_enable_codemode = config.auto_enable_codemode;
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

    McpServerSnapshot MakeBaseSnapshot(const McpServerDefinition& def) {
      return McpServerSnapshot{
          .name = def.Name(),
          .scope = def.scope,
          .source_path = def.source_path,
          .override_path = def.override_path,
          .transport = def.transport,
          .enabled = def.enabled,
          .exposure = def.exposure,
          .state =
              def.enabled ? McpServerState::kFailed : McpServerState::kDisabled,
          .summary = McpServerSummary(def.description, {}),
      };
    }

    void RegisterAndFinish() {
      for (Impl::ServerEntry& entry : impl->entries) {
        if (entry.snapshot.state != McpServerState::kConnected ||
            entry.client == nullptr) {
          continue;
        }
        McpToolRegistrationOptions opts;
        opts.default_exposure = entry.def.exposure;
        opts.tool_exposure = entry.def.tool_exposure;
        opts.server_description = entry.def.description;
        opts.registered_names_out = &entry.registered_tools;
        const Status registered =
            RegisterMcpTools(pipeline, *entry.client, opts);
        if (!registered.has_value()) {
          if (fail_fast) {
            Finish(std::unexpected(registered.error()));
            return;
          }
          entry.snapshot.state = McpServerState::kFailed;
          entry.snapshot.error_message = registered.error().message;
          entry.client.reset();
          continue;
        }
        entry.snapshot.tool_names = entry.registered_tools;
        entry.snapshot.tool_count = entry.registered_tools.size();
        entry.snapshot.has_resources = entry.client->HasResources();
        entry.snapshot.summary = McpServerSummary(entry.def.description,
                                                  entry.client->Instructions());
      }
      impl->RebuildResourceToolsAndAutoActivation();
      Finish(McpHost{std::move(impl)});
    }

    void StartNext() {
      if (done) {
        return;
      }
      while (index < config.servers.size()) {
        const McpServerDefinition& server = config.servers[index++];
        Impl::ServerEntry entry;
        entry.def = server;
        entry.snapshot = MakeBaseSnapshot(server);
        if (!server.enabled) {
          impl->entries.push_back(std::move(entry));
          continue;
        }

        const std::size_t entry_idx = impl->entries.size();
        impl->entries.push_back(std::move(entry));
        auto self = shared_from_this();

        if (server.transport == McpTransport::kStdio) {
          auto client = std::make_unique<McpStdioClient>(loop);
          McpStdioClient* raw = client.get();
          impl->entries[entry_idx].client = std::move(client);
          active = raw->Start(
              server.stdio, [self, entry_idx](McpResult<void> started) {
                if (self->done) {
                  return;
                }
                if (!started.has_value()) {
                  const McpProtocolError proto_err = started.error();
                  if (self->fail_fast) {
                    (void)self->loop.ScheduleTimerAfter(
                        pike::EventLoop::Milliseconds{0},
                        [self, err = proto_err.ToError()]() mutable {
                          self->Finish(std::unexpected(std::move(err)));
                        });
                    return;
                  }
                  auto& e = self->impl->entries[entry_idx];
                  e.snapshot.state = McpServerState::kFailed;
                  e.snapshot.error_message = proto_err.ToError().message;
                  e.client.reset();
                } else {
                  self->impl->entries[entry_idx].snapshot.state =
                      McpServerState::kConnected;
                }
                (void)self->loop.ScheduleTimerAfter(
                    pike::EventLoop::Milliseconds{0},
                    [self]() { self->StartNext(); });
              });
          return;
        }

        pike::HttpClient* http = impl->shared_http;
        if (http == nullptr) {
          if (!impl->owned_http) {
            auto created = pike::HttpClient::Create(loop);
            if (!created.has_value()) {
              if (fail_fast) {
                Finish(std::unexpected(std::move(created.error())));
                return;
              }
              impl->entries[entry_idx].snapshot.state = McpServerState::kFailed;
              impl->entries[entry_idx].snapshot.error_message =
                  created.error().message;
              continue;
            }
            impl->owned_http =
                std::make_unique<pike::HttpClient>(std::move(*created));
          }
          http = impl->owned_http.get();
        }

        const std::string server_name = server.http.name;
        auto client = std::make_unique<McpHttpClient>(
            loop, *http,
            [server_name, cb = impl->on_oauth](std::string_view url) {
              if (cb) {
                cb(server_name, url);
              }
            });
        McpHttpClient* raw = client.get();
        impl->entries[entry_idx].client = std::move(client);
        active = raw->Start(server.http, [self,
                                          entry_idx](McpResult<void> started) {
          if (self->done) {
            return;
          }
          if (!started.has_value()) {
            const McpProtocolError proto_err = started.error();
            if (self->fail_fast) {
              (void)self->loop.ScheduleTimerAfter(
                  pike::EventLoop::Milliseconds{0},
                  [self, err = proto_err.ToError()]() mutable {
                    self->Finish(std::unexpected(std::move(err)));
                  });
              return;
            }
            auto& e = self->impl->entries[entry_idx];
            e.snapshot.state = proto_err.kind == McpErrorKind::kAuthRequired
                                   ? McpServerState::kNeedsAuth
                                   : McpServerState::kFailed;
            e.snapshot.error_message = proto_err.ToError().message;
            e.snapshot.authorization_url = proto_err.authorization_url;
            e.client.reset();
          } else {
            self->impl->entries[entry_idx].snapshot.state =
                McpServerState::kConnected;
          }
          (void)self->loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{0},
                                              [self]() { self->StartNext(); });
        });
        return;
      }

      RegisterAndFinish();
    }
  };

  auto state = std::make_shared<HostStartState>(
      loop, pipeline, config, shared_http, std::move(on_oauth), fail_fast);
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

McpOperation McpHost::StartFromEnv(
    pike::EventLoop& loop, ToolPipeline& pipeline, StartCallback on_complete,
    pike::HttpClient* shared_http, OAuthPromptCallback on_oauth,
    const LoadMcpConfigOptions* config_options, bool fail_fast) {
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
               std::move(on_oauth), fail_fast);
}

void McpHost::Stop() noexcept {
  if (impl_) {
    impl_->Stop();
  }
}

std::size_t McpHost::ServerCount() const noexcept {
  if (!impl_) {
    return 0;
  }
  std::size_t count = 0;
  for (const Impl::ServerEntry& entry : impl_->entries) {
    if (entry.snapshot.state == McpServerState::kConnected) {
      ++count;
    }
  }
  return count;
}

std::size_t McpHost::ToolCount() const noexcept {
  if (!impl_) {
    return 0;
  }
  std::size_t count = impl_->resource_tools.size();
  for (const Impl::ServerEntry& entry : impl_->entries) {
    count += entry.registered_tools.size();
  }
  return count;
}

std::vector<McpServerSnapshot> McpHost::ServerSnapshots() const {
  std::vector<McpServerSnapshot> out;
  if (!impl_) {
    return out;
  }
  out.reserve(impl_->entries.size());
  for (const Impl::ServerEntry& entry : impl_->entries) {
    out.push_back(entry.snapshot);
  }
  return out;
}

std::string McpHost::RenderMcpServersSection() const {
  if (!impl_) {
    return {};
  }
  std::vector<std::string> lines;
  bool any_resources = false;
  for (const Impl::ServerEntry& entry : impl_->entries) {
    if (entry.snapshot.state != McpServerState::kConnected ||
        entry.def.exposure == ToolExposure::kHidden) {
      continue;
    }
    std::string line = "- " + entry.snapshot.name + " (namespace `" +
                       McpNamespace(entry.snapshot.name) + "`, " +
                       std::to_string(entry.snapshot.tool_count) + " tools, " +
                       std::string{ToolExposureToString(entry.def.exposure)} +
                       ")";
    if (!entry.snapshot.summary.empty()) {
      line += ": " + entry.snapshot.summary;
    }
    lines.push_back(std::move(line));
    if (entry.snapshot.has_resources) {
      any_resources = true;
    }
  }
  if (lines.empty()) {
    return {};
  }
  std::string section = "MCP Servers:\n";
  for (const std::string& line : lines) {
    section += line;
    section.push_back('\n');
  }
  if (any_resources) {
    section +=
        "Use `list_mcp_resources`, `list_mcp_resource_templates`, and "
        "`read_mcp_resource` to inspect server resources.\n";
  }
  return section;
}

std::optional<std::string> McpHost::ServerHttpUrl(
    std::string_view server_name) const {
  if (!impl_) {
    return std::nullopt;
  }
  for (const Impl::ServerEntry& entry : impl_->entries) {
    if (entry.def.Name() == server_name &&
        entry.def.transport == McpTransport::kHttp) {
      return entry.def.http.url;
    }
  }
  return std::nullopt;
}

Status McpHost::SetServerExposure(std::string_view server_name,
                                  ToolExposure exposure) {
  if (!impl_ || impl_->pipeline == nullptr) {
    return Fail(ErrorCode::kInvalidArgument, "MCP host is not active");
  }
  for (Impl::ServerEntry& entry : impl_->entries) {
    if (entry.def.Name() != server_name) {
      continue;
    }
    entry.def.exposure = exposure;
    entry.snapshot.exposure = exposure;
    if (entry.client != nullptr && entry.client->Running()) {
      const auto& raw_tools = entry.client->Tools();
      for (std::size_t i = 0;
           i < entry.registered_tools.size() && i < raw_tools.size(); ++i) {
        const ToolExposure eff = ResolveMcpToolExposure(
            exposure, entry.def.tool_exposure, raw_tools[i].name);
        (void)impl_->pipeline->UpdateToolExposure(entry.registered_tools[i],
                                                  eff);
      }
    }
    impl_->RebuildResourceToolsAndAutoActivation();
    return Ok();
  }
  return Fail(ErrorCode::kNotFound,
              "unknown MCP server '" + std::string{server_name} + "'");
}

Status McpHost::DisableServer(std::string_view server_name) {
  if (!impl_) {
    return Fail(ErrorCode::kInvalidArgument, "MCP host is not active");
  }
  for (Impl::ServerEntry& entry : impl_->entries) {
    if (entry.def.Name() != server_name) {
      continue;
    }
    impl_->UnregisterServerTools(entry);
    entry.client.reset();
    entry.def.enabled = false;
    entry.snapshot.enabled = false;
    entry.snapshot.state = McpServerState::kDisabled;
    entry.snapshot.has_resources = false;
    entry.snapshot.error_message.clear();
    entry.snapshot.authorization_url.clear();
    impl_->RebuildResourceToolsAndAutoActivation();
    return Ok();
  }
  return Fail(ErrorCode::kNotFound,
              "unknown MCP server '" + std::string{server_name} + "'");
}

McpOperation McpHost::StartReconnect(pike::EventLoop& loop,
                                     std::string_view server_name,
                                     std::function<void(Status)> on_complete,
                                     bool enable_if_disabled) {
  const pike::OpId op = loop.CreateOp();
  if (!impl_ || impl_->pipeline == nullptr) {
    if (on_complete) {
      on_complete(Fail(ErrorCode::kInvalidArgument, "MCP host is not active"));
    }
    loop.Complete(op);
    return McpOperation{.op = op};
  }

  std::vector<std::size_t> targets;
  for (std::size_t i = 0; i < impl_->entries.size(); ++i) {
    auto& entry = impl_->entries[i];
    if (!server_name.empty()) {
      if (entry.def.Name() == server_name) {
        if (enable_if_disabled) {
          entry.def.enabled = true;
          entry.snapshot.enabled = true;
        }
        targets.push_back(i);
        break;
      }
    } else if (entry.def.enabled) {
      targets.push_back(i);
    }
  }

  if (!server_name.empty() && targets.empty()) {
    if (on_complete) {
      on_complete(
          Fail(ErrorCode::kNotFound,
               "unknown MCP server '" + std::string{server_name} + "'"));
    }
    loop.Complete(op);
    return McpOperation{.op = op};
  }

  struct ReconnectState : std::enable_shared_from_this<ReconnectState> {
    pike::EventLoop& loop;
    Impl* impl{nullptr};
    std::shared_ptr<bool> alive{};
    std::uint64_t reconnect_id{0};
    std::vector<std::size_t> targets{};
    std::size_t pos{0};
    pike::OpId op{0};
    std::function<void(Status)> on_complete{};
    McpOperation active{};
    bool done{false};

    ReconnectState(pike::EventLoop& loop_ref, Impl* impl_ptr,
                   std::shared_ptr<bool> alive_flag, std::uint64_t id,
                   std::vector<std::size_t> t, pike::OpId op_id,
                   std::function<void(Status)> cb)
        : loop(loop_ref),
          impl(impl_ptr),
          alive(std::move(alive_flag)),
          reconnect_id(id),
          targets(std::move(t)),
          op(op_id),
          on_complete(std::move(cb)) {}

    void Finish(Status status) {
      if (done) {
        return;
      }
      done = true;
      active = {};
      if (*alive) {
        impl->active_reconnects.erase(
            std::remove_if(impl->active_reconnects.begin(),
                           impl->active_reconnects.end(),
                           [id = reconnect_id](const auto& pair) {
                             return pair.first == id;
                           }),
            impl->active_reconnects.end());
        impl->RebuildResourceToolsAndAutoActivation();
      }
      auto cb = std::move(on_complete);
      if (cb) {
        cb(std::move(status));
      }
      loop.Complete(op);
    }

    void RunNext() {
      if (done) {
        return;
      }
      if (!*alive) {
        Finish(Fail(ErrorCode::kCancelled, "Operation aborted"));
        return;
      }
      while (pos < targets.size()) {
        const std::size_t idx = targets[pos++];
        if (idx >= impl->entries.size()) {
          continue;
        }
        Impl::ServerEntry& entry = impl->entries[idx];
        impl->UnregisterServerTools(entry);
        entry.client.reset();
        entry.snapshot.error_message.clear();
        entry.snapshot.authorization_url.clear();
        if (!entry.def.enabled) {
          entry.snapshot.state = McpServerState::kDisabled;
          continue;
        }

        auto self = shared_from_this();
        auto on_started = [self, idx](McpResult<void> started) {
          if (self->done) {
            return;
          }
          if (!*self->alive || idx >= self->impl->entries.size()) {
            self->Finish(Fail(ErrorCode::kCancelled, "Operation aborted"));
            return;
          }
          Impl::ServerEntry& e = self->impl->entries[idx];
          if (!started.has_value()) {
            e.snapshot.state =
                started.error().kind == McpErrorKind::kAuthRequired
                    ? McpServerState::kNeedsAuth
                    : McpServerState::kFailed;
            e.snapshot.error_message = started.error().ToError().message;
            e.snapshot.authorization_url = started.error().authorization_url;
            e.client.reset();
          } else {
            McpToolRegistrationOptions opts;
            opts.default_exposure = e.def.exposure;
            opts.tool_exposure = e.def.tool_exposure;
            opts.server_description = e.def.description;
            opts.registered_names_out = &e.registered_tools;
            const Status reg =
                RegisterMcpTools(*self->impl->pipeline, *e.client, opts);
            if (!reg.has_value()) {
              e.snapshot.state = McpServerState::kFailed;
              e.snapshot.error_message = reg.error().message;
              e.client.reset();
            } else {
              e.snapshot.state = McpServerState::kConnected;
              e.snapshot.tool_names = e.registered_tools;
              e.snapshot.tool_count = e.registered_tools.size();
              e.snapshot.has_resources = e.client->HasResources();
              e.snapshot.summary =
                  McpServerSummary(e.def.description, e.client->Instructions());
            }
          }
          (void)self->loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{0},
                                              [self]() { self->RunNext(); });
        };

        if (entry.def.transport == McpTransport::kStdio) {
          auto client = std::make_unique<McpStdioClient>(loop);
          McpStdioClient* raw = client.get();
          entry.client = std::move(client);
          active = raw->Start(entry.def.stdio, std::move(on_started));
          return;
        }

        pike::HttpClient* http = impl->shared_http;
        if (http == nullptr) {
          if (!impl->owned_http) {
            auto created = pike::HttpClient::Create(loop);
            if (!created.has_value()) {
              entry.snapshot.state = McpServerState::kFailed;
              entry.snapshot.error_message = created.error().message;
              continue;
            }
            impl->owned_http =
                std::make_unique<pike::HttpClient>(std::move(*created));
          }
          http = impl->owned_http.get();
        }
        const std::string srv = entry.def.http.name;
        auto client = std::make_unique<McpHttpClient>(
            loop, *http, [srv, cb = impl->on_oauth](std::string_view url) {
              if (cb) {
                cb(srv, url);
              }
            });
        McpHttpClient* raw = client.get();
        entry.client = std::move(client);
        active = raw->Start(entry.def.http, std::move(on_started));
        return;
      }
      Finish(Ok());
    }
  };

  const std::uint64_t reconnect_id = impl_->next_reconnect_id++;
  auto state = std::make_shared<ReconnectState>(
      loop, impl_.get(), impl_->alive, reconnect_id, std::move(targets), op,
      std::move(on_complete));
  auto cancel_fn = [state]() {
    if (state->done) {
      return;
    }
    auto cancel = std::move(state->active.cancel);
    state->active = {};
    if (cancel) {
      cancel();
    }
    state->Finish(Fail(ErrorCode::kCancelled, "Operation aborted"));
  };
  impl_->active_reconnects.emplace_back(reconnect_id, cancel_fn);
  state->RunNext();

  return McpOperation{
      .op = op,
      .cancel = std::move(cancel_fn),
  };
}

}  // namespace pike::tools
