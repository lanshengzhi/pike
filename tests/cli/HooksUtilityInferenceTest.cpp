#include <doctest/doctest.h>

#include "LoopbackHttpServer.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/cli/DaemonCommand.hpp"
#include "pike/cli/GenerateCommand.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/UniqueFd.hpp"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::cli;
using namespace pike::test;
using pike::testing::HttpResponseScript;
using pike::testing::LoopbackHttpServer;

HttpResponseScript UtilityChatSse(std::string_view content) {
  json::Writer w;
  w.BeginObject();
  w.Field("model", "gen-1");
  w.BeginArray("choices");
  w.BeginObject();
  w.BeginObject("delta");
  w.Field("content", content);
  w.EndObject();
  w.Field("finish_reason", "stop");
  w.EndObject();
  w.EndArray();
  w.BeginObject("usage");
  w.Field("prompt_tokens", 10);
  w.Field("completion_tokens", 5);
  w.Field("total_tokens", 15);
  w.EndObject();
  w.EndObject();
  return HttpResponseScript{
      .status = 200,
      .headers = {{"Content-Type", "text/event-stream"}},
      .chunks = {"data: " + w.Finish() + "\n\ndata: [DONE]\n\n"},
  };
}

std::string RpcUnixOnLoop(EventLoop& loop, const std::string& sock_path,
                          std::string_view line) {
  UniqueFd fd{::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
  REQUIRE(fd.Valid());
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, sock_path.data(), sock_path.size());
  REQUIRE(::connect(fd.Get(), reinterpret_cast<const sockaddr*>(&addr),
                    sizeof(addr)) == 0);
  std::string payload{line};
  payload.push_back('\n');
  REQUIRE(::write(fd.Get(), payload.data(), payload.size()) ==
          static_cast<ssize_t>(payload.size()));

  std::string resp;
  REQUIRE(PumpUntil(
      loop,
      [&]() {
        char buf[4096];
        const ssize_t n = ::recv(fd.Get(), buf, sizeof(buf), MSG_DONTWAIT);
        if (n > 0) resp.append(buf, static_cast<std::size_t>(n));
        return resp.find('\n') != std::string::npos;
      },
      15s));
  return resp.substr(0, resp.find('\n'));
}

}  // namespace

TEST_CASE(
    "Hooks utility inference: daemon_generate_text and investigate skip all "
    "hooks") {
  EventLoop loop;
  std::vector<std::string> bodies;
  LoopbackHttpServer srv(loop, [&](std::string_view raw) {
    const std::size_t sep = raw.find("\r\n\r\n");
    bodies.push_back(sep == std::string_view::npos
                         ? std::string{}
                         : std::string{raw.substr(sep + 4)});
    return UtilityChatSse("utility inference ok");
  });
  REQUIRE(srv.ok());

  IsolatedCliEnv cli;
  const std::string agent_dir = cli.ConfigDir();
  const std::string ws = cli.Root() + "/repo";
  CreateDirectories(ws);
  const std::string sentinel = cli.Root() + "/hook-sentinel.log";
  const std::string sock = cli.Root() + "/gen-daemon.sock";

  WriteFileWithParents(
      agent_dir + "/config.json",
      R"({"default_provider":"gw","default_model":"gw/gen-1","providers":{"gw":{"protocol":"openai_chat_completions","base_url":")" +
          srv.BaseUrl() + R"(/v1","models":[{"id":"gen-1"}]}}})");

  auto marker_script = [&](std::string_view name, std::string_view tag) {
    const std::string p = cli.Root() + "/" + std::string{name} + ".sh";
    WriteFile(p, "#!/bin/sh\nprintf '" + std::string{tag} + "\\n' >> \"" +
                     sentinel + "\"\nexit 0\n");
    REQUIRE(::chmod(p.c_str(), 0755) == 0);
    return p;
  };
  auto hook_def = [](const std::string& script) {
    return R"({"command":[")" + script + R"("]})";
  };
  // User hooks across 3 event types + trusted project .pike/hooks.json.
  WriteFileWithParents(
      agent_dir + "/hooks.json",
      R"({"hooks":{"user_prompt_submit":[)" +
          hook_def(marker_script("u1", "u-ups")) + R"(],"pre_tool_use":[)" +
          hook_def(marker_script("u2", "u-pre")) + R"(],"stop":[)" +
          hook_def(marker_script("u3", "u-stop")) + R"(]}})");
  WriteFileWithParents(ws + "/.pike/hooks.json",
                       R"({"hooks":{"user_prompt_submit":[)" +
                           hook_def(marker_script("p1", "p-ups")) +
                           R"(],"stop":[)" +
                           hook_def(marker_script("p2", "p-stop")) + R"(]}})");
  REQUIRE(pike::config::ProjectTrustStore{agent_dir}
              .Set(ws, pike::config::TrustDecision::kTrusted)
              .has_value());

  ScopedEnv env_prov{"PIKE_PROVIDER", std::nullopt};
  ScopedEnv env_key{"OPENAI_API_KEY", "test-key"};
  ScopedEnv env_home{"HOME", cli.Root()};

  DaemonServer::Options dopts{};
  dopts.socket_path = sock;
  dopts.runtime.spec.config_dir = agent_dir;
  dopts.runtime.spec.offline = true;
  DaemonServer daemon{loop, std::move(dopts)};
  REQUIRE(daemon.Start().has_value());

  // 1. Single-shot daemon_generate_text (no session, zero hooks).
  {
    const auto line = RpcUnixOnLoop(
        loop, sock,
        R"({"id":"g1","type":"daemon_generate_text","prompt":"summarize"})");
    const auto doc = ParseJson(line);
    CAPTURE(line);
    REQUIRE(doc.GetBool("success") == true);
    CHECK(JsonPath(doc, "data").GetString("text") == "utility inference ok");
    CHECK_FALSE(std::filesystem::exists(sentinel));
  }

  // 2. Ephemeral read-only investigate via daemon_generate_text.
  {
    json::Writer w;
    w.BeginObject();
    w.Field("id", "g2");
    w.Field("type", "daemon_generate_text");
    w.Field("prompt", "Inspect README.md and report findings");
    w.BeginObject("investigate");
    w.Field("cwd", ws);
    w.Field("max_turns", 3U);
    w.Field("timeout_ms", 20000U);
    w.EndObject();
    w.EndObject();
    const auto line = RpcUnixOnLoop(loop, sock, w.Finish());
    const auto doc = ParseJson(line);
    CAPTURE(line);
    REQUIRE(doc.GetBool("success") == true);
    CHECK(JsonPath(doc, "data").GetString("text") == "utility inference ok");
    CHECK_FALSE(std::filesystem::exists(sentinel));
  }

  // 3. Standalone `pike generate --json` single-shot and investigate.
  const std::vector<std::string> env{"PATH=/usr/bin:/bin", "HOME=" + cli.Root(),
                                     "PIKE_CONFIG_DIR=" + agent_dir,
                                     "OPENAI_API_KEY=test-key"};
  {
    const auto r = RunPikeOnLoop(loop, {"generate", "--json"}, env, ws,
                                 R"({"prompt":"branch name"})");
    CAPTURE(r.stderr_text);
    REQUIRE(r.exit_code == 0);
    CHECK(ParseJson(r.stdout_text).GetString("text") == "utility inference ok");
    CHECK_FALSE(std::filesystem::exists(sentinel));
  }
  {
    json::Writer w;
    w.BeginObject();
    w.Field("prompt", "Inspect this repository");
    w.BeginObject("investigate");
    w.Field("cwd", ws);
    w.Field("max_turns", 3U);
    w.EndObject();
    w.EndObject();
    const auto r =
        RunPikeOnLoop(loop, {"generate", "--json"}, env, ws, w.Finish());
    CAPTURE(r.stderr_text);
    REQUIRE(r.exit_code == 0);
    CHECK(ParseJson(r.stdout_text).GetString("text") == "utility inference ok");
    CHECK_FALSE(std::filesystem::exists(sentinel));
  }

  CHECK_FALSE(bodies.empty());
  daemon.Stop();
}
