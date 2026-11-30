#include "pike/tools/McpHost.hpp"

#include "McpAsync.hpp"
#include "McpHttpClient.hpp"
#include "McpOAuth.hpp"
#include "McpStdioClient.hpp"
#include "McpToolSource.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/LifetimeGuard.hpp"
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
  if (exposure == ToolExposure::kDirect) return 2;
  if (exposure == ToolExposure::kDeferred) return 1;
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

  // Destruction order: owned_http outlives clients; Stop() unregisters tools
  // first.
  std::unique_ptr<pike::HttpClient> owned_http{};
  pike::HttpClient* shared_http{nullptr};
  OAuthPromptCallback on_oauth{};
  std::vector<ServerEntry> entries{};
  ToolPipeline* pipeline{nullptr};
  pike::EventLoop* event_loop{nullptr};
  std::vector<std::string> resource_tools{};
  pike::LifetimeOwner<Impl> lifetime{this};
  std::vector<std::pair<std::uint64_t, std::move_only_function<void()>>>
      active_reconnects{};
  std::uint64_t next_reconnect_id{1};

  Result<pike::HttpClient*> EnsureHttpClient(pike::EventLoop& loop) {
    if (shared_http != nullptr) return shared_http;
    if (!owned_http) {
      PIKE_ASSIGN_OR_RETURN(pike::HttpClient created,
                            pike::HttpClient::Create(loop));
      owned_http = std::make_unique<pike::HttpClient>(std::move(created));
    }
    return owned_http.get();
  }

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
          if (cb) cb(server_name, url);
        });
    McpHttpClient* raw = client.get();
    entry.client = std::move(client);
    return raw->Start(entry.def.http, std::move(on_started));
  }

  Status RegisterConnectedServer(ServerEntry& entry) {
    const Status reg =
        RegisterMcpTools(*pipeline, *entry.client,
                         McpToolRegistrationOptions{
                             .default_exposure = entry.def.exposure,
                             .tool_exposure = entry.def.tool_exposure,
                             .server_description = entry.def.description,
                             .registered_names_out = &entry.registered_tools,
                         });
    if (!reg.has_value()) {
      entry.snapshot.state = McpServerState::kFailed;
      entry.snapshot.error_message = reg.error().message;
      entry.client.reset();
      return reg;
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
                                 const McpProtocolError& err) {
    const bool is_http = entry.def.transport == McpTransport::kHttp;
    entry.snapshot.state = (is_http && err.kind == McpErrorKind::kAuthRequired)
                               ? McpServerState::kNeedsAuth
                               : McpServerState::kFailed;
    entry.snapshot.error_message = err.ToError().message;
    if (is_http) entry.snapshot.authorization_url = err.authorization_url;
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
    if (pipeline == nullptr) return;
    bool has_deferred = false;
    std::vector<McpToolSource*> resource_sources;
    ToolExposure widest = ToolExposure::kHidden;

    for (const ServerEntry& entry : entries) {
      if (entry.snapshot.state != McpServerState::kConnected ||
          entry.client == nullptr || !entry.client->Running()) {
        continue;
      }
      if (entry.def.exposure != ToolExposure::kHidden &&
          entry.client->HasResources()) {
        resource_sources.push_back(entry.client.get());
        if (ExposureRank(entry.def.exposure) > ExposureRank(widest)) {
          widest = entry.def.exposure;
        }
      }
      for (const McpToolDescriptor& tool : entry.client->Tools()) {
        if (ResolveMcpToolExposure(entry.def.exposure, entry.def.tool_exposure,
                                   tool.name) == ToolExposure::kDeferred) {
          has_deferred = true;
        }
      }
    }
    if (!resource_sources.empty() && widest != ToolExposure::kHidden) {
      if (auto reg = RegisterMcpResourceTools(
              *event_loop, *pipeline, std::move(resource_sources), widest);
          reg.has_value()) {
        resource_tools = std::move(*reg);
        if (widest == ToolExposure::kDeferred) has_deferred = true;
      }
    }
    pipeline->ApplyMcpAutoActivation(has_deferred);
  }

  void RemoveActiveReconnect(std::uint64_t id) noexcept {
    active_reconnects.erase(
        std::remove_if(active_reconnects.begin(), active_reconnects.end(),
                       [id](const auto& pair) { return pair.first == id; }),
        active_reconnects.end());
  }

  void Stop() noexcept {
    lifetime.Invalidate();
    auto cancels = std::move(active_reconnects);
    active_reconnects.clear();
    for (auto& [id, cancel] : cancels) {
      (void)id;
      if (cancel) cancel();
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

pike::AsyncOp McpHost::Start(pike::EventLoop& loop, ToolPipeline& pipeline,
                             const McpConfig& config, StartCallback on_complete,
                             StartOptions options) {
  auto run = [](pike::EventLoop& lp, ToolPipeline& pl, McpConfig cfg,
                StartOptions opts) -> pike::Task<Result<McpHost>> {
    auto impl = std::make_unique<Impl>();
    impl->pipeline = &pl;
    impl->event_loop = &lp;
    impl->shared_http = opts.shared_http;
    impl->on_oauth = std::move(opts.on_oauth);
    const bool fail_fast = opts.fail_fast;

    for (const McpServerDefinition& server : cfg.servers) {
      Impl::ServerEntry entry{.def = server,
                              .snapshot = MakeBaseSnapshot(server)};
      if (!server.enabled) {
        impl->entries.push_back(std::move(entry));
        continue;
      }
      const std::size_t idx = impl->entries.size();
      impl->entries.push_back(std::move(entry));

      if (server.transport == McpTransport::kHttp) {
        if (auto http = impl->EnsureHttpClient(lp); !http.has_value()) {
          if (fail_fast) {
            impl->Stop();
            co_return std::unexpected(std::move(http.error()));
          }
          impl->entries[idx].snapshot.state = McpServerState::kFailed;
          impl->entries[idx].snapshot.error_message = http.error().message;
          continue;
        }
      }

      auto outcome = co_await detail::AwaitOp<McpResult<void>>(
          [&](auto cb) -> pike::AsyncOp {
            auto started =
                impl->StartServerClient(lp, impl->entries[idx], std::move(cb));
            return started.has_value() ? std::move(*started) : pike::AsyncOp{};
          });
      // Yield one reactor tick so HttpClient/ProcDriver callbacks unwind before
      // destroying or advancing to the next server.
      (void)co_await pike::Sleep(lp, pike::EventLoop::Milliseconds{0});
      if (!outcome.has_value()) {
        if (fail_fast) {
          pike::Error err = outcome.error().ToError();
          impl->Stop();
          co_return std::unexpected(std::move(err));
        }
        Impl::RecordStartFailure(impl->entries[idx], outcome.error());
      } else {
        impl->entries[idx].snapshot.state = McpServerState::kConnected;
      }
    }

    for (Impl::ServerEntry& entry : impl->entries) {
      if (entry.snapshot.state != McpServerState::kConnected ||
          entry.client == nullptr) {
        continue;
      }
      const Status reg = impl->RegisterConnectedServer(entry);
      if (!reg.has_value() && fail_fast) {
        impl->Stop();
        co_return std::unexpected(reg.error());
      }
    }
    impl->RebuildResourceToolsAndAutoActivation();
    co_return McpHost{std::move(impl)};
  };

  return detail::LaunchCancelableTask<Result<McpHost>>(
      loop, run(loop, pipeline, config, std::move(options)),
      std::move(on_complete), []() -> Result<McpHost> {
        return Fail(ErrorCode::kCancelled, "Operation aborted");
      });
}

pike::AsyncOp McpHost::StartFromEnv(pike::EventLoop& loop,
                                    ToolPipeline& pipeline,
                                    StartCallback on_complete,
                                    StartOptions options) {
  auto config = options.config_options != nullptr
                    ? LoadMcpConfig(*options.config_options)
                    : LoadMcpConfig();
  if (!config.has_value()) {
    return detail::CompleteNow<Result<McpHost>>(
        loop, on_complete, std::unexpected(std::move(config.error())));
  }
  return Start(loop, pipeline, *config, std::move(on_complete),
               std::move(options));
}

pike::AsyncOp McpHost::StartAuthenticateHttpServer(
    pike::EventLoop& loop, pike::HttpClient& transport,
    McpHttpServerConfig config,
    std::move_only_function<void(Status)> on_complete,
    std::function<void(std::string_view)> authorization_presenter) {
  auto run = [](pike::EventLoop& lp, pike::HttpClient& tr,
                McpHttpServerConfig cfg,
                std::function<void(std::string_view)> presenter)
      -> pike::Task<Status> {
    auto client = std::make_unique<McpHttpClient>(lp, tr, std::move(presenter));
    auto res = co_await detail::AwaitOp<McpResult<void>>(
        [raw = client.get(), cfg = std::move(cfg)](auto cb) mutable {
          return raw->Start(std::move(cfg), std::move(cb));
        });
    client->Stop();
    if (!res.has_value()) co_return std::unexpected(res.error().ToError());
    co_return Ok();
  };
  return detail::LaunchCancelableTask<Status>(
      loop,
      run(loop, transport, std::move(config),
          std::move(authorization_presenter)),
      std::move(on_complete), []() -> Status {
        return Fail(ErrorCode::kCancelled, "Operation aborted");
      });
}

Result<bool> McpHost::RemoveOAuthCredential(std::string_view server_url,
                                            std::string credential_store_path) {
  return McpOAuthSession::RemoveCredential(server_url,
                                           std::move(credential_store_path));
}

void McpHost::Stop() noexcept {
  if (impl_) impl_->Stop();
}

std::size_t McpHost::ServerCount() const noexcept {
  if (!impl_) return 0;
  std::size_t count = 0;
  for (const auto& e : impl_->entries) {
    if (e.snapshot.state == McpServerState::kConnected) ++count;
  }
  return count;
}

std::size_t McpHost::ToolCount() const noexcept {
  if (!impl_) return 0;
  std::size_t count = impl_->resource_tools.size();
  for (const auto& e : impl_->entries) count += e.registered_tools.size();
  return count;
}

std::vector<McpServerSnapshot> McpHost::ServerSnapshots() const {
  std::vector<McpServerSnapshot> out;
  if (!impl_) return out;
  out.reserve(impl_->entries.size());
  for (const auto& e : impl_->entries) out.push_back(e.snapshot);
  return out;
}

std::string McpHost::RenderMcpServersSection() const {
  if (!impl_) return {};
  std::vector<std::string> lines;
  bool any_resources = false;
  for (const auto& e : impl_->entries) {
    if (e.snapshot.state != McpServerState::kConnected ||
        e.def.exposure == ToolExposure::kHidden) {
      continue;
    }
    std::string line = "- " + e.snapshot.name + " (namespace `" +
                       McpNamespace(e.snapshot.name) + "`, " +
                       std::to_string(e.snapshot.tool_count) + " tools, " +
                       std::string{ToolExposureToString(e.def.exposure)} + ")";
    if (!e.snapshot.summary.empty()) line += ": " + e.snapshot.summary;
    lines.push_back(std::move(line));
    if (e.snapshot.has_resources) any_resources = true;
  }
  if (lines.empty()) return {};
  std::string section = "MCP Servers:\n";
  for (const auto& l : lines) {
    section += l;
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
  if (!impl_) return std::nullopt;
  for (const auto& e : impl_->entries) {
    if (e.def.Name() == server_name && e.def.transport == McpTransport::kHttp) {
      return e.def.http.url;
    }
  }
  return std::nullopt;
}

Status McpHost::SetServerExposure(std::string_view server_name,
                                  ToolExposure exposure) {
  if (!impl_ || impl_->pipeline == nullptr) {
    return Fail(ErrorCode::kInvalidArgument, "MCP host is not active");
  }
  for (auto& e : impl_->entries) {
    if (e.def.Name() != server_name) continue;
    e.def.exposure = exposure;
    e.snapshot.exposure = exposure;
    if (e.client != nullptr && e.client->Running()) {
      const auto& raw_tools = e.client->Tools();
      for (std::size_t i = 0;
           i < e.registered_tools.size() && i < raw_tools.size(); ++i) {
        (void)impl_->pipeline->UpdateToolExposure(
            e.registered_tools[i],
            ResolveMcpToolExposure(exposure, e.def.tool_exposure,
                                   raw_tools[i].name));
      }
    }
    impl_->RebuildResourceToolsAndAutoActivation();
    return Ok();
  }
  return Fail(ErrorCode::kNotFound,
              "unknown MCP server '" + std::string{server_name} + "'");
}

Status McpHost::DisableServer(std::string_view server_name) {
  if (!impl_)
    return Fail(ErrorCode::kInvalidArgument, "MCP host is not active");
  for (auto& e : impl_->entries) {
    if (e.def.Name() != server_name) continue;
    impl_->UnregisterServerTools(e);
    e.client.reset();
    e.def.enabled = false;
    e.snapshot.enabled = false;
    e.snapshot.state = McpServerState::kDisabled;
    e.snapshot.has_resources = false;
    e.snapshot.error_message.clear();
    e.snapshot.authorization_url.clear();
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
  if (!impl_ || impl_->pipeline == nullptr) {
    return detail::CompleteNow<Status>(
        loop, on_complete,
        Fail(ErrorCode::kInvalidArgument, "MCP host is not active"));
  }

  std::vector<std::size_t> targets;
  for (std::size_t i = 0; i < impl_->entries.size(); ++i) {
    auto& e = impl_->entries[i];
    if (!server_name.empty()) {
      if (e.def.Name() == server_name) {
        if (enable_if_disabled) {
          e.def.enabled = true;
          e.snapshot.enabled = true;
        }
        targets.push_back(i);
        break;
      }
    } else if (e.def.enabled) {
      targets.push_back(i);
    }
  }
  if (!server_name.empty() && targets.empty()) {
    return detail::CompleteNow<Status>(
        loop, on_complete,
        Fail(ErrorCode::kNotFound,
             "unknown MCP server '" + std::string{server_name} + "'"));
  }

  const std::uint64_t reconnect_id = impl_->next_reconnect_id++;
  const auto weak = impl_->lifetime.Weak();
  auto run = [](pike::EventLoop& lp, pike::WeakHandle<Impl> owner,
                std::uint64_t id,
                std::vector<std::size_t> idxs) -> pike::Task<Status> {
    for (const std::size_t idx : idxs) {
      Impl* impl = owner.Get();
      if (impl == nullptr) {
        co_return Fail(ErrorCode::kCancelled, "Operation aborted");
      }
      if (idx >= impl->entries.size()) continue;
      Impl::ServerEntry& entry = impl->entries[idx];
      impl->UnregisterServerTools(entry);
      entry.client.reset();
      entry.snapshot.error_message.clear();
      entry.snapshot.authorization_url.clear();
      if (!entry.def.enabled) {
        entry.snapshot.state = McpServerState::kDisabled;
        continue;
      }
      if (entry.def.transport == McpTransport::kHttp) {
        if (auto http = impl->EnsureHttpClient(lp); !http.has_value()) {
          entry.snapshot.state = McpServerState::kFailed;
          entry.snapshot.error_message = http.error().message;
          continue;
        }
      }
      auto started =
          co_await detail::AwaitOp<McpResult<void>>([impl, &lp, idx](auto cb) {
            auto r =
                impl->StartServerClient(lp, impl->entries[idx], std::move(cb));
            return r.has_value() ? std::move(*r) : pike::AsyncOp{};
          });
      impl = owner.Get();
      if (impl == nullptr || idx >= impl->entries.size()) {
        co_return Fail(ErrorCode::kCancelled, "Operation aborted");
      }
      if (!started.has_value()) {
        Impl::RecordStartFailure(impl->entries[idx], started.error());
      } else {
        (void)impl->RegisterConnectedServer(impl->entries[idx]);
      }
      (void)co_await pike::Sleep(lp, pike::EventLoop::Milliseconds{0});
    }
    if (Impl* impl = owner.Get()) {
      impl->RemoveActiveReconnect(id);
      impl->RebuildResourceToolsAndAutoActivation();
    }
    co_return Ok();
  };

  pike::AsyncOp op = detail::LaunchCancelableTask<Status>(
      loop, run(loop, weak, reconnect_id, std::move(targets)),
      std::move(on_complete), [weak, reconnect_id]() -> Status {
        if (Impl* impl = weak.Get()) {
          impl->RemoveActiveReconnect(reconnect_id);
          impl->RebuildResourceToolsAndAutoActivation();
        }
        return Fail(ErrorCode::kCancelled, "Operation aborted");
      });
  if (op.cancel) {
    auto shared_cancel =
        std::make_shared<std::move_only_function<void()>>(std::move(op.cancel));
    op.cancel = [shared_cancel]() {
      if (auto fn = std::move(*shared_cancel)) fn();
    };
    impl_->active_reconnects.emplace_back(reconnect_id, [shared_cancel]() {
      if (auto fn = std::move(*shared_cancel)) fn();
    });
  }
  return op;
}

}  // namespace pike::tools
