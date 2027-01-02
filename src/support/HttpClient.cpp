#include "pike/support/HttpClient.hpp"

#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/internal/HttpClientTimerHooks.hpp"
#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <curl/curl.h>

#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike {
namespace {

template <auto Cleanup>
struct CurlDeleter {
  template <typename T>
  void operator()(T* handle) const noexcept {
    if (handle != nullptr) {
      (void)Cleanup(handle);
    }
  }
};

using UniqueCurlEasy = std::unique_ptr<CURL, CurlDeleter<curl_easy_cleanup>>;
using UniqueCurlMulti = std::unique_ptr<CURLM, CurlDeleter<curl_multi_cleanup>>;
using UniqueCurlShare =
    std::unique_ptr<CURLSH, CurlDeleter<curl_share_cleanup>>;
using UniqueCurlSlist =
    std::unique_ptr<curl_slist, CurlDeleter<curl_slist_free_all>>;

void EnsureCurlGlobalInit() {
  // Magic static: single-threaded runtime, initialized at most once.
  static const bool initialized = [] {
    return curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
  }();
  (void)initialized;
}

// Process-wide refcounted libcurl share handle pooling TLS session tickets and
// DNS cache entries across HttpClient instances (e.g., ModelRuntime, McpHost,
// OAuth, and concurrent SessionChannels). Unsynchronized by design: all pike
// I/O runs on the single-threaded reactor. Destroyed cleanly after the last
// HttpClient tears down its CURLM/CURL handles.
struct CurlShareHandle {
  UniqueCurlShare handle{};

  CurlShareHandle() {
    EnsureCurlGlobalInit();
    handle.reset(curl_share_init());
    if (handle == nullptr) return;
    (void)curl_share_setopt(handle.get(), CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
    (void)curl_share_setopt(handle.get(), CURLSHOPT_SHARE,
                            CURL_LOCK_DATA_SSL_SESSION);
  }

  CurlShareHandle(const CurlShareHandle&) = delete;
  CurlShareHandle& operator=(const CurlShareHandle&) = delete;
  CurlShareHandle(CurlShareHandle&&) = delete;
  CurlShareHandle& operator=(CurlShareHandle&&) = delete;
  ~CurlShareHandle() = default;
};

std::shared_ptr<CurlShareHandle> AcquireCurlShare() {
  static std::weak_ptr<CurlShareHandle> weak_share;
  auto sp = weak_share.lock();
  if (sp == nullptr) {
    sp = std::make_shared<CurlShareHandle>();
    weak_share = sp;
  }
  return sp;
}

// Per-socket bookkeeping owned through curl_multi_assign(). `fd` doubles as
// the EventLoop registration key; 0 events means not registered.
struct SockCtx {
  curl_socket_t fd{-1};
  std::uint32_t registered_events{0};
};

Error MapCurlError(CURLcode code) {
  switch (code) {
    case CURLE_OK:
      return {};
    case CURLE_OPERATION_TIMEDOUT:
      return MakeError(ErrorCode::kTimeout, curl_easy_strerror(code));
    case CURLE_ABORTED_BY_CALLBACK:
    case CURLE_WRITE_ERROR:
      return MakeError(ErrorCode::kCancelled, curl_easy_strerror(code));
    case CURLE_COULDNT_CONNECT:
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_GOT_NOTHING:
      return MakeError(ErrorCode::kNetworkError, curl_easy_strerror(code));
    default:
      return MakeError(ErrorCode::kNetworkError, curl_easy_strerror(code))
          .WithSysOrHttpCode(static_cast<std::int64_t>(code));
  }
}

void ParseHeaderBlock(const std::string_view block, long& status_code,
                      std::vector<HttpHeader>& headers) {
  // Status line: "HTTP/1.1 200 OK".
  const auto line_end = block.find("\r\n");
  const std::string_view first_line =
      line_end == std::string_view::npos ? block : block.substr(0, line_end);
  const auto space = first_line.find(' ');
  if (space != std::string_view::npos) {
    const std::string_view rest = first_line.substr(space + 1);
    const auto digits_end = rest.find(' ');
    const std::string_view digits = digits_end == std::string_view::npos
                                        ? rest
                                        : rest.substr(0, digits_end);
    int status = 0;
    if (std::from_chars(digits.data(), digits.data() + digits.size(), status)
            .ec == std::errc{}) {
      status_code = status;
    }
  }
  // Header fields after the status line.
  std::size_t pos = line_end == std::string::npos ? block.size() : line_end + 2;
  while (pos < block.size()) {
    const auto end = block.find("\r\n", pos);
    if (end == std::string::npos || end == pos) {
      break;
    }
    const std::string_view line{block.data() + pos, end - pos};
    const auto colon = line.find(':');
    if (colon != std::string_view::npos) {
      HttpHeader header;
      header.name.assign(line.substr(0, colon));
      std::string_view value = line.substr(colon + 1);
      if (!value.empty() && value.front() == ' ') {
        value.remove_prefix(1);
      }
      header.value.assign(value);
      headers.push_back(std::move(header));
    }
    pos = end + 2;
  }
}

constexpr std::string_view kRedacted = "<redacted>";

[[nodiscard]] bool IsCredentialHeader(std::string_view name) noexcept {
  constexpr std::array<std::string_view, 7> kCredentialHeaders = {
      "authorization", "proxy-authorization", "x-api-key",  "cookie",
      "cookie2",       "set-cookie",          "set-cookie2"};
  for (const std::string_view sensitive : kCredentialHeaders) {
    if (EqualsIgnoreCaseAscii(name, sensitive)) {
      return true;
    }
  }
  return false;
}

// Process-wide registry of trace paths held by live recorders. Constructed
// before any TraceFile instance claims a path, so C++ LIFO teardown destroys
// live recorders first. Unsynchronized by design: all pike I/O runs on the
// single-threaded reactor.
[[nodiscard]] std::set<std::string>& OpenTracePaths() {
  static std::set<std::string> paths{};
  return paths;
}

[[nodiscard]] bool ClaimTracePath(const std::string& path) {
  return OpenTracePaths().insert(path).second;
}

void ReleaseTracePath(const std::string& path) { OpenTracePaths().erase(path); }

[[nodiscard]] std::string PerRequestTracePath(const std::string& base,
                                              std::uint64_t index) {
  return base + ".req" + std::to_string(index);
}

// Internal SSE-framed trace file writer owned by HttpClient.
class TraceFile {
  struct PassKey {};

 public:
  TraceFile(PassKey, UniqueFile file, std::string path)
      : file_(std::move(file)), path_(std::move(path)) {}
  ~TraceFile() { Close(); }
  TraceFile(const TraceFile&) = delete;
  TraceFile& operator=(const TraceFile&) = delete;
  TraceFile(TraceFile&&) = delete;
  TraceFile& operator=(TraceFile&&) = delete;

  [[nodiscard]] static Result<std::shared_ptr<TraceFile>> Open(
      std::string_view path) {
    const std::string p{path};
    // Claim before fopen: fopen("wb") truncates, so the exclusivity check must
    // happen first or a rejected open would destroy the live recorder's bytes.
    if (!ClaimTracePath(p)) {
      return Fail(ErrorCode::kAlreadyExists,
                  std::string{"TraceRecorder: trace path '"} + p +
                      "' is already held by a live recorder in this process");
    }
    UniqueFile file = OpenFile(p.c_str(), "wb");
    if (file == nullptr) {
      ReleaseTracePath(p);
      const int err = errno;
      return Fail(ErrorCode::kIoError,
                  std::string{"TraceRecorder: cannot open '"} + p +
                      "': " + std::strerror(err))
          .WithSysOrHttpCode(err);
    }
    auto recorder = std::make_shared<TraceFile>(PassKey{}, std::move(file), p);
    recorder->WriteComment("PIKE_TRACE v1");
    return recorder;
  }

  void RecordRequest(std::string_view method, std::string_view url,
                     std::span<const HttpHeader> headers,
                     std::string_view body) {
    WriteComment("PIKE_TRACE request " + std::string{method} + " " +
                 std::string{url});
    RecordHeaders("request-header", headers);
    if (!body.empty()) {
      WriteComment("PIKE_TRACE request-body follows");
      std::size_t pos = 0;
      while (pos <= body.size()) {
        const auto end = body.find('\n', pos);
        std::string_view line = end == std::string_view::npos
                                    ? body.substr(pos)
                                    : body.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r') {
          line.remove_suffix(1);
        }
        WriteComment("PIKE_TRACE request-body | " + std::string{line});
        if (end == std::string_view::npos) {
          break;
        }
        pos = end + 1;
      }
    }
  }

  void RecordResponseStart(long http_status,
                           std::span<const HttpHeader> headers) {
    WriteComment("PIKE_TRACE response " + std::to_string(http_status));
    RecordHeaders("response-header", headers);
  }

  void RecordResponseBodyChunk(std::string_view bytes) { WriteAll(bytes); }

  [[nodiscard]] Status Flush() {
    if (file_ == nullptr) {
      return Ok();
    }
    if (error_.has_value()) {
      return std::unexpected(*error_);
    }
    if (std::fflush(file_.get()) != 0) {
      CaptureIoError("flush");
      return status();
    }
    return Ok();
  }

  [[nodiscard]] Status status() const {
    if (error_.has_value()) {
      return std::unexpected(*error_);
    }
    return Ok();
  }

 private:
  void RecordHeaders(std::string_view label,
                     std::span<const HttpHeader> headers) {
    for (const HttpHeader& header : headers) {
      WriteComment("PIKE_TRACE " + std::string{label} + " " + header.name +
                   ": " +
                   (IsCredentialHeader(header.name) ? std::string{kRedacted}
                                                    : header.value));
    }
  }

  void Close() noexcept {
    file_.reset();
    if (!path_.empty()) {
      ReleaseTracePath(path_);
      path_.clear();
    }
  }

  void WriteComment(std::string_view text) {
    if (file_ == nullptr) {
      return;
    }
    // Sanitize CR/LF so hostile metadata can never forge SSE frames.
    std::string sanitized{text};
    for (char& c : sanitized) {
      if (c == '\r' || c == '\n') {
        c = ' ';
      }
    }
    WriteAll(": ");
    WriteAll(sanitized);
    WriteAll("\n");
  }

  void WriteAll(std::string_view bytes) {
    if (file_ == nullptr || bytes.empty() || error_.has_value()) {
      return;
    }
    if (std::fwrite(bytes.data(), 1, bytes.size(), file_.get()) !=
        bytes.size()) {
      CaptureIoError("write");
    }
  }

  void CaptureIoError(const char* op) {
    if (error_.has_value()) {
      return;
    }
    const int err = errno != 0 ? errno : EIO;
    Error error =
        MakeError(ErrorCode::kIoError, std::string{"TraceRecorder: "} + op +
                                           " failed on '" + path_ +
                                           "': " + std::strerror(err));
    error.WithSysOrHttpCode(err);
    error_ = std::move(error);
  }

  UniqueFile file_{};
  std::string path_{};
  std::optional<Error> error_{};
};

}  // namespace

struct HttpClient::Impl {
  static constexpr std::size_t kMaxHeaderBytes = std::size_t{64} * 1024U;

  struct RequestCtx {
    Impl* impl{nullptr};
    OpId op{0};
    UniqueCurlSlist request_headers{};
    std::string request_body{};
    std::shared_ptr<HttpUpload> upload{};
    std::size_t sent{0};
    Handlers handlers{};
    std::string header_block{};
    std::vector<HttpHeader> parsed_headers{};
    std::optional<Error> callback_error{};
    long status_code{0};
    bool headers_delivered{false};
    std::uint64_t bytes_received{0};
    ScopedTimer deadline_timer{};
    bool finished{false};
    // Must be declared last so curl_easy_cleanup() runs before request_headers,
    // request_body, and callback state are destroyed.
    UniqueCurlEasy easy{};
  };

  Impl(EventLoop& loop_ref, std::string path,
       std::shared_ptr<TraceFile> primary)
      : loop(loop_ref),
        trace_path(std::move(path)),
        trace_primary(std::move(primary)) {
    EnsureCurlGlobalInit();
    curl_share = AcquireCurlShare();
    multi.reset(curl_multi_init());
    timer_fd.Reset(timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC));
    timer_ok = multi != nullptr && timer_fd.Valid();
    if (multi != nullptr) {
      curl_multi_setopt(multi.get(), CURLMOPT_SOCKETFUNCTION,
                        &Impl::OnCurlSocket);
      curl_multi_setopt(multi.get(), CURLMOPT_SOCKETDATA, this);
      curl_multi_setopt(multi.get(), CURLMOPT_TIMERFUNCTION,
                        &Impl::OnCurlTimer);
      curl_multi_setopt(multi.get(), CURLMOPT_TIMERDATA, this);
      curl_multi_setopt(multi.get(), CURLMOPT_PIPELINING, CURLPIPE_MULTIPLEX);
      curl_multi_setopt(multi.get(), CURLMOPT_MAXCONNECTS, 32L);
      curl_multi_setopt(multi.get(), CURLMOPT_MAX_HOST_CONNECTIONS, 8L);
    }
    if (timer_fd.Valid()) {
      const Status reg =
          loop.RegisterFd(timer_fd.Get(), EPOLLIN,
                          [this](std::uint32_t) { OnCurlTimerFdReady(); });
      timer_ok = timer_ok && reg.has_value();
    }
  }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  ~Impl() {
    lifetime.Invalidate();
    // In-flight transfers resolve through the same public contract as any
    // other abort: on_complete fires exactly once per started transfer with
    // kCancelled, then the RunUntil pump is released. Contexts move to a
    // local list first so the callbacks below observe a client with no
    // in-flight state while wrapped on_complete callbacks still co-own their
    // TraceFile (Start() during destruction is a use-after-free by contract).
    std::vector<std::unique_ptr<RequestCtx>> pending;
    pending.reserve(requests.size());
    for (auto& [op, ctx] : requests) {
      (void)op;
      ctx->deadline_timer.Reset();
      (void)curl_multi_remove_handle(multi.get(), ctx->easy.get());
      easy_to_op.erase(ctx->easy.get());
      pending.push_back(std::move(ctx));
    }
    requests.clear();
    for (auto& ctx : pending) {
      const OpId op = ctx->op;
      ctx->easy.reset();
      ctx->request_headers.reset();
      HttpTransferResult result;
      result.error = MakeError(ErrorCode::kCancelled,
                               "HttpClient destroyed with transfer in flight");
      result.http_status = ctx->status_code;
      result.bytes_received = ctx->bytes_received;
      if (ctx->handlers.on_complete) {
        ctx->handlers.on_complete(op, result);
      }
      loop.Complete(op);
    }
    multi.reset();
    // curl_multi_cleanup does not reliably run the socket callback for
    // sockets that are still attached; reap any watches it left behind so
    // the reactor never dispatches through a dangling context.
    for (const auto& [fd, sock] : socks) {
      if (sock != nullptr && sock->registered_events != 0) {
        (void)loop.RemoveFd(fd);
      }
    }
    socks.clear();
    if (timer_fd.Valid()) {
      (void)loop.RemoveFd(timer_fd.Get());
      (void)timer_fd.Close();
    }
  }

  // ---- libcurl multi-socket callbacks (never call socket_action here) ----

  static int OnCurlTimer(CURLM*, long timeout_ms, void* userp) {
    auto* self = static_cast<Impl*>(userp);
    itimerspec its{};
    if (timeout_ms > 0) {
      its.it_value.tv_sec = timeout_ms / 1000;
      its.it_value.tv_nsec = (timeout_ms % 1000) * 1'000'000L;
    } else if (timeout_ms == 0) {
      // {0, 0} would disarm the timerfd; 1 ns fires on the next wait.
      its.it_value.tv_nsec = 1;
    }  // timeout_ms < 0: zeroed spec disarms the timerfd.
    timerfd_settime(self->timer_fd.Get(), /*flags=*/0, &its,
                    /*old_value=*/nullptr);
    return 0;
  }

  static int OnCurlSocket(CURL*, curl_socket_t s, int what, void* userp,
                          void* socketp) {
    auto* self = static_cast<Impl*>(userp);
    auto* sock = static_cast<SockCtx*>(socketp);

    if (what == CURL_POLL_REMOVE) {
      if (sock != nullptr) {
        if (sock->registered_events != 0) {
          (void)self->loop.RemoveFd(sock->fd);
        }
        if (self->multi != nullptr) {
          curl_multi_assign(self->multi.get(), s, nullptr);
        }
        self->socks.erase(sock->fd);
      }
      return 0;
    }

    const std::uint32_t events = ((what & CURL_POLL_IN) != 0 ? EPOLLIN : 0u) |
                                 ((what & CURL_POLL_OUT) != 0 ? EPOLLOUT : 0u);
    if (events == 0) {
      return 0;  // CURL_POLL_NONE: nothing to register yet.
    }

    if (sock == nullptr) {
      auto owned =
          std::make_unique<SockCtx>(SockCtx{.fd = s, .registered_events = 0});
      sock = owned.get();
      curl_multi_assign(self->multi.get(), s, sock);
      self->socks.emplace(s, std::move(owned));
    }
    if (sock->registered_events == 0) {
      const Status reg = self->loop.RegisterFd(
          s, events,
          [self, s](std::uint32_t ev) { self->OnSocketReady(s, ev); });
      if (reg.has_value()) {
        sock->registered_events = events;
      }
    } else if (sock->registered_events != events) {
      const Status mod = self->loop.ModifyFd(s, events);
      if (mod.has_value()) {
        sock->registered_events = events;
      }
    }
    return 0;
  }

  // ---- EventLoop dispatches ----

  void OnCurlTimerFdReady() {
    std::uint64_t expirations = 0;
    while (read(timer_fd.Get(), &expirations, sizeof(expirations)) ==
           static_cast<ssize_t>(sizeof(expirations))) {
    }
    int running = 0;
    (void)curl_multi_socket_action(multi.get(), CURL_SOCKET_TIMEOUT, 0,
                                   &running);
    DrainCompletions();
  }

  void OnSocketReady(curl_socket_t s, std::uint32_t epoll_events) {
    const auto it = socks.find(s);
    if (it == socks.end()) {
      return;
    }
    const int mask =
        ((epoll_events & EPOLLIN) != 0 ? CURL_CSELECT_IN : 0) |
        ((epoll_events & EPOLLOUT) != 0 ? CURL_CSELECT_OUT : 0) |
        ((epoll_events & (EPOLLERR | EPOLLHUP)) != 0 ? CURL_CSELECT_ERR : 0);
    int running = 0;
    (void)curl_multi_socket_action(multi.get(), s, mask, &running);
    DrainCompletions();
  }

  void OnDeadline(OpId op) {
    const auto it = requests.find(op);
    if (it == requests.end() || it->second->finished) {
      return;
    }
    Finish(it->second.get(),
           MakeError(ErrorCode::kTimeout,
                     "HttpClient transfer deadline exceeded"));
  }

  // ---- Completion handling ----

  void DrainCompletions() {
    const WeakHandle<Impl> weak = lifetime.Weak();
    int msgs_left = 0;
    while (weak.Alive()) {
      CURLMsg* msg = curl_multi_info_read(multi.get(), &msgs_left);
      if (msg == nullptr) {
        break;
      }
      if (msg->msg != CURLMSG_DONE) {
        continue;
      }
      CURL* easy = msg->easy_handle;
      const auto op_it = easy_to_op.find(easy);
      if (op_it == easy_to_op.end()) {
        continue;
      }
      const auto req_it = requests.find(op_it->second);
      if (req_it == requests.end() || req_it->second->finished) {
        continue;
      }
      RequestCtx* req = req_it->second.get();
      long http_status = 0;
      (void)curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &http_status);
      req->status_code = http_status;
      Error err = req->callback_error.has_value()
                      ? std::move(*req->callback_error)
                      : MapCurlError(msg->data.result);
      Finish(req, std::move(err));
    }
  }

  // Resolves the transfer exactly once: detaches the easy handle, cancels
  // the deadline timer, fires on_complete, and releases the RunUntil pump.
  void Finish(RequestCtx* req, Error error) {
    if (req->finished) {
      return;
    }
    req->finished = true;
    const OpId op = req->op;

    HttpTransferResult result;
    result.error = std::move(error);
    result.http_status = req->status_code;
    result.bytes_received = req->bytes_received;

    (void)curl_multi_remove_handle(multi.get(), req->easy.get());
    req->deadline_timer.Reset();
    easy_to_op.erase(req->easy.get());
    auto on_complete = std::move(req->handlers.on_complete);
    requests.erase(op);

    EventLoop& loop_ref = loop;
    if (on_complete) {
      on_complete(op, result);
    }
    loop_ref.Complete(op);
  }

  // ---- easy-handle callbacks (must not detach the easy handle) ----

  static size_t ReadOnce(char* ptr, size_t size, size_t nmemb, void* userp) {
    auto& ctx = *static_cast<RequestCtx*>(userp);
    const auto remaining = ctx.request_body.size() - ctx.sent;
    if (remaining == 0 || (ctx.sent == 0 && ctx.upload->started))
      return CURL_READFUNC_ABORT;
    ctx.upload->started = true;
    const auto count = std::min(remaining, size * nmemb);
    std::memcpy(ptr, ctx.request_body.data() + ctx.sent, count);
    ctx.sent += count;
    return count;
  }

  static size_t OnBody(void* ptr, size_t size, size_t nmemb, void* userp) {
    auto* req = static_cast<RequestCtx*>(userp);
    const size_t n = size * nmemb;
    req->bytes_received += n;
    if (req->handlers.on_body) {
      req->handlers.on_body(std::string_view{static_cast<const char*>(ptr), n});
    }
    return n;
  }

  static size_t OnHeader(char* ptr, size_t size, size_t nmemb, void* userp) {
    auto* req = static_cast<RequestCtx*>(userp);
    const size_t n = size * nmemb;
    if (req->headers_delivered) {
      return n;  // Trailers after the final block are ignored.
    }
    if (req->header_block.size() > kMaxHeaderBytes ||
        n > kMaxHeaderBytes - req->header_block.size()) {
      req->callback_error =
          MakeError(ErrorCode::kProtocolError,
                    "HTTP response headers exceeded 65536-byte limit");
      return 0;
    }
    req->header_block.append(static_cast<const char*>(ptr), n);
    // libcurl replays this callback for every response block, including
    // interim 1xx ones ("HTTP/1.1 100 Continue\r\n\r\n") that precede the
    // final response. A block ends at its first blank line; consume
    // completed blocks in order and deliver only the final (non-1xx) one so
    // an interim status line can never mask the real headers.
    while (!req->headers_delivered) {
      const auto block_end = req->header_block.find("\r\n\r\n");
      if (block_end == std::string::npos) {
        break;
      }
      const std::string_view block{req->header_block.data(), block_end + 4};
      req->header_block.erase(0, block_end + 4);
      long status = 0;
      std::vector<HttpHeader> headers;
      ParseHeaderBlock(block, status, headers);
      // 100 Continue and 103 Early Hints are interim; 101 Switching
      // Protocols is itself the terminal response for an upgraded stream.
      if (status >= 100 && status < 200 && status != 101) {
        continue;
      }
      req->status_code = status;
      req->parsed_headers = std::move(headers);
      req->headers_delivered = true;
      if (req->handlers.on_headers) {
        req->handlers.on_headers(
            req->status_code,
            std::span<const HttpHeader>(req->parsed_headers.data(),
                                        req->parsed_headers.size()));
      }
    }
    return n;
  }

  // ---- transfer lifecycle ----

  Result<OpId> StartTransfer(HttpRequest request, Handlers handlers) {
    if (!timer_ok || multi == nullptr) {
      return Fail(ErrorCode::kInternal,
                  "HttpClient reactor plumbing is unavailable");
    }

    UniqueCurlEasy easy{curl_easy_init()};
    if (easy == nullptr) {
      return Fail(ErrorCode::kInternal, "curl_easy_init failed");
    }

    auto ctx = std::make_unique<RequestCtx>();
    RequestCtx* raw = ctx.get();
    raw->impl = this;
    raw->op = loop.CreateOp();
    raw->handlers = std::move(handlers);
    raw->easy = std::move(easy);
    CURL* easy_raw = raw->easy.get();

    curl_easy_setopt(easy_raw, CURLOPT_URL, request.url.c_str());
    if (request.method == "GET") {
      curl_easy_setopt(easy_raw, CURLOPT_HTTPGET, 1L);
    } else if (request.method == "POST") {
      curl_easy_setopt(easy_raw, CURLOPT_POST, 1L);
    } else {
      curl_easy_setopt(easy_raw, CURLOPT_CUSTOMREQUEST, request.method.c_str());
    }
    if (!request.body.empty()) {
      raw->request_body = std::move(request.body);
      if (request.single_send) {
        raw->upload = std::move(request.single_send);
        curl_easy_setopt(easy_raw, CURLOPT_FRESH_CONNECT, 1L);
        curl_easy_setopt(easy_raw, CURLOPT_READFUNCTION, &Impl::ReadOnce);
        curl_easy_setopt(easy_raw, CURLOPT_READDATA, raw);
        curl_easy_setopt(
            easy_raw, CURLOPT_SEEKFUNCTION,
            +[](void*, curl_off_t, int) { return CURL_SEEKFUNC_FAIL; });
      } else {
        curl_easy_setopt(easy_raw, CURLOPT_POSTFIELDS,
                         raw->request_body.data());
      }
      curl_easy_setopt(easy_raw, CURLOPT_POSTFIELDSIZE,
                       static_cast<long>(raw->request_body.size()));
    }
    bool has_expect_header = false;
    for (const HttpHeader& header : request.headers) {
      if (EqualsIgnoreCaseAscii(header.name, "expect")) {
        has_expect_header = true;
      }
      curl_slist* appended =
          curl_slist_append(raw->request_headers.get(),
                            (header.name + ": " + header.value).c_str());
      if (appended != nullptr) {
        (void)raw->request_headers.release();
        raw->request_headers.reset(appended);
      }
    }
    if (!raw->request_body.empty() && !has_expect_header) {
      // Disable libcurl's default `Expect: 100-continue` handshake on POST
      // bodies > 1024 B so HTTP/1.1 servers/proxies never stall waiting for
      // a 100 Continue response or the 1s curl fallback timer.
      curl_slist* appended =
          curl_slist_append(raw->request_headers.get(), "Expect:");
      if (appended != nullptr) {
        (void)raw->request_headers.release();
        raw->request_headers.reset(appended);
      }
    }
    if (raw->request_headers != nullptr) {
      curl_easy_setopt(easy_raw, CURLOPT_HTTPHEADER,
                       raw->request_headers.get());
    }
    curl_easy_setopt(easy_raw, CURLOPT_CONNECTTIMEOUT_MS,
                     static_cast<long>(request.connect_timeout.count()));
    if (request.total_timeout > std::chrono::milliseconds::zero()) {
      curl_easy_setopt(easy_raw, CURLOPT_TIMEOUT_MS,
                       static_cast<long>(request.total_timeout.count()));
    }
    curl_easy_setopt(easy_raw, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);
    if (request.url.size() >= 8U &&
        EqualsIgnoreCaseAscii(std::string_view{request.url}.substr(0U, 8U),
                              "https://")) {
      curl_easy_setopt(easy_raw, CURLOPT_PIPEWAIT, 1L);
    }
    curl_easy_setopt(easy_raw, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(easy_raw, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(easy_raw, CURLOPT_TCP_KEEPIDLE, 30L);
    curl_easy_setopt(easy_raw, CURLOPT_TCP_KEEPINTVL, 15L);
    curl_easy_setopt(easy_raw, CURLOPT_DNS_CACHE_TIMEOUT, 300L);
    if (curl_share != nullptr && curl_share->handle != nullptr) {
      curl_easy_setopt(easy_raw, CURLOPT_SHARE, curl_share->handle.get());
    }
    curl_easy_setopt(easy_raw, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(easy_raw, CURLOPT_PRIVATE, raw);
    curl_easy_setopt(easy_raw, CURLOPT_WRITEFUNCTION, &Impl::OnBody);
    curl_easy_setopt(easy_raw, CURLOPT_WRITEDATA, raw);
    curl_easy_setopt(easy_raw, CURLOPT_HEADERFUNCTION, &Impl::OnHeader);
    curl_easy_setopt(easy_raw, CURLOPT_HEADERDATA, raw);

    // Reactor-side hard deadline: fires promptly even if libcurl's own
    // timeout accounting lags, and guarantees watch/timer cleanup.
    if (request.total_timeout > std::chrono::milliseconds::zero()) {
      raw->deadline_timer.Schedule(
          loop, request.total_timeout,
          [weak = lifetime.Weak(), op = raw->op] {
            if (auto* self = weak.Get()) self->OnDeadline(op);
          },
          timer_hooks);
    }

    requests.emplace(raw->op, std::move(ctx));
    easy_to_op.emplace(easy_raw, raw->op);
    const CURLMcode rc = curl_multi_add_handle(multi.get(), easy_raw);
    if (rc != CURLM_OK) {
      const OpId failed_op = raw->op;
      easy_to_op.erase(easy_raw);
      requests.erase(failed_op);
      loop.Complete(failed_op);
      return Fail(ErrorCode::kNetworkError, curl_multi_strerror(rc))
          .WithSysOrHttpCode(static_cast<std::int64_t>(rc));
    }
    return raw->op;
  }

  bool CancelTransfer(OpId op) noexcept {
    const auto it = requests.find(op);
    if (it == requests.end()) {
      return false;
    }
    Finish(it->second.get(),
           MakeError(ErrorCode::kCancelled, "HttpClient transfer cancelled"));
    return true;
  }

  EventLoop& loop;
  std::string trace_path;
  std::shared_ptr<TraceFile> trace_primary;
  std::uint64_t next_trace_index{0};
  // Declared before requests/multi so CURLSH outlives every CURL* and CURLM*.
  std::shared_ptr<CurlShareHandle> curl_share{};
  UniqueFd timer_fd{};
  bool timer_ok{false};
  std::map<curl_socket_t, std::unique_ptr<SockCtx>> socks{};
  std::map<CURL*, OpId> easy_to_op{};
  std::map<OpId, std::unique_ptr<RequestCtx>> requests{};
  TimerHooks timer_hooks{};
  UniqueCurlMulti multi{};
  LifetimeOwner<Impl> lifetime{this};
};

Result<HttpClient> HttpClient::Create(EventLoop& loop) {
  const char* env_value = std::getenv("PIKE_TRACE");
  const bool tracing = env_value != nullptr && *env_value != '\0';
  const std::string trace_path = tracing ? env_value : "";
  std::shared_ptr<TraceFile> primary;
  if (tracing) {
    PIKE_ASSIGN_OR_RETURN(primary, TraceFile::Open(trace_path));
  }
  HttpClient client;
  client.impl_ = std::make_unique<Impl>(loop, trace_path, std::move(primary));
  return client;
}

HttpClient HttpClient::CreateUntraced(EventLoop& loop) {
  HttpClient client;
  client.impl_ = std::make_unique<Impl>(loop, std::string{}, nullptr);
  return client;
}

void SetHttpClientTimerHooksForTests(HttpClient& client, TimerHooks hooks) {
  if (client.impl_) {
    client.impl_->timer_hooks = std::move(hooks);
  }
}

HttpClient::~HttpClient() = default;
HttpClient::HttpClient(HttpClient&& other) noexcept = default;
HttpClient& HttpClient::operator=(HttpClient&& other) noexcept = default;

Result<OpId> HttpClient::Start(HttpRequest request, Handlers handlers) {
  Impl& impl = *impl_;
  if (impl.trace_path.empty() || !request.record_trace) {
    return impl.StartTransfer(std::move(request), std::move(handlers));
  }

  const std::uint64_t trace_index = impl.next_trace_index++;
  std::shared_ptr<TraceFile> trace = impl.trace_primary;
  if (trace_index > 0) {
    PIKE_ASSIGN_OR_RETURN(trace, TraceFile::Open(PerRequestTracePath(
                                     impl.trace_path, trace_index)));
  }

  trace->RecordRequest(request.method, request.url,
                       std::span<const HttpHeader>(request.headers.data(),
                                                   request.headers.size()),
                       request.body);
  if (const auto st = trace->status(); !st.has_value()) {
    return std::unexpected(st.error());
  }

  Handlers wrapped;
  wrapped.on_headers = [trace, user = std::move(handlers.on_headers)](
                           long status,
                           std::span<const HttpHeader> headers) mutable {
    trace->RecordResponseStart(status, headers);
    if (user) {
      user(status, headers);
    }
  };
  wrapped.on_body = [trace, user = std::move(handlers.on_body)](
                        std::string_view chunk) mutable {
    trace->RecordResponseBodyChunk(chunk);
    if (user) {
      user(chunk);
    }
  };
  wrapped.on_complete = [trace, user = std::move(handlers.on_complete)](
                            OpId op, const HttpTransferResult& result) mutable {
    const auto flush_status = trace->Flush();
    if (!flush_status.has_value() && result.ok()) {
      HttpTransferResult trace_failed = result;
      trace_failed.error = flush_status.error();
      trace_failed.error.partial_output_emitted = result.bytes_received > 0;
      if (user) {
        user(op, trace_failed);
      }
      return;
    }
    if (user) {
      user(op, result);
    }
  };
  return impl.StartTransfer(std::move(request), std::move(wrapped));
}

bool HttpClient::Cancel(OpId op) noexcept { return impl_->CancelTransfer(op); }

std::size_t HttpClient::InFlightCount() const noexcept {
  return impl_->requests.size();
}

Result<OpId> HttpClient::StartBuffered(HttpRequest request,
                                       std::size_t max_response_bytes,
                                       BufferedCallback on_complete) {
  struct BufferedState {
    HttpResponse response{};
    std::size_t max_bytes{0};
    BufferedCallback on_complete{};
  };
  auto state = std::make_shared<BufferedState>();
  state->max_bytes = max_response_bytes;
  state->on_complete = std::move(on_complete);

  Handlers handlers;
  handlers.on_headers = [state](long, std::span<const HttpHeader> headers) {
    state->response.headers.assign(headers.begin(), headers.end());
  };
  handlers.on_body = [state](std::string_view chunk) {
    if (state->max_bytes == 0) {
      state->response.body.append(chunk);
      return;
    }
    if (state->response.truncated) {
      return;
    }
    const std::size_t remaining =
        state->response.body.size() < state->max_bytes
            ? state->max_bytes - state->response.body.size()
            : 0;
    if (chunk.size() > remaining) {
      state->response.truncated = true;
      state->response.body.append(chunk.substr(0, remaining));
      return;
    }
    state->response.body.append(chunk);
  };
  handlers.on_complete = [state](OpId, const HttpTransferResult& result) {
    state->response.http_status = result.http_status;
    auto cb = std::move(state->on_complete);
    if (!cb) {
      return;
    }
    if (result.error.code != ErrorCode::kUnknown) {
      cb(std::unexpected(result.error));
      return;
    }
    cb(std::move(state->response));
  };
  return Start(std::move(request), std::move(handlers));
}

bool HttpClient::Tracing() const noexcept {
  return impl_->trace_primary != nullptr;
}

EventLoop& HttpClient::Loop() noexcept { return impl_->loop; }

std::optional<std::string_view> FindHttpHeader(
    std::span<const HttpHeader> headers, std::string_view name) noexcept {
  for (const HttpHeader& header : headers) {
    if (EqualsIgnoreCaseAscii(header.name, name)) {
      return header.value;
    }
  }
  return std::nullopt;
}

}  // namespace pike
