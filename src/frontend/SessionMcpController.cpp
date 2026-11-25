#include "SessionMcpController.hpp"

#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::frontend {
namespace {

constexpr glz::opts kLenient{.error_on_unknown_keys = false};

bool IsValidMcpServerName(std::string_view name) noexcept {
  if (name.empty() || name.size() > 64) {
    return false;
  }
  return std::all_of(name.begin(), name.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
  });
}

std::string ScopeToString(pike::tools::McpConfigScope scope) {
  switch (scope) {
    case pike::tools::McpConfigScope::kUser:
      return "user";
    case pike::tools::McpConfigScope::kProject:
      return "project";
    case pike::tools::McpConfigScope::kExplicit:
      return "explicit";
  }
  return "user";
}

std::string StateToString(pike::tools::McpServerState state) {
  switch (state) {
    case pike::tools::McpServerState::kConnected:
      return "connected";
    case pike::tools::McpServerState::kDisabled:
      return "disabled";
    case pike::tools::McpServerState::kFailed:
      return "failed";
    case pike::tools::McpServerState::kNeedsAuth:
      return "needs-auth";
  }
  return "failed";
}

std::vector<pike::session::ReadMcpServer> ProjectMcpServers(
    const pike::tools::McpHost& host) {
  const auto snapshots = host.ServerSnapshots();
  std::vector<pike::session::ReadMcpServer> out;
  out.reserve(snapshots.size());
  for (const pike::tools::McpServerSnapshot& s : snapshots) {
    out.push_back(pike::session::ReadMcpServer{
        .name = s.name,
        .scope = ScopeToString(s.scope),
        .source_path = s.source_path,
        .override_path = s.override_path,
        .transport =
            s.transport == pike::tools::McpTransport::kStdio ? "stdio" : "http",
        .enabled = s.enabled,
        .exposure = std::string{pike::tools::ToolExposureToString(s.exposure)},
        .state = StateToString(s.state),
        .tool_count = s.tool_count,
        .has_resources = s.has_resources,
        .summary = s.summary,
        .error_message = s.error_message,
        .authorization_url = s.authorization_url,
    });
  }
  return out;
}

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

pike::Result<std::vector<std::pair<std::string, std::string>>> ParseKeyValueMap(
    const glz::generic& node, std::string_view field_label) {
  std::vector<std::pair<std::string, std::string>> pairs;
  if (node.is_null()) {
    return pairs;
  }
  if (node.is_object()) {
    for (const auto& [k, v] : node.get_object()) {
      if (!v.is_string()) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "MCP server " + std::string{field_label} +
                              " values must be strings");
      }
      pairs.emplace_back(k, pike::tools::ExpandMcpEnvVars(v.get_string()));
    }
    return pairs;
  }
  if (node.is_array()) {
    for (const glz::generic& item : node.get_array()) {
      if (!item.is_object() || !item.contains("name") ||
          !item["name"].is_string() || !item.contains("value") ||
          !item["value"].is_string()) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "MCP server " + std::string{field_label} +
                              " array entries require string name and value");
      }
      pairs.emplace_back(
          item["name"].get_string(),
          pike::tools::ExpandMcpEnvVars(item["value"].get_string()));
    }
    return pairs;
  }
  return pike::Fail(pike::ErrorCode::kInvalidArgument,
                    "MCP server " + std::string{field_label} +
                        " must be an object or array of {name, value}");
}

pike::Result<pike::tools::McpServerDefinition> ParseSingleAcpMcpServer(
    std::string name, const glz::generic& obj) {
  if (!obj.is_object()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "MCP server entry must be a JSON object");
  }
  if (name.empty() && obj.contains("name") && obj["name"].is_string()) {
    name = obj["name"].get_string();
  }
  if (!IsValidMcpServerName(name)) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "invalid MCP server name '" + name +
                          "' (expected [A-Za-z0-9_-]{1,64})");
  }

  pike::tools::McpServerDefinition def;
  def.scope = pike::tools::McpConfigScope::kExplicit;
  def.source_path = "acp:session/new";
  def.exposure = pike::tools::ToolExposure::kDirect;
  if (obj.contains("enabled") && obj["enabled"].is_boolean()) {
    def.enabled = obj["enabled"].get_boolean();
  }
  if (obj.contains("description") && obj["description"].is_string()) {
    def.description = obj["description"].get_string();
  }
  if (obj.contains("exposure") && obj["exposure"].is_string()) {
    PIKE_ASSIGN_OR_RETURN(def.exposure, pike::tools::ParseToolExposure(
                                            obj["exposure"].get_string()));
  }

  const bool has_url = obj.contains("url") && obj["url"].is_string() &&
                       !obj["url"].get_string().empty();
  const bool has_cmd = obj.contains("command") && obj["command"].is_string() &&
                       !obj["command"].get_string().empty();
  if (has_url == has_cmd) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "MCP server '" + name + "' must specify either 'command' or 'url'");
  }

  if (has_cmd) {
    def.transport = pike::tools::McpTransport::kStdio;
    def.stdio.name = name;
    def.stdio.argv.push_back(
        pike::tools::ExpandMcpEnvVars(obj["command"].get_string()));
    if (obj.contains("args")) {
      if (!obj["args"].is_array()) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "MCP server '" + name + "' args must be an array");
      }
      for (const glz::generic& a : obj["args"].get_array()) {
        if (!a.is_string()) {
          return pike::Fail(
              pike::ErrorCode::kInvalidArgument,
              "MCP server '" + name + "' args entries must be strings");
        }
        def.stdio.argv.push_back(pike::tools::ExpandMcpEnvVars(a.get_string()));
      }
    }
    if (obj.contains("cwd") && obj["cwd"].is_string()) {
      def.stdio.cwd = pike::tools::ExpandMcpEnvVars(obj["cwd"].get_string());
    }
    if (obj.contains("env")) {
      PIKE_ASSIGN_OR_RETURN(def.stdio.env, ParseKeyValueMap(obj["env"], "env"));
    }
    return def;
  }

  const std::string url =
      pike::tools::ExpandMcpEnvVars(obj["url"].get_string());
  if (!url.starts_with("http://") && !url.starts_with("https://")) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "MCP HTTP server '" + name +
                          "' url must start with http:// or https://");
  }
  def.transport = pike::tools::McpTransport::kHttp;
  def.http.name = name;
  def.http.url = url;
  if (obj.contains("headers")) {
    PIKE_ASSIGN_OR_RETURN(def.http.headers,
                          ParseKeyValueMap(obj["headers"], "headers"));
  }
  return def;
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

pike::Result<std::vector<pike::tools::McpServerDefinition>> ParseAcpMcpServers(
    std::string_view raw_json) {
  std::vector<pike::tools::McpServerDefinition> out;
  const std::size_t first = raw_json.find_first_not_of(" \t\r\n");
  if (first == std::string_view::npos) {
    return out;
  }
  const std::string_view trimmed = raw_json.substr(first);
  if (trimmed == "null") {
    return out;
  }

  glz::generic doc{};
  if (const auto ec = glz::read<kLenient>(doc, trimmed); ec) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "invalid mcpServers JSON: " + glz::format_error(ec, trimmed));
  }
  if (doc.is_null()) {
    return out;
  }
  if (doc.is_array()) {
    for (const glz::generic& item : doc.get_array()) {
      PIKE_ASSIGN_OR_RETURN(pike::tools::McpServerDefinition def,
                            ParseSingleAcpMcpServer({}, item));
      out.push_back(std::move(def));
    }
    return out;
  }
  if (doc.is_object()) {
    for (const auto& [key, val] : doc.get_object()) {
      PIKE_ASSIGN_OR_RETURN(pike::tools::McpServerDefinition def,
                            ParseSingleAcpMcpServer(key, val));
      out.push_back(std::move(def));
    }
    return out;
  }
  return pike::Fail(pike::ErrorCode::kInvalidArgument,
                    "mcpServers must be a JSON array or object");
}

struct SessionMcpController::Impl {
  struct PendingStartup {
    pike::AsyncOp op{};
    std::shared_ptr<bool> finished{};

    [[nodiscard]] bool IsPending() const noexcept {
      return finished != nullptr && !*finished;
    }

    void Clear() {
      op = {};
      finished.reset();
    }

    void Cancel() {
      if (finished != nullptr) {
        *finished = true;
        finished.reset();
      }
      pike::AsyncOp pending = std::move(op);
      op = {};
      pending.Cancel();
    }
  };

  struct Attachment {
    class Port final : public pike::session::McpRuntimePort {
     public:
      explicit Port(Attachment& owner) noexcept : owner_(owner) {}

      std::vector<pike::session::ReadMcpServer> SnapshotServers()
          const override {
        return ProjectMcpServers(owner_.mcp_host);
      }

      std::string RenderServersSection() const override {
        return owner_.mcp_host.RenderMcpServersSection();
      }

      bool HasTools() const noexcept override {
        return owner_.mcp_host.HasTools();
      }

      std::move_only_function<void()> StartReload(
          bool project_trusted, ReloadCallback done) override {
        return owner_.HandleReload(project_trusted, std::move(done));
      }

      std::move_only_function<void()> StartManage(
          const pike::session::ManageMcp& command,
          ManageCallback done) override {
        return owner_.HandleManage(command, std::move(done));
      }

     private:
      Attachment& owner_;
    };

    Impl& controller;
    pike::session::SessionCoordinator* coordinator{nullptr};
    pike::tools::ToolPipeline* pipeline{nullptr};
    std::string workspace_root{};
    std::string config_dir{};
    std::vector<pike::tools::McpServerDefinition> explicit_servers{};
    pike::tools::McpHost mcp_host{};
    PendingStartup startup{};
    pike::AsyncOp active_reload_op{};
    pike::AsyncOp active_reconnect_op{};
    pike::session::ReadModelSubscription lifecycle_sub{};
    std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
    bool stopped{false};
    Port port{*this};

    explicit Attachment(Impl& ctrl) noexcept : controller(ctrl) {}

    ~Attachment() { ShutdownHost(); }

    Attachment(const Attachment&) = delete;
    Attachment& operator=(const Attachment&) = delete;
    Attachment(Attachment&&) = delete;
    Attachment& operator=(Attachment&&) = delete;

    void ShutdownHost() noexcept {
      if (stopped) {
        return;
      }
      stopped = true;
      *alive = false;
      lifecycle_sub.Reset();
      startup.Cancel();
      active_reload_op.Cancel();
      active_reconnect_op.Cancel();
      mcp_host.Stop();
      pipeline = nullptr;
    }

    pike::Result<pike::tools::McpConfig> BuildMcpConfig(
        bool project_trusted) const {
      pike::tools::McpConfig cfg;
      if (!controller.options.no_mcp) {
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

    pike::Status StartSync(bool project_trusted) {
      if ((controller.options.no_mcp && explicit_servers.empty()) ||
          pipeline == nullptr) {
        return pike::Ok();
      }
      PIKE_ASSIGN_OR_RETURN(const pike::tools::McpConfig cfg,
                            BuildMcpConfig(project_trusted));
      if (cfg.servers.empty()) {
        return pike::Ok();
      }
      std::optional<pike::Result<pike::tools::McpHost>> mcp_result{};
      pike::AsyncOp mcp_op = pike::tools::McpHost::Start(
          controller.engine.Loop(), *pipeline, cfg,
          [&mcp_result](pike::Result<pike::tools::McpHost> res) {
            mcp_result = std::move(res);
          },
          pike::tools::McpHost::StartOptions{
              .shared_http = controller.options.shared_http,
              .on_oauth = controller.options.on_oauth,
          });
      if (!mcp_result.has_value()) {
        const pike::Status pumped = controller.engine.Loop().RunUntil(
            mcp_op.op, pike::EventLoop::Now() + std::chrono::minutes{10});
        if (!pumped.has_value()) {
          mcp_op.Cancel();
          return std::unexpected(pumped.error());
        }
      }
      if (!mcp_result.has_value()) {
        return pike::Fail(pike::ErrorCode::kInternal,
                          "MCP host startup completed without a result");
      }
      if (!mcp_result->has_value()) {
        return std::unexpected(std::move(mcp_result->error()));
      }
      mcp_host = std::move(**mcp_result);
      if (coordinator != nullptr &&
          (mcp_host.ToolCount() > 0 || !mcp_host.ServerSnapshots().empty())) {
        (void)coordinator->Submit(
            pike::session::SessionCommand{pike::session::ManageMcp{
                .action = pike::session::McpAction::kSync,
            }});
      }
      return pike::Ok();
    }

    void StartAsync(bool project_trusted) {
      if ((controller.options.no_mcp && explicit_servers.empty()) ||
          pipeline == nullptr) {
        return;
      }
      startup.Cancel();
      auto cfg = BuildMcpConfig(project_trusted);
      if (!cfg.has_value()) {
        if (controller.options.on_diagnostic) {
          controller.options.on_diagnostic(cfg.error().message);
        }
        if (coordinator != nullptr) {
          (void)coordinator->Submit(
              pike::session::SessionCommand{pike::session::ManageMcp{
                  .action = pike::session::McpAction::kSync,
                  .status_message =
                      "MCP startup failed: " + cfg.error().message,
              }});
        }
        return;
      }
      if (cfg->servers.empty()) {
        return;
      }
      auto finished = std::make_shared<bool>(false);
      auto in_sync_call = std::make_shared<bool>(true);
      startup.finished = finished;
      const std::shared_ptr<bool> alive_ref = alive;
      startup.op = pike::tools::McpHost::Start(
          controller.engine.Loop(), *pipeline, *cfg,
          [this, alive_ref, finished,
           in_sync_call](pike::Result<pike::tools::McpHost> res) mutable {
            if (!*alive_ref || *finished || stopped) {
              if (res.has_value()) {
                res->Stop();
              }
              return;
            }
            *finished = true;
            startup.Clear();

            if (coordinator == nullptr) {
              if (res.has_value()) {
                res->Stop();
              }
              return;
            }
            const auto& snap = coordinator->Snapshot();
            if (snap.status == pike::session::SessionStatus::kClosed) {
              if (res.has_value()) {
                res->Stop();
              }
              return;
            }

            if (!res.has_value()) {
              if (controller.options.on_diagnostic) {
                controller.options.on_diagnostic(res.error().message);
              }
              (void)coordinator->Submit(
                  pike::session::SessionCommand{pike::session::ManageMcp{
                      .action = pike::session::McpAction::kSync,
                      .status_message =
                          "MCP startup failed: " + res.error().message,
                  }});
              return;
            }

            mcp_host = std::move(*res);
            const auto snapshots = mcp_host.ServerSnapshots();
            if (snapshots.empty() && *in_sync_call) {
              return;
            }
            (void)coordinator->Submit(
                pike::session::SessionCommand{pike::session::ManageMcp{
                    .action = pike::session::McpAction::kSync,
                    .status_message = FormatMcpStartupStatus(snapshots),
                }});
          },
          pike::tools::McpHost::StartOptions{
              .shared_http = controller.options.shared_http,
              .on_oauth = controller.options.on_oauth,
              .fail_fast = false,
          });
      *in_sync_call = false;
      if (*finished) {
        startup.Clear();
      }
    }

    std::move_only_function<void()> HandleReload(
        bool project_trusted,
        std::move_only_function<void(pike::Result<std::size_t>)> done) {
      startup.Cancel();
      mcp_host.Stop();
      if ((controller.options.no_mcp && explicit_servers.empty()) ||
          pipeline == nullptr || stopped) {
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
      active_reload_op.Cancel();
      auto finished = std::make_shared<bool>(false);
      const std::shared_ptr<bool> alive_ref = alive;
      active_reload_op = pike::tools::McpHost::Start(
          controller.engine.Loop(), *pipeline, *cfg,
          [this, alive_ref, finished, done = std::move(done)](
              pike::Result<pike::tools::McpHost> res) mutable {
            if (!*alive_ref || *finished || stopped) {
              if (res.has_value()) {
                res->Stop();
              }
              return;
            }
            *finished = true;
            active_reload_op = {};
            if (!res.has_value()) {
              done(std::unexpected(std::move(res.error())));
              return;
            }
            mcp_host = std::move(*res);
            done(mcp_host.ToolCount());
          },
          pike::tools::McpHost::StartOptions{
              .shared_http = controller.options.shared_http,
              .on_oauth = controller.options.on_oauth,
          });
      if (*finished || !active_reload_op.cancel) {
        return {};
      }
      return [this, alive_ref, finished]() {
        if (!*alive_ref || *finished) {
          return;
        }
        *finished = true;
        active_reload_op.Cancel();
      };
    }

    std::move_only_function<void()> HandleManage(
        const pike::session::ManageMcp& cmd,
        std::move_only_function<void(pike::Result<std::string>)> done) {
      if (controller.options.no_mcp && explicit_servers.empty()) {
        done(pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "MCP is disabled (--no-mcp)"));
        return {};
      }
      if (startup.IsPending() &&
          cmd.action != pike::session::McpAction::kSync &&
          cmd.action != pike::session::McpAction::kStatus) {
        if (cmd.action == pike::session::McpAction::kReconnect &&
            cmd.server.empty()) {
          bool trusted = false;
          if (coordinator != nullptr) {
            const auto& snap = coordinator->Snapshot();
            trusted = snap.resources.project_trusted;
          }
          return HandleReload(
              trusted, [done = std::move(done)](
                           pike::Result<std::size_t> reloaded) mutable {
                if (!reloaded.has_value()) {
                  done(std::unexpected(std::move(reloaded.error())));
                  return;
                }
                done(std::string{"reconnected all enabled MCP servers"});
              });
        }
        done(pike::Fail(
            pike::ErrorCode::kInvalidArgument,
            "MCP servers are still starting up; retry once startup finishes or "
            "run /reload"));
        return {};
      }
      switch (cmd.action) {
        case pike::session::McpAction::kSync:
          done(std::string{});
          return {};
        case pike::session::McpAction::kStatus:
          done(std::string{"MCP status refreshed"});
          return {};
        case pike::session::McpAction::kDisable: {
          const pike::Status st = mcp_host.DisableServer(cmd.server);
          if (!st.has_value()) {
            done(std::unexpected(st.error()));
            return {};
          }
          done("MCP server '" + cmd.server + "' disabled");
          return {};
        }
        case pike::session::McpAction::kSetExposure: {
          auto parsed = pike::tools::ParseToolExposure(cmd.exposure);
          if (!parsed.has_value()) {
            done(std::unexpected(parsed.error()));
            return {};
          }
          const pike::Status st =
              mcp_host.SetServerExposure(cmd.server, *parsed);
          if (!st.has_value()) {
            done(std::unexpected(st.error()));
            return {};
          }
          done("MCP server '" + cmd.server + "' exposure set to " +
               std::string{pike::tools::ToolExposureToString(*parsed)});
          return {};
        }
        case pike::session::McpAction::kLogout: {
          const auto url = mcp_host.ServerHttpUrl(cmd.server);
          if (!url.has_value()) {
            done(pike::Fail(pike::ErrorCode::kNotFound,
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
        case pike::session::McpAction::kEnable:
        case pike::session::McpAction::kReconnect: {
          const bool enable = cmd.action == pike::session::McpAction::kEnable;
          active_reconnect_op.Cancel();
          auto finished = std::make_shared<bool>(false);
          const std::shared_ptr<bool> alive_ref = alive;
          active_reconnect_op = mcp_host.StartReconnect(
              controller.engine.Loop(), cmd.server,
              [this, alive_ref, finished, server = cmd.server, enable,
               done = std::move(done)](pike::Status st) mutable {
                if (!*alive_ref || *finished || stopped) {
                  return;
                }
                *finished = true;
                active_reconnect_op = {};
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
          if (*finished || !active_reconnect_op.cancel) {
            return {};
          }
          return [this, alive_ref, finished]() {
            if (!*alive_ref || *finished) {
              return;
            }
            *finished = true;
            active_reconnect_op.Cancel();
          };
        }
      }
      return {};
    }
  };

  pike::session::WorkspaceEngine& engine;
  Options options;
  std::vector<std::unique_ptr<Attachment>> attachments{};

  Impl(pike::session::WorkspaceEngine& eng, Options opts)
      : engine(eng), options(std::move(opts)) {}

  ~Impl() { ShutdownAll(); }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  void PruneClosedAttachments() {
    std::unordered_set<const pike::session::SessionCoordinator*> live_coords;
    for (const pike::session::ActiveSessionInfo& info :
         engine.ListActiveSessions()) {
      if (const auto* coord = engine.GetSession(info.session_id);
          coord != nullptr) {
        live_coords.insert(coord);
      }
    }
    attachments.erase(
        std::remove_if(attachments.begin(), attachments.end(),
                       [&live_coords](const std::unique_ptr<Attachment>& att) {
                         if (!live_coords.contains(att->coordinator)) {
                           att->ShutdownHost();
                           return true;
                         }
                         return false;
                       }),
        attachments.end());
  }

  Attachment* FindByCoordinator(
      const pike::session::SessionCoordinator* coord) noexcept {
    for (const auto& att : attachments) {
      if (att->coordinator == coord && !att->stopped) {
        return att.get();
      }
    }
    return nullptr;
  }

  void ShutdownAll() noexcept {
    for (const auto& att : attachments) {
      att->ShutdownHost();
    }
  }
};

SessionMcpController::SessionMcpController(
    pike::session::WorkspaceEngine& engine)
    : SessionMcpController(engine, Options{}) {}

SessionMcpController::SessionMcpController(
    pike::session::WorkspaceEngine& engine, Options options)
    : impl_(std::make_unique<Impl>(engine, std::move(options))) {}

SessionMcpController::~SessionMcpController() = default;

pike::Result<pike::session::SessionCoordinator*>
SessionMcpController::OpenSession(
    pike::session::SessionOpenSpec spec,
    std::vector<pike::tools::McpServerDefinition> explicit_servers,
    std::optional<bool> async_startup_override,
    std::optional<pike::config::ResourceSnapshot> initial_resources) {
  impl_->PruneClosedAttachments();

  if ((spec.mode == pike::session::SessionOpenSpec::Mode::kOpen ||
       spec.mode == pike::session::SessionOpenSpec::Mode::kSessionId) &&
      (!spec.session_arg.empty() || !spec.session_id.empty()) &&
      spec.fork_record_id.empty()) {
    const std::string_view probe = !spec.session_id.empty()
                                       ? std::string_view{spec.session_id}
                                       : std::string_view{spec.session_arg};
    if (auto* existing = impl_->engine.GetSession(probe); existing != nullptr) {
      return existing;
    }
  }

  auto attachment = std::make_unique<Impl::Attachment>(*impl_);
  attachment->explicit_servers = std::move(explicit_servers);

  std::optional<pike::session::SessionCoordinator::Config> sess_cfg_override;
  if (impl_->options.base_session_config.has_value()) {
    pike::session::SessionCoordinator::Config cfg =
        *impl_->options.base_session_config;
    cfg.mcp_runtime = &attachment->port;
    if (initial_resources.has_value()) {
      cfg.initial_resources = std::move(initial_resources);
    }
    if (!spec.cwd.empty() && cfg.resources.has_value()) {
      cfg.resources->cwd = spec.cwd;
    }
    sess_cfg_override = std::move(cfg);
  }

  auto opened =
      impl_->engine.OpenSession(std::move(spec), std::move(sess_cfg_override));
  if (!opened.has_value()) {
    return std::unexpected(std::move(opened.error()));
  }

  pike::session::SessionCoordinator* coord = *opened;
  if (Impl::Attachment* existing_att = impl_->FindByCoordinator(coord);
      existing_att != nullptr) {
    return coord;
  }

  const auto& snap = coord->Snapshot();
  const std::string sid = snap.session_id;
  const bool project_trusted = snap.resources.project_trusted;
  attachment->coordinator = coord;
  attachment->pipeline = impl_->engine.GetSessionPipeline(sid);
  attachment->workspace_root =
      !snap.cwd.empty() ? snap.cwd : impl_->options.default_workspace_root;
  attachment->config_dir = !snap.resources.config_dir.empty()
                               ? snap.resources.config_dir
                               : impl_->options.default_config_dir;

  Impl::Attachment* raw_att = attachment.get();
  const std::shared_ptr<bool> att_alive = attachment->alive;
  attachment->lifecycle_sub = coord->Subscribe(
      8, [raw_att, att_alive](const pike::session::ReadModelEvent& ev) {
        if (!*att_alive || raw_att->stopped) {
          return;
        }
        const auto* patch = std::get_if<pike::session::ReadModelPatch>(&ev);
        if (patch == nullptr) {
          return;
        }
        if (std::holds_alternative<pike::session::SessionClosed>(
                patch->payload)) {
          // Stop McpHost synchronously while ToolPipeline is still alive inside
          // WorkspaceEngine::CloseSession(), before ManagedSession is erased.
          raw_att->ShutdownHost();
        } else if (const auto* rep =
                       std::get_if<pike::session::SessionReplaced>(
                           &patch->payload)) {
          if (!rep->cwd.empty()) {
            raw_att->workspace_root = rep->cwd;
          }
        }
      });
  (void)attachment->lifecycle_sub.Drain();

  const bool async_startup =
      async_startup_override.value_or(impl_->options.async_startup);
  if (!async_startup) {
    const pike::Status st = attachment->StartSync(project_trusted);
    if (!st.has_value()) {
      attachment->ShutdownHost();
      (void)impl_->engine.CloseSession(sid);
      return std::unexpected(st.error());
    }
  } else {
    attachment->StartAsync(project_trusted);
  }

  impl_->attachments.push_back(std::move(attachment));
  return coord;
}

void SessionMcpController::UpdateBaseModel(std::string model,
                                           std::string provider) {
  if (impl_->options.base_session_config.has_value()) {
    impl_->options.base_session_config->model = std::move(model);
    if (!provider.empty()) {
      impl_->options.base_session_config->provider = std::move(provider);
    }
  }
}

void SessionMcpController::ShutdownAll() noexcept { impl_->ShutdownAll(); }

void SessionMcpController::Clear() noexcept {
  impl_->ShutdownAll();
  impl_->attachments.clear();
}

std::size_t SessionMcpController::TotalToolCount() const noexcept {
  std::size_t total = 0;
  for (const auto& att : impl_->attachments) {
    if (!att->stopped) {
      total += att->mcp_host.ToolCount();
    }
  }
  return total;
}

bool SessionMcpController::AnyStartupPending() const noexcept {
  for (const auto& att : impl_->attachments) {
    if (!att->stopped && att->startup.IsPending()) {
      return true;
    }
  }
  return false;
}

}  // namespace pike::frontend
