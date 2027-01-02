#include <doctest/doctest.h>

#include "HostClient.hpp"
#include "PikeE2ERunner.hpp"
#include "TestPaths.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/cli/CliApp.hpp"
#include "pike/cli/DaemonCommand.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/UniqueFd.hpp"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::cli;
using namespace pike::test;

std::string RpcOnLoop(EventLoop& loop, const std::string& sock_path,
                      std::string_view request_json) {
  UniqueFd fd{::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
  REQUIRE(fd.Valid());
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  REQUIRE(sock_path.size() < sizeof(addr.sun_path));
  std::memcpy(addr.sun_path, sock_path.data(), sock_path.size());
  const int rc = ::connect(fd.Get(), reinterpret_cast<const sockaddr*>(&addr),
                           sizeof(addr));
  REQUIRE((rc == 0 || errno == EINPROGRESS));
  std::string out = std::string{request_json} + "\n";
  std::string resp;
  const OpId done = loop.CreateOp();
  REQUIRE(loop.RegisterFd(
                  fd.Get(), EPOLLIN | EPOLLOUT | EPOLLRDHUP,
                  [&](std::uint32_t ev) {
                    if ((ev & EPOLLOUT) != 0U && !out.empty()) {
                      const ssize_t n =
                          ::write(fd.Get(), out.data(), out.size());
                      if (n > 0) out.erase(0, static_cast<std::size_t>(n));
                      if (out.empty()) {
                        (void)loop.ModifyFd(fd.Get(), EPOLLIN | EPOLLRDHUP);
                      }
                    }
                    if ((ev & EPOLLIN) != 0U) {
                      char buf[4096];
                      for (;;) {
                        const ssize_t n = ::read(fd.Get(), buf, sizeof(buf));
                        if (n > 0) {
                          resp.append(buf, static_cast<std::size_t>(n));
                          if (resp.find('\n') != std::string::npos) {
                            loop.Complete(done);
                            return;
                          }
                          continue;
                        }
                        break;
                      }
                    }
                    if (ev & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) {
                      loop.Complete(done);
                    }
                  })
              .has_value());
  REQUIRE(loop.RunUntil(done, EventLoop::Now() + 15s).has_value());
  (void)loop.RemoveFd(fd.Get());
  const std::size_t nl = resp.find('\n');
  REQUIRE(nl != std::string::npos);
  return resp.substr(0, nl);
}

struct DaemonHookRig {
  IsolatedCliEnv cli{};
  EventLoop loop{};
  std::string sse_file;
  std::string hits;
  std::string sock;
  ScopedEnv prov_env{"PIKE_PROVIDER", "mock"};
  ScopedEnv sse_env;
  ScopedEnv depth_env{"PIKE_HOOK_DEPTH", std::nullopt};
  std::unique_ptr<DaemonServer> daemon{};

  explicit DaemonHookRig(bool daemon_default_no_hooks = false)
      : sse_file(cli.Root() + "/reply.sse"),
        hits(cli.Root() + "/hits.log"),
        sock(cli.Root() + "/daemon.sock"),
        sse_env("PIKE_MOCK_SSE", sse_file) {
    WriteFile(sse_file, pike::test::sse::ChatTurn("daemon mock reply"));
    DaemonServer::Options dopts{};
    dopts.socket_path = sock;
    dopts.runtime.spec.config_dir = cli.ConfigDir();
    dopts.runtime.spec.no_hooks = daemon_default_no_hooks;
    dopts.runtime.spec.offline = true;
    daemon = std::make_unique<DaemonServer>(loop, std::move(dopts));
    REQUIRE(daemon->Start().has_value());
  }

  ~DaemonHookRig() { daemon->Stop(); }

  std::string MarkerScript(std::string_view name, std::string_view tag) const {
    const std::string path = cli.Root() + "/" + std::string{name} + "-hook.sh";
    WriteFile(path, "#!/bin/sh\nprintf '" + std::string{tag} + "\\n' >> \"" +
                        hits + "\"\nexit 0\n");
    REQUIRE(::chmod(path.c_str(), 0755) == 0);
    return path;
  }

  std::string WriteHooksFile(std::string_view file_name,
                             const std::string& script) const {
    const std::string path = cli.Root() + "/" + std::string{file_name};
    WriteFile(
        path,
        R"({"hooks":{"user_prompt_submit":[{"name":"exp-h","command":[")" +
            script + R"("]}]}})");
    return path;
  }

  json::Value Call(std::string_view id, std::string_view type,
                   std::string_view key,
                   const std::function<void(json::Writer&)>& write_spec,
                   std::string_view prompt = {}) {
    json::Writer w;
    w.BeginObject();
    w.Field("id", id);
    w.Field("type", type);
    if (!key.empty()) w.Field("key", std::string{key});
    if (!prompt.empty()) w.Field("prompt", prompt);
    if (type == "daemon_attach") {
      w.Field("protocol_version", kHostProtocolVersion);
      w.Field("history_projection", "metadata_only");
    }
    if (write_spec) {
      w.BeginObject("session_spec");
      write_spec(w);
      w.EndObject();
    }
    w.EndObject();
    return ParseJson(RpcOnLoop(loop, sock, w.Finish()));
  }

  static void BaseSessionFields(json::Writer& w, const std::string& cwd) {
    w.Field("session_mode", "in_memory");
    w.Field("cwd", cwd);
    w.Field("no_mcp", true);
  }
};

}  // namespace

TEST_CASE(
    "Hooks daemon: ParseDaemonStartArgs accepts hooks flags and rejects "
    "conflict") {
  auto parse_d = [](std::initializer_list<std::string_view> args) {
    return ParseDaemonStartArgs(std::vector<std::string_view>{args}, false);
  };
  const auto nh = parse_d({"--no-hooks"});
  REQUIRE(nh.has_value());
  CHECK(nh->options.runtime.spec.no_hooks);

  const auto h = parse_d({"--hooks", "/tmp/dh.json"});
  REQUIRE(h.has_value());
  CHECK(h->options.runtime.spec.hooks_config_path == "/tmp/dh.json");

  CHECK_FALSE(parse_d({"--hooks", "/tmp/dh.json", "--no-hooks"}).has_value());
  CHECK_FALSE(parse_d({"--hooks="}).has_value());
}

TEST_CASE("Hooks daemon: daemon_open_session and daemon_attach hooks drift") {
  DaemonHookRig rig;
  const std::string p1 =
      rig.WriteHooksFile("hooks-a.json", rig.MarkerScript("a", "explicit-a"));
  const std::string p2 =
      rig.WriteHooksFile("hooks-b.json", rig.MarkerScript("b", "explicit-b"));

  auto spec_with = [&](bool no_hooks, const std::string& hp) {
    return [no_hooks, hp, &rig](json::Writer& w) {
      DaemonHookRig::BaseSessionFields(w, rig.cli.Root());
      w.Field("no_hooks", no_hooks);
      if (!hp.empty()) w.Field("hooks_config_path", hp);
    };
  };

  SUBCASE("conflicting hook options fail at open") {
    const auto result = rig.Call("o0", "daemon_open_session", "k-conflict",
                                 spec_with(true, p1));
    CHECK(result.GetBool("success") == false);
    CHECK(result.GetString("error_code") == "invalid_argument");
  }

  SUBCASE("identical reuse succeeds; no_hooks drift fails invalid_argument") {
    const auto r1 =
        rig.Call("o1", "daemon_open_session", "k-open", spec_with(true, ""));
    REQUIRE(r1.GetBool("success") == true);
    CHECK(r1.GetString("command").value_or("") == "daemon_open_session");
    const auto data1 = JsonPath(r1, "data");
    CHECK(data1.IsObject());
    CHECK(data1.GetBool("reused") == false);

    const auto r2 =
        rig.Call("o2", "daemon_open_session", "k-open", spec_with(true, ""));
    REQUIRE(r2.GetBool("success") == true);
    CHECK(JsonPath(r2, "data").GetBool("reused") == true);

    const auto drift =
        rig.Call("o3", "daemon_open_session", "k-open", spec_with(false, ""));
    CHECK(drift.GetBool("success") == false);
    CHECK(drift.GetString("error_code") == "invalid_argument");
    CheckHas(drift.GetString("error").value_or(""), "no_hooks");
  }

  SUBCASE("hooks_config_path drift and relative paths fail") {
    const auto r1 =
        rig.Call("o1", "daemon_open_session", "k-path", spec_with(false, p1));
    REQUIRE(r1.GetBool("success") == true);

    for (const std::string& hp : {p2, std::string{}}) {
      const auto d =
          rig.Call("od", "daemon_open_session", "k-path", spec_with(false, hp));
      CAPTURE(hp);
      CHECK(d.GetBool("success") == false);
      CHECK(d.GetString("error_code") == "invalid_argument");
      CheckHas(d.GetString("error").value_or(""), "hooks_config_path");
    }

    // The daemon cannot know which directory a relative path was meant for,
    // even when one happens to name the same file under the session's cwd.
    for (const std::string& hp : {"./" + p1.substr(rig.cli.Root().size() + 1),
                                  std::string{"~/hooks-a.json"}}) {
      CAPTURE(hp);
      const auto rel = rig.Call("orel", "daemon_open_session", "k-path",
                                spec_with(false, hp));
      CHECK(rel.GetBool("success") == false);
      CHECK(rel.GetString("error_code") == "invalid_argument");
      CheckHas(rel.GetString("error").value_or(""), "must be absolute");
    }
  }

  SUBCASE("daemon_attach reuse validates hooks drift") {
    const auto r1 =
        rig.Call("o1", "daemon_open_session", "k-att", spec_with(false, p1));
    REQUIRE(r1.GetBool("success") == true);

    const auto d1 =
        rig.Call("a1", "daemon_attach", "k-att", spec_with(true, ""));
    CHECK(d1.GetBool("success") == false);
    CHECK(d1.GetString("error_code") == "invalid_argument");

    const auto d2 =
        rig.Call("a2", "daemon_attach", "k-att", spec_with(false, p2));
    CHECK(d2.GetBool("success") == false);
    CHECK(d2.GetString("error_code") == "invalid_argument");

    // Same spec still attaches cleanly after failed drift attempts.
    const auto ok =
        rig.Call("a3", "daemon_attach", "k-att", spec_with(false, p1));
    CAPTURE(ok.GetString("error").value_or(""));
    REQUIRE(ok.GetBool("success") == true);
  }

  SUBCASE("bad explicit paths and conflicting options fail at open") {
    const std::string missing = rig.cli.Root() + "/absent-hooks.json";
    const auto bad = rig.Call("ob", "daemon_open_session", "k-bad",
                              spec_with(false, missing));
    CHECK(bad.GetBool("success") == false);
    CHECK(bad.GetString("error_code") == "not_found");

    const auto prec = rig.Call("op", "daemon_open_session", "k-prec",
                               spec_with(true, missing));
    CAPTURE(prec.GetString("error").value_or(""));
    CHECK(prec.GetBool("success") == false);
    CHECK(prec.GetString("error_code") == "invalid_argument");
  }
}

TEST_CASE("Hooks daemon: daemon_run executes and reuses hooks settings") {
  // Daemon started with default no_hooks=true to verify client no_hooks=false
  // overrides it.
  DaemonHookRig rig{/*daemon_default_no_hooks=*/true};
  WriteFileWithParents(
      rig.cli.ConfigDir() + "/hooks.json",
      R"({"hooks":{"user_prompt_submit":[{"name":"u-h","command":[")" +
          rig.MarkerScript("u", "user") + R"("]}]}})");
  const std::string p1 =
      rig.WriteHooksFile("hooks-a.json", rig.MarkerScript("a", "explicit-a"));

  auto spec_for = [](bool no_hooks, const std::string& hp) {
    return [no_hooks, hp](json::Writer& w) {
      w.Field("session_mode", "in_memory");
      w.Field("no_mcp", true);
      w.Field("no_hooks", no_hooks);
      if (!hp.empty()) w.Field("hooks_config_path", hp);
    };
  };

  const auto r1 = rig.Call("r1", "daemon_run", "k-run1", spec_for(false, p1),
                           "first prompt");
  CAPTURE(r1.GetString("error").value_or(""));
  REQUIRE(r1.GetBool("success") == true);
  CHECK(JsonPath(r1, "data").GetString("status") == "completed");
  CHECK(ReadFileOrEmpty(rig.hits) == "explicit-a\n");

  const auto r2 = rig.Call("r2", "daemon_run", "k-run1", spec_for(false, p1),
                           "second prompt");
  CAPTURE(r2.GetString("error").value_or(""));
  REQUIRE(r2.GetBool("success") == true);
  CHECK(ReadFileOrEmpty(rig.hits) == "explicit-a\nexplicit-a\n");

  const auto drift = rig.Call("r3", "daemon_run", "k-run1", spec_for(true, p1),
                              "drift prompt");
  CHECK(drift.GetBool("success") == false);
  CHECK(drift.GetString("error_code") == "invalid_argument");

  const auto r4 = rig.Call("r4", "daemon_run", "k-nh", spec_for(true, ""),
                           "no hooks prompt");
  REQUIRE(r4.GetBool("success") == true);
  CHECK(ReadFileOrEmpty(rig.hits) == "explicit-a\nexplicit-a\n");

  const auto r5 = rig.Call("r5", "daemon_run", "k-disc", spec_for(false, ""),
                           "default discovery prompt");
  CAPTURE(r5.GetString("error").value_or(""));
  REQUIRE(r5.GetBool("success") == true);
  CHECK(ReadFileOrEmpty(rig.hits) == "explicit-a\nexplicit-a\nuser\n");
}

namespace {

struct DaemonProc {
  EventLoop& loop;
  IsolatedCliEnv& cli;
  ProcDriver procs;
  std::string sock;
  OpId op{0};
  bool exited{false};
  int exit_code{-1};
  std::string stderr_text{};

  DaemonProc(EventLoop& l, IsolatedCliEnv& c, const std::string& sse_file)
      : loop(l), cli(c), procs(l), sock(c.Root() + "/daemon.sock") {
    ProcDriver::SpawnConfig cfg{};
    cfg.working_directory = c.Root();
    cfg.retain_output = false;
    cfg.env_unset = {"PIKE_HOOK_DEPTH", "PIKE_DAEMON", "ANTHROPIC_API_KEY",
                     "OPENAI_API_KEY"};
    for (const std::string& kv :
         c.Env({"PATH=/usr/bin:/bin", "PIKE_PROVIDER=mock",
                "PIKE_MOCK_SSE=" + sse_file})) {
      const auto eq = kv.find('=');
      cfg.env_set.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
    }
    std::vector<std::string> argv{PikeBin(),  "daemon", "start",
                                  "--socket", sock,     "--parent-death-exit"};
    auto spawned = procs.Spawn(
        std::move(argv), std::move(cfg),
        [this](ProcDriver::Stream stream, std::string_view data) {
          if (stream == ProcDriver::Stream::kStderr) stderr_text.append(data);
        },
        [this](OpId, const ProcDriver::Outcome& outcome) {
          exited = true;
          exit_code = outcome.exit_code;
        });
    REQUIRE(spawned.has_value());
    op = *spawned;
    std::error_code ec;
    REQUIRE(PumpUntil(
        loop, [&] { return exited || std::filesystem::exists(sock, ec); }, 8s));
    REQUIRE_FALSE(exited);
  }

  void Stop() {
    if (exited) return;
    (void)RunPikeOnLoop(loop, {"daemon", "stop", "--socket", sock}, cli.Env(),
                        cli.Root());
    (void)PumpUntil(loop, [&] { return exited; }, 8s);
    if (!exited) {
      (void)procs.CancelAll();
      (void)loop.RunUntil(op, EventLoop::Now() + 3s);
    }
  }

  ~DaemonProc() { Stop(); }
};

std::vector<std::string> ClientEnvFor(const IsolatedCliEnv& cli,
                                      const std::string& cwd,
                                      const std::string& sse_file) {
  auto env = cli.Env({"PATH=/usr/bin:/bin", "PIKE_PROVIDER=mock",
                      "PIKE_MOCK_SSE=" + sse_file});
  for (auto& kv : env) {
    if (kv.starts_with("PIKE_WORKSPACE=")) kv = "PIKE_WORKSPACE=" + cwd;
  }
  return env;
}

}  // namespace

TEST_CASE("Hooks daemon: CLI daemon_run and daemon_attach invocations E2E") {
  IsolatedCliEnv cli;
  ScopedEnv depth_env{"PIKE_HOOK_DEPTH", std::nullopt};
  const std::string ws = cli.Root() + "/client-ws";
  CreateDirectories(ws);
  const std::string hits = cli.Root() + "/cli-daemon-hits.log";
  const std::string sse_file = cli.Root() + "/cli-reply.sse";
  WriteFile(sse_file, pike::test::sse::ChatTurn("daemon routed ok"));

  auto write_script = [&](std::string_view name, std::string_view tag) {
    const std::string p = cli.Root() + "/" + std::string{name} + ".sh";
    WriteFile(p, "#!/bin/sh\nprintf '" + std::string{tag} + "\\n' >> \"" +
                     hits + "\"\nexit 0\n");
    REQUIRE(::chmod(p.c_str(), 0755) == 0);
    return p;
  };
  WriteFileWithParents(cli.ConfigDir() + "/hooks.json",
                       R"({"hooks":{"user_prompt_submit":[{"command":[")" +
                           write_script("u", "user") + R"("]}]}})");
  // Explicit hook file lives in client's ws subdirectory (daemon cwd differs).
  const std::string rel_hooks_name = "rel-hooks.json";
  WriteFile(ws + "/" + rel_hooks_name,
            R"({"hooks":{"user_prompt_submit":[{"name":"exp","command":[")" +
                write_script("e", "explicit") + R"("]}]}})");

  EventLoop loop;
  DaemonProc daemon{loop, cli, sse_file};

  SUBCASE(
      "pike -p --daemon=on forwards --hooks relative and --no-hooks via "
      "daemon_run") {
    const auto r1 = RunPikeOnLoop(
        loop,
        {"-p", "--no-mcp", "--daemon=on", "--daemon-socket", daemon.sock,
         "--daemon-key", "k-cli-run", "--hooks", rel_hooks_name, "hi"},
        ClientEnvFor(cli, ws, sse_file), ws);
    CAPTURE(r1.stderr_text);
    REQUIRE(r1.exit_code == 0);
    CHECK(ReadFileOrEmpty(hits) == "explicit\n");

    // Identical key + flags reuses cleanly.
    const auto r2 = RunPikeOnLoop(
        loop,
        {"-p", "--no-mcp", "--daemon=on", "--daemon-socket", daemon.sock,
         "--daemon-key", "k-cli-run", "--hooks", rel_hooks_name, "again"},
        ClientEnvFor(cli, ws, sse_file), ws);
    CAPTURE(r2.stderr_text);
    REQUIRE(r2.exit_code == 0);
    CHECK(ReadFileOrEmpty(hits) == "explicit\nexplicit\n");

    // Same key with --no-hooks fails reuse compatibility on daemon.
    const auto drift = RunPikeOnLoop(
        loop,
        {"-p", "--no-mcp", "--daemon=on", "--daemon-socket", daemon.sock,
         "--daemon-key", "k-cli-run", "--no-hooks", "drift"},
        ClientEnvFor(cli, ws, sse_file), ws);
    CHECK(drift.exit_code != 0);
    CHECK(ReadFileOrEmpty(hits) == "explicit\nexplicit\n");

    // Fresh key with --no-hooks runs model but skips all hooks.
    const auto r3 =
        RunPikeOnLoop(loop,
                      {"-p", "--no-mcp", "--daemon=on", "--daemon-socket",
                       daemon.sock, "--no-hooks", "no hooks run"},
                      ClientEnvFor(cli, ws, sse_file), ws);
    CAPTURE(r3.stderr_text);
    REQUIRE(r3.exit_code == 0);
    CheckHas(r3.stdout_text, "daemon routed ok");
    CHECK(ReadFileOrEmpty(hits) == "explicit\nexplicit\n");
  }

  SUBCASE("pike --mode host --daemon=on forwards hooks via daemon_attach") {
    for (const auto& tc : std::array<std::pair<std::string, std::string>, 2>{
             {{"--hooks", rel_hooks_name}, {"--no-hooks", ""}}}) {
      CAPTURE(tc.first);
      HostTestClient client{loop};
      std::vector<std::string> args{
          "--mode",
          "host",
          "--daemon=on",
          "--daemon-socket",
          daemon.sock,
          "--daemon-key",
          tc.first == "--hooks" ? "k-da-h" : "k-da-nh",
          "--no-mcp",
          tc.first};
      if (!tc.second.empty()) args.push_back(tc.second);
      REQUIRE(client.SpawnStdio(args, ClientEnvFor(cli, ws, sse_file), ws));
      client.SendRequest("init", "initialize", [](json::Writer& w) {
        w.Field("protocol_version", kHostProtocolVersion);
      });
      const auto init = ParseJson(client.WaitResponse("init"));
      REQUIRE(init.GetBool("success") == true);
      client.SendRequest("p", "submit_prompt",
                         [](json::Writer& w) { w.Field("prompt", "hi"); });
      const auto p_resp = ParseJson(client.WaitResponse("p"));
      REQUIRE(p_resp.GetBool("success") == true);
      (void)client.WaitPatch("run_finished");
      client.Close();
    }
    CHECK(ReadFileOrEmpty(hits) == "explicit\n");
  }

  daemon.Stop();
  CHECK(daemon.exited);
  CHECK(daemon.exit_code == 0);
}
