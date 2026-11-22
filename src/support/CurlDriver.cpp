#include "pike/support/CurlDriver.hpp"

#include <curl/curl.h>

#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <cstring>
#include <map>
#include <utility>

namespace pike {
namespace {

void EnsureCurlGlobalInit() {
  // Magic static: single-threaded runtime, initialized at most once.
  static const bool initialized = [] {
    return curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
  }();
  (void)initialized;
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

}  // namespace

struct CurlDriver::Impl {
  struct RequestCtx {
    Impl* impl{nullptr};
    OpId op{0};
    CURL* easy{nullptr};
    curl_slist* request_headers{nullptr};
    std::string request_body{};
    Handlers handlers{};
    std::string header_block{};
    std::vector<HttpHeader> parsed_headers{};
    long status_code{0};
    bool headers_delivered{false};
    std::uint64_t bytes_received{0};
    OpId deadline_timer{0};
    bool finished{false};
  };

  explicit Impl(EventLoop& loop_ref) : loop(loop_ref) {
    EnsureCurlGlobalInit();
    multi = curl_multi_init();
    timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    timer_ok = multi != nullptr && timer_fd >= 0;
    if (multi != nullptr) {
      curl_multi_setopt(multi, CURLMOPT_SOCKETFUNCTION, &Impl::OnCurlSocket);
      curl_multi_setopt(multi, CURLMOPT_SOCKETDATA, this);
      curl_multi_setopt(multi, CURLMOPT_TIMERFUNCTION, &Impl::OnCurlTimer);
      curl_multi_setopt(multi, CURLMOPT_TIMERDATA, this);
    }
    if (timer_fd >= 0) {
      const Status reg = loop.RegisterFd(
          timer_fd, EPOLLIN, [this](std::uint32_t) { OnCurlTimerFdReady(); });
      timer_ok = timer_ok && reg.has_value();
    }
  }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  ~Impl() {
    // In-flight transfers resolve through the same public contract as any
    // other abort: on_complete fires exactly once per started transfer with
    // kCancelled, then the RunUntil pump is released. Contexts move to a
    // local list first so the callbacks below observe a driver with no
    // in-flight state (a Cancel() query finds nothing; Start() during
    // destruction is a use-after-free by contract and must not happen).
    std::vector<std::unique_ptr<RequestCtx>> pending;
    pending.reserve(requests.size());
    for (auto& [op, ctx] : requests) {
      (void)op;
      if (ctx->deadline_timer != 0) {
        (void)loop.CancelTimer(ctx->deadline_timer);
      }
      (void)curl_multi_remove_handle(multi, ctx->easy);
      easy_to_op.erase(ctx->easy);
      pending.push_back(std::move(ctx));
    }
    requests.clear();
    for (auto& ctx : pending) {
      const OpId op = ctx->op;
      curl_slist_free_all(ctx->request_headers);
      curl_easy_cleanup(ctx->easy);
      HttpTransferResult result;
      result.error = MakeError(ErrorCode::kCancelled,
                               "CurlDriver destroyed with transfer in flight");
      result.http_status = ctx->status_code;
      result.bytes_received = ctx->bytes_received;
      if (ctx->handlers.on_complete) {
        ctx->handlers.on_complete(op, result);
      }
      loop.Complete(op);
    }
    if (multi != nullptr) {
      curl_multi_cleanup(multi);
    }
    // curl_multi_cleanup does not reliably run the socket callback for
    // sockets that are still attached; reap any watches it left behind so
    // the reactor never dispatches through a dangling context.
    for (const auto& [fd, sock] : socks) {
      if (sock != nullptr && sock->registered_events != 0) {
        (void)loop.RemoveFd(fd);
      }
      delete sock;
    }
    socks.clear();
    if (timer_fd >= 0) {
      (void)loop.RemoveFd(timer_fd);
      close(timer_fd);
    }
    // SockCtx nodes are owned by curl_multi_assign; curl_multi_cleanup has
    // released them by now (POLL_REMOVE per socket).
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
    timerfd_settime(self->timer_fd, /*flags=*/0, &its, /*old_value=*/nullptr);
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
        self->socks.erase(sock->fd);
        curl_multi_assign(self->multi, s, nullptr);
        delete sock;
      }
      return 0;
    }

    const std::uint32_t events = ((what & CURL_POLL_IN) != 0 ? EPOLLIN : 0u) |
                                 ((what & CURL_POLL_OUT) != 0 ? EPOLLOUT : 0u);
    if (events == 0) {
      return 0;  // CURL_POLL_NONE: nothing to register yet.
    }

    if (sock == nullptr) {
      sock = new SockCtx{.fd = s, .registered_events = 0};
      curl_multi_assign(self->multi, s, sock);
      self->socks.emplace(s, sock);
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
    while (read(timer_fd, &expirations, sizeof(expirations)) ==
           static_cast<ssize_t>(sizeof(expirations))) {
    }
    int running = 0;
    (void)curl_multi_socket_action(multi, CURL_SOCKET_TIMEOUT, 0, &running);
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
    (void)curl_multi_socket_action(multi, s, mask, &running);
    DrainCompletions();
  }

  void OnDeadline(OpId op) {
    const auto it = requests.find(op);
    if (it == requests.end() || it->second->finished) {
      return;
    }
    Finish(it->second.get(),
           MakeError(ErrorCode::kTimeout,
                     "CurlDriver transfer deadline exceeded"));
  }

  // ---- Completion handling ----

  void DrainCompletions() {
    int msgs_left = 0;
    while (CURLMsg* msg = curl_multi_info_read(multi, &msgs_left)) {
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
      Finish(req, MapCurlError(msg->data.result));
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

    (void)curl_multi_remove_handle(multi, req->easy);
    if (req->deadline_timer != 0) {
      (void)loop.CancelTimer(req->deadline_timer);
      req->deadline_timer = 0;
    }
    easy_to_op.erase(req->easy);
    curl_slist_free_all(req->request_headers);
    curl_easy_cleanup(req->easy);
    auto on_complete = std::move(req->handlers.on_complete);
    requests.erase(op);

    if (on_complete) {
      on_complete(op, result);
    }
    loop.Complete(op);
  }

  // ---- easy-handle callbacks (must not detach the easy handle) ----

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
                  "CurlDriver reactor plumbing is unavailable");
    }

    auto ctx = std::make_unique<RequestCtx>();
    RequestCtx* raw = ctx.get();
    raw->impl = this;
    raw->op = loop.CreateOp();
    raw->handlers = std::move(handlers);

    CURL* easy = curl_easy_init();
    if (easy == nullptr) {
      return Fail(ErrorCode::kInternal, "curl_easy_init failed");
    }
    raw->easy = easy;

    curl_easy_setopt(easy, CURLOPT_URL, request.url.c_str());
    if (request.method == "GET") {
      curl_easy_setopt(easy, CURLOPT_HTTPGET, 1L);
    } else if (request.method == "POST") {
      curl_easy_setopt(easy, CURLOPT_POST, 1L);
    } else {
      curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, request.method.c_str());
    }
    if (!request.body.empty()) {
      raw->request_body = std::move(request.body);
      curl_easy_setopt(easy, CURLOPT_POSTFIELDS, raw->request_body.data());
      curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE,
                       static_cast<long>(raw->request_body.size()));
    }
    for (const HttpHeader& header : request.headers) {
      raw->request_headers = curl_slist_append(
          raw->request_headers, (header.name + ": " + header.value).c_str());
    }
    if (raw->request_headers != nullptr) {
      curl_easy_setopt(easy, CURLOPT_HTTPHEADER, raw->request_headers);
    }
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS,
                     static_cast<long>(request.connect_timeout.count()));
    if (request.total_timeout > std::chrono::milliseconds::zero()) {
      curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS,
                       static_cast<long>(request.total_timeout.count()));
    }
    if (request.idle_timeout > std::chrono::milliseconds::zero()) {
      // SSE guard: long-lived streams stay open while bytes flow, but a
      // stalled transfer aborts cleanly.
      curl_easy_setopt(easy, CURLOPT_LOW_SPEED_LIMIT, 1L);
      const auto idle_s =
          std::chrono::duration_cast<std::chrono::seconds>(request.idle_timeout)
              .count();
      curl_easy_setopt(easy, CURLOPT_LOW_SPEED_TIME,
                       static_cast<long>(idle_s < 1 ? 1 : idle_s));
    }
    curl_easy_setopt(easy, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(easy, CURLOPT_PRIVATE, raw);
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, &Impl::OnBody);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, raw);
    curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, &Impl::OnHeader);
    curl_easy_setopt(easy, CURLOPT_HEADERDATA, raw);

    // Reactor-side hard deadline: fires promptly even if libcurl's own
    // timeout accounting lags, and guarantees watch/timer cleanup.
    if (request.total_timeout > std::chrono::milliseconds::zero()) {
      raw->deadline_timer = loop.ScheduleTimerAfter(
          request.total_timeout, [this, op = raw->op] { OnDeadline(op); });
    }

    requests.emplace(raw->op, std::move(ctx));
    easy_to_op.emplace(easy, raw->op);
    const CURLMcode rc = curl_multi_add_handle(multi, easy);
    if (rc != CURLM_OK) {
      easy_to_op.erase(easy);
      curl_slist_free_all(raw->request_headers);
      curl_easy_cleanup(easy);
      (void)loop.CancelTimer(raw->deadline_timer);
      requests.erase(raw->op);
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
           MakeError(ErrorCode::kCancelled, "CurlDriver transfer cancelled"));
    return true;
  }

  [[nodiscard]] std::size_t InFlight() const noexcept {
    return requests.size();
  }

  EventLoop& loop;
  CURLM* multi{nullptr};
  int timer_fd{-1};
  bool timer_ok{false};
  std::map<OpId, std::unique_ptr<RequestCtx>> requests{};
  std::map<CURL*, OpId> easy_to_op{};
  std::map<curl_socket_t, SockCtx*> socks{};
};

std::optional<std::string_view> FindHttpHeader(
    std::span<const HttpHeader> headers, std::string_view name) noexcept {
  for (const HttpHeader& header : headers) {
    if (header.name.size() != name.size()) {
      continue;
    }
    bool equal = true;
    for (std::size_t i = 0; i < name.size(); ++i) {
      const char a = header.name[i];
      const char b = name[i];
      const char lower_a =
          (a >= 'A' && a <= 'Z') ? static_cast<char>(a - 'A' + 'a') : a;
      const char lower_b =
          (b >= 'A' && b <= 'Z') ? static_cast<char>(b - 'A' + 'a') : b;
      if (lower_a != lower_b) {
        equal = false;
        break;
      }
    }
    if (equal) {
      return header.value;
    }
  }
  return std::nullopt;
}

CurlDriver::CurlDriver(EventLoop& loop) : impl_(std::make_unique<Impl>(loop)) {}

CurlDriver::~CurlDriver() = default;

Result<OpId> CurlDriver::Start(HttpRequest request, Handlers handlers) {
  return impl_->StartTransfer(std::move(request), std::move(handlers));
}

Result<OpId> CurlDriver::StartBuffered(HttpRequest request,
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

Result<HttpResponse> CurlDriver::Send(HttpRequest request,
                                      std::size_t max_response_bytes) {
  const std::chrono::milliseconds timeout =
      request.total_timeout > std::chrono::milliseconds::zero()
          ? request.total_timeout
          : std::chrono::seconds{60};
  const std::string target_url = request.url;

  std::optional<Result<HttpResponse>> outcome{};
  PIKE_ASSIGN_OR_RETURN(const OpId op,
                        StartBuffered(std::move(request), max_response_bytes,
                                      [&outcome](Result<HttpResponse> result) {
                                        outcome = std::move(result);
                                      }));
  const Status pumped = impl_->loop.RunUntil(
      op, EventLoop::Now() + timeout + std::chrono::seconds{1});
  if (!outcome.has_value()) {
    (void)Cancel(op);
    if (!pumped.has_value() && pumped.error().code != ErrorCode::kTimeout) {
      return std::unexpected(pumped.error());
    }
    return Fail(ErrorCode::kTimeout,
                "HTTP request to '" + target_url + "' did not respond in time");
  }
  return std::move(*outcome);
}

bool CurlDriver::Cancel(OpId op) noexcept { return impl_->CancelTransfer(op); }

std::size_t CurlDriver::InFlightCount() const noexcept {
  return impl_->InFlight();
}

}  // namespace pike
