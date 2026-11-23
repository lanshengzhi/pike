#include "pike/tools/McpHost.hpp"

#include "McpHttpClient.hpp"
#include "McpOAuth.hpp"
#include "McpStdioClient.hpp"
#include "McpToolSource.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/tools/McpConfig.hpp"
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

}  // namespace

struct McpHost::Impl {
  Impl() = default;
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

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
  std::vector<std::pair<std::uint64_t, std::move_only_function<void()>>>
      active_reconnects{};
  std::uint64_t next_reconnect_id{1};

  Result<pike::HttpClient*> EnsureHttpClient(pike::EventLoop& loop) {
    if (shared_http != nullptr) {
      return shared_http;
    }
    if (!owned_http) {
      PIKE_ASSIGN_OR_RETURN(pike::HttpClient created,
                            pike::HttpClient::Create(loop));
      owned_http = std::make_unique<pike::HttpClient>(std::move(created));
    }
    return owned_http.get();
  }

  // Starts one stdio or HTTP client for `entry` and binds it to `entry.client`.
  // Returns `std::unexpected` if lazy HttpClient creation fails.
  Result<pike::AsyncOp> StartServerClient(
      pike::EventLoop& loop, ServerEntry& entry,
      std::move_only_function<void(McpResult<void>)> on_started) {
    if (entry.def.transport == McpTransport::kStdio) {
      auto client = std::make_unique<McpStdioClient>(loop);
      McpStdioClient* raw = client.get();
      entry.client = std::move(client);
      return raw->Start(entry.def.stdio, std::move(on_started));
    }

    PIKE_ASSIGN_OR_RETURN(pike::HttpClient * http, EnsureHttpClient(loop));
    const std::string server_name = entry.def.http.name;
    auto client = std::make_unique<McpHttpClient>(
        loop, *http, [server_name, cb = on_oauth](std::string_view url) {
          if (cb) {
            cb(server_name, url);
          }
        });
    McpHttpClient* raw = client.get();
    entry.client = std::move(client);
    return raw->Start(entry.def.http, std::move(on_started));
  }

  Status RegisterConnectedServer(ServerEntry& entry) {
    McpToolRegistrationOptions opts;
    opts.default_exposure = entry.def.exposure;
    opts.tool_exposure = entry.def.tool_exposure;
    opts.server_description = entry.def.description;
    opts.registered_names_out = &entry.registered_tools;
    const Status registered = RegisterMcpTools(*pipeline, *entry.client, opts);
    if (!registered.has_value()) {
      entry.snapshot.state = McpServerState::kFailed;
      entry.snapshot.error_message = registered.error().message;
      entry.client.reset();
      return registered;
    }
    entry.snapshot.state = McpServerState::kConnected;
    entry.snapshot.tool_names = entry.registered_tools;
    entry.snapshot.tool_count = entry.registered_tools.size();
    entry.snapshot.has_resources = entry.client->HasResources();
    entry.snapshot.summary =
        McpServerSummary(entry.def.description, entry.client->Instructions());
    return Ok();
  }

  static void RecordStartFailure(ServerEntry& entry,
                                 const McpProtocolError& proto_err) {
    const bool is_http = entry.def.transport == McpTransport::kHttp;
    entry.snapshot.state =
        (is_http && proto_err.kind == McpErrorKind::kAuthRequired)
            ? McpServerState::kNeedsAuth
            : McpServerState::kFailed;
    entry.snapshot.error_message = proto_err.ToError().message;
    if (is_http) {
      entry.snapshot.authorization_url = proto_err.authorization_url;
    }
    entry.client.reset();
  }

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

  struct HostStartState : std::enable_shared_from_this<HostStartState> {
    pike::EventLoop& loop;
    McpConfig config;
    bool fail_fast{true};
    McpHost::StartCallback on_complete{};
    pike::OpId op{0};
    std::unique_ptr<Impl> impl{std::make_unique<Impl>()};
    std::size_t index{0};
    pike::AsyncOp active{};
    bool cancelling{false};
    bool done{false};

    HostStartState(pike::EventLoop& loop_ref, ToolPipeline& pipeline_ref,
                   McpConfig cfg, StartOptions options)
        : loop(loop_ref), config(std::move(cfg)), fail_fast(options.fail_fast) {
      impl->pipeline = &pipeline_ref;
      impl->shared_http = options.shared_http;
      impl->on_oauth = std::move(options.on_oauth);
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
      McpHost::StartCallback cb = std::move(on_complete);
      if (cb) {
        cb(std::move(result));
      }
      loop.Complete(op);
    }

    void HandleServerStarted(std::size_t entry_idx, McpResult<void> started) {
      if (done || cancelling) {
        return;
      }
      if (!started.has_value()) {
        const McpProtocolError& proto_err = started.error();
        if (fail_fast) {
          auto self = shared_from_this();
          (void)loop.ScheduleTimerAfter(
              pike::EventLoop::Milliseconds{0},
              [self, err = proto_err.ToError()]() mutable {
                self->Finish(std::unexpected(std::move(err)));
              });
          return;
        }
        RecordStartFailure(impl->entries[entry_idx], proto_err);
      } else {
        impl->entries[entry_idx].snapshot.state = McpServerState::kConnected;
      }
      auto self = shared_from_this();
      (void)loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{0},
                                    [self]() { self->StartNext(); });
    }

    void RegisterAndFinish() {
      for (ServerEntry& entry : impl->entries) {
        if (entry.snapshot.state != McpServerState::kConnected ||
            entry.client == nullptr) {
          continue;
        }
        const Status registered = impl->RegisterConnectedServer(entry);
        if (!registered.has_value() && fail_fast) {
          Finish(std::unexpected(registered.error()));
          return;
        }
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
        ServerEntry entry;
        entry.def = server;
        entry.snapshot = MakeBaseSnapshot(server);
        if (!server.enabled) {
          impl->entries.push_back(std::move(entry));
          continue;
        }

        const std::size_t entry_idx = impl->entries.size();
        impl->entries.push_back(std::move(entry));
        auto self = shared_from_this();

        auto started = impl->StartServerClient(
            loop, impl->entries[entry_idx],
            [self, entry_idx](McpResult<void> res) {
              self->HandleServerStarted(entry_idx, std::move(res));
            });
        if (!started.has_value()) {
          if (fail_fast) {
            Finish(std::unexpected(std::move(started.error())));
            return;
          }
          impl->entries[entry_idx].snapshot.state = McpServerState::kFailed;
          impl->entries[entry_idx].snapshot.error_message =
              started.error().message;
          continue;
        }
        active = std::move(*started);
        return;
      }

      RegisterAndFinish();
    }
  };

  struct ReconnectState : std::enable_shared_from_this<ReconnectState> {
    pike::EventLoop& loop;
    Impl* impl{nullptr};
    std::shared_ptr<bool> alive{};
    std::uint64_t reconnect_id{0};
    std::vector<std::size_t> targets{};
    std::size_t pos{0};
    pike::OpId op{0};
    std::move_only_function<void(Status)> on_complete{};
    pike::AsyncOp active{};
    bool cancelling{false};
    bool done{false};

    ReconnectState(pike::EventLoop& loop_ref, Impl* impl_ptr,
                   std::shared_ptr<bool> alive_flag, std::uint64_t id,
                   std::vector<std::size_t> t, pike::OpId op_id,
                   std::move_only_function<void(Status)> cb)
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

    void HandleReconnectStarted(std::size_t idx, McpResult<void> started) {
      if (done || cancelling) {
        return;
      }
      if (!*alive || idx >= impl->entries.size()) {
        Finish(Fail(ErrorCode::kCancelled, "Operation aborted"));
        return;
      }
      ServerEntry& e = impl->entries[idx];
      if (!started.has_value()) {
        RecordStartFailure(e, started.error());
      } else {
        (void)impl->RegisterConnectedServer(e);
      }
      auto self = shared_from_this();
      (void)loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{0},
                                    [self]() { self->RunNext(); });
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
        ServerEntry& entry = impl->entries[idx];
        impl->UnregisterServerTools(entry);
        entry.client.reset();
        entry.snapshot.error_message.clear();
        entry.snapshot.authorization_url.clear();
        if (!entry.def.enabled) {
          entry.snapshot.state = McpServerState::kDisabled;
          continue;
        }

        auto self = shared_from_this();
        auto started = impl->StartServerClient(
            loop, entry, [self, idx](McpResult<void> res) {
              self->HandleReconnectStarted(idx, std::move(res));
            });
        if (!started.has_value()) {
          entry.snapshot.state = McpServerState::kFailed;
          entry.snapshot.error_message = started.error().message;
          continue;
        }
        active = std::move(*started);
        return;
      }
      Finish(Ok());
    }
  };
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

pike::AsyncOp McpHost::Start(pike::EventLoop& loop, ToolPipeline& pipeline,
                             const McpConfig& config, StartCallback on_complete,
                             StartOptions options) {
  const pike::OpId op = loop.CreateOp();

  auto state = std::make_shared<Impl::HostStartState>(loop, pipeline, config,
                                                      std::move(options));
  state->on_complete = std::move(on_complete);
  state->op = op;
  state->StartNext();

  return pike::AsyncOp{
      .op = op,
      .cancel =
          [state]() {
            if (state->done || state->cancelling) {
              return;
            }
            state->cancelling = true;
            state->active.Cancel();
            state->Finish(Fail(ErrorCode::kCancelled, "Operation aborted"));
          },
  };
}

pike::AsyncOp McpHost::StartFromEnv(pike::EventLoop& loop,
                                    ToolPipeline& pipeline,
                                    StartCallback on_complete,
                                    StartOptions options) {
  auto config = options.config_options != nullptr
                    ? LoadMcpConfig(*options.config_options)
                    : LoadMcpConfig();
  if (!config.has_value()) {
    const pike::OpId op = loop.CreateOp();
    if (on_complete) {
      on_complete(std::unexpected(std::move(config.error())));
    }
    loop.Complete(op);
    return pike::AsyncOp{.op = op};
  }
  return Start(loop, pipeline, *config, std::move(on_complete),
               std::move(options));
}

pike::AsyncOp McpHost::StartAuthenticateHttpServer(
    pike::EventLoop& loop, pike::HttpClient& transport,
    McpHttpServerConfig config,
    std::move_only_function<void(Status)> on_complete,
    std::function<void(std::string_view)> authorization_presenter) {
  const pike::OpId op = loop.CreateOp();
  struct AuthState {
    pike::EventLoop& loop;
    pike::OpId op{0};
    std::unique_ptr<McpHttpClient> client{};
    pike::AsyncOp active{};
    std::move_only_function<void(Status)> on_complete{};
    bool cancelling{false};
    bool done{false};

    void Finish(Status status) {
      if (done) {
        return;
      }
      done = true;
      active = {};
      if (client) {
        client->Stop();
        client.reset();
      }
      if (auto cb = std::move(on_complete)) {
        cb(std::move(status));
      }
      loop.Complete(op);
    }
  };
  auto state = std::make_shared<AuthState>(AuthState{
      .loop = loop,
      .op = op,
      .client = std::make_unique<McpHttpClient>(
          loop, transport, std::move(authorization_presenter)),
      .on_complete = std::move(on_complete),
  });
  McpHttpClient* raw_client = state->client.get();
  pike::AsyncOp started =
      raw_client->Start(std::move(config), [state](McpResult<void> result) {
        if (state->cancelling) {
          return;
        }
        if (!result.has_value()) {
          state->Finish(std::unexpected(result.error().ToError()));
          return;
        }
        state->Finish(Ok());
      });
  if (!state->done) {
    state->active = std::move(started);
  }
  return pike::AsyncOp{
      .op = op,
      .cancel =
          [state]() {
            if (state->done || state->cancelling) {
              return;
            }
            state->cancelling = true;
            state->active.Cancel();
            state->Finish(Fail(ErrorCode::kCancelled, "Operation aborted"));
          },
  };
}

Result<bool> McpHost::RemoveOAuthCredential(std::string_view server_url,
                                            std::string credential_store_path) {
  return McpOAuthSession::RemoveCredential(server_url,
                                           std::move(credential_store_path));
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

pike::AsyncOp McpHost::StartReconnect(
    pike::EventLoop& loop, std::string_view server_name,
    std::move_only_function<void(Status)> on_complete,
    bool enable_if_disabled) {
  const pike::OpId op = loop.CreateOp();
  if (!impl_ || impl_->pipeline == nullptr) {
    if (on_complete) {
      on_complete(Fail(ErrorCode::kInvalidArgument, "MCP host is not active"));
    }
    loop.Complete(op);
    return pike::AsyncOp{.op = op};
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
    return pike::AsyncOp{.op = op};
  }

  const std::uint64_t reconnect_id = impl_->next_reconnect_id++;
  auto state = std::make_shared<Impl::ReconnectState>(
      loop, impl_.get(), impl_->alive, reconnect_id, std::move(targets), op,
      std::move(on_complete));
  auto cancel_fn = [state]() {
    if (state->done || state->cancelling) {
      return;
    }
    state->cancelling = true;
    state->active.Cancel();
    state->Finish(Fail(ErrorCode::kCancelled, "Operation aborted"));
  };
  impl_->active_reconnects.emplace_back(reconnect_id, cancel_fn);
  state->RunNext();

  return pike::AsyncOp{
      .op = op,
      .cancel = std::move(cancel_fn),
  };
}

}  // namespace pike::tools
