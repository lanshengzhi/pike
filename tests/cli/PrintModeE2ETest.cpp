#include <doctest/doctest.h>

#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

struct RunResult {
  int exit_code{-1};
  std::string stdout_text{};
  std::string stderr_text{};
};

std::string ReadAll(int fd) {
  std::string out;
  char buf[4096];
  while (const ssize_t n = ::read(fd, buf, sizeof(buf))) {
    if (n < 0) {
      break;
    }
    out.append(buf, static_cast<std::size_t>(n));
  }
  return out;
}

// Spawns the real pike binary with an exact environment (no inheritance).
RunResult RunPike(const std::vector<std::string>& args,
                  const std::vector<std::string>& env) {
  int out_pipe[2];
  int err_pipe[2];
  if (::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0) {
    return {.exit_code = -1};
  }

  const pid_t pid = ::fork();
  if (pid == 0) {
    ::dup2(out_pipe[1], STDOUT_FILENO);
    ::dup2(err_pipe[1], STDERR_FILENO);
    ::close(out_pipe[0]);
    ::close(out_pipe[1]);
    ::close(err_pipe[0]);
    ::close(err_pipe[1]);

    std::vector<std::string> argv_storage;
    argv_storage.push_back(PIKE_E2E_PIKE_BIN);
    argv_storage.insert(argv_storage.end(), args.begin(), args.end());
    std::vector<char*> argv;
    argv.reserve(argv_storage.size() + 1);
    for (auto& s : argv_storage) {
      argv.push_back(s.data());
    }
    argv.push_back(nullptr);

    std::vector<char*> envp;
    envp.reserve(env.size() + 1);
    for (auto& s : env) {
      // Strings outlive execve (copied by the kernel at exec); discarding
      // const here only satisfies the legacy char* const envp[] signature.
      envp.push_back(const_cast<char*>(s.data()));
    }
    envp.push_back(nullptr);

    ::execve(PIKE_E2E_PIKE_BIN, argv.data(), envp.data());
    _exit(127);
  }

  ::close(out_pipe[1]);
  ::close(err_pipe[1]);
  RunResult result;
  result.stdout_text = ReadAll(out_pipe[0]);
  result.stderr_text = ReadAll(err_pipe[0]);
  ::close(out_pipe[0]);
  ::close(err_pipe[0]);

  int status = 0;
  if (::waitpid(pid, &status, 0) == pid && WIFEXITED(status)) {
    result.exit_code = WEXITSTATUS(status);
  }
  return result;
}

std::string HelloFixturePath() { return std::string{PIKE_TEST_FIXTURE_DIR} + "/mock_openai_hello.sse"; }

std::string AnthropicFixturePath() {
  return std::string{PIKE_TEST_FIXTURE_DIR} + "/mock_anthropic_tools.sse";
}

}  // namespace

TEST_CASE("Print mode E2E: PIKE_PROVIDER=mock pike --print streams the reply") {
  const RunResult result =
      RunPike({"--print", "say hello"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath()});

  CHECK(result.exit_code == 0);
  CHECK(result.stdout_text == "Hello, world \xf0\x9f\x8e\x89\n");
  CHECK(result.stderr_text.empty());
}

TEST_CASE("Print mode E2E: scripted structured error fails non-zero with a diagnostic trace") {
  const RunResult result =
      RunPike({"--print", "trigger failure"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_ERROR=RateLimited:mock rate limit hit"});

  CHECK(result.exit_code != 0);
  CHECK(result.stdout_text.empty());
  CHECK(result.stderr_text.find("Error[RateLimited]") != std::string::npos);
  CHECK(result.stderr_text.find("mock rate limit hit") != std::string::npos);
}

TEST_CASE("Print mode E2E: partial output is streamed before a terminal error") {
  const RunResult result = RunPike(
      {"--print", "partial failure"},
      {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
       "PIKE_MOCK_ERROR=UpstreamServerError:mock upstream 500"});

  CHECK(result.exit_code != 0);
  CHECK(result.stdout_text == "Hello, world \xf0\x9f\x8e\x89\n");
  CHECK(result.stderr_text.find("Error[UpstreamServerError]") != std::string::npos);
  CHECK(result.stderr_text.find("partial_output=true") != std::string::npos);
}

TEST_CASE("Print mode E2E: provider selection is explicit") {
  SUBCASE("unsupported provider is rejected") {
    const RunResult result =
        RunPike({"--print", "hi"}, {"PIKE_PROVIDER=bogus"});
    CHECK(result.exit_code != 0);
    CHECK(result.stderr_text.find("bogus") != std::string::npos);
    CHECK(result.stderr_text.find("PIKE_PROVIDER") != std::string::npos);
  }

  SUBCASE("missing provider is rejected") {
    const RunResult result = RunPike({"--print", "hi"}, {});
    CHECK(result.exit_code != 0);
    CHECK(result.stderr_text.find("PIKE_PROVIDER") != std::string::npos);
  }

  SUBCASE("mock provider accepts print mode without a prompt argument") {
    const RunResult result = RunPike({"--print"}, {"PIKE_PROVIDER=mock"});
    CHECK(result.exit_code == 0);
    CHECK(result.stdout_text == "Hello from the pike mock adapter.\n");
  }

  SUBCASE("mock provider without a fixture streams the canned greeting") {
    const RunResult result = RunPike({"--print", "hi"}, {"PIKE_PROVIDER=mock"});
    CHECK(result.exit_code == 0);
    CHECK(result.stdout_text == "Hello from the pike mock adapter.\n");
  }
}

TEST_CASE("Print mode E2E: recorded Anthropic streams replay through the mock adapter") {
  const RunResult result =
      RunPike({"--print", "weather in Paris?"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_FORMAT=anthropic",
               "PIKE_MOCK_SSE=" + AnthropicFixturePath()});

  CHECK(result.exit_code == 0);
  // Only TextDeltas reach stdout: "I'll check " + "the weather.".
  CHECK(result.stdout_text == "I'll check the weather.\n");
  CHECK(result.stderr_text.empty());
}

TEST_CASE("Print mode E2E: anthropic provider validates its configuration") {
  SUBCASE("missing API key is a configuration error") {
    const RunResult result =
        RunPike({"--print", "hi"}, {"PIKE_PROVIDER=anthropic"});
    CHECK(result.exit_code == 2);
    CHECK(result.stdout_text.empty());
    CHECK(result.stderr_text.find("PIKE_API_KEY") != std::string::npos);
  }

  SUBCASE("missing model is a configuration error") {
    const RunResult result = RunPike({"--print", "hi"},
                                     {"PIKE_PROVIDER=anthropic",
                                      "PIKE_API_KEY=test-key"});
    CHECK(result.exit_code == 2);
    CHECK(result.stdout_text.empty());
    CHECK(result.stderr_text.find("PIKE_MODEL") != std::string::npos);
  }
}
