#include <doctest/doctest.h>

#include "PikeE2ERunner.hpp"

TEST_CASE("--list-models reports an unavailable magpie gateway") {
  const auto result = pike::test::RunPike(
      {"--list-models"}, {"PIKE_MAGPIE_URL=http://127.0.0.1:1"});
  CHECK(result.exit_code != 0);
  CHECK(result.stderr_text.find("magpie") != std::string::npos);
}

TEST_CASE("Print mode rejects removed direct provider selection") {
  const auto result =
      pike::test::RunPike({"--print", "hi"}, {"PIKE_PROVIDER=openai"});
  CHECK(result.exit_code == 2);
  CHECK(result.stderr_text.find("magpie") != std::string::npos);
}
