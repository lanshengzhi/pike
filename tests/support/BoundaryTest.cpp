#include <doctest/doctest.h>

#include "pike/support/Result.hpp"

#include <cstdio>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using Graph = std::map<std::string, std::vector<std::string>>;

Graph ParseGraph(std::string_view content) {
  Graph g;
  std::istringstream iss{std::string(content)};
  std::string line;
  while (std::getline(iss, line)) {
    const auto arrow = line.find(" -> ");
    if (arrow == std::string::npos) {
      continue;
    }
    const std::string src = line.substr(0, arrow);
    const std::string dst = line.substr(arrow + 4);
    if (!src.empty() && !dst.empty()) {
      g[src].push_back(dst);
    }
  }
  return g;
}

bool IsForbiddenTargetForHeadlessCore(std::string_view name) {
  return name.find("tui") != std::string_view::npos ||
         name == "pike_frontend" || name == "pike_cli" || name == "md4c" ||
         name == "utf8proc";
}

bool IsCoreLayerViolation(std::string_view root, std::string_view dep) {
  if (root == "pike_support") {
    return dep == "pike_config" || dep == "pike_ai" ||
           dep == "pike_code_intel" || dep == "pike_tools" ||
           dep == "pike_session";
  }
  if (root == "pike_config") {
    return dep == "pike_ai" || dep == "pike_code_intel" ||
           dep == "pike_tools" || dep == "pike_session";
  }
  if (root == "pike_ai") {
    return dep == "pike_config" || dep == "pike_code_intel" ||
           dep == "pike_tools" || dep == "pike_session";
  }
  if (root == "pike_code_intel") {
    return dep == "pike_config" || dep == "pike_ai" || dep == "pike_tools" ||
           dep == "pike_session";
  }
  if (root == "pike_tools") {
    return dep == "pike_session";
  }
  return false;
}

pike::Status CheckHeadlessCoreBoundaries(const Graph& g) {
  const std::vector<std::string_view> core_targets{
      "pike_support",    "pike_config", "pike_ai",
      "pike_code_intel", "pike_tools",  "pike_session"};

  for (std::string_view root : core_targets) {
    if (!g.contains(std::string(root))) {
      continue;
    }
    std::set<std::string> visited;
    std::vector<std::string> stack{std::string(root)};
    while (!stack.empty()) {
      std::string cur = std::move(stack.back());
      stack.pop_back();
      if (!visited.insert(cur).second) {
        continue;
      }
      auto it = g.find(cur);
      if (it == g.end()) {
        continue;
      }
      for (const auto& dep : it->second) {
        if (IsForbiddenTargetForHeadlessCore(dep)) {
          return pike::Fail(
              pike::ErrorCode::kInternal,
              "Headless Core target '" + std::string(root) +
                  "' transitively depends on forbidden TUI/frontend target '" +
                  dep + "'");
        }
        if (IsCoreLayerViolation(root, dep)) {
          return pike::Fail(pike::ErrorCode::kInternal,
                            "Core layering violation: '" + std::string(root) +
                                "' depends on '" + dep + "'");
        }
        stack.push_back(dep);
      }
    }
  }
  return pike::Ok();
}

pike::Result<std::string> ReadFile(const char* path) {
  std::FILE* f = std::fopen(path, "rb");
  if (f == nullptr) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      std::string("Failed to open ") + path);
  }
  std::string content;
  char buf[4096];
  while (const std::size_t n = std::fread(buf, 1, sizeof(buf), f)) {
    content.append(buf, n);
  }
  std::fclose(f);
  return content;
}

}  // namespace

TEST_CASE(
    "Architecture boundary: Headless Core has no TUI/frontend dependencies") {
  SUBCASE("generated CMake target graph satisfies Headless Core boundaries") {
    auto content = ReadFile(PIKE_TARGET_GRAPH_PATH);
    REQUIRE(content.has_value());
    if (!content.has_value()) {
      return;
    }

    const Graph g = ParseGraph(*content);
    CHECK(g.contains("pike_support"));
    CHECK(g.contains("pike_frontend"));
    CHECK(g.contains("pike_cli"));
    CHECK(g.contains("pike_tui"));

    const auto status = CheckHeadlessCoreBoundaries(g);
    const std::string status_msg =
        status.has_value() ? "" : status.error().Format();
    INFO(status_msg);
    CHECK(status.has_value());
  }

  SUBCASE(
      "detector rejects Headless Core linking TUI libraries or upper layers") {
    const Graph bad_tui_dep = ParseGraph(
        "pike_session -> pike_tools\n"
        "pike_tools -> md4c\n");
    CHECK(!CheckHeadlessCoreBoundaries(bad_tui_dep).has_value());

    const Graph bad_tui = ParseGraph("pike_session -> pike_tui\n");
    CHECK(!CheckHeadlessCoreBoundaries(bad_tui).has_value());

    const Graph bad_fe = ParseGraph("pike_session -> pike_frontend\n");
    CHECK(!CheckHeadlessCoreBoundaries(bad_fe).has_value());

    const Graph bad_layer = ParseGraph("pike_ai -> pike_session\n");
    CHECK(!CheckHeadlessCoreBoundaries(bad_layer).has_value());
  }
}
