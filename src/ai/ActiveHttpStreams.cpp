#include "ActiveHttpStreams.hpp"

#include "pike/support/Json.hpp"
#include "pike/support/SseParser.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::ai::proto_detail {

std::uint64_t ParseRetryAfterMs(
    std::span<const pike::HttpHeader> headers) noexcept;
pike::Error ClassifyProviderError(long http_status, std::string_view body,
                                  std::uint64_t retry_after_ms,
                                  std::string_view provider_name);

struct ActiveHttpStreams::Ctx {
  std::string provider_name{}, error_body{};
  pike::HttpClient* http{nullptr};
  pike::OpId op{0};
  long http_status{0};
  std::uint64_t retry_after_ms{0};
  std::optional<pike::Error> decode_error{}, timeout_error{};
  FeedEventFn feed_event{};
  FinalizeFn finalize{};
  detail::StreamCompletionCallback on_complete{};
  std::shared_ptr<detail::StreamLiveness> liveness{};
  std::unique_ptr<SseParser> parser{};
};

std::unique_ptr<SseParser> ActiveHttpStreams::MakeParser(
    Ctx* raw, std::size_t max_bytes) {
  return std::make_unique<SseParser>(
      [raw](const SseParser::Event& ev) {
        if (!raw->on_complete || raw->decode_error) return;
        if (const auto st = raw->feed_event(ev); !st) {
          raw->decode_error = st.error();
          return;
        }
        if (raw->on_complete && !raw->decode_error && raw->liveness) {
          raw->liveness->OnDecodedEvent(ev);
        }
      },
      max_bytes,
      [raw]() {
        if (raw->on_complete && !raw->decode_error && raw->liveness) {
          raw->liveness->OnSseComment();
        }
      });
}

void ActiveHttpStreams::CompleteTransfer(
    const std::shared_ptr<Ctx>& ctx,
    const pike::WeakHandle<ActiveHttpStreams>& self,
    const pike::HttpTransferResult& res) {
  if (auto* owner = self.Get()) owner->active_ops_.erase(ctx->op);
  if (!ctx->on_complete) return;
  if (ctx->liveness) ctx->liveness->Stop();

  std::optional<pike::Error> failure{};
  if (ctx->timeout_error.has_value() || !res.ok()) {
    if (ctx->decode_error.has_value() &&
        (ctx->timeout_error.has_value() ||
         res.error.code != pike::ErrorCode::kCancelled)) {
      failure = std::move(*ctx->decode_error);
    } else if (ctx->timeout_error.has_value()) {
      failure = std::move(*ctx->timeout_error);
    } else {
      failure = res.error;
    }
  } else if (ctx->http_status >= 400) {
    failure = ClassifyProviderError(ctx->http_status, ctx->error_body,
                                    ctx->retry_after_ms, ctx->provider_name);
  } else {
    // parser->Complete() may still deliver a trailing event through on_event,
    // so keep ctx->on_complete and callbacks alive until after it runs.
    if (!ctx->decode_error && ctx->parser && !ctx->parser->Complete()) {
      ctx->decode_error = ctx->parser->status().error();
    }
    if (!ctx->decode_error && ctx->finalize) {
      if (const auto st = ctx->finalize(); !st) {
        ctx->decode_error = st.error();
      }
    }
    if (ctx->decode_error) failure = std::move(*ctx->decode_error);
  }

  if (failure.has_value() && ctx->retry_after_ms > 0 &&
      failure->retry_after_ms == 0) {
    failure->retry_after_ms = ctx->retry_after_ms;
  }

  auto cb = std::move(ctx->on_complete);
  ctx->parser.reset();
  ctx->feed_event = {};
  ctx->finalize = {};
  ctx->liveness.reset();
  if (!cb) return;
  if (failure.has_value()) {
    cb(std::unexpected(std::move(*failure)));
    return;
  }
  cb(pike::Ok());
}

pike::Result<pike::OpId> ActiveHttpStreams::StartSseStream(
    pike::HttpRequest request, std::string provider_name,
    FeedEventFn feed_sse_event, FinalizeFn on_eof,
    detail::StreamCompletionCallback on_complete,
    std::size_t max_sse_buffer_bytes,
    detail::StreamLiveness::Config liveness_cfg,
    detail::TerminalSignal& terminal_signal) {
  auto ctx = std::make_shared<Ctx>();
  ctx->provider_name = std::move(provider_name);
  ctx->http = &http_;
  ctx->feed_event = std::move(feed_sse_event);
  ctx->finalize = std::move(on_eof);
  ctx->on_complete = std::move(on_complete);
  ctx->liveness = std::make_shared<detail::StreamLiveness>(
      http_.Loop(), std::move(liveness_cfg));
  ctx->parser = MakeParser(ctx.get(), max_sse_buffer_bytes);

  const auto weak_ctx = std::weak_ptr<Ctx>(ctx);
  ctx->liveness->SetOnTimeout([weak_ctx](pike::Error err) mutable {
    auto c = weak_ctx.lock();
    if (!c || !c->on_complete) return;
    c->timeout_error = std::move(err);
    // Timer callbacks run outside libcurl body/header callbacks, so the
    // underlying transfer can be cancelled synchronously here.
    if (c->op != 0 && c->http != nullptr) (void)c->http->Cancel(c->op);
  });
  ctx->liveness->SetOnConflict([weak_ctx]() mutable {
    if (auto c = weak_ctx.lock(); c && c->on_complete && !c->decode_error) {
      c->decode_error =
          pike::MakeError(pike::ErrorCode::kProtocolError,
                          "conflicting terminal event after stream terminal");
    }
  });
  const auto weak_live = std::weak_ptr<detail::StreamLiveness>(ctx->liveness);
  terminal_signal.cb = [weak_live](std::optional<std::string_view> key) {
    if (auto live = weak_live.lock()) live->OnTerminal(key);
  };

  const auto self = lifetime_.Weak();
  ctx->liveness->Start();
  auto started = http_.Start(
      std::move(request),
      {.on_headers =
           [ctx](long status, std::span<const pike::HttpHeader> hdrs) {
             ctx->http_status = status;
             ctx->retry_after_ms = ParseRetryAfterMs(hdrs);
             if (ctx->on_complete && ctx->liveness)
               ctx->liveness->OnOriginHeaders();
           },
       .on_body =
           [ctx](std::string_view chunk) {
             if (ctx->http_status >= 400) {
               if (ctx->error_body.size() < 16384) {
                 ctx->error_body.append(
                     chunk.substr(0, 16384 - ctx->error_body.size()));
               }
               return;
             }
             if (!ctx->decode_error && ctx->parser &&
                 !ctx->parser->Feed(chunk)) {
               ctx->decode_error = ctx->parser->status().error();
             }
           },
       .on_complete =
           [self, ctx](pike::OpId /*op*/, const pike::HttpTransferResult& res) {
             CompleteTransfer(ctx, self, res);
           }});
  if (!started) {
    ctx->liveness->Stop();
    return std::unexpected(std::move(started.error()));
  }
  ctx->op = *started;
  active_ops_.insert(*started);
  return *started;
}

}  // namespace pike::ai::proto_detail
