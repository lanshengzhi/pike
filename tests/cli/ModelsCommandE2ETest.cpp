#include <doctest/doctest.h>

#include "PikeE2ERunner.hpp"

#include <cstdio>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

using pike::test::RunPike;
using pike::test::RunResult;

std::string MakeTempDir(const char* tmpl) {
  std::string path{tmpl};
  char* dir = ::mkdtemp(path.data());
  REQUIRE(dir != nullptr);
  return dir;
}

void WriteFile(const std::string& path, const std::string& content) {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  REQUIRE(fd >= 0);
  REQUIRE(::write(fd, content.data(), content.size()) ==
          static_cast<ssize_t>(content.size()));
  ::close(fd);
}

}  // namespace

TEST_CASE("Models command E2E: lists XDG-configured and env-discovered models") {
  // A legacy ~/.pi tree with a malformed decoy must never be consulted.
  const std::string home = MakeTempDir("/tmp/pike-models-e2e-home-XXXXXX");
  const std::string legacy_dir = home + "/.pi";
  REQUIRE(::mkdir(legacy_dir.c_str(), 0700) == 0);
  WriteFile(legacy_dir + "/models.json", "not json at all {{{");

  const std::string xdg = MakeTempDir("/tmp/pike-models-e2e-xdg-XXXXXX");
  const std::string pike_dir = xdg + "/pike";
  REQUIRE(::mkdir(pike_dir.c_str(), 0700) == 0);
  WriteFile(pike_dir + "/models.json", R"json({
    "default_model": "gpt-4.1",
    "models": [
      {"id": "gpt-4.1", "base_url": "https://api.openai.com/v1",
       "api_key_env": "PIKE_E2E_KEY"},
      {"id": "local-qwen", "base_url": "http://127.0.0.1:3425/v1",
       "router": true}
    ]
  })json");

  const RunResult result = RunPike(
      {"models"},
      {
          "HOME=" + home,
          "XDG_CONFIG_HOME=" + xdg,
          "PIKE_E2E_KEY=sk-e2e-secret",
          "PIKE_BASE_URL=http://127.0.0.1:48921/v1",
          "PIKE_API_KEY=sk-env-secret",
          "PIKE_ROUTER_URL=http://127.0.0.1:3425/v1",
      });

  CHECK(result.exit_code == 0);
  CHECK(result.stderr_text.empty());
  CHECK(result.stdout_text.find("gpt-4.1") != std::string::npos);
  CHECK(result.stdout_text.find("local-qwen") != std::string::npos);
  CHECK(result.stdout_text.find("default") != std::string::npos);
  CHECK(result.stdout_text.find("router") != std::string::npos);
  // Key sources are named, never printed.
  CHECK(result.stdout_text.find("PIKE_E2E_KEY") != std::string::npos);
  CHECK(result.stdout_text.find("sk-e2e-secret") == std::string::npos);
  CHECK(result.stdout_text.find("sk-env-secret") == std::string::npos);
  // The default model is marked.
  CHECK(result.stdout_text.find("*") != std::string::npos);
}

TEST_CASE("Models command E2E: an empty catalog is not an error") {
  const std::string xdg = MakeTempDir("/tmp/pike-models-e2e-empty-XXXXXX");
  const RunResult result = RunPike(
      {"models"},
      {
          "HOME=/nonexistent-pike-e2e-home",
          "XDG_CONFIG_HOME=" + xdg,
      });

  CHECK(result.exit_code == 0);
  CHECK(result.stdout_text.empty());
  CHECK(result.stderr_text.find("models.json") != std::string::npos);
  CHECK(result.stderr_text.find("PIKE_BASE_URL") != std::string::npos);
}

TEST_CASE("Models command E2E: a malformed catalog fails with a typed diagnostic") {
  const std::string xdg = MakeTempDir("/tmp/pike-models-e2e-bad-XXXXXX");
  const std::string pike_dir = xdg + "/pike";
  REQUIRE(::mkdir(pike_dir.c_str(), 0700) == 0);
  WriteFile(pike_dir + "/models.json", "{ broken");

  const RunResult result = RunPike(
      {"models"},
      {
          "HOME=/nonexistent-pike-e2e-home",
          "XDG_CONFIG_HOME=" + xdg,
      });

  CHECK(result.exit_code != 0);
  CHECK(result.stdout_text.empty());
  CHECK(result.stderr_text.find("ParseError") != std::string::npos);
}

TEST_CASE("Print mode E2E: PIKE_PROVIDER=openai without endpoints is a config error") {
  const std::string xdg = MakeTempDir("/tmp/pike-models-e2e-openai-XXXXXX");
  const RunResult result = RunPike(
      {"--print", "hi"},
      {
          "HOME=/nonexistent-pike-e2e-home",
          "XDG_CONFIG_HOME=" + xdg,
          "PIKE_PROVIDER=openai",
      });

  CHECK(result.exit_code == 2);
  CHECK(result.stderr_text.find("PIKE_BASE_URL") != std::string::npos);
  CHECK(result.stderr_text.find("models.json") != std::string::npos);
}

TEST_CASE("Print mode E2E: PIKE_PROVIDER=openai maps live transport failures") {
  const std::string xdg = MakeTempDir("/tmp/pike-models-e2e-openai2-XXXXXX");
  // Port 1 is the tcpmux reserved port: nothing listens there, so the
  // connection is refused deterministically.
  const RunResult result = RunPike(
      {"--print", "hi"},
      {
          "HOME=/nonexistent-pike-e2e-home",
          "XDG_CONFIG_HOME=" + xdg,
          "PIKE_PROVIDER=openai",
          "PIKE_BASE_URL=http://127.0.0.1:1/v1",
      });

  CHECK(result.exit_code == 1);
  CHECK(result.stderr_text.find("Error[") != std::string::npos);
}
