#include "pike/code_intel/LspDiagnosticsBridge.hpp"

#include <glaze/glaze.hpp>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <coroutine>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::code_intel {
namespace {

namespace fs = std::filesystem;

std::string_view DetectLanguageId(std::string_view file_path) noexcept {
  if (file_path.ends_with(".cpp") || file_path.ends_with(".cc") ||
      file_path.ends_with(".cxx") || file_path.ends_with(".hpp") ||
      file_path.ends_with(".hxx")) {
    return "cpp";
  }
  if (file_path.ends_with(".c") || file_path.ends_with(".h")) {
    return "c";
  }
  if (file_path.ends_with(".py")) {
    return "python";
  }
  if (file_path.ends_with(".rs")) {
    return "rust";
  }
  if (file_path.ends_with(".go")) {
    return "go";
  }
  if (file_path.ends_with(".ts") || file_path.ends_with(".tsx")) {
    return "typescript";
  }
  if (file_path.ends_with(".js") || file_path.ends_with(".jsx")) {
    return "javascript";
  }
  return "plaintext";
}

std::string FrameJsonRpc(std::string_view payload) {
  std::string framed = "Content-Length: ";
  framed.append(std::to_string(payload.size()));
  framed.append("\r\n\r\n");
  framed.append(payload);
  return framed;
}

std::optional<std::size_t> ParseContentLengthHeader(std::string_view headers) {
  std::size_t pos = 0;
  while (pos < headers.size()) {
    const std::size_t eol = headers.find("\r\n", pos);
    const std::string_view line = eol == std::string_view::npos
                                      ? headers.substr(pos)
                                      : headers.substr(pos, eol - pos);
    pos = eol == std::string_view::npos ? headers.size() : eol + 2;

    constexpr std::string_view kPrefix = "Content-Length:";
    if (line.size() >= kPrefix.size() &&
        std::equal(kPrefix.begin(), kPrefix.end(), line.begin(),
                   [](char a, char b) {
                     return std::tolower(static_cast<unsigned char>(a)) ==
                            std::tolower(static_cast<unsigned char>(b));
                   })) {
      std::string_view val = line.substr(kPrefix.size());
      while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) {
        val.remove_prefix(1);
      }
      std::size_t length = 0;
      const auto [ptr, ec] =
          std::from_chars(val.data(), val.data() + val.size(), length);
      if (ec == std::errc{}) {
        return length;
      }
    }
  }
  return std::nullopt;
}

}  // namespace

namespace detail {

struct LspPositionWire {
  std::uint32_t line{0};
  std::uint32_t character{0};
};

struct LspRangeWire {
  LspPositionWire start{};
  LspPositionWire end{};
};

struct LspDiagnosticWire {
  LspRangeWire range{};
  std::optional<int> severity{};
  std::optional<glz::generic> code{};
  std::optional<std::string> source{};
  std::string message{};
};

struct PublishDiagnosticsParamsWire {
  std::string uri{};
  std::vector<LspDiagnosticWire> diagnostics{};
};

struct InitializeRequestWire {
  std::string jsonrpc{"2.0"};
  std::int64_t id{1};
  std::string method{"initialize"};
  glz::generic params{};
};

struct InitializedNotificationWire {
  std::string jsonrpc{"2.0"};
  std::string method{"initialized"};
  glz::generic params{glz::generic::object_t{}};
};

struct DidOpenTextDocumentItemWire {
  std::string uri{};
  std::string languageId{};
  int version{1};
  std::string text{};
};

struct DidOpenParamsWire {
  DidOpenTextDocumentItemWire textDocument{};
};

struct DidOpenNotificationWire {
  std::string jsonrpc{"2.0"};
  std::string method{"textDocument/didOpen"};
  DidOpenParamsWire params{};
};

struct VersionedTextDocumentIdWire {
  std::string uri{};
  int version{1};
};

struct ContentChangeEventWire {
  std::string text{};
};

struct DidChangeParamsWire {
  VersionedTextDocumentIdWire textDocument{};
  std::vector<ContentChangeEventWire> contentChanges{};
};

struct DidChangeNotificationWire {
  std::string jsonrpc{"2.0"};
  std::string method{"textDocument/didChange"};
  DidChangeParamsWire params{};
};

}  // namespace detail

using namespace detail;

struct LspDiagnosticsBridge::Impl
    : std::enable_shared_from_this<LspDiagnosticsBridge::Impl> {
  struct Waiter {
    std::string uri{};  // empty for initialize response waiter
    std::int64_t request_id{0};
    std::uint64_t min_epoch{0};
    bool done{false};
    OpId timer_op{0};
    std::coroutine_handle<> continuation{};
  };

  class WaitAwaiter {
   public:
    WaitAwaiter(std::shared_ptr<Impl> impl, std::shared_ptr<Waiter> waiter,
                EventLoop::Milliseconds timeout, CancelToken token)
        : impl_(std::move(impl)),
          waiter_(std::move(waiter)),
          timeout_(timeout),
          token_(std::move(token)) {}

    ~WaitAwaiter() {
      cancel_reg_.Reset();
      if (waiter_ && !waiter_->done) {
        waiter_->done = true;
        waiter_->continuation = {};
        if (waiter_->timer_op != 0) {
          (void)impl_->loop.CancelTimer(waiter_->timer_op);
          waiter_->timer_op = 0;
        }
        impl_->PruneDoneWaiters();
      }
    }

    WaitAwaiter(const WaitAwaiter&) = delete;
    WaitAwaiter& operator=(const WaitAwaiter&) = delete;
    WaitAwaiter(WaitAwaiter&&) = delete;
    WaitAwaiter& operator=(WaitAwaiter&&) = delete;

    [[nodiscard]] bool await_ready() const noexcept {
      if (token_.IsCancelled() || !impl_->running || waiter_->done) {
        return true;
      }
      if (!waiter_->uri.empty()) {
        const auto it = impl_->diagnostics_epoch.find(waiter_->uri);
        if (it != impl_->diagnostics_epoch.end() &&
            it->second >= waiter_->min_epoch) {
          return true;
        }
      }
      return false;
    }

    bool await_suspend(std::coroutine_handle<> awaiting) {
      if (await_ready()) {
        waiter_->done = true;
        return false;
      }
      waiter_->continuation = awaiting;
      impl_->waiters.push_back(waiter_);
      waiter_->timer_op = impl_->loop.ScheduleTimerAfter(
          timeout_, [impl = impl_, w = waiter_]() {
            if (!w->done) {
              w->timer_op = 0;
              impl->FinishWaiter(*w);
              impl->PruneDoneWaiters();
            }
          });
      cancel_reg_ = token_.OnCancel([impl = impl_, w = waiter_]() {
        if (!w->done) {
          impl->FinishWaiter(*w);
          impl->PruneDoneWaiters();
        }
      });
      return !waiter_->done;
    }

    void await_resume() noexcept { cancel_reg_.Reset(); }

   private:
    std::shared_ptr<Impl> impl_;
    std::shared_ptr<Waiter> waiter_;
    EventLoop::Milliseconds timeout_;
    CancelToken token_;
    CancelToken::Registration cancel_reg_{};
  };

  EventLoop& loop;
  ProcDriver& proc_driver;
  LspServerConfig config;
  OpId proc_op{0};
  bool running{false};
  bool initialized{false};
  std::int64_t next_id{1};
  std::string recv_buffer{};
  std::string send_buffer{};
  std::unordered_map<std::string, int> doc_versions{};
  std::unordered_map<std::string, std::vector<LspDiagnostic>>
      diagnostics_by_uri{};
  std::unordered_map<std::string, std::uint64_t> diagnostics_epoch{};
  std::vector<std::shared_ptr<Waiter>> waiters{};

  Impl(EventLoop& l, ProcDriver& pd, LspServerConfig cfg)
      : loop(l), proc_driver(pd), config(std::move(cfg)) {}

  void EnqueueJson(std::string_view json) {
    if (!running || proc_op == 0) {
      return;
    }
    send_buffer.append(FrameJsonRpc(json));
    FlushStdin();
  }

  void FlushStdin() {
    if (!running || proc_op == 0 || send_buffer.empty()) {
      return;
    }
    auto res = proc_driver.WriteStdin(proc_op, send_buffer);
    if (!res.has_value()) {
      send_buffer.clear();
      return;
    }
    send_buffer.erase(0, *res);
  }

  void WakeWaitersMatching(std::int64_t response_id, std::string_view uri) {
    auto snapshot = waiters;
    for (const auto& w : snapshot) {
      if (w->done) {
        continue;
      }
      const bool match_id = (w->request_id > 0 && w->request_id == response_id);
      const bool match_uri = (!w->uri.empty() && w->uri == uri &&
                              diagnostics_epoch[w->uri] >= w->min_epoch);
      if (match_id || match_uri) {
        FinishWaiter(*w);
      }
    }
    PruneDoneWaiters();
  }

  void WakeAllWaiters() {
    auto snapshot = waiters;
    for (const auto& w : snapshot) {
      if (!w->done) {
        FinishWaiter(*w);
      }
    }
    waiters.clear();
  }

  void FinishWaiter(Waiter& w) {
    w.done = true;
    if (w.timer_op != 0) {
      (void)loop.CancelTimer(w.timer_op);
      w.timer_op = 0;
    }
    auto cont = std::exchange(w.continuation, {});
    if (cont) {
      cont.resume();
    }
  }

  void PruneDoneWaiters() {
    std::erase_if(waiters,
                  [](const std::shared_ptr<Waiter>& w) { return w->done; });
  }

  void OnStdout(std::string_view data) {
    recv_buffer.append(data);
    for (;;) {
      const std::size_t sep = recv_buffer.find("\r\n\r\n");
      if (sep == std::string::npos) {
        break;
      }
      const auto content_len = ParseContentLengthHeader(
          std::string_view{recv_buffer}.substr(0, sep));
      if (!content_len.has_value()) {
        recv_buffer.erase(0, sep + 4);
        continue;
      }
      const std::size_t frame_total = sep + 4 + *content_len;
      if (recv_buffer.size() < frame_total) {
        break;
      }
      std::string payload = recv_buffer.substr(sep + 4, *content_len);
      recv_buffer.erase(0, frame_total);
      HandlePayload(payload);
    }
  }

  void HandlePayload(std::string_view payload) {
    glz::generic doc{};
    if (glz::read_json(doc, payload) || !doc.is_object()) {
      return;
    }
    const auto& obj = doc.get_object();
    const auto id_it = obj.find("id");
    const auto method_it = obj.find("method");

    if (method_it != obj.end() && method_it->second.is_string()) {
      const std::string& method = method_it->second.get_string();
      if (id_it != obj.end()) {
        glz::generic reply = glz::generic::object_t{
            {"jsonrpc", "2.0"},
            {"id", id_it->second},
            {"result", nullptr},
        };
        std::string reply_json;
        if (!glz::write_json(reply, reply_json)) {
          EnqueueJson(reply_json);
        }
        return;
      }
      if (method == "textDocument/publishDiagnostics") {
        const auto params_it = obj.find("params");
        if (params_it != obj.end()) {
          std::string params_raw;
          if (!glz::write_json(params_it->second, params_raw)) {
            PublishDiagnosticsParamsWire params{};
            if (!glz::read<glz::opts{.error_on_unknown_keys = false}>(
                    params, params_raw)) {
              StorePublishedDiagnostics(params);
            }
          }
        }
      }
      return;
    }

    if (id_it != obj.end() && id_it->second.is_number()) {
      const auto resp_id =
          static_cast<std::int64_t>(id_it->second.get_number());
      WakeWaitersMatching(resp_id, "");
    }
  }

  void StorePublishedDiagnostics(const PublishDiagnosticsParamsWire& params) {
    std::vector<LspDiagnostic> converted;
    converted.reserve(params.diagnostics.size());
    for (const LspDiagnosticWire& wire : params.diagnostics) {
      LspDiagnostic d{};
      d.line = wire.range.start.line + 1U;
      d.character = wire.range.start.character + 1U;
      const int sev = wire.severity.value_or(1);
      if (sev >= 1 && sev <= 4) {
        d.severity = static_cast<LspDiagnosticSeverity>(sev);
      }
      d.source = wire.source.value_or("");
      if (wire.code.has_value()) {
        if (wire.code->is_string()) {
          d.code = wire.code->get_string();
        } else if (wire.code->is_number()) {
          d.code = std::to_string(
              static_cast<std::int64_t>(wire.code->get_number()));
        }
      }
      d.message = wire.message;
      converted.push_back(std::move(d));
    }
    diagnostics_by_uri[params.uri] = std::move(converted);
    const std::uint64_t epoch = ++diagnostics_epoch[params.uri];
    (void)epoch;
    WakeWaitersMatching(0, params.uri);
  }
};

LspDiagnosticsBridge::LspDiagnosticsBridge(EventLoop& loop,
                                           ProcDriver& proc_driver,
                                           LspServerConfig config)
    : impl_(std::make_shared<Impl>(loop, proc_driver, std::move(config))) {}

LspDiagnosticsBridge::~LspDiagnosticsBridge() { Stop(); }

bool LspDiagnosticsBridge::IsRunning() const noexcept {
  return impl_ != nullptr && impl_->running;
}

void LspDiagnosticsBridge::Stop() noexcept {
  if (!impl_ || !impl_->running) {
    return;
  }
  const OpId op = std::exchange(impl_->proc_op, 0);
  impl_->running = false;
  impl_->initialized = false;
  if (op != 0) {
    (void)impl_->proc_driver.Cancel(op);
  }
  impl_->WakeAllWaiters();
}

Task<Status> LspDiagnosticsBridge::Start(CancelToken cancel_token) {
  if (impl_->running && impl_->initialized) {
    co_return Ok();
  }
  if (impl_->config.argv.empty()) {
    co_return Fail(ErrorCode::kInvalidArgument,
                   "LspDiagnosticsBridge requires non-empty server argv");
  }

  ProcDriver::SpawnConfig spawn_cfg{};
  spawn_cfg.retain_output = false;
  spawn_cfg.stdin_pipe = true;
  if (!impl_->config.workspace_root.empty()) {
    spawn_cfg.working_directory = impl_->config.workspace_root;
  }
  spawn_cfg.env_set = impl_->config.env_set;

  std::weak_ptr<Impl> weak_impl = impl_;
  auto spawned = impl_->proc_driver.Spawn(
      impl_->config.argv, std::move(spawn_cfg),
      [weak_impl](ProcDriver::Stream stream, std::string_view chunk) {
        if (stream != ProcDriver::Stream::kStdout) {
          return;
        }
        if (auto locked = weak_impl.lock()) {
          locked->OnStdout(chunk);
        }
      },
      [weak_impl](OpId, const ProcDriver::Outcome&) {
        if (auto locked = weak_impl.lock()) {
          locked->running = false;
          locked->initialized = false;
          locked->proc_op = 0;
          locked->WakeAllWaiters();
        }
      });
  if (!spawned.has_value()) {
    co_return std::unexpected(spawned.error());
  }

  impl_->proc_op = *spawned;
  impl_->running = true;
  (void)impl_->proc_driver.SetStdinWritableCallback(
      impl_->proc_op, [weak_impl](OpId) {
        if (auto locked = weak_impl.lock()) {
          locked->FlushStdin();
        }
      });

  const std::int64_t init_id = impl_->next_id++;
  auto waiter = std::make_shared<Impl::Waiter>();
  waiter->request_id = init_id;

  const std::string root_uri =
      impl_->config.workspace_root.empty()
          ? ""
          : PathToFileUri(impl_->config.workspace_root);
  InitializeRequestWire init_req{};
  init_req.id = init_id;
  init_req.params = glz::generic::object_t{
      {"processId", static_cast<double>(::getpid())},
      {"rootUri", root_uri},
      {"capabilities",
       glz::generic::object_t{
           {"textDocument",
            glz::generic::object_t{
                {"publishDiagnostics", glz::generic::object_t{}},
            }},
       }},
  };
  std::string init_json;
  if (glz::write_json(init_req, init_json)) {
    Stop();
    co_return Fail(ErrorCode::kInternal,
                   "Failed to serialize LSP initialize request");
  }
  impl_->EnqueueJson(init_json);

  co_await Impl::WaitAwaiter{impl_, waiter, EventLoop::Milliseconds{5000},
                             cancel_token};
  if (cancel_token.IsCancelled()) {
    Stop();
    co_return Fail(ErrorCode::kCancelled, "LSP initialize cancelled");
  }
  if (!impl_->running) {
    co_return Fail(ErrorCode::kSubprocessFailed,
                   "LSP server exited during initialize handshake");
  }

  InitializedNotificationWire initialized_notif{};
  std::string initialized_json;
  if (!glz::write_json(initialized_notif, initialized_json)) {
    impl_->EnqueueJson(initialized_json);
  }
  impl_->initialized = true;
  co_return Ok();
}

Task<Result<std::vector<LspDiagnostic>>>
LspDiagnosticsBridge::NotifyFileChanged(const std::string& file_path,
                                        std::string_view content,
                                        EventLoop::Milliseconds settle_timeout,
                                        CancelToken cancel_token) {
  if (!impl_->running) {
    const Status start_st = co_await Start(cancel_token);
    if (!start_st.has_value()) {
      co_return std::unexpected(start_st.error());
    }
  }

  const std::string uri = PathToFileUri(file_path);
  const std::uint64_t target_epoch = impl_->diagnostics_epoch[uri] + 1U;
  auto waiter = std::make_shared<Impl::Waiter>();
  waiter->uri = uri;
  waiter->min_epoch = target_epoch;

  auto ver_it = impl_->doc_versions.find(uri);
  if (ver_it == impl_->doc_versions.end()) {
    impl_->doc_versions[uri] = 1;
    DidOpenNotificationWire msg{};
    msg.params.textDocument.uri = uri;
    msg.params.textDocument.languageId =
        std::string{DetectLanguageId(file_path)};
    msg.params.textDocument.version = 1;
    msg.params.textDocument.text = std::string{content};
    std::string json;
    if (!glz::write_json(msg, json)) {
      impl_->EnqueueJson(json);
    }
  } else {
    const int version = ++(ver_it->second);
    DidChangeNotificationWire msg{};
    msg.params.textDocument.uri = uri;
    msg.params.textDocument.version = version;
    msg.params.contentChanges.push_back(
        ContentChangeEventWire{.text = std::string{content}});
    std::string json;
    if (!glz::write_json(msg, json)) {
      impl_->EnqueueJson(json);
    }
  }

  co_await Impl::WaitAwaiter{impl_, waiter, settle_timeout, cancel_token};
  if (cancel_token.IsCancelled()) {
    co_return Fail(ErrorCode::kCancelled, "LSP diagnostics query cancelled");
  }
  co_return GetCachedDiagnostics(file_path);
}

std::vector<LspDiagnostic> LspDiagnosticsBridge::GetCachedDiagnostics(
    const std::string& file_path) const {
  const std::string uri = PathToFileUri(file_path);
  const auto it = impl_->diagnostics_by_uri.find(uri);
  if (it == impl_->diagnostics_by_uri.end()) {
    return {};
  }
  return it->second;
}

std::string LspDiagnosticsBridge::PathToFileUri(const std::string& file_path) {
  std::error_code ec;
  fs::path p{file_path};
  if (p.is_relative()) {
    p = fs::absolute(p, ec);
  }
  std::string norm = p.lexically_normal().generic_string();
  if (!norm.starts_with('/')) {
    norm.insert(norm.begin(), '/');
  }
  return "file://" + norm;
}

std::string LspDiagnosticsBridge::FormatDiagnosticsSummary(
    std::string_view display_path,
    const std::vector<LspDiagnostic>& diagnostics, std::size_t max_items) {
  std::vector<const LspDiagnostic*> actionable;
  for (const LspDiagnostic& d : diagnostics) {
    if (d.severity == LspDiagnosticSeverity::kError ||
        d.severity == LspDiagnosticSeverity::kWarning) {
      actionable.push_back(&d);
    }
  }
  if (actionable.empty()) {
    return {};
  }

  std::string out = "\n[LSP diagnostics for ";
  out.append(display_path);
  out.append("]\n");
  const std::size_t shown = std::min(actionable.size(), max_items);
  for (std::size_t i = 0; i < shown; ++i) {
    const LspDiagnostic& d = *actionable[i];
    out.append(d.severity == LspDiagnosticSeverity::kError ? "  ERROR "
                                                           : "  WARN  ");
    out.append(std::to_string(d.line));
    out.push_back(':');
    out.append(std::to_string(d.character));
    out.append(" - ");
    out.append(d.message);
    if (!d.code.empty()) {
      out.append(" [");
      out.append(d.code);
      out.push_back(']');
    }
    out.push_back('\n');
  }
  if (actionable.size() > shown) {
    out.append("  ... and ");
    out.append(std::to_string(actionable.size() - shown));
    out.append(" more diagnostic(s)\n");
  }
  return out;
}

}  // namespace pike::code_intel
