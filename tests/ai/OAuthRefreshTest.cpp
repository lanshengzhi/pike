#include "TestDsl.hpp"

#include "pike/config/ProviderCredentialStore.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace oauth_refresh_test {

using namespace pike;
using namespace pike::ai;
using namespace pike::test;
using namespace pike::testing;
namespace sse = pike::test::sse;

std::int64_t NowSec() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// A provider whose answer to a refresh waits until the test sends it. It spends
// the old refresh token when the request arrives, so the answer holds the only
// one that still works.
struct SlowRefresh {
  EventLoop loop{};
  HttpClient http{HttpClient::CreateUntraced(loop)};
  int refreshes{0};
  std::string authorization{};
  LoopbackHttpServer srv{
      loop, [this](std::string_view raw) {
        const auto req = ParseRecordedRequest(raw);
        if (req.target == "/oauth/token") {
          ++refreshes;
          return HttpResponseScript{.keep_open_after_chunks = true,
                                    .stream_tag = "refresh"};
        }
        authorization = req.Header("Authorization");
        return sse::SseResponse(
            {sse::MinimalStopFrame(ProviderProtocol::kAnthropicMessages)});
      }};
  TempDir tmp{};
  config::ProviderCredentialStore store{tmp.Path() + "/data"};
  ScopedEnv no_key{"ANTHROPIC_API_KEY"};
  std::optional<ModelRuntime> models{};
  const InferenceRequest request{
      .model = "anthropic/claude-sonnet-4",
      .messages = {{.role = MessageRole::kUser, .content = "hello"}}};

  SlowRefresh() {
    REQUIRE(srv.ok());
    WriteFileWithParents(
        tmp.Path() + "/cfg/config.json",
        R"({"providers":{"anthropic":{"protocol":"anthropic_messages","base_url":")" +
            srv.BaseUrl() + R"("}}})");
    REQUIRE(store
                .SetOAuth("anthropic",
                          {.auth_type = "oauth",
                           .access_token = "sk-ant-oat-old",
                           .refresh_token = "rt-old",
                           .expires_at_unix_sec = NowSec() + 60,
                           .token_endpoint = srv.BaseUrl() + "/oauth/token",
                           .client_id = "client",
                           .scope = "user:inference",
                           .is_subscription = true})
                .has_value());
    auto opened = ModelRuntime::Open(http, {.cwd = tmp.Path(),
                                            .config_dir = tmp.Path() + "/cfg",
                                            .data_dir = tmp.Path() + "/data",
                                            .state_dir = tmp.Path() + "/state",
                                            .project_trusted = false});
    REQUIRE(opened.has_value());
    models = std::move(*opened);
  }
};

TEST_CASE("OAuth refresh: cancelling a stream keeps the rotated token") {
  SlowRefresh f;
  CancelSource cancel;
  std::optional<Status> outcome;
  const AsyncOp stream = StartTask(
      f.loop, f.models->Inference().Stream(f.request, {}, cancel.Token()),
      [&](Status status) { outcome = std::move(status); });
  REQUIRE(PumpUntil(f.loop, [&] { return f.refreshes == 1; }));

  cancel.Cancel();
  // The operator does not wait for the provider's answer.
  REQUIRE(PumpUntil(f.loop, [&] { return outcome.has_value(); }));
  CheckErr(*outcome, ErrorCode::kCancelled);

  REQUIRE(f.srv.PushToStream(
      "refresh",
      R"({"access_token":"sk-ant-oat-new","refresh_token":"rt-new","expires_in":3600})",
      /*close_after=*/true));
  CHECK(PumpUntil(f.loop, [&] {
    const auto got = f.store.Get("anthropic");
    return got && *got && (*got)->refresh_token == "rt-new";
  }));

  REQUIRE(RunTaskSync(f.loop, f.models->Inference().Stream(f.request, {}))
              .has_value());
  CHECK(f.refreshes == 1);
  CHECK(f.authorization == "Bearer sk-ant-oat-new");
}

TEST_CASE("OAuth refresh: closing the runtime ends the refresh and its lock") {
  SlowRefresh f;
  CancelSource cancel;
  std::optional<Status> outcome;
  const AsyncOp stream = StartTask(
      f.loop, f.models->Inference().Stream(f.request, {}, cancel.Token()),
      [&](Status status) { outcome = std::move(status); });
  REQUIRE(PumpUntil(f.loop, [&] { return f.refreshes == 1; }));
  CHECK_FALSE(f.store.AcquireExclusiveLock().has_value());

  SUBCASE("while the stream waits for it") {}
  SUBCASE("after the stream was cancelled") { cancel.Cancel(); }
  f.models.reset();
  CHECK(PumpUntil(f.loop, [&] { return outcome.has_value(); }));
  CheckErr(outcome.value_or(Ok()), ErrorCode::kCancelled);
  CHECK(f.store.AcquireExclusiveLock().has_value());
}

}  // namespace oauth_refresh_test
