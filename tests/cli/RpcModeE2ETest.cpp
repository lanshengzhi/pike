#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "pike/cli/RpcMode.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <poll.h>
#include <signal.h>
#include <span>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

std::string HelloFixturePath() {
  return std::string{PIKE_TEST_FIXTURE_DIR} + "/mock_openai_hello.sse";
}

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-rpc-e2e-XXXXXX";
    if (char* p = ::mkdtemp(tmpl); p != nullptr) {
      path_ = p;
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  [[nodiscard]] const std::string& Path() const { return path_; }

 private:
  std::string path_{};
};

class ScopedEnvVar {
 public:
  ScopedEnvVar(std::string name, std::string value) : name_(std::move(name)) {
    if (const char* cur = std::getenv(name_.c_str()); cur != nullptr) {
      had_prev_ = true;
      prev_ = cur;
    }
    (void)::setenv(name_.c_str(), value.c_str(), 1);
  }
  ~ScopedEnvVar() {
    if (had_prev_) {
      (void)::setenv(name_.c_str(), prev_.c_str(), 1);
    } else {
      (void)::unsetenv(name_.c_str());
    }
  }
  ScopedEnvVar(const ScopedEnvVar&) = delete;
  ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

 private:
  std::string name_{};
  bool had_prev_{false};
  std::string prev_{};
};

// Bidirectional pipe harness for interactive `--mode rpc` E2E tests.
class InteractiveRpcProcess {
 public:
  InteractiveRpcProcess(const std::vector<std::string>& args,
                        const std::vector<std::string>& env,
                        const std::string& cwd) {
    int in_fds[2]{-1, -1};
    int out_fds[2]{-1, -1};
    int err_fds[2]{-1, -1};
    REQUIRE(::pipe(in_fds) == 0);
    pike::UniqueFd in_read(in_fds[0]);
    pike::UniqueFd in_write(in_fds[1]);
    REQUIRE(::pipe(out_fds) == 0);
    pike::UniqueFd out_read(out_fds[0]);
    pike::UniqueFd out_write(out_fds[1]);
    REQUIRE(::pipe(err_fds) == 0);
    pike::UniqueFd err_read(err_fds[0]);
    pike::UniqueFd err_write(err_fds[1]);

    const pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
      (void)::dup2(in_read.Get(), STDIN_FILENO);
      (void)::dup2(out_write.Get(), STDOUT_FILENO);
      (void)::dup2(err_write.Get(), STDERR_FILENO);
      in_read.Reset();
      in_write.Reset();
      out_read.Reset();
      out_write.Reset();
      err_read.Reset();
      err_write.Reset();

      if (!cwd.empty()) {
        (void)::chdir(cwd.c_str());
      }

      std::vector<std::string> argv_storage;
      argv_storage.reserve(args.size() + 1);
      argv_storage.emplace_back(PIKE_E2E_PIKE_BIN);
      for (const std::string& arg : args) {
        argv_storage.push_back(arg);
      }
      std::vector<char*> argv_ptrs;
      argv_ptrs.reserve(argv_storage.size() + 1);
      for (std::string& s : argv_storage) {
        argv_ptrs.push_back(s.data());
      }
      argv_ptrs.push_back(nullptr);

      std::vector<std::string> env_storage = env;
      bool has_path = false;
      for (const std::string& e : env_storage) {
        if (e.starts_with("PATH=")) {
          has_path = true;
          break;
        }
      }
      if (!has_path) {
        if (const char* path = std::getenv("PATH"); path != nullptr) {
          env_storage.push_back(std::string{"PATH="} + path);
        }
      }
      std::vector<char*> env_ptrs;
      env_ptrs.reserve(env_storage.size() + 1);
      for (std::string& e : env_storage) {
        env_ptrs.push_back(e.data());
      }
      env_ptrs.push_back(nullptr);

      ::execve(PIKE_E2E_PIKE_BIN, argv_ptrs.data(), env_ptrs.data());
      ::_exit(127);
    }

    pid_ = pid;
    stdin_fd_ = std::move(in_write);
    stdout_fd_ = std::move(out_read);
    stderr_fd_ = std::move(err_read);
  }

  ~InteractiveRpcProcess() {
    if (pid_ > 0) {
      stdin_fd_.Reset();
      (void)::kill(pid_, SIGKILL);
      int status = 0;
      (void)::waitpid(pid_, &status, 0);
    }
  }

  InteractiveRpcProcess(const InteractiveRpcProcess&) = delete;
  InteractiveRpcProcess& operator=(const InteractiveRpcProcess&) = delete;

  void SendLine(std::string_view line) {
    REQUIRE(stdin_fd_.Valid());
    std::string payload{line};
    payload.push_back('\n');
    std::size_t off = 0;
    while (off < payload.size()) {
      const ssize_t n =
          ::write(stdin_fd_.Get(), payload.data() + off, payload.size() - off);
      if (n < 0 && errno == EINTR) {
        continue;
      }
      REQUIRE(n > 0);
      off += static_cast<std::size_t>(n);
    }
  }

  std::optional<std::string> ReadNextLine(int timeout_ms = 5000) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (true) {
      if (const auto nl = stdout_buf_.find('\n'); nl != std::string::npos) {
        std::string line = stdout_buf_.substr(0, nl);
        stdout_buf_.erase(0, nl + 1);
        if (line.empty()) {
          continue;
        }
        return line;
      }
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        return std::nullopt;
      }
      const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
      pollfd pfd{};
      pfd.fd = stdout_fd_.Get();
      pfd.events = POLLIN;
      const int pr = ::poll(&pfd, 1, static_cast<int>(remaining.count()));
      if (pr < 0 && errno == EINTR) {
        continue;
      }
      if (pr <= 0) {
        return std::nullopt;
      }
      char buf[4096];
      const ssize_t n = ::read(stdout_fd_.Get(), buf, sizeof(buf));
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n <= 0) {
        return std::nullopt;
      }
      stdout_buf_.append(buf, static_cast<std::size_t>(n));
    }
  }

  std::optional<glz::generic> ReadNextJson(int timeout_ms = 5000) {
    auto line = ReadNextLine(timeout_ms);
    if (!line.has_value()) {
      return std::nullopt;
    }
    glz::generic doc{};
    INFO("line=" << *line);
    REQUIRE(!glz::read_json(doc, *line));
    return doc;
  }

  std::vector<glz::generic> ReadUntil(
      const std::function<bool(const glz::generic&)>& pred,
      int timeout_ms = 5000) {
    std::vector<glz::generic> collected;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (true) {
      const auto now = std::chrono::steady_clock::now();
      const int rem = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
              .count());
      if (rem <= 0) {
        break;
      }
      auto doc = ReadNextJson(rem);
      if (!doc.has_value()) {
        break;
      }
      const bool done = pred(*doc);
      collected.push_back(std::move(*doc));
      if (done) {
        break;
      }
    }
    return collected;
  }

  std::pair<int, std::string> CloseStdinAndWait() {
    stdin_fd_.Reset();
    std::string stderr_text;
    bool out_open = stdout_fd_.Valid();
    bool err_open = stderr_fd_.Valid();
    char buf[4096];
    while (out_open || err_open) {
      pollfd pfds[2]{};
      nfds_t nfds = 0;
      int out_idx = -1;
      int err_idx = -1;
      if (out_open) {
        out_idx = static_cast<int>(nfds);
        pfds[nfds++] =
            pollfd{.fd = stdout_fd_.Get(), .events = POLLIN, .revents = 0};
      }
      if (err_open) {
        err_idx = static_cast<int>(nfds);
        pfds[nfds++] =
            pollfd{.fd = stderr_fd_.Get(), .events = POLLIN, .revents = 0};
      }
      const int pr = ::poll(pfds, nfds, 5000);
      if (pr < 0 && errno == EINTR) {
        continue;
      }
      if (pr <= 0) {
        break;
      }
      if (out_idx >= 0 && pfds[out_idx].revents != 0) {
        const ssize_t n = ::read(stdout_fd_.Get(), buf, sizeof(buf));
        if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) {
          out_open = false;
        }
      }
      if (err_idx >= 0 && pfds[err_idx].revents != 0) {
        const ssize_t n = ::read(stderr_fd_.Get(), buf, sizeof(buf));
        if (n > 0) {
          stderr_text.append(buf, static_cast<std::size_t>(n));
        } else if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) {
          err_open = false;
        }
      }
    }
    int status = 0;
    while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
    }
    pid_ = -1;
    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return {code, std::move(stderr_text)};
  }

 private:
  pid_t pid_{-1};
  pike::UniqueFd stdin_fd_{};
  pike::UniqueFd stdout_fd_{};
  pike::UniqueFd stderr_fd_{};
  std::string stdout_buf_{};
};

bool IsResponseWithId(const glz::generic& doc, std::string_view id) {
  if (!doc.is_object()) {
    return false;
  }
  const auto& obj = doc.get_object();
  const auto type_it = obj.find("type");
  const auto id_it = obj.find("id");
  return type_it != obj.end() && type_it->second.is_string() &&
         type_it->second.get_string() == "response" && id_it != obj.end() &&
         id_it->second.is_string() && id_it->second.get_string() == id;
}

const glz::generic* FindResponseById(const std::vector<glz::generic>& docs,
                                     std::string_view id) {
  for (const glz::generic& doc : docs) {
    if (IsResponseWithId(doc, id)) {
      return &doc;
    }
  }
  return nullptr;
}

}  // namespace

TEST_CASE(
    "RPC mode E2E: interactive wire protocol, settings, prompt stream, and "
    "clean EOF shutdown") {
  TempDir tmp;
  REQUIRE_FALSE(tmp.Path().empty());

  InteractiveRpcProcess proc(
      {"--mode", "rpc", "--no-session", "--no-mcp"},
      {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
       "HOME=" + tmp.Path()},
      tmp.Path());

  // First emitted line is the response to our first command (no unsolicited
  // session header or snapshot preamble).
  proc.SendLine(R"({"id":"r1","type":"get_state"})");
  auto r1_opt = proc.ReadNextJson();
  REQUIRE(r1_opt.has_value());
  CHECK((*r1_opt)["type"].get_string() == "response");
  CHECK((*r1_opt)["id"].get_string() == "r1");
  CHECK((*r1_opt)["command"].get_string() == "get_state");
  CHECK((*r1_opt)["success"].get_boolean());
  const auto& st = (*r1_opt)["data"].get_object();
  CHECK_FALSE(st.at("isStreaming").get_boolean());
  CHECK(st.at("pendingMessageCount").get_number() == 0.0);
  CHECK(st.find("auto_retry_enabled") == st.end());

  // Settings, canonical enum values, rejection of aliases, unknown command,
  // ignored extension_ui_response, and redacted parse error.
  proc.SendLine(R"({"id":"r2","type":"set_session_name","name":"RPC Test"})");
  proc.SendLine(R"({"id":"r3","type":"set_thinking_level","level":"medium"})");
  proc.SendLine(R"({"id":"r3_bad","type":"set_thinking_level","level":"med"})");
  proc.SendLine(
      R"({"id":"r3_case","type":"set_thinking_level","level":"HIGH"})");
  proc.SendLine(R"({"id":"r4","type":"set_steering_mode","mode":"all"})");
  proc.SendLine(
      R"({"id":"r5","type":"set_follow_up_mode","mode":"one-at-a-time"})");
  proc.SendLine(
      R"({"id":"r5_bad","type":"set_follow_up_mode","mode":"one_at_a_time"})");
  proc.SendLine(R"({"id":"r6","type":"set_auto_compaction","enabled":false})");
  proc.SendLine(R"({"id":"r7","type":"set_auto_retry","enabled":false})");
  proc.SendLine(R"({"id":"r8","type":"get_available_models"})");
  proc.SendLine(R"({"id":"r9","type":"get_available_thinking_levels"})");
  proc.SendLine(R"({"id":"r10","type":"get_commands"})");
  proc.SendLine(R"({"id":"r11","type":"unknown_op"})");
  proc.SendLine(
      R"({"type":"extension_ui_response","id":"ui-1","confirmed":true})");
  proc.SendLine("not valid json secret-token-xyz");
  proc.SendLine(R"({"id":"r12","type":"export_html"})");

  const auto batch = proc.ReadUntil(
      [](const glz::generic& doc) { return IsResponseWithId(doc, "r12"); });

  for (const char* ok_id :
       {"r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10"}) {
    const glz::generic* r = FindResponseById(batch, ok_id);
    INFO("id=" << ok_id);
    REQUIRE(r != nullptr);
    if (r != nullptr) {
      CHECK((*r)["success"].get_boolean());
    }
  }

  for (const char* bad_id : {"r3_bad", "r3_case", "r5_bad"}) {
    const glz::generic* r = FindResponseById(batch, bad_id);
    INFO("id=" << bad_id);
    REQUIRE(r != nullptr);
    if (r != nullptr) {
      CHECK_FALSE((*r)["success"].get_boolean());
    }
  }

  const glz::generic* r8 = FindResponseById(batch, "r8");
  REQUIRE(r8 != nullptr);
  if (r8 != nullptr) {
    REQUIRE_FALSE((*r8)["data"]["models"].get_array().empty());
    const auto& first_model =
        (*r8)["data"]["models"].get_array()[0].get_object();
    CHECK(first_model.find("contextWindow") != first_model.end());
    CHECK(first_model.find("maxTokens") != first_model.end());
    // Unknown pricing must not fabricate zero cost (ADR-0008).
    CHECK(first_model.find("cost") == first_model.end());
  }

  const glz::generic* r11 = FindResponseById(batch, "r11");
  REQUIRE(r11 != nullptr);
  if (r11 != nullptr) {
    CHECK_FALSE((*r11)["success"].get_boolean());
    CHECK((*r11)["error"].get_string().find("Unknown command") !=
          std::string::npos);
  }

  const glz::generic* r12 = FindResponseById(batch, "r12");
  REQUIRE(r12 != nullptr);
  if (r12 != nullptr) {
    CHECK_FALSE((*r12)["success"].get_boolean());
  }

  bool saw_parse_error = false;
  bool saw_session_info_changed = false;
  bool saw_thinking_changed = false;
  for (const glz::generic& doc : batch) {
    const std::string& type = doc["type"].get_string();
    if (type == "response" && doc["command"].get_string() == "parse" &&
        !doc["success"].get_boolean()) {
      saw_parse_error = true;
      // Parse errors must not echo raw input payload (ADR-0005).
      CHECK(doc["error"].get_string().find("secret-token-xyz") ==
            std::string::npos);
    }
    if (type == "session_info_changed") {
      saw_session_info_changed = true;
    }
    if (type == "thinking_level_changed") {
      saw_thinking_changed = true;
    }
  }
  CHECK(saw_parse_error);
  CHECK(saw_session_info_changed);
  CHECK(saw_thinking_changed);

  // Prompting emits the preflight response first, followed by the full
  // streaming event sequence, entry_appended, and agent_settled.
  proc.SendLine(R"({"id":"p1","type":"prompt","message":"say hello"})");
  const auto prompt_docs = proc.ReadUntil([](const glz::generic& doc) {
    return doc.is_object() && doc["type"].get_string() == "agent_settled";
  });

  const glz::generic* p1 = FindResponseById(prompt_docs, "p1");
  REQUIRE(p1 != nullptr);
  if (p1 != nullptr) {
    CHECK((*p1)["success"].get_boolean());
    CHECK((*p1)["data"]["disposition"].get_string() == "started");
  }
  REQUIRE_FALSE(prompt_docs.empty());
  CHECK(IsResponseWithId(prompt_docs.front(), "p1"));

  bool saw_agent_start = false;
  bool saw_entry_appended = false;
  bool saw_pending_start = false;
  std::string accumulated_delta;
  bool saw_agent_end = false;
  bool saw_settled = false;
  for (const glz::generic& doc : prompt_docs) {
    const std::string& type = doc["type"].get_string();
    if (type == "agent_start") {
      saw_agent_start = true;
    } else if (type == "entry_appended") {
      saw_entry_appended = true;
    } else if (type == "message_start") {
      const auto& msg = doc["message"].get_object();
      if (msg.at("role").get_string() == "assistant" &&
          msg.at("stopReason").get_string() == "pending") {
        saw_pending_start = true;
      }
    } else if (type == "message_update") {
      const auto& obj = doc.get_object();
      const auto it = obj.find("assistantMessageEvent");
      if (it != obj.end() && it->second.is_object() &&
          it->second["type"].get_string() == "text_delta") {
        accumulated_delta += it->second["delta"].get_string();
      }
    } else if (type == "agent_end") {
      saw_agent_end = true;
    } else if (type == "agent_settled") {
      saw_settled = true;
    }
  }
  CHECK(saw_agent_start);
  CHECK(saw_entry_appended);
  CHECK(saw_pending_start);
  CHECK(accumulated_delta.find("Hello, world") != std::string::npos);
  CHECK(saw_agent_end);
  CHECK(saw_settled);

  proc.SendLine(R"({"id":"p2","type":"get_last_assistant_text"})");
  proc.SendLine(R"({"id":"p3","type":"get_messages"})");
  proc.SendLine(R"({"id":"p4","type":"get_state"})");
  const auto p4_docs = proc.ReadUntil(
      [](const glz::generic& doc) { return IsResponseWithId(doc, "p4"); });
  const glz::generic* p2 = FindResponseById(p4_docs, "p2");
  REQUIRE(p2 != nullptr);
  if (p2 != nullptr) {
    CHECK((*p2)["success"].get_boolean());
    CHECK((*p2)["data"]["text"].get_string().find("Hello, world") !=
          std::string::npos);
  }
  const glz::generic* p3 = FindResponseById(p4_docs, "p3");
  const glz::generic* p4 = FindResponseById(p4_docs, "p4");
  REQUIRE(p3 != nullptr);
  REQUIRE(p4 != nullptr);
  if (p3 != nullptr && p4 != nullptr) {
    CHECK((*p3)["data"]["messages"].get_array().size() ==
          static_cast<std::size_t>((*p4)["data"]["messageCount"].get_number()));
  }

  const auto [exit_code, stderr_text] = proc.CloseStdinAndWait();
  CHECK(exit_code == 0);
  CHECK(stderr_text.empty());
}

TEST_CASE(
    "RPC mode E2E: persisted bash, get_entries, get_tree, get_session_stats, "
    "clone, and new_session via --agent-dir") {
  TempDir tmp;
  REQUIRE_FALSE(tmp.Path().empty());
  const std::string agent_dir = tmp.Path() + "/agent";

  {
    InteractiveRpcProcess proc(
        {"--agent-dir", agent_dir, "--mode", "rpc", "--no-mcp"},
        {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
         "HOME=" + tmp.Path()},
        tmp.Path());

    proc.SendLine(
        R"({"id":"b1","type":"bash","command":"printf 'rpc-bash-ok'"})");
    const auto docs = proc.ReadUntil(
        [](const glz::generic& doc) { return IsResponseWithId(doc, "b1"); });
    const glz::generic* b1 = FindResponseById(docs, "b1");
    REQUIRE(b1 != nullptr);
    if (b1 != nullptr) {
      CHECK((*b1)["success"].get_boolean());
      CHECK((*b1)["data"]["exitCode"].get_number() == 0.0);
      CHECK((*b1)["data"]["output"].get_string().find("rpc-bash-ok") !=
            std::string::npos);
      CHECK_FALSE((*b1)["data"]["cancelled"].get_boolean());
      CHECK_FALSE((*b1)["data"]["truncated"].get_boolean());
    }

    const auto [code, err] = proc.CloseStdinAndWait();
    CHECK(code == 0);
    CHECK(err.empty());
  }

  {
    InteractiveRpcProcess proc(
        {"--agent-dir", agent_dir, "--mode", "rpc", "-c", "--no-mcp"},
        {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
         "HOME=" + tmp.Path()},
        tmp.Path());

    proc.SendLine(R"({"id":"i1","type":"get_entries"})");
    proc.SendLine(R"({"id":"i2","type":"get_tree"})");
    proc.SendLine(R"({"id":"i3","type":"get_messages"})");
    proc.SendLine(R"({"id":"i4","type":"get_session_stats"})");

    const auto docs = proc.ReadUntil(
        [](const glz::generic& doc) { return IsResponseWithId(doc, "i4"); });

    const glz::generic* i1 = FindResponseById(docs, "i1");
    REQUIRE(i1 != nullptr);
    std::string last_id;
    if (i1 != nullptr) {
      CHECK((*i1)["success"].get_boolean());
      const auto& entries = (*i1)["data"]["entries"].get_array();
      REQUIRE_FALSE(entries.empty());
      if (!entries.empty()) {
        last_id = entries.back()["id"].get_string();
        CHECK_FALSE(last_id.empty());
      }
    }

    // Incremental `get_entries` with `since` returns only newer entries.
    proc.SendLine(std::string{R"({"id":"i1b","type":"get_entries","since":")"} +
                  last_id + R"("})");
    const auto i1b_docs = proc.ReadUntil(
        [](const glz::generic& doc) { return IsResponseWithId(doc, "i1b"); });
    const glz::generic* i1b = FindResponseById(i1b_docs, "i1b");
    REQUIRE(i1b != nullptr);
    if (i1b != nullptr) {
      CHECK((*i1b)["success"].get_boolean());
      CHECK((*i1b)["data"]["entries"].get_array().empty());
    }

    const glz::generic* i2 = FindResponseById(docs, "i2");
    REQUIRE(i2 != nullptr);
    if (i2 != nullptr) {
      CHECK((*i2)["success"].get_boolean());
      CHECK_FALSE((*i2)["data"]["tree"].get_array().empty());
      CHECK((*i2)["data"]["leafId"].get_string() == last_id);
    }

    const glz::generic* i3 = FindResponseById(docs, "i3");
    REQUIRE(i3 != nullptr);
    if (i3 != nullptr) {
      CHECK((*i3)["success"].get_boolean());
      CHECK_FALSE((*i3)["data"]["messages"].get_array().empty());
    }

    const glz::generic* i4 = FindResponseById(docs, "i4");
    REQUIRE(i4 != nullptr);
    if (i4 != nullptr) {
      CHECK((*i4)["success"].get_boolean());
      CHECK((*i4)["data"]["totalMessages"].get_number() >= 1.0);
      CHECK((*i4)["data"]["tokens"].is_object());
    }

    proc.SendLine(R"({"id":"i5","type":"clone"})");
    proc.SendLine(R"({"id":"i6","type":"new_session"})");
    proc.SendLine(
        R"({"id":"i7","type":"set_session_name","name":"Fresh RPC"})");
    proc.SendLine(R"({"id":"i8","type":"get_state"})");
    const auto tail = proc.ReadUntil(
        [](const glz::generic& doc) { return IsResponseWithId(doc, "i8"); });

    for (const char* ok_id : {"i5", "i6", "i7", "i8"}) {
      const glz::generic* r = FindResponseById(tail, ok_id);
      INFO("id=" << ok_id);
      REQUIRE(r != nullptr);
      if (r != nullptr) {
        CHECK((*r)["success"].get_boolean());
      }
    }
    const glz::generic* i8 = FindResponseById(tail, "i8");
    REQUIRE(i8 != nullptr);
    if (i8 != nullptr) {
      CHECK((*i8)["data"]["sessionName"].get_string() == "Fresh RPC");
    }

    const auto [code, err] = proc.CloseStdinAndWait();
    CHECK(code == 0);
    CHECK(err.empty());
  }
}

TEST_CASE(
    "RpcSessionHost unit: exact-once compact error, strict streamingBehavior, "
    "and re-entrant destruction safety") {
  ScopedEnvVar prov("PIKE_PROVIDER", "mock");
  ScopedEnvVar sse("PIKE_MOCK_SSE", HelloFixturePath());

  pike::frontend::FrontendRuntime::Options opts;
  opts.session.mode = pike::session::SessionOpenSpec::Mode::kInMemory;
  opts.tools.no_mcp = true;
  opts.offline = true;

  auto runtime_res = pike::frontend::FrontendRuntime::Open(std::move(opts));
  REQUIRE(runtime_res.has_value());
  auto channel = pike::frontend::SessionChannel::CreateInProcess(**runtime_res);
  REQUIRE(channel != nullptr);

  SUBCASE("synchronous compact error emits exactly one error response") {
    std::vector<glz::generic> emitted;
    pike::cli::RpcSessionHost host(*channel, [&](std::string_view line) {
      glz::generic doc{};
      REQUIRE(!glz::read_json(doc, line));
      emitted.push_back(std::move(doc));
    });
    host.Start();

    host.HandleLine(R"({"id":"c1","type":"compact"})");
    int c1_count = 0;
    for (const glz::generic& doc : emitted) {
      if (IsResponseWithId(doc, "c1")) {
        ++c1_count;
        CHECK_FALSE(doc["success"].get_boolean());
      }
    }
    CHECK(c1_count == 1);
    CHECK(host.IsIdle());
  }

  SUBCASE("destroying RpcSessionHost inside write_line callback is safe") {
    std::unique_ptr<pike::cli::RpcSessionHost> host;
    int callback_calls = 0;
    host = std::make_unique<pike::cli::RpcSessionHost>(
        *channel, [&](std::string_view /*line*/) {
          ++callback_calls;
          host.reset();
        });
    host->Start();
    host->HandleLine(R"({"id":"d1","type":"get_state"})");
    CHECK(callback_calls == 1);
    CHECK(host == nullptr);
  }

  SUBCASE("destroying RpcSessionHost mid-multi-line event callback is safe") {
    std::unique_ptr<pike::cli::RpcSessionHost> host;
    int callback_calls = 0;
    host = std::make_unique<pike::cli::RpcSessionHost>(
        *channel, [&](std::string_view /*line*/) {
          ++callback_calls;
          if (callback_calls == 2) {
            host.reset();
          }
        });
    host->Start();
    host->HandleLine(R"({"id":"d2","type":"prompt","message":"hi"})");
    CHECK(callback_calls == 2);
    CHECK(host == nullptr);
  }
}

TEST_CASE(
    "RpcSessionHost unit: multiple concurrent abort commands all receive "
    "responses") {
  TempDir script_dir;
  REQUIRE_FALSE(script_dir.Path().empty());
  {
    const std::string turn0 = script_dir.Path() + "/turn-0.sse";
    const std::string payload =
        "data: {\"id\":\"chatcmpl-abort\",\"choices\":[{\"index\":0,"
        "\"delta\":{\"role\":\"assistant\",\"tool_calls\":[{\"index\":0,"
        "\"id\":\"tc_sleep\",\"type\":\"function\",\"function\":{"
        "\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"sleep 5\\\"}\""
        "}}]},\"finish_reason\":null}]}\n\n"
        "data: {\"id\":\"chatcmpl-abort\",\"choices\":[{\"index\":0,"
        "\"delta\":{},\"finish_reason\":\"tool_calls\"}]}\n\n"
        "data: [DONE]\n\n";
    std::ofstream ofs(turn0, std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.good());
    ofs << payload;
    ofs.close();
    REQUIRE(ofs.good());
  }

  ScopedEnvVar prov("PIKE_PROVIDER", "mock");
  ScopedEnvVar sse_dir("PIKE_MOCK_SSE_DIR", script_dir.Path());

  pike::frontend::FrontendRuntime::Options opts;
  opts.session.mode = pike::session::SessionOpenSpec::Mode::kInMemory;
  opts.tools.no_mcp = true;
  opts.offline = true;

  auto runtime_res = pike::frontend::FrontendRuntime::Open(std::move(opts));
  REQUIRE(runtime_res.has_value());
  auto channel = pike::frontend::SessionChannel::CreateInProcess(**runtime_res);
  REQUIRE(channel != nullptr);

  std::vector<glz::generic> emitted;
  const pike::OpId done_op = channel->Loop().CreateOp();
  pike::cli::RpcSessionHost host(*channel, [&](std::string_view line) {
    glz::generic doc{};
    REQUIRE(!glz::read_json(doc, line));
    emitted.push_back(std::move(doc));
  });
  host.SetOnIdle([&]() { channel->Loop().Complete(done_op); });
  host.Start();

  // Start the prompt; mock completes turn 0 synchronously and enters the async
  // `bash` tool call (`sleep 5`), leaving the session running.
  host.HandleLine(R"({"id":"p_abort","type":"prompt","message":"run sleep"})");
  REQUIRE_FALSE(host.IsIdle());

  // Send two concurrent `abort` commands before RunFinished; both must be
  // answered without overwriting the earlier request ID.
  host.HandleLine(R"({"id":"a1","type":"abort"})");
  host.HandleLine(R"({"id":"a2","type":"abort"})");

  if (!host.IsIdle()) {
    const auto pumped = channel->Loop().RunUntil(
        done_op, pike::EventLoop::Now() + std::chrono::seconds{5});
    REQUIRE(pumped.has_value());
  }

  const glz::generic* a1 = FindResponseById(emitted, "a1");
  const glz::generic* a2 = FindResponseById(emitted, "a2");
  REQUIRE(a1 != nullptr);
  REQUIRE(a2 != nullptr);
  if (a1 != nullptr) {
    CHECK((*a1)["success"].get_boolean());
    CHECK((*a1)["command"].get_string() == "abort");
  }
  if (a2 != nullptr) {
    CHECK((*a2)["success"].get_boolean());
    CHECK((*a2)["command"].get_string() == "abort");
  }
  bool saw_aborted_settled = false;
  for (const glz::generic& doc : emitted) {
    if (doc["type"].get_string() == "agent_settled" &&
        doc["aborted"].get_boolean()) {
      saw_aborted_settled = true;
    }
  }
  CHECK(saw_aborted_settled);
}

TEST_CASE(
    "RPC mode E2E: read text and image expose body-free structured details in "
    "events and get_messages") {
  TempDir workspace;
  TempDir script_dir;
  TempDir session_dir;
  REQUIRE_FALSE(workspace.Path().empty());
  REQUIRE_FALSE(script_dir.Path().empty());
  REQUIRE_FALSE(session_dir.Path().empty());

  const std::string text_path = workspace.Path() + "/notes.txt";
  {
    std::ofstream ofs(text_path, std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.good());
    ofs << "unique-rpc-body-secret\nline-two\nline-three\n";
  }
  const std::string png_bytes{
      "\x89PNG\r\n\x1a\n"
      "\x00\x00\x00\x0dIHDR"
      "\x00\x00\x00\x02\x00\x00\x00\x02\x08\x02\x00\x00\x00"
      "\x00\x00\x00\x00"
      "\x00\x00\x00\x01IDAT\x00\x00\x00\x00\x00"
      "\x00\x00\x00\x00IEND\xAE\x42\x60\x82",
      58};
  const std::string png_path = workspace.Path() + "/dot.png";
  {
    std::ofstream ofs(png_path, std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.good());
    ofs.write(png_bytes.data(), static_cast<std::streamsize>(png_bytes.size()));
  }
  const std::string png_b64 = pike::Base64Encode(std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(png_bytes.data()),
      png_bytes.size()});

  constexpr std::int64_t kExactSec = 1'795'846'752LL;
  constexpr std::int64_t kExactNsec = 123'456'789LL;
  const std::array<timespec, 2> exact_times{
      timespec{.tv_sec = kExactSec, .tv_nsec = kExactNsec},
      timespec{.tv_sec = kExactSec, .tv_nsec = kExactNsec},
  };
  REQUIRE(::utimensat(AT_FDCWD, text_path.c_str(), exact_times.data(), 0) == 0);
  REQUIRE(::utimensat(AT_FDCWD, png_path.c_str(), exact_times.data(), 0) == 0);

  struct stat text_st{};
  REQUIRE(::stat(text_path.c_str(), &text_st) == 0);
  const std::int64_t expected_text_mtime_ns =
      static_cast<std::int64_t>(text_st.st_mtim.tv_sec) * 1'000'000'000LL +
      static_cast<std::int64_t>(text_st.st_mtim.tv_nsec);

  struct stat png_st{};
  REQUIRE(::stat(png_path.c_str(), &png_st) == 0);
  const std::int64_t expected_png_mtime_ns =
      static_cast<std::int64_t>(png_st.st_mtim.tv_sec) * 1'000'000'000LL +
      static_cast<std::int64_t>(png_st.st_mtim.tv_nsec);

  {
    const std::string turn0 =
        "data: {\"id\":\"chatcmpl-rpc-rd\",\"choices\":[{\"index\":0,"
        "\"delta\":{\"role\":\"assistant\",\"tool_calls\":["
        "{\"index\":0,\"id\":\"rpc_txt\",\"type\":\"function\",\"function\":{"
        "\"name\":\"read\","
        "\"arguments\":\"{\\\"path\\\":\\\"notes.txt\\\",\\\"limit\\\":2}\""
        "}},"
        "{\"index\":1,\"id\":\"rpc_img\",\"type\":\"function\",\"function\":{"
        "\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"dot.png\\\"}\""
        "}}]},\"finish_reason\":null}]}\n\n"
        "data: {\"id\":\"chatcmpl-rpc-rd\",\"choices\":[{\"index\":0,"
        "\"delta\":{},\"finish_reason\":\"tool_calls\"}]}\n\n"
        "data: [DONE]\n\n";
    std::ofstream ofs(script_dir.Path() + "/turn-0.sse",
                      std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.good());
    ofs << turn0;
  }
  {
    const std::string turn1 =
        "data: {\"id\":\"chatcmpl-rpc-rd2\",\"choices\":[{\"index\":0,"
        "\"delta\":{\"role\":\"assistant\",\"content\":\"All read.\"},"
        "\"finish_reason\":null}]}\n\n"
        "data: {\"id\":\"chatcmpl-rpc-rd2\",\"choices\":[{\"index\":0,"
        "\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
        "data: [DONE]\n\n";
    std::ofstream ofs(script_dir.Path() + "/turn-1.sse",
                      std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.good());
    ofs << turn1;
  }

  InteractiveRpcProcess proc(
      {"--mode", "rpc", "--no-session"},
      {"PIKE_PROVIDER=mock",
       R"(PIKE_MOCK_MODELS=[{"id":"mock","provider":"mock","context_window":128000,"input_modalities":["text","image"]}])",
       "PIKE_MOCK_SSE_DIR=" + script_dir.Path(),
       "PIKE_SESSION_DIR=" + session_dir.Path()},
      workspace.Path());

  proc.SendLine(R"({"id":"p1","type":"prompt","message":"read both"})");

  auto read_u64_until =
      [&](const std::function<bool(const glz::generic_u64&)>& pred) {
        std::vector<glz::generic_u64> docs;
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (std::chrono::steady_clock::now() < deadline) {
          const auto rem =
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  deadline - std::chrono::steady_clock::now())
                  .count();
          if (rem <= 0) {
            break;
          }
          auto line = proc.ReadNextLine(static_cast<int>(rem));
          if (!line.has_value()) {
            break;
          }
          glz::generic_u64 doc{};
          REQUIRE(!glz::read_json(doc, *line));
          const bool done = pred(doc);
          docs.push_back(std::move(doc));
          if (done) {
            break;
          }
        }
        return docs;
      };

  const auto run_docs = read_u64_until([](const glz::generic_u64& d) {
    return d.contains("type") && d["type"].get_string() == "agent_settled";
  });

  proc.SendLine(R"({"id":"m1","type":"get_messages"})");
  const auto msg_docs = read_u64_until([](const glz::generic_u64& d) {
    return d.contains("type") && d["type"].get_string() == "response" &&
           d.contains("id") && d["id"].get_string() == "m1";
  });

  const auto [exit_code, stderr_out] = proc.CloseStdinAndWait();
  CHECK(exit_code == 0);
  CHECK(stderr_out.empty());

  auto check_text_details = [&](const glz::generic_u64& det) {
    REQUIRE(det.is_object());
    std::string serialized;
    REQUIRE(!glz::write_json(det, serialized));
    CHECK(serialized.find("unique-rpc-body-secret") == std::string::npos);
    CHECK(det["file_kind"].get_string() == "regular");
    CHECK(det["page_stop"].get_string() == "line_limit_reached");
    CHECK(det["page_hash"].get_string().size() == 16U);
    CHECK(det["mutated_during_read"].get_boolean() == false);
    CHECK(det["file_identity"]["mtime_ns"].as<std::int64_t>() ==
          expected_text_mtime_ns);
  };

  auto check_img_details = [&](const glz::generic_u64& det) {
    REQUIRE(det.is_object());
    std::string serialized;
    REQUIRE(!glz::write_json(det, serialized));
    CHECK_FALSE(det.contains("data"));
    CHECK(serialized.find(png_b64) == std::string::npos);
    CHECK(det["file_kind"].get_string() == "regular");
    CHECK(det["file_identity"]["mtime_ns"].as<std::int64_t>() ==
          expected_png_mtime_ns);
    CHECK(det["image_meta"]["mime_type"].get_string() == "image/png");
    CHECK(det["image_meta"]["width"].as<std::uint64_t>() == 2U);
    CHECK(det["image_meta"]["height"].as<std::uint64_t>() == 2U);
    CHECK(det["image_meta"]["byte_size"].as<std::uint64_t>() ==
          png_bytes.size());
    CHECK(det["page_hash"].get_string().size() == 16U);
  };

  bool saw_txt_exec_end = false;
  bool saw_img_exec_end = false;
  for (const glz::generic_u64& doc : run_docs) {
    if (doc.contains("type") &&
        doc["type"].get_string() == "tool_execution_end") {
      const std::string& call_id = doc["toolCallId"].get_string();
      CHECK_FALSE(doc["isError"].get_boolean());
      if (call_id == "rpc_txt") {
        saw_txt_exec_end = true;
        check_text_details(doc["result"]["details"]);
      } else if (call_id == "rpc_img") {
        saw_img_exec_end = true;
        check_img_details(doc["result"]["details"]);
      }
    }
  }
  CHECK(saw_txt_exec_end);
  CHECK(saw_img_exec_end);

  bool saw_txt_get_msg = false;
  bool saw_img_get_msg = false;
  for (const glz::generic_u64& doc : msg_docs) {
    if (doc.contains("type") && doc["type"].get_string() == "response" &&
        doc.contains("id") && doc["id"].get_string() == "m1") {
      REQUIRE(doc["success"].get_boolean());
      for (const glz::generic_u64& msg : doc["data"]["messages"].get_array()) {
        if (msg["role"].get_string() != "toolResult") {
          continue;
        }
        const std::string& call_id = msg["toolCallId"].get_string();
        if (call_id == "rpc_txt") {
          saw_txt_get_msg = true;
          check_text_details(msg["details"]);
        } else if (call_id == "rpc_img") {
          saw_img_get_msg = true;
          check_img_details(msg["details"]);
        }
      }
    }
  }
  CHECK(saw_txt_get_msg);
  CHECK(saw_img_get_msg);
}

TEST_CASE(
    "RPC mode E2E: truncated, UTF-16 BOM CRLF, and lossy reads emit next_read "
    "and encoding metadata in events and get_messages") {
  TempDir workspace;
  TempDir script_dir;
  TempDir session_dir;
  REQUIRE_FALSE(workspace.Path().empty());
  REQUIRE_FALSE(script_dir.Path().empty());
  REQUIRE_FALSE(session_dir.Path().empty());

  {
    std::ofstream ofs(workspace.Path() + "/long_line.txt",
                      std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.good());
    ofs << "RPCMODE-SECRET-" << std::string(60U, 'r') << "\nline2\n";
  }
  {
    const std::string u16_ascii = "U16RPCMODE\r\nline2\r\nline3\r\n";
    std::ofstream ofs(workspace.Path() + "/win_u16.txt",
                      std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.good());
    const std::array<char, 2> bom{static_cast<char>(0xFFU),
                                  static_cast<char>(0xFEU)};
    ofs.write(bom.data(), 2);
    for (const char ch : u16_ascii) {
      const std::array<char, 2> unit{ch, '\0'};
      ofs.write(unit.data(), 2);
    }
  }
  {
    std::string lossy =
        "\xEF\xBB\xBF"
        "LOSSYRPCMODE caf";
    lossy.push_back(static_cast<char>(0xE9U));
    lossy += "\r\nsecond\n";
    std::ofstream ofs(workspace.Path() + "/lossy_mixed.txt",
                      std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.good());
    ofs.write(lossy.data(), static_cast<std::streamsize>(lossy.size()));
  }

  {
    const std::string turn0 =
        "data: {\"id\":\"chatcmpl-rpc-enc\",\"choices\":[{\"index\":0,"
        "\"delta\":{\"role\":\"assistant\",\"tool_calls\":["
        "{\"index\":0,\"id\":\"rpc_trunc\",\"type\":\"function\",\"function\":{"
        "\"name\":\"read\","
        "\"arguments\":\"{\\\"path\\\":\\\"long_line.txt\\\",\\\"offset\\\":1,"
        "\\\"limit\\\":1}\""
        "}},"
        "{\"index\":1,\"id\":\"rpc_u16\",\"type\":\"function\",\"function\":{"
        "\"name\":\"read\","
        "\"arguments\":\"{\\\"path\\\":\\\"win_u16.txt\\\",\\\"limit\\\":2}\""
        "}},"
        "{\"index\":2,\"id\":\"rpc_lossy\",\"type\":\"function\",\"function\":{"
        "\"name\":\"read\","
        "\"arguments\":\"{\\\"path\\\":\\\"lossy_mixed.txt\\\"}\""
        "}}]},\"finish_reason\":null}]}\n\n"
        "data: {\"id\":\"chatcmpl-rpc-enc\",\"choices\":[{\"index\":0,"
        "\"delta\":{},\"finish_reason\":\"tool_calls\"}]}\n\n"
        "data: [DONE]\n\n";
    std::ofstream ofs(script_dir.Path() + "/turn-0.sse",
                      std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.good());
    ofs << turn0;
  }
  {
    const std::string turn1 =
        "data: {\"id\":\"chatcmpl-rpc-enc2\",\"choices\":[{\"index\":0,"
        "\"delta\":{\"role\":\"assistant\",\"content\":\"Done.\"},"
        "\"finish_reason\":null}]}\n\n"
        "data: {\"id\":\"chatcmpl-rpc-enc2\",\"choices\":[{\"index\":0,"
        "\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
        "data: [DONE]\n\n";
    std::ofstream ofs(script_dir.Path() + "/turn-1.sse",
                      std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.good());
    ofs << turn1;
  }

  InteractiveRpcProcess proc(
      {"--mode", "rpc", "--no-session"},
      {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + script_dir.Path(),
       "PIKE_SESSION_DIR=" + session_dir.Path()},
      workspace.Path());

  proc.SendLine(R"({"id":"p1","type":"prompt","message":"read all"})");

  auto read_u64_until =
      [&](const std::function<bool(const glz::generic_u64&)>& pred) {
        std::vector<glz::generic_u64> docs;
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (std::chrono::steady_clock::now() < deadline) {
          const auto rem =
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  deadline - std::chrono::steady_clock::now())
                  .count();
          if (rem <= 0) {
            break;
          }
          auto line = proc.ReadNextLine(static_cast<int>(rem));
          if (!line.has_value()) {
            break;
          }
          glz::generic_u64 doc{};
          REQUIRE(!glz::read_json(doc, *line));
          const bool done = pred(doc);
          docs.push_back(std::move(doc));
          if (done) {
            break;
          }
        }
        return docs;
      };

  const auto run_docs = read_u64_until([](const glz::generic_u64& d) {
    return d.contains("type") && d["type"].get_string() == "agent_settled";
  });

  proc.SendLine(R"({"id":"m1","type":"get_messages"})");
  const auto msg_docs = read_u64_until([](const glz::generic_u64& d) {
    return d.contains("type") && d["type"].get_string() == "response" &&
           d.contains("id") && d["id"].get_string() == "m1";
  });

  const auto [exit_code, stderr_out] = proc.CloseStdinAndWait();
  CHECK(exit_code == 0);
  CHECK(stderr_out.empty());

  auto verify_details = [](const std::string& call_id,
                           const glz::generic_u64& det) {
    REQUIRE(det.is_object());
    std::string serialized;
    REQUIRE(!glz::write_json(det, serialized));
    CHECK(serialized.find("RPCMODE-SECRET-") == std::string::npos);
    CHECK(serialized.find("U16RPCMODE") == std::string::npos);
    CHECK(serialized.find("LOSSYRPCMODE") == std::string::npos);
    if (call_id == "rpc_trunc") {
      CHECK(det["page_stop"].get_string() == "line_limit_reached");
      CHECK(det["encoding"].get_string() == "utf-8");
      CHECK(det["line_endings"].get_string() == "lf");
      CHECK(det["bom"].get_boolean() == false);
      CHECK(det["lossy"].get_boolean() == false);
      REQUIRE(det.contains("next_read"));
      CHECK(det["next_read"]["path"].get_string() == "long_line.txt");
      CHECK(det["next_read"]["offset"].as<std::int64_t>() == 2);
      CHECK(det["next_read"]["limit"].as<std::uint64_t>() == 1U);
    } else if (call_id == "rpc_u16") {
      CHECK(det["page_stop"].get_string() == "line_limit_reached");
      CHECK(det["encoding"].get_string() == "utf-16le");
      CHECK(det["line_endings"].get_string() == "crlf");
      CHECK(det["bom"].get_boolean() == true);
      CHECK(det["lossy"].get_boolean() == false);
      REQUIRE(det.contains("next_read"));
      CHECK(det["next_read"]["path"].get_string() == "win_u16.txt");
      CHECK(det["next_read"]["offset"].as<std::int64_t>() == 3);
      CHECK(det["next_read"]["limit"].as<std::uint64_t>() == 2U);
    } else if (call_id == "rpc_lossy") {
      CHECK(det["page_stop"].get_string() == "end_of_file");
      CHECK(det["encoding"].get_string() == "utf-8");
      CHECK(det["line_endings"].get_string() == "mixed");
      CHECK(det["bom"].get_boolean() == true);
      CHECK(det["lossy"].get_boolean() == true);
      CHECK_FALSE(det.contains("next_read"));
    }
  };

  std::unordered_set<std::string> exec_end_ids;
  for (const glz::generic_u64& doc : run_docs) {
    if (doc.contains("type") &&
        doc["type"].get_string() == "tool_execution_end") {
      const std::string& call_id = doc["toolCallId"].get_string();
      CHECK_FALSE(doc["isError"].get_boolean());
      exec_end_ids.insert(call_id);
      verify_details(call_id, doc["result"]["details"]);
    }
  }
  CHECK(exec_end_ids.contains("rpc_trunc"));
  CHECK(exec_end_ids.contains("rpc_u16"));
  CHECK(exec_end_ids.contains("rpc_lossy"));

  std::unordered_set<std::string> get_msg_ids;
  for (const glz::generic_u64& doc : msg_docs) {
    if (doc.contains("type") && doc["type"].get_string() == "response" &&
        doc.contains("id") && doc["id"].get_string() == "m1") {
      REQUIRE(doc["success"].get_boolean());
      for (const glz::generic_u64& msg : doc["data"]["messages"].get_array()) {
        if (msg["role"].get_string() != "toolResult") {
          continue;
        }
        const std::string& call_id = msg["toolCallId"].get_string();
        get_msg_ids.insert(call_id);
        verify_details(call_id, msg["details"]);
      }
    }
  }
  CHECK(get_msg_ids.contains("rpc_trunc"));
  CHECK(get_msg_ids.contains("rpc_u16"));
  CHECK(get_msg_ids.contains("rpc_lossy"));
}

TEST_CASE(
    "RPC mode E2E: background_tasks_enabled streams background job events, "
    "projects get_state, and handles stop_background_job") {
  TempDir work;
  TempDir sse_dir;
  TempDir state_dir;
  REQUIRE(!work.Path().empty());
  REQUIRE(!sse_dir.Path().empty());
  REQUIRE(!state_dir.Path().empty());

  const std::string turn0 =
      "data: {\"id\":\"chatcmpl-bg-0\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"tool_calls\":[{\"index\":0,\"id\":\"call_bg_rpc\",\"type\":"
      "\"function\","
      "\"function\":{\"name\":\"bash\","
      "\"arguments\":\"{\\\"command\\\":\\\"echo rpc-bg-started; sleep 10\\\","
      "\\\"background\\\":true}\"}}]},"
      "\"finish_reason\":\"tool_calls\"}]}\n\n"
      "data: [DONE]\n\n";
  const std::string turn1 =
      "data: {\"id\":\"chatcmpl-bg-1\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"content\":\"Launched background job.\"},"
      "\"finish_reason\":\"stop\"}]}\n\n"
      "data: [DONE]\n\n";

  {
    std::ofstream f0(sse_dir.Path() + "/turn-0.sse");
    f0 << turn0;
    std::ofstream f1(sse_dir.Path() + "/turn-1.sse");
    f1 << turn1;
  }

  // First verify FrontendRuntime tool exposure respects
  // background_tasks_enabled (print mode false vs RPC mode true).
  {
    ScopedEnvVar env_provider("PIKE_PROVIDER", "mock");
    ScopedEnvVar env_state("PIKE_STATE_DIR", state_dir.Path());
    pike::frontend::FrontendRuntime::Options print_opts;
    print_opts.session = pike::session::SessionOpenSpec::InMemory();
    print_opts.session.cwd = work.Path();
    print_opts.resources.cwd = work.Path();
    print_opts.background_tasks_enabled = false;
    auto print_rt =
        pike::frontend::FrontendRuntime::Open(std::move(print_opts));
    REQUIRE(print_rt.has_value());
    const auto print_tools = (*print_rt)->ActiveToolNames();
    CHECK(std::find(print_tools.begin(), print_tools.end(), "bash_stop") ==
          print_tools.end());

    pike::frontend::FrontendRuntime::Options rpc_opts;
    rpc_opts.session = pike::session::SessionOpenSpec::InMemory();
    rpc_opts.session.cwd = work.Path();
    rpc_opts.resources.cwd = work.Path();
    rpc_opts.background_tasks_enabled = true;
    auto rpc_rt = pike::frontend::FrontendRuntime::Open(std::move(rpc_opts));
    REQUIRE(rpc_rt.has_value());
    const auto rpc_tools = (*rpc_rt)->ActiveToolNames();
    CHECK(std::find(rpc_tools.begin(), rpc_tools.end(), "bash_stop") !=
          rpc_tools.end());
  }

  InteractiveRpcProcess proc(
      {"--mode", "rpc", "--no-session"},
      {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + sse_dir.Path(),
       "PIKE_STATE_DIR=" + state_dir.Path()},
      work.Path());

  proc.SendLine(R"({"id":"p1","type":"prompt","message":"launch bg"})");
  auto run_docs = proc.ReadUntil(
      [](const glz::generic& doc) {
        return doc.contains("type") &&
               doc["type"].get_string() == "agent_settled";
      },
      10000);

  bool saw_bg_started = false;
  for (const glz::generic& doc : run_docs) {
    if (doc.contains("type") &&
        doc["type"].get_string() == "background_job_started") {
      saw_bg_started = true;
      CHECK(doc["job_id"].get_string() == "bg_1");
      CHECK(doc["running"].get_boolean() == true);
      CHECK(doc.contains("display_command"));
      CHECK(doc.contains("started_ms"));
      CHECK(doc.contains("spill_path"));
    }
  }
  CHECK(saw_bg_started);

  // Query state while bg_1 is running: turn_settled is true, quiescent is
  // false, and active_background_jobs contains bg_1.
  proc.SendLine(R"({"id":"s1","type":"get_state"})");
  auto state_docs = proc.ReadUntil(
      [](const glz::generic& doc) {
        return doc.contains("type") && doc["type"].get_string() == "response" &&
               doc.contains("id") && doc["id"].get_string() == "s1";
      },
      5000);
  REQUIRE(!state_docs.empty());
  const glz::generic& state_resp = state_docs.back();
  REQUIRE(state_resp["success"].get_boolean());
  CHECK(state_resp["data"]["turn_settled"].get_boolean() == true);
  CHECK(state_resp["data"]["quiescent"].get_boolean() == false);
  REQUIRE(state_resp["data"]["active_background_jobs"].is_array());
  REQUIRE(state_resp["data"]["active_background_jobs"].get_array().size() ==
          1U);
  CHECK(
      state_resp["data"]["active_background_jobs"][0]["job_id"].get_string() ==
      "bg_1");

  // Stop bg_1 via RPC stop_background_job command.
  proc.SendLine(
      R"({"id":"stop1","type":"stop_background_job","job_id":"bg_1"})");
  auto stop_docs = proc.ReadUntil(
      [](const glz::generic& doc) {
        return doc.contains("type") &&
               doc["type"].get_string() == "background_job_finished";
      },
      10000);
  REQUIRE(!stop_docs.empty());
  const glz::generic& fin = stop_docs.back();
  CHECK(fin["job_id"].get_string() == "bg_1");
  CHECK(fin["stopped_by_request"].get_boolean() == true);
  REQUIRE(fin.contains("details"));
  REQUIRE(fin["details"].is_object());
  CHECK(fin["details"].contains("execution_stop"));
  CHECK_FALSE(fin["details"].contains("output"));

  // State is now quiescent.
  proc.SendLine(R"({"id":"s2","type":"get_state"})");
  auto state2_docs = proc.ReadUntil(
      [](const glz::generic& doc) {
        return doc.contains("type") && doc["type"].get_string() == "response" &&
               doc.contains("id") && doc["id"].get_string() == "s2";
      },
      5000);
  REQUIRE(!state2_docs.empty());
  CHECK(state2_docs.back()["data"]["quiescent"].get_boolean() == true);
  CHECK(
      state2_docs.back()["data"]["active_background_jobs"].get_array().empty());
  auto [rc, err_text] = proc.CloseStdinAndWait();
  INFO("stderr=" << err_text);
  CHECK(rc == 0);
}
