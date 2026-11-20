#include <doctest/doctest.h>

#include <pike/support/CurlDriver.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/tools/McpOAuth.hpp>

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace std::chrono_literals;

using pike::CurlDriver;
using pike::EventLoop;
using pike::HttpHeader;
using pike::HttpRequest;
using pike::OpId;
using pike::tools::OAuthCallback;
using pike::tools::OAuthLoopbackListener;

struct BrowserResponse {
  bool done{false};
  long status{0};
  pike::Error error{};
  std::string body{};
};

// One independent HTTP client connection to the loopback listener, driven by
// the test's own reactor (a stand-in for the user's browser).
struct Browser {
  explicit Browser(EventLoop& loop) : driver(loop) {}

  void Visit(std::string url) {
    const std::size_t index = responses.size();
    responses.emplace_back();
    HttpRequest request;
    request.method = "GET";
    request.url = std::move(url);
    request.connect_timeout = 3000ms;
    request.total_timeout = 5000ms;
    auto started = driver.Start(
        std::move(request),
        {.on_body =
             [this, index](std::string_view chunk) {
               responses[index].body.append(chunk);
             },
         .on_complete =
             [this, index](OpId, const pike::HttpTransferResult& result) {
               responses[index].done = true;
               responses[index].status = result.http_status;
               responses[index].error = result.error;
             }});
    REQUIRE(started.has_value());
  }

  // Driver callbacks reference responses, including while CurlDriver's
  // destructor settles outstanding transfers. Declare responses first so the
  // driver is destroyed first and the referenced storage remains alive.
  std::vector<BrowserResponse> responses{};
  CurlDriver driver;
};

std::string QueryEscape(std::string_view text) {
  static constexpr std::string_view kHex = "0123456789ABCDEF";
  std::string out;
  for (const char raw : text) {
    const auto c = static_cast<unsigned char>(raw);
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[(c >> 4U) & 0x0fU]);
      out.push_back(kHex[c & 0x0fU]);
    }
  }
  return out;
}

}  // namespace

TEST_CASE("OAuth loopback listener binds 127.0.0.1 on an ephemeral port") {
  EventLoop loop;
  auto listener = OAuthLoopbackListener::Bind(loop);
  REQUIRE(listener.has_value());
  CHECK(listener->port() > 0);
  CHECK(listener->listening());
  CHECK(listener->RedirectUri() ==
        "http://127.0.0.1:" + std::to_string(listener->port()) + "/callback");
  listener->Close();
  CHECK(!listener->listening());
}

TEST_CASE(
    "OAuth loopback listener captures code and state then closes immediately") {
  EventLoop loop;
  auto listener = OAuthLoopbackListener::Bind(loop);
  REQUIRE(listener.has_value());
  const std::string redirect_uri = listener->RedirectUri();
  const std::uint16_t port = listener->port();

  Browser browser(loop);
  browser.Visit(redirect_uri + "?code=the-code-123&state=state-abc");

  const auto callback = listener->WaitUntil(EventLoop::Now() + 5s, "state-abc");
  REQUIRE(callback.has_value());
  CHECK(callback->code == "the-code-123");
  CHECK(callback->state == "state-abc");
  CHECK(!listener->listening());

  // Drive the reactor until the browser read the completion page.
  const auto deadline = EventLoop::Now() + 5s;
  while (browser.responses.size() == 1 && !browser.responses[0].done &&
         EventLoop::Now() < deadline) {
    const OpId probe = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(5ms,
                                  [&loop, probe] { loop.Complete(probe); });
    REQUIRE(loop.RunUntil(probe, deadline).has_value());
  }
  REQUIRE(browser.responses[0].done);
  CHECK(browser.responses[0].status == 200);
  CHECK(browser.responses[0].body.find("Authorization complete") !=
        std::string::npos);

  // The listener socket is gone: a fresh connection is refused.
  Browser after(loop);
  after.Visit("http://127.0.0.1:" + std::to_string(port) +
              "/callback?code=x&state=y");
  const OpId probe = loop.CreateOp();
  (void)loop.ScheduleTimerAfter(500ms,
                                [&loop, probe] { loop.Complete(probe); });
  (void)loop.RunUntil(probe, EventLoop::Now() + 2s);
  REQUIRE(after.responses.size() == 1);
  REQUIRE(after.responses[0].done);
  CHECK(after.responses[0].error.code != pike::ErrorCode::kUnknown);
}

TEST_CASE("OAuth loopback listener answers unrelated paths and keeps waiting") {
  EventLoop loop;
  auto listener = OAuthLoopbackListener::Bind(loop);
  REQUIRE(listener.has_value());
  const std::string redirect_uri = listener->RedirectUri();

  Browser browser(loop);
  browser.Visit("http://127.0.0.1:" + std::to_string(listener->port()) +
                "/favicon.ico");
  browser.Visit(redirect_uri + "?code=real-code&state=state-1");

  const auto callback = listener->WaitUntil(EventLoop::Now() + 5s, "state-1");
  REQUIRE(callback.has_value());
  CHECK(callback->code == "real-code");

  const auto deadline = EventLoop::Now() + 5s;
  while (EventLoop::Now() < deadline &&
         !(browser.responses.size() == 2 && browser.responses[0].done &&
           browser.responses[1].done)) {
    const OpId probe = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(5ms,
                                  [&loop, probe] { loop.Complete(probe); });
    REQUIRE(loop.RunUntil(probe, deadline).has_value());
  }
  REQUIRE(browser.responses[0].done);
  REQUIRE(browser.responses[1].done);
  CHECK(browser.responses[0].status == 404);
  CHECK(browser.responses[1].status == 200);
}

TEST_CASE("OAuth loopback listener rejects a mismatched state") {
  EventLoop loop;
  auto listener = OAuthLoopbackListener::Bind(loop);
  REQUIRE(listener.has_value());

  Browser browser(loop);
  browser.Visit(listener->RedirectUri() + "?code=code&state=attacker");

  const auto callback =
      listener->WaitUntil(EventLoop::Now() + 5s, "expected-state");
  REQUIRE(!callback.has_value());
  CHECK(callback.error().code == pike::ErrorCode::kAuthError);
  CHECK(callback.error().message.find("state") != std::string::npos);
  CHECK(!listener->listening());

  const auto deadline = EventLoop::Now() + 5s;
  while (!browser.responses[0].done && EventLoop::Now() < deadline) {
    const OpId probe = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(5ms,
                                  [&loop, probe] { loop.Complete(probe); });
    REQUIRE(loop.RunUntil(probe, deadline).has_value());
  }
  REQUIRE(browser.responses[0].done);
  CHECK(browser.responses[0].status == 400);
}

TEST_CASE("OAuth loopback listener surfaces an error redirect") {
  EventLoop loop;
  auto listener = OAuthLoopbackListener::Bind(loop);
  REQUIRE(listener.has_value());

  Browser browser(loop);
  browser.Visit(listener->RedirectUri() +
                "?error=access_denied&error_description=" +
                QueryEscape("user denied the request") + "&state=s1");

  const auto callback = listener->WaitUntil(EventLoop::Now() + 5s, "s1");
  REQUIRE(!callback.has_value());
  CHECK(callback.error().code == pike::ErrorCode::kAuthError);
  CHECK(callback.error().message.find("access_denied") != std::string::npos);
  CHECK(callback.error().message.find("user denied the request") !=
        std::string::npos);
  CHECK(!listener->listening());
}

TEST_CASE("OAuth loopback listener times out without a redirect and closes") {
  EventLoop loop;
  auto listener = OAuthLoopbackListener::Bind(loop);
  REQUIRE(listener.has_value());
  const std::uint16_t port = listener->port();

  const auto callback = listener->WaitUntil(EventLoop::Now() + 20ms, "s1");
  REQUIRE(!callback.has_value());
  CHECK(callback.error().code == pike::ErrorCode::kTimeout);
  CHECK(!listener->listening());

  Browser browser(loop);
  browser.Visit("http://127.0.0.1:" + std::to_string(port) +
                "/callback?code=x&state=y");
  const OpId probe = loop.CreateOp();
  (void)loop.ScheduleTimerAfter(300ms,
                                [&loop, probe] { loop.Complete(probe); });
  (void)loop.RunUntil(probe, EventLoop::Now() + 2s);
  REQUIRE(browser.responses[0].done);
  CHECK(browser.responses[0].error.code != pike::ErrorCode::kUnknown);
}

TEST_CASE("OAuth loopback listener Close cancels a pending wait") {
  EventLoop loop;
  auto listener = OAuthLoopbackListener::Bind(loop);
  REQUIRE(listener.has_value());

  (void)loop.ScheduleTimerAfter(10ms, [&listener] { listener->Close(); });
  const auto callback = listener->WaitUntil(EventLoop::Now() + 5s, "s1");
  REQUIRE(!callback.has_value());
  CHECK(callback.error().code == pike::ErrorCode::kCancelled);
}
