#include <doctest/doctest.h>

#include "PikeE2ERunner.hpp"

#include <string>

TEST_CASE("pike models works zero-daemon offline from BuiltinCatalog") {
  const auto result = pike::test::RunPike({"models"}, {});
  CHECK(result.exit_code == 0);
  CHECK(result.stderr_text.empty());
  CHECK(result.stdout_text.find("anthropic") != std::string::npos);
  CHECK(result.stdout_text.find("claude-sonnet-4-5") != std::string::npos);
  CHECK(result.stdout_text.find("openai") != std::string::npos);
  CHECK(result.stdout_text.find("gpt-5.2-codex") != std::string::npos);
  CHECK(result.stdout_text.find("gemini") != std::string::npos);
  CHECK(result.stdout_text.find("gemini-2.5-pro") != std::string::npos);

  const auto filtered = pike::test::RunPike({"models", "claude"}, {});
  CHECK(filtered.exit_code == 0);
  CHECK(filtered.stdout_text.find("claude-sonnet-4-5") != std::string::npos);
  CHECK(filtered.stdout_text.find("gemini-2.5-pro") == std::string::npos);
}

TEST_CASE(
    "Exec mode resolves native providers lazily and rejects unknown "
    "providers") {
  const auto unknown = pike::test::RunPike(
      {"exec", "--no-session", "hi"}, {"PIKE_PROVIDER=nonexistent-provider"});
  CHECK(unknown.exit_code == 2);
  CHECK(unknown.stderr_text.find("nonexistent-provider") != std::string::npos);

  const auto missing_key =
      pike::test::RunPike({"exec", "--no-session", "hi"},
                          {"PIKE_PROVIDER=openai", "OPENAI_API_KEY="});
  CHECK(missing_key.exit_code != 0);
  CHECK(missing_key.stderr_text.find("OPENAI_API_KEY") != std::string::npos);
}
