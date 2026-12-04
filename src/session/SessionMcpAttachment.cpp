#include "pike/session/SessionMcpAttachment.hpp"

#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/ActiveTaskSlot.hpp"
#include "pike/support/LifetimeGuard.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::session {
namespace {

std::string FormatMcpStartupStatus(
    const std::vector<pike::tools::McpServerSnapshot>& snapshots) {
  if (snapshots.empty()) {
    return {};
  }
  std::size_t connected = 0;
  std::size_t failed = 0;
  std::size_t needs_auth = 0;
  for (const pike::tools::McpServerSnapshot& s : snapshots) {
    switch (s.state) {
      case pike::tools::McpServerState::kConnected:
        ++connected;
        break;
      case pike::tools::McpServerState::kFailed:
        ++failed;
        break;
      case pike::tools::McpServerState::kNeedsAuth:
        ++needs_auth;
        break;
      case pike::tools::McpServerState::kDisabled:
        break;
    }
  }
  if (connected == 0 && failed == 0 && needs_auth == 0) {
    return {};
  }
  std::string msg = "MCP: " + std::to_string(connected) + "/" +
                    std::to_string(snapshots.size()) + " connected";
  if (needs_auth > 0) {
    msg += ", " + std::to_string(needs_auth) + " needs auth";
  }
  if (failed > 0) {
    msg += ", " + std::to_string(failed) + " failed";
  }
  return msg;
}

void MergeMcpServers(
    pike::tools::McpConfig& base,
    const std::vector<pike::tools::McpServerDefinition>& extra) {
  for (const pike::tools::McpServerDefinition& srv : extra) {
    const std::string& name = srv.Name();
    auto it = std::find_if(base.servers.begin(), base.servers.end(),
                           [&name](const pike::tools::McpServerDefinition& d) {
                             return d.Name() == name;
                           });
    if (it != base.servers.end()) {
      *it = srv;
    } else {
      base.servers.push_back(srv);
    }
  }
}

}  // namespace

struct SessionMcpAttachment::Impl {
  struct StartupWaiter {
    pike::OpId op{0};
    bool cancelled{false};
    std::move_only_function<void(Status)> callback{};
  };

  class PortImpl final : public McpRuntimePort {
   public:
    explicit PortImpl(Impl& owner) noexcept : owner_(owner) {}

    std::vector<pike::tools::McpServerSnapshot> SnapshotServers()
        const override {
      return owner_.mcp_host.ServerSnapshots();
    }

    std::string RenderServersSection() const override {
      return owner_.mcp_host.RenderMcpServersSection();
    }

    bool HasTools() const noexcept override {
      return owner_.mcp_host.HasTools();
    }

    std::move_only_function<void()> StartReload(bool project_trusted,
                                                ReloadCallback done) override {
      return owner_.HandleReload(project_trusted, std::move(done));
    }

    std::move_only_function<void()> StartManage(const ManageMcp& command,
                                                ManageCallback done) override {
      return owner_.HandleManage(command, std::move(done));
    }

   private:
    Impl& owner_;
  };

  pike::EventLoop& loop;
  SessionMcpOptions options;
  SessionCoordinator* coordinator{nullptr};
  pike::tools::ToolPipeline* pipeline{nullptr};
  std::string workspace_root{};
  std::string config_dir{};
  std::vector<pike::tools::McpServerDefinition> explicit_servers{};
  pike::tools::McpHost mcp_host{};
  pike::ActiveTaskSlot startup_slot{};
  std::optional<Status> last_startup_status{};
  std::vector<std::shared_ptr<StartupWaiter>> startup_waiters{};
  pike::ActiveTaskSlot reload_slot{};
  pike::ActiveTaskSlot reconnect_slot{};
  std::optional<pike::Error>* sync_start_error{nullptr};
  ReadModelSubscription lifecycle_sub{};
  pike::LifetimeOwner<Impl> lifetime{this};
  bool stopped{false};
  PortImpl port{*this};

  Impl(pike::EventLoop& loop_ref, SessionMcpOptions opts,
       std::vector<pike::tools::McpServerDefinition> explicit_srvs)
      : loop(loop_ref),
        options(std::move(opts)),
        explicit_servers(std::move(explicit_srvs)) {}

  ~Impl() { ShutdownHost(); }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  [[nodiscard]] bool IsMcpDisabled() const noexcept {
    return options.mode != SessionMcpMode::kDiscoverConfig &&
           explicit_servers.empty();
  }

  void FinishStartup(Status status) {
    last_startup_status = status;
    auto waiters = std::move(startup_waiters);
    startup_waiters.clear();
    for (const auto& w : waiters) {
      if (w->cancelled) {
        continue;
      }
      w->cancelled = true;
      auto cb = std::move(w->callback);
      if (cb) {
        cb(status);
      }
      if (w->op != 0) {
        loop.Complete(w->op);
      }
    }
  }

  void ShutdownHost() noexcept {
    if (stopped) {
      return;
    }
    stopped = true;
    lifetime.Invalidate();
    lifecycle_sub.Reset();
    startup_slot.Cancel();
    reload_slot.Cancel();
    reconnect_slot.Cancel();
    FinishStartup(Fail(ErrorCode::kCancelled,
                       "MCP host stopped before startup finished"));
    mcp_host.Stop();
    pipeline = nullptr;
    coordinator = nullptr;
  }

  Result<pike::tools::McpConfig> BuildMcpConfig(bool project_trusted) const {
    pike::tools::McpConfig cfg;
    if (options.mode == SessionMcpMode::kDiscoverConfig) {
      const pike::tools::LoadMcpConfigOptions opts{
          .cwd = workspace_root,
          .config_dir = config_dir,
          .project_trusted = project_trusted,
      };
      PIKE_ASSIGN_OR_RETURN(cfg, pike::tools::LoadMcpConfig(opts));
    }
    if (!explicit_servers.empty()) {
      MergeMcpServers(cfg, explicit_servers);
    }
    return cfg;
  }

  Status Start(bool project_trusted, bool fail_fast) {
    if (IsMcpDisabled() || pipeline == nullptr) {
      last_startup_status = Ok();
      return Ok();
    }
    if (startup_slot.Active()) {
      startup_slot.Cancel();
      FinishStartup(
          Fail(ErrorCode::kCancelled, "MCP startup superseded by restart"));
    }
    last_startup_status.reset();

    auto cfg = BuildMcpConfig(project_trusted);
    if (!cfg.has_value()) {
      if (fail_fast) {
        last_startup_status = std::unexpected(cfg.error());
        return std::unexpected(std::move(cfg.error()));
      }
      if (options.on_diagnostic) {
        options.on_diagnostic(cfg.error().message);
      }
      if (coordinator != nullptr) {
        (void)coordinator->Submit(SessionCommand{ManageMcp{
            .action = McpAction::kSync,
            .status_message = "MCP startup failed: " + cfg.error().message,
        }});
      }
      last_startup_status = Ok();
      return Ok();
    }
    if (cfg->servers.empty()) {
      last_startup_status = Ok();
      return Ok();
    }

    const std::uint64_t gen = startup_slot.Begin();
    const auto weak = lifetime.Weak();
    std::optional<pike::Error> sync_error;
    sync_start_error = &sync_error;
    pike::AsyncOp op = pike::tools::McpHost::Start(
        loop, *pipeline, *cfg,
        [weak, gen, fail_fast](Result<pike::tools::McpHost> res) mutable {
          Impl* self = weak.Get();
          if (self == nullptr || !self->startup_slot.IsCurrent(gen) ||
              self->stopped) {
            if (res.has_value()) {
              res->Stop();
            }
            return;
          }
          self->startup_slot.Clear(gen);

          if (self->coordinator == nullptr) {
            if (res.has_value()) {
              res->Stop();
            }
            self->FinishStartup(
                Fail(ErrorCode::kCancelled, "session detached"));
            return;
          }
          const auto& snap = self->coordinator->Snapshot();
          if (snap.status == SessionStatus::kClosed) {
            if (res.has_value()) {
              res->Stop();
            }
            self->FinishStartup(Fail(ErrorCode::kCancelled, "session closed"));
            return;
          }

          if (!res.has_value()) {
            if (fail_fast) {
              if (self->sync_start_error != nullptr) {
                *self->sync_start_error = res.error();
              }
              self->FinishStartup(std::unexpected(std::move(res.error())));
              return;
            }
            if (self->options.on_diagnostic) {
              self->options.on_diagnostic(res.error().message);
            }
            (void)self->coordinator->Submit(SessionCommand{ManageMcp{
                .action = McpAction::kSync,
                .status_message = "MCP startup failed: " + res.error().message,
            }});
            self->FinishStartup(Ok());
            return;
          }

          self->mcp_host = std::move(*res);
          const auto snapshots = self->mcp_host.ServerSnapshots();
          if (fail_fast) {
            if (self->mcp_host.ToolCount() > 0 || !snapshots.empty()) {
              (void)self->coordinator->Submit(SessionCommand{ManageMcp{
                  .action = McpAction::kSync,
              }});
            }
          } else if (!snapshots.empty() || self->sync_start_error == nullptr) {
            (void)self->coordinator->Submit(SessionCommand{ManageMcp{
                .action = McpAction::kSync,
                .status_message = FormatMcpStartupStatus(snapshots),
            }});
          }
          self->FinishStartup(Ok());
        },
        pike::tools::McpHost::StartOptions{
            .shared_http = options.shared_http,
            .on_oauth = options.on_oauth,
            .fail_fast = fail_fast,
        });
    if (weak.Alive()) {
      sync_start_error = nullptr;
      if (startup_slot.IsCurrent(gen)) {
        startup_slot.AttachOp(gen, std::move(op));
      }
    }
    if (sync_error.has_value()) {
      return std::unexpected(std::move(*sync_error));
    }
    return Ok();
  }

  pike::AsyncOp WatchStartup(
      std::move_only_function<void(Status)> on_complete) {
    if (stopped) {
      if (on_complete) {
        on_complete(Fail(ErrorCode::kCancelled, "MCP host stopped"));
      }
      return {};
    }
    if (!startup_slot.Active()) {
      if (on_complete) {
        on_complete(last_startup_status.value_or(Ok()));
      }
      return {};
    }
    const pike::OpId op = loop.CreateOp();
    auto waiter = std::make_shared<StartupWaiter>();
    waiter->op = op;
    waiter->callback = std::move(on_complete);
    startup_waiters.push_back(waiter);
    const auto weak = lifetime.Weak();
    return pike::AsyncOp{
        .op = op,
        .cancel =
            [weak, waiter]() {
              if (waiter->cancelled) {
                return;
              }
              waiter->cancelled = true;
              waiter->callback = {};
              if (Impl* self = weak.Get()) {
                std::erase(self->startup_waiters, waiter);
                if (waiter->op != 0) {
                  self->loop.Complete(waiter->op);
                }
              }
            },
    };
  }

  std::move_only_function<void()> HandleReload(
      bool project_trusted,
      std::move_only_function<void(Result<std::size_t>)> done) {
    if (startup_slot.Active()) {
      startup_slot.Cancel();
      FinishStartup(
          Fail(ErrorCode::kCancelled, "MCP startup superseded by reload"));
    }
    mcp_host.Stop();
    if (IsMcpDisabled() || pipeline == nullptr || stopped) {
      done(std::size_t{0});
      return {};
    }
    auto cfg = BuildMcpConfig(project_trusted);
    if (!cfg.has_value()) {
      done(std::unexpected(std::move(cfg.error())));
      return {};
    }
    if (cfg->servers.empty()) {
      done(std::size_t{0});
      return {};
    }
    const std::uint64_t gen = reload_slot.Begin();
    const auto weak = lifetime.Weak();
    pike::AsyncOp op = pike::tools::McpHost::Start(
        loop, *pipeline, *cfg,
        [weak, gen,
         done = std::move(done)](Result<pike::tools::McpHost> res) mutable {
          Impl* self = weak.Get();
          if (self == nullptr || !self->reload_slot.IsCurrent(gen) ||
              self->stopped) {
            if (res.has_value()) {
              res->Stop();
            }
            return;
          }
          self->reload_slot.Clear(gen);
          if (!res.has_value()) {
            done(std::unexpected(std::move(res.error())));
            return;
          }
          self->mcp_host = std::move(*res);
          done(self->mcp_host.ToolCount());
        },
        pike::tools::McpHost::StartOptions{
            .shared_http = options.shared_http,
            .on_oauth = options.on_oauth,
        });
    if (!weak.Alive() || !reload_slot.IsCurrent(gen) || !op.cancel) {
      return {};
    }
    reload_slot.AttachOp(gen, std::move(op));
    return [weak, gen]() {
      if (Impl* self = weak.Get();
          self != nullptr && self->reload_slot.IsCurrent(gen)) {
        self->reload_slot.Cancel();
      }
    };
  }

  std::move_only_function<void()> HandleManage(
      const ManageMcp& cmd,
      std::move_only_function<void(Result<std::string>)> done) {
    if (IsMcpDisabled()) {
      done(Fail(ErrorCode::kInvalidArgument, "MCP is disabled"));
      return {};
    }
    if (startup_slot.Active() && cmd.action != McpAction::kSync &&
        cmd.action != McpAction::kStatus) {
      if (cmd.action == McpAction::kReconnect && cmd.server.empty()) {
        bool trusted = false;
        if (coordinator != nullptr) {
          const auto& snap = coordinator->Snapshot();
          trusted = snap.resources.project_trusted;
        }
        return HandleReload(trusted, [done = std::move(done)](
                                         Result<std::size_t> reloaded) mutable {
          if (!reloaded.has_value()) {
            done(std::unexpected(std::move(reloaded.error())));
            return;
          }
          done(std::string{"reconnected all enabled MCP servers"});
        });
      }
      done(Fail(
          ErrorCode::kInvalidArgument,
          "MCP servers are still starting up; retry once startup finishes or "
          "reload resources"));
      return {};
    }
    switch (cmd.action) {
      case McpAction::kSync:
        done(std::string{});
        return {};
      case McpAction::kStatus:
        done(std::string{"MCP status refreshed"});
        return {};
      case McpAction::kDisable: {
        const Status st = mcp_host.DisableServer(cmd.server);
        if (!st.has_value()) {
          done(std::unexpected(st.error()));
          return {};
        }
        done("MCP server '" + cmd.server + "' disabled");
        return {};
      }
      case McpAction::kSetExposure: {
        auto parsed = pike::tools::ParseToolExposure(cmd.exposure);
        if (!parsed.has_value()) {
          done(std::unexpected(parsed.error()));
          return {};
        }
        const Status st = mcp_host.SetServerExposure(cmd.server, *parsed);
        if (!st.has_value()) {
          done(std::unexpected(st.error()));
          return {};
        }
        done("MCP server '" + cmd.server + "' exposure set to " +
             std::string{pike::tools::ToolExposureToString(*parsed)});
        return {};
      }
      case McpAction::kLogout: {
        const auto url = mcp_host.ServerHttpUrl(cmd.server);
        if (!url.has_value()) {
          done(Fail(ErrorCode::kNotFound,
                    "MCP HTTP server '" + cmd.server + "' not found"));
          return {};
        }
        auto removed = pike::tools::McpHost::RemoveOAuthCredential(*url);
        if (!removed.has_value()) {
          done(std::unexpected(removed.error()));
          return {};
        }
        done(*removed
                 ? ("logged out of MCP server '" + cmd.server + "'")
                 : ("no stored OAuth credentials for '" + cmd.server + "'"));
        return {};
      }
      case McpAction::kEnable:
      case McpAction::kReconnect: {
        const bool enable = cmd.action == McpAction::kEnable;
        const std::uint64_t gen = reconnect_slot.Begin();
        const auto weak = lifetime.Weak();
        pike::AsyncOp op = mcp_host.StartReconnect(
            loop, cmd.server,
            [weak, gen, server = cmd.server, enable,
             done = std::move(done)](Status st) mutable {
              Impl* self = weak.Get();
              if (self == nullptr || !self->reconnect_slot.IsCurrent(gen) ||
                  self->stopped) {
                return;
              }
              self->reconnect_slot.Clear(gen);
              if (!st.has_value()) {
                done(std::unexpected(st.error()));
                return;
              }
              if (server.empty()) {
                done(std::string{"reconnected all enabled MCP servers"});
              } else if (enable) {
                done("enabled MCP server '" + server + "'");
              } else {
                done("reconnected MCP server '" + server + "'");
              }
            },
            enable);
        if (!weak.Alive() || !reconnect_slot.IsCurrent(gen) || !op.cancel) {
          return {};
        }
        reconnect_slot.AttachOp(gen, std::move(op));
        return [weak, gen]() {
          if (Impl* self = weak.Get();
              self != nullptr && self->reconnect_slot.IsCurrent(gen)) {
            self->reconnect_slot.Cancel();
          }
        };
      }
    }
    return {};
  }
};

SessionMcpAttachment::SessionMcpAttachment(
    pike::EventLoop& loop, SessionMcpOptions options,
    std::vector<pike::tools::McpServerDefinition> explicit_servers)
    : impl_(std::make_unique<Impl>(loop, std::move(options),
                                   std::move(explicit_servers))) {}

SessionMcpAttachment::~SessionMcpAttachment() = default;

McpRuntimePort& SessionMcpAttachment::Port() noexcept { return impl_->port; }

void SessionMcpAttachment::BindSession(SessionCoordinator& coordinator,
                                       pike::tools::ToolPipeline& pipeline,
                                       std::string default_workspace_root) {
  const auto& snap = coordinator.Snapshot();
  impl_->coordinator = &coordinator;
  impl_->pipeline = &pipeline;
  if (!snap.cwd.empty()) {
    impl_->workspace_root = snap.cwd;
  } else {
    impl_->workspace_root = std::move(default_workspace_root);
  }
  impl_->config_dir = !snap.resources.config_dir.empty()
                          ? snap.resources.config_dir
                          : impl_->options.default_config_dir;

  const auto weak = impl_->lifetime.Weak();
  impl_->lifecycle_sub =
      coordinator.Subscribe([weak](const ReadModelEvent& ev) {
        Impl* self = weak.Get();
        if (self == nullptr || self->stopped) {
          return;
        }
        const auto* patch = std::get_if<ReadModelPatch>(&ev);
        if (patch == nullptr) {
          return;
        }
        if (std::holds_alternative<SessionClosed>(patch->payload)) {
          self->ShutdownHost();
        } else if (const auto* rep =
                       std::get_if<SessionReplaced>(&patch->payload)) {
          if (!rep->cwd.empty()) {
            self->workspace_root = rep->cwd;
          }
        }
      });
}

Status SessionMcpAttachment::Start(bool project_trusted, bool fail_fast) {
  return impl_->Start(project_trusted, fail_fast);
}

pike::AsyncOp SessionMcpAttachment::WatchStartup(
    std::move_only_function<void(Status)> on_complete) {
  return impl_->WatchStartup(std::move(on_complete));
}

}  // namespace pike::session
