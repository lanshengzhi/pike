#include <doctest/doctest.h>

#include <pike/ai/Catalog.hpp>

#include <cstdlib>
#include <fstream>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace {

// Scoped environment guard: restores the previous value (or unset) on
// destruction. doctest runs test cases sequentially, so this is race-free.
class EnvGuard {
 public:
  EnvGuard(const char* key, const std::string& value) : key_(key) {
    if (const char* prev = std::getenv(key)) {
      saved_ = prev;
    }
    setenv(key, value.c_str(), 1);
  }
  explicit EnvGuard(const char* key) : key_(key) {
    if (const char* prev = std::getenv(key)) {
      saved_ = prev;
    }
    unsetenv(key);
  }
  ~EnvGuard() {
    if (saved_.has_value()) {
      setenv(key_, saved_->c_str(), 1);
    } else {
      unsetenv(key_);
    }
  }
  EnvGuard(const EnvGuard&) = delete;
  EnvGuard& operator=(const EnvGuard&) = delete;

 private:
  const char* key_;
  std::optional<std::string> saved_{};
};

std::string MakeTempDir() {
  std::string tmpl = "/tmp/pike-catalog-test-XXXXXX";
  char* dir = ::mkdtemp(tmpl.data());
  REQUIRE(dir != nullptr);
  return dir;
}

void WriteFile(const std::string& path, const std::string& content) {
  std::ofstream out(path);
  REQUIRE(out.good());
  out << content;
}

const pike::ai::ModelEndpoint* FindById(const pike::ai::Catalog& catalog,
                                        std::string_view id) {
  for (const auto& model : catalog.models) {
    if (model.id == id) {
      return &model;
    }
  }
  return nullptr;
}

}  // namespace

TEST_CASE("Catalog: loads endpoints from the XDG config namespace") {
  const std::string xdg = MakeTempDir();
  const std::string pike_dir = xdg + "/pike";
  REQUIRE(mkdir(pike_dir.c_str(), 0700) == 0);

  EnvGuard xdg_guard("XDG_CONFIG_HOME", xdg);
  EnvGuard key_guard("PIKE_TEST_CATALOG_KEY", "sk-test-secret");
  EnvGuard base_url_guard("PIKE_BASE_URL");
  EnvGuard router_guard("PIKE_ROUTER_URL");
  EnvGuard model_guard("PIKE_MODEL");

  SUBCASE("models.json entries resolve api keys through api_key_env") {
    WriteFile(pike_dir + "/models.json", R"json({
      "default_model": "gpt-4.1",
      "models": [
        {"id": "gpt-4.1", "base_url": "https://api.openai.com/v1",
         "api_key_env": "PIKE_TEST_CATALOG_KEY"},
        {"id": "local-qwen", "base_url": "http://127.0.0.1:3425/v1",
         "router": true}
      ]
    })json");

    const auto catalog = pike::ai::LoadCatalog();
    REQUIRE(catalog.has_value());
    REQUIRE(catalog->models.size() == 2);
    CHECK(catalog->default_model == "gpt-4.1");

    const auto* gpt = FindById(*catalog, "gpt-4.1");
    REQUIRE(gpt != nullptr);
    CHECK(gpt->base_url == "https://api.openai.com/v1");
    CHECK(gpt->api_key == "sk-test-secret");
    CHECK(gpt->api_key_env == "PIKE_TEST_CATALOG_KEY");
    CHECK(!gpt->router);

    const auto* qwen = FindById(*catalog, "local-qwen");
    REQUIRE(qwen != nullptr);
    CHECK(qwen->router);
    CHECK(qwen->api_key.empty());
  }

  SUBCASE("a missing models.json yields an empty catalog, not an error") {
    const auto catalog = pike::ai::LoadCatalog();
    REQUIRE(catalog.has_value());
    CHECK(catalog->models.empty());
    CHECK(catalog->default_model.empty());
  }

  SUBCASE("a malformed models.json fails with kParseError") {
    WriteFile(pike_dir + "/models.json", "{ not json ");
    const auto catalog = pike::ai::LoadCatalog();
    REQUIRE(!catalog.has_value());
    CHECK(catalog.error().code == pike::ErrorCode::kParseError);
  }

  SUBCASE("an entry without an id or base_url fails with kInvalidArgument") {
    WriteFile(pike_dir + "/models.json",
              R"json({"models": [{"base_url": "http://x"}]})json");
    const auto catalog = pike::ai::LoadCatalog();
    REQUIRE(!catalog.has_value());
    CHECK(catalog.error().code == pike::ErrorCode::kInvalidArgument);
  }
}

TEST_CASE("Catalog: environment variables discover endpoints") {
  const std::string xdg = MakeTempDir();
  EnvGuard xdg_guard("XDG_CONFIG_HOME", xdg);
  EnvGuard model_guard("PIKE_MODEL");

  SUBCASE("PIKE_BASE_URL/PIKE_API_KEY add a direct endpoint") {
    EnvGuard base_url_guard("PIKE_BASE_URL", "http://127.0.0.1:48921/v1");
    EnvGuard key_guard("PIKE_API_KEY", "sk-env-key");
    EnvGuard router_guard("PIKE_ROUTER_URL");

    const auto catalog = pike::ai::LoadCatalog();
    REQUIRE(catalog.has_value());
    REQUIRE(catalog->models.size() == 1);
    CHECK(catalog->models[0].id == "default");
    CHECK(catalog->models[0].base_url == "http://127.0.0.1:48921/v1");
    CHECK(catalog->models[0].api_key == "sk-env-key");
    CHECK(catalog->models[0].api_key_env == "PIKE_API_KEY");
    CHECK(catalog->default_model == "default");
  }

  SUBCASE("PIKE_ROUTER_URL adds a router endpoint and PIKE_MODEL names it") {
    EnvGuard base_url_guard("PIKE_BASE_URL");
    EnvGuard key_guard("PIKE_API_KEY");
    EnvGuard router_guard("PIKE_ROUTER_URL", "http://127.0.0.1:3425/v1");
    EnvGuard model_env_guard("PIKE_MODEL", "local-qwen");

    const auto catalog = pike::ai::LoadCatalog();
    REQUIRE(catalog.has_value());
    REQUIRE(catalog->models.size() == 1);
    CHECK(catalog->models[0].id == "local-qwen");
    CHECK(catalog->models[0].router);
    CHECK(catalog->default_model == "local-qwen");
  }

  SUBCASE("env entries overlay file entries with the same id") {
    const std::string pike_dir = xdg + "/pike";
    REQUIRE(mkdir(pike_dir.c_str(), 0700) == 0);
    WriteFile(pike_dir + "/models.json", R"json({
      "models": [
        {"id": "twin", "base_url": "http://from-file/v1"},
        {"id": "other", "base_url": "http://other/v1"}
      ]
    })json");
    EnvGuard base_url_guard("PIKE_BASE_URL", "http://from-env/v1");
    EnvGuard key_guard("PIKE_API_KEY");
    EnvGuard router_guard("PIKE_ROUTER_URL");
    EnvGuard model_env_guard("PIKE_MODEL", "twin");

    const auto catalog = pike::ai::LoadCatalog();
    REQUIRE(catalog.has_value());
    REQUIRE(catalog->models.size() == 2);
    const auto* twin = FindById(*catalog, "twin");
    REQUIRE(twin != nullptr);
    CHECK(twin->base_url == "http://from-env/v1");
    CHECK(FindById(*catalog, "other") != nullptr);
  }
}

TEST_CASE("Catalog: legacy ~/.pi paths are never consulted") {
  // HOME contains a legacy tree that must be ignored; XDG_CONFIG_HOME points
  // elsewhere. If the loader fell back to ~/.pi, listing would show the
  // decoy models (and the malformed decoy file would break the parse).
  const std::string home = MakeTempDir();
  const std::string legacy = home + "/.pi";
  REQUIRE(mkdir(legacy.c_str(), 0700) == 0);
  WriteFile(legacy + "/models.json", "{ legacy junk not json ");

  const std::string xdg = MakeTempDir();
  const std::string pike_dir = xdg + "/pike";
  REQUIRE(mkdir(pike_dir.c_str(), 0700) == 0);
  WriteFile(pike_dir + "/models.json", R"json({
    "models": [{"id": "xdg-model", "base_url": "http://xdg/v1"}]
  })json");

  EnvGuard home_guard("HOME", home);
  EnvGuard xdg_guard("XDG_CONFIG_HOME", xdg);
  EnvGuard base_url_guard("PIKE_BASE_URL");
  EnvGuard router_guard("PIKE_ROUTER_URL");
  EnvGuard model_guard("PIKE_MODEL");

  const auto catalog = pike::ai::LoadCatalog();
  REQUIRE(catalog.has_value());
  REQUIRE(catalog->models.size() == 1);
  CHECK(catalog->models[0].id == "xdg-model");

  SUBCASE("without XDG_CONFIG_HOME the fallback is $HOME/.config, not ~/.pi") {
    EnvGuard unset_xdg("XDG_CONFIG_HOME");
    const std::string config = home + "/.config";
    REQUIRE(mkdir(config.c_str(), 0700) == 0);
    const std::string config_pike = config + "/pike";
    REQUIRE(mkdir(config_pike.c_str(), 0700) == 0);
    WriteFile(config_pike + "/models.json", R"json({
      "models": [{"id": "home-config-model", "base_url": "http://home/v1"}]
    })json");

    const auto fallback = pike::ai::LoadCatalog();
    REQUIRE(fallback.has_value());
    REQUIRE(fallback->models.size() == 1);
    CHECK(fallback->models[0].id == "home-config-model");
  }
}

TEST_CASE("Catalog: ResolveEndpoint picks the requested, then default model") {
  pike::ai::Catalog catalog;
  catalog.models = {
      pike::ai::ModelEndpoint{.id = "first", .base_url = "http://a/v1"},
      pike::ai::ModelEndpoint{.id = "second", .base_url = "http://b/v1"},
  };
  catalog.default_model = "second";

  CHECK(pike::ai::ResolveEndpoint(catalog, "first")->id == "first");
  CHECK(pike::ai::ResolveEndpoint(catalog, "second")->id == "second");
  CHECK(pike::ai::ResolveEndpoint(catalog, "")->id == "second");
  CHECK(pike::ai::ResolveEndpoint(catalog, "missing") == nullptr);

  catalog.default_model.clear();
  CHECK(pike::ai::ResolveEndpoint(catalog, "")->id == "first");
}
