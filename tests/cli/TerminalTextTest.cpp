#include "HookTestHelpers.hpp"
#include "LoopbackHttpServer.hpp"
#include "PikeE2ERunner.hpp"
#include "PtyHarness.hpp"
#include "TestDsl.hpp"
#include "pike/frontend/TerminalText.hpp"
#include "pike/support/UniqueFd.hpp"

#include <doctest/doctest.h>

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace pike::test;

const std::string kCodes = "\x1b]52;c;YQ==\a\x1b]0;outside-title\x1b\\\x1b[2J";
const std::string kReply = "before" + kCodes + "after\a\u202e\u200b!";
constexpr std::string_view kJsonCodes =
    R"(\u001b]52;c;YQ==\u0007\u001b]0;outside-title\u001b\\\u001b[2J)";

struct TerminalFixture : IsolatedCliEnv {
  std::vector<std::string> Script(std::string_view text) const {
    const auto file = Root() + "/reply.sse";
    WriteFile(file, sse::ChatTurn(text));
    return Env({"PIKE_PROVIDER=mock", "TERM=xterm-256color",
                "PATH=/usr/bin:/bin", "PIKE_MOCK_SSE=" + file});
  }

  std::string Run(const std::vector<std::string>& args,
                  const std::vector<std::string>& env, int exit = 0) const {
    auto p = OpenPtySession(args, env, Root());
    REQUIRE(p.WaitExit(5000));
    CHECK(p.exit_code() == exit);
    return p.output();
  }
};

void CheckOutsideCodes(std::string_view output) {
  CHECK_FALSE(output.contains("\x1b]52;c;YQ=="));
  CHECK_FALSE(output.contains("outside-title"));
  CHECK_FALSE(output.contains("\u202e"));
  CHECK_FALSE(output.contains("\u200b"));
}

void CheckCliBytes(std::string_view output) {
  CheckOutsideCodes(output);
  CHECK_FALSE(output.contains("\x1b[2J"));
}

void FinishScreen(PtyProcess& p) {
  REQUIRE(p.Write("\x04"));
  REQUIRE(p.WaitExit(5000));
  CHECK(p.exit_code() == 0);
  CheckOutsideCodes(p.output());
  CHECK(p.output().contains("\x1b[0m"));
}
}  // namespace

TEST_CASE("Terminal text: CLI answers follow the output destination") {
  TerminalFixture cli;
  const auto env = cli.Script(kReply);
  SUBCASE("file redirection") {
    pike::EventLoop loop;
    pike::ProcDriver driver{loop};
    std::vector<std::string> command{"/usr/bin/env", "-i"};
    command.insert(command.end(), env.begin(), env.end());
    command.insert(
        command.end(),
        {"/bin/sh", "-c", R"(exec "$1" -p hi >answer)", "sh", PikeBin()});
    const auto result = RunCmd(loop, driver, std::move(command),
                               {.working_directory = cli.Root()});
    CHECK(result.exit_code == 0);
    CHECK(ReadFile(cli.Root() + "/answer") == kReply + "\n");
  }
  SUBCASE("JSON escapes the answer") {
    const auto bytes = cli.Run({"--mode", "json", "hi"}, env);
    CHECK_FALSE(bytes.contains('\x1b'));
    CHECK(bytes.contains("\\u001B"));
  }
  SUBCASE("print and generate") {
    for (const auto& args :
         {std::vector<std::string>{"-p", "hi"},
          std::vector<std::string>{"generate", "--prompt", "hi"}}) {
      CAPTURE(args);
      const auto pipe = RunPike(args, env, cli.Root());
      CHECK(pipe.exit_code == 0);
      CHECK(pipe.stdout_text == kReply + "\n");
      const auto terminal = cli.Run(args, env);
      CheckCliBytes(terminal);
      CHECK(
          terminal.contains("beforeafter???"
                            "!"));
    }
  }
}

TEST_CASE("Terminal text: CLI listings clean outside names") {
  TerminalFixture cli;
  const auto env = cli.Script("answer");
  SUBCASE("Session title") {
    REQUIRE(
        RunPike({"-p", "start" + kCodes + "end"}, env, cli.Root()).exit_code ==
        0);
    const auto bytes = cli.Run({"session", "list", "--all"}, env);
    CheckCliBytes(bytes);
    CHECK(bytes.contains("startend"));
  }
  SUBCASE("model name") {
    cli.WriteConfig(
        R"({"providers":{"gw":{"protocol":"openai_chat_completions","base_url":"http://127.0.0.1:4000/v1","models":[{"id":"start)" +
        std::string{kJsonCodes} + R"(end"}]}}})");
    const auto bytes =
        cli.Run({"--list-models", "--offline", "--all"}, cli.Env());
    CheckCliBytes(bytes);
    CHECK(bytes.contains("startend"));
    CHECK(bytes.contains("\x1b[2m"));
  }
  SUBCASE("MCP command") {
    WriteFileWithParents(cli.ConfigDir() + "/mcp.json",
                         R"({"mcp_servers":{"test":{"command":"start)" +
                             std::string{kJsonCodes} + R"(end"}}})");
    const auto bytes = cli.Run({"mcp", "list", "--offline"}, env);
    CheckCliBytes(bytes);
    CHECK(bytes.contains("startend"));
  }
}

TEST_CASE("Terminal text: daemon attachment flushes the last partial line") {
  TerminalFixture cli;
  const auto path = cli.Root() + "/daemon.sock";
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  REQUIRE(path.size() < sizeof(addr.sun_path));
  std::ranges::copy(path, addr.sun_path);
  pike::UniqueFd listener{::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)};
  REQUIRE(listener.Valid());
  REQUIRE(::bind(listener.Get(), reinterpret_cast<sockaddr*>(&addr),
                 sizeof(addr)) == 0);
  REQUIRE(::listen(listener.Get(), 1) == 0);
  auto p =
      OpenPtySession({"--mode", "host", "--daemon=on", "--daemon-socket", path},
                     cli.Env(), cli.Root());
  pollfd incoming{.fd = listener.Get(), .events = POLLIN, .revents = 0};
  REQUIRE(::poll(&incoming, 1, 5000) == 1);
  pike::UniqueFd peer{
      ::accept4(listener.Get(), nullptr, nullptr, SOCK_CLOEXEC)};
  REQUIRE(peer.Valid());
  const auto receive = [&](std::string_view command) {
    std::string request;
    while (!request.contains('\n')) {
      pollfd ready{.fd = peer.Get(), .events = POLLIN, .revents = 0};
      REQUIRE(::poll(&ready, 1, 5000) == 1);
      std::array<char, 2048> buf{};
      const auto count = ::read(peer.Get(), buf.data(), buf.size());
      REQUIRE(count > 0);
      request.append(buf.data(), static_cast<std::size_t>(count));
    }
    REQUIRE(request.contains(command));
  };
  const auto send = [&](std::string_view bytes) {
    REQUIRE(::write(peer.Get(), bytes.data(), bytes.size()) ==
            static_cast<ssize_t>(bytes.size()));
  };
  receive("daemon_ping");
  send(R"({"success":true,"data":{"agent_dir":")" + cli.ConfigDir() + "\"}}\n");
  receive("daemon_attach");
  send("{\"success\":true}\nstart\x1b]52;");
  send("c;YQ==\aend\nunfinished\x1b[2Jtail");
  REQUIRE(::shutdown(peer.Get(), SHUT_WR) == 0);
  REQUIRE(p.WaitExit(5000));
  CHECK(p.exit_code() == 0);
  CheckCliBytes(p.output());
  CHECK(p.output().contains("startend"));
  CHECK(p.output().ends_with("unfinishedtail"));
}

TEST_CASE("Terminal text: Gateway errors follow the stderr destination") {
  TerminalFixture cli;
  const auto env = cli.Script("");
  WriteFile(
      cli.Root() + "/reply.sse",
      "data: {\"error\":{\"code\":\"invalid_api_key\",\"message\":\"start" +
          std::string{kJsonCodes} + "end\"}}\n\n");
  const std::vector<std::string> args{"-p", "hi"};
  const auto pipe = RunPike(args, env, cli.Root());
  CHECK(pipe.exit_code == 1);
  CHECK(pipe.stderr_text.contains("invalid_api_key"));
  CHECK_FALSE(pipe.stderr_text.contains("start"));
  const auto bytes = cli.Run(args, env, 1);
  CheckCliBytes(bytes);
  CHECK(bytes.contains("invalid_api_key"));
  CHECK_FALSE(bytes.contains("startend"));
  for (const auto* mode : {"fullscreen", "regular"}) {
    CAPTURE(mode);
    auto p = OpenPtySession({"--tui-mode", mode}, env, cli.Root());
    REQUIRE(p.WaitFor("type a prompt", 5000));
    REQUIRE(p.Write("hi\r"));
    REQUIRE(p.WaitFor("invalid_api_key", 5000));
    FinishScreen(p);
    CheckOutsideCodes(p.output());
    CHECK_FALSE(p.output().contains("startend"));
  }
}

TEST_CASE("Terminal text: both screens clean model answers before Markdown") {
  TerminalFixture cli;
  const auto env = cli.Script(
      "plain\x1b]0;plain-title\atext\n\n`inline\x1b]0;inline-title\acode`\n\n"
      "|head|\n|---|\n|table\x1b]0;table-title\acell|\n\n"
      "[link](https://example.org/\x1b]0;link-title\aurl)\n\n"
      "```\nblock\x1b]0;block-title\aend\n```\n\n" +
      kReply + "\n\nfinished");
  for (const auto* mode : {"fullscreen", "regular"}) {
    CAPTURE(mode);
    auto p = OpenPtySession({"--tui-mode", mode}, env, cli.Root());
    REQUIRE(p.WaitFor("type a prompt", 5000));
    REQUIRE(p.Write("hi\r"));
    REQUIRE(p.WaitFor("finished", 5000));
    FinishScreen(p);
    const auto& bytes = p.output();
    for (const auto* title : {"plain-title", "inline-title", "table-title",
                              "link-title", "block-title"}) {
      CAPTURE(title);
      CHECK_FALSE(bytes.contains(title));
    }
    CHECK(bytes.contains("plaintext"));
    CHECK(bytes.contains("inlinecode"));
    CHECK(bytes.contains("tablecell"));
    CHECK(bytes.contains("example.org/url"));
    CHECK(bytes.contains("blockend"));
    CHECK(bytes.contains("beforeafter???"));
  }
}

TEST_CASE("Terminal text: sequences stop at the line boundary") {
  using pike::frontend::TerminalText;
  SUBCASE("unfinished and cancelled sequences") {
    CHECK(TerminalText::Show("a\x1b]unfinished\nb\x1b[\nc\x1b").View() ==
          "a\nb\nc?");
    CHECK(TerminalText::Show("A\x1b[\x18"
                             "B\x1b]x\x1a"
                             "C")
              .View() == "A?B?C");
  }
  SUBCASE("7-bit and 8-bit controls") {
    CHECK(TerminalText::Show(
              "a\x1bPignored\x1b\\b\x1b[31mc\u009dtitle\u009cd\u009b2Je\x9b"
              "31mf")
              .View() == "abcdef");
  }
}

TEST_CASE(
    "Terminal text: individual controls and hidden characters become visible") {
  using pike::frontend::TerminalText;
  SUBCASE("controls and direction marks") {
    CHECK(TerminalText::Show("\x7f\a\x01\r\t\u202a\u2069\u200f\u00ad\u034f"
                             "\ufeff\u061c\u3164\U000e0001\n\u03db\u96ea")
              .View() == "????\t?????????\n\u03db\u96ea");
  }
  SUBCASE("visible notation in a decision") {
    CHECK(TerminalText::Reveal("a\x1b[2J\u202e\u200b\x9b").View() ==
          R"(a\x1b[2J\u{202e}\u{200b}\x9b)");
  }
  SUBCASE("malformed UTF-8") {
    CHECK(TerminalText::Show("\xc0\xaf\xed\xa0\x80\xf4\xbf\xbf\xbf").View() ==
          "?????????");
    CHECK(TerminalText::Show("\xe2\x1b[2J\x82\xac\xff").View() == "????");
  }
}

TEST_CASE("Terminal text: sequences split at every byte in streaming answers") {
  TerminalFixture cli;
  auto env = cli.Script("");
  sse::StreamBuilder stream;
  for (std::size_t cut = 0; cut <= kCodes.size(); ++cut) {
    stream.ChatDelta("before" + kCodes.substr(0, cut));
    stream.ChatDelta(kCodes.substr(cut) + "after\n\n");
  }
  WriteFile(cli.Root() + "/reply.sse",
            stream.ChatDelta("finished", {}, "stop").ChatDone().Build());
  for (const auto* mode : {"fullscreen", "regular"}) {
    CAPTURE(mode);
    auto p = OpenPtySession({"--tui-mode", mode}, env, cli.Root(), 100, 80);
    REQUIRE(p.WaitFor("type a prompt", 5000));
    REQUIRE(p.Write("hi\r"));
    REQUIRE(p.WaitFor("finished", 5000));
    REQUIRE(p.WaitForCount("beforeafter", kCodes.size() + 1, 5000));
    FinishScreen(p);
  }
}

TEST_CASE("Terminal text: split Gateway replies are cleaned before display") {
  TerminalFixture cli;
  pike::EventLoop loop;
  int requests = 0;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view request) {
        if (request.starts_with("GET "))
          return sse::JsonResponse(R"({"data":[{"id":"local"}]})");
        ++requests;
        return sse::StreamBuilder{}
            .AnthropicMessageStart(10)
            .AnthropicText(0, "before\x1b]52;c;")
            .Event(
                "content_block_delta",
                R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"YQ==\u0007after"}})")
            .Event("content_block_stop",
                   R"({"type":"content_block_stop","index":0})")
            .AnthropicMessageDelta("end_turn", 2)
            .AnthropicMessageStop()
            .Response();
      }};
  REQUIRE(server.ok());
  cli.WriteConfig(
      R"({"default_model":"gw/local","providers":{"gw":{"protocol":"anthropic_messages","base_url":")" +
      server.BaseUrl() + R"(","models":[{"id":"local"}]}}})");
  SUBCASE("print and generate") {
    for (const auto& args : {std::vector<std::string>{"-p", "--offline", "hi"},
                             std::vector<std::string>{"generate", "--offline",
                                                      "--prompt", "hi"}}) {
      CAPTURE(args);
      auto p = OpenPtySession(args, cli.Env(), cli.Root());
      REQUIRE(p.WaitForOnLoop(
          loop, "after", pike::EventLoop::Now() + std::chrono::seconds{5}));
      REQUIRE(p.WaitExit(5000));
      CHECK(p.exit_code() == 0);
      CheckCliBytes(p.output());
      CHECK(p.output().contains("beforeafter"));
    }
  }
  SUBCASE("both screens") {
    for (const auto* mode : {"fullscreen", "regular"}) {
      CAPTURE(mode);
      auto p = OpenPtySession({"--tui-mode", mode, "--offline", "--no-session"},
                              cli.Env({"TERM=xterm-256color"}), cli.Root());
      REQUIRE(p.WaitFor("type a prompt", 5000));
      REQUIRE(p.Write("hi\r"));
      REQUIRE(p.WaitForOnLoop(
          loop, "after", pike::EventLoop::Now() + std::chrono::seconds{5}));
      FinishScreen(p);
      CHECK_FALSE(p.output().contains("\x1b]52;c;"));
      CHECK(p.output().contains("beforeafter"));
    }
  }
  CHECK(requests == 2);
}

TEST_CASE("Terminal text: both screens clean tool cards") {
  TerminalFixture cli;
  WriteFile(cli.Root() + "/contents", "output\x1b]0;output-title\aend\n");
  sse::WriteTurns(
      cli.Root(),
      std::array{
          sse::ToolCallTurn({{.id = "x",
                              .name = "tool" + kCodes + "name",
                              .arguments = "{}"}}),
          sse::BashTurn(
              "y",
              R"({"command":"cat contents # cmd\u001b]0;command-title\u0007end"})"),
          sse::ToolCallTurn(
              {{.id = "z",
                .name = "read",
                .arguments =
                    R"({"path":"path\u001b]0;path-title\u0007end"})"}}),
          sse::ChatTurn("finished")});
  const auto env =
      cli.Env({"PIKE_PROVIDER=mock", "TERM=xterm-256color",
               "PATH=/usr/bin:/bin", "PIKE_MOCK_SSE_DIR=" + cli.Root()});
  for (const auto* mode : {"fullscreen", "regular"}) {
    CAPTURE(mode);
    auto p = OpenPtySession({"--tui-mode", mode}, env, cli.Root(), 140, 40);
    REQUIRE(p.WaitFor("type a prompt", 5000));
    REQUIRE(p.Write("hi\r"));
    REQUIRE(p.WaitFor("finished", 5000));
    REQUIRE(p.Write("\x0f"));
    REQUIRE(p.WaitFor("outputend", 5000));
    FinishScreen(p);
    const auto& bytes = p.output();
    CHECK_FALSE(bytes.contains("command-title"));
    CHECK_FALSE(bytes.contains("output-title"));
    CHECK_FALSE(bytes.contains("path-title"));
    CHECK(bytes.contains("toolname"));
    CHECK(bytes.contains("cmdend"));
    CHECK(bytes.contains("pathend"));
  }
}

TEST_CASE("Terminal text: both screens clean filenames on attachments") {
  TerminalFixture cli;
  const auto env = cli.Script("finished");
  const std::string name = "pdf\x1b]52;c;YQ==\aend.pdf";
  WriteFile(cli.Root() + "/" + name,
            "%PDF-1.4\n1 0 obj\n<< /Type /Catalog >>\nendobj\n%%EOF\n");
  for (const auto* mode : {"fullscreen", "regular"}) {
    CAPTURE(mode);
    auto p = OpenPtySession({"--tui-mode", mode, "@" + name}, env, cli.Root());
    REQUIRE(p.WaitFor("end.pdf", 5000));
    CHECK(p.output().contains("pdfend.pdf"));
    CHECK_FALSE(p.output().contains("\x1b]52;c;YQ=="));
    REQUIRE(p.Write("hi\r"));
    REQUIRE(p.WaitFor("finished", 5000));
    FinishScreen(p);
    CHECK(p.output().contains("[PDF: pdfend.pdf"));
  }
}

TEST_CASE("Terminal text: both screens clean branch and Session names") {
  TerminalFixture cli;
  const auto env = cli.Script("finished");
  WriteFileWithParents(cli.Root() + "/.git/HEAD",
                       "ref: refs/heads/branch\u202eend\n");
  for (const auto* mode : {"fullscreen", "regular"}) {
    CAPTURE(mode);
    auto p = OpenPtySession({"--tui-mode", mode}, env, cli.Root());
    REQUIRE(p.WaitFor("branch?end", 5000));
    REQUIRE(p.Write("/name session\u200bend\r"));
    REQUIRE(p.WaitFor("session?end", 5000));
    FinishScreen(p);
  }
}

TEST_CASE("Terminal text: both screens clean workspace paths") {
  TerminalFixture cli;
  const auto workspace = cli.Root() + "/cwd" + kCodes + "end";
  CreateDirectories(workspace);
  WriteFile(workspace + "/file\x1b]0;file-title\aend.txt", "content");
  auto env = cli.Script("finished");
  for (auto& entry : env) {
    if (entry.starts_with("PIKE_WORKSPACE="))
      entry = "PIKE_WORKSPACE=" + workspace;
  }
  for (const auto* mode : {"fullscreen", "regular"}) {
    CAPTURE(mode);
    auto p = OpenPtySession({"--tui-mode", mode}, env, workspace, 140, 35);
    REQUIRE(p.WaitFor("type a prompt", 5000));
    CHECK(p.output().contains("cwdend"));
    CHECK_FALSE(p.output().contains("outside-title"));
    REQUIRE(p.Write("@fi"));
    REQUIRE(p.WaitFor("end.txt", 5000));
    CHECK(p.output().contains("fileend.txt"));
    CHECK_FALSE(p.output().contains("file-title"));
    REQUIRE(p.Write("\x15"));
    FinishScreen(p);
  }
}

TEST_CASE("Terminal text: both screens clean Lifecycle Hook notices") {
  TerminalFixture cli;
  const auto hook =
      WriteHookTestScript(cli.Root(), "error.sh",
                          "cat >/dev/null\nprintf "
                          "'failure\\033]0;hook-body\\007end' >&2\nexit 1\n");
  const auto hooks = cli.Root() + "/hooks.json";
  WriteFile(hooks, HookConfigFileBody(
                       {BuildHookJsonConfig("guard" + kCodes + "end", hook, {},
                                            R"({"on_error":"warn"})")},
                       "user_prompt_submit"));
  const auto env = cli.Script("finished");
  for (const auto* mode : {"fullscreen", "regular"}) {
    CAPTURE(mode);
    auto p = OpenPtySession({"--tui-mode", mode, "--hooks", hooks}, env,
                            cli.Root(), 140, 35);
    REQUIRE(p.WaitFor("type a prompt", 5000));
    REQUIRE(p.Write("hi\r"));
    REQUIRE(p.WaitFor("failure", 5000));
    CHECK(p.output().contains("guardend"));
    CHECK(p.output().contains("failureend"));
    CHECK_FALSE(p.output().contains("hook-body"));
    REQUIRE(p.WaitFor("finished", 5000));
    FinishScreen(p);
  }
}
