#include <doctest/doctest.h>

#include "pike/config/AgentPaths.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/config/Frontmatter.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/PromptTemplates.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/config/Settings.hpp"
#include "pike/config/Skills.hpp"
#include "pike/support/FileLock.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace {

namespace fs = std::filesystem;

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-config-test-XXXXXX";
    char* made = ::mkdtemp(tmpl);
    if (made != nullptr) {
      path_ = made;
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      std::error_code ec;
      fs::remove_all(fs::path{path_}, ec);
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  [[nodiscard]] const std::string& Path() const { return path_; }

 private:
  std::string path_{};
};

class ScopedEnv {
 public:
  explicit ScopedEnv(std::string name,
                     std::optional<std::string> value = std::nullopt)
      : name_(std::move(name)) {
    if (const char* existing = std::getenv(name_.c_str());
        existing != nullptr) {
      previous_ = std::string{existing};
    }
    if (value.has_value()) {
      ::setenv(name_.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }
  ~ScopedEnv() {
    if (previous_.has_value()) {
      ::setenv(name_.c_str(), previous_->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }
  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;

  void Set(const std::string& value) {
    ::setenv(name_.c_str(), value.c_str(), 1);
  }
  void Unset() { ::unsetenv(name_.c_str()); }

 private:
  std::string name_;
  std::optional<std::string> previous_{};
};

void WriteFile(const std::string& path, std::string_view content) {
  std::error_code ec;
  fs::create_directories(fs::path{path}.parent_path(), ec);
  REQUIRE(!ec);
  std::FILE* f = std::fopen(path.c_str(), "wb");
  REQUIRE(f != nullptr);
  REQUIRE(std::fwrite(content.data(), 1, content.size(), f) == content.size());
  REQUIRE(std::fclose(f) == 0);
}

}  // namespace

TEST_CASE(
    "Config AgentPaths: resolves XDG config, data, state, and runtime "
    "directories with PIKE_* overrides") {
  TempDir tmp;
  ScopedEnv cfg_env{"PIKE_CONFIG_DIR"};
  ScopedEnv data_env{"PIKE_DATA_DIR"};
  ScopedEnv state_env{"PIKE_STATE_DIR"};
  ScopedEnv rt_env{"PIKE_RUNTIME_DIR"};
  ScopedEnv xdg_cfg{"XDG_CONFIG_HOME"};
  ScopedEnv xdg_data{"XDG_DATA_HOME"};
  ScopedEnv xdg_state{"XDG_STATE_HOME"};
  ScopedEnv xdg_rt{"XDG_RUNTIME_DIR"};
  ScopedEnv home_env{"HOME", tmp.Path()};

  SUBCASE("defaults to HOME XDG base directories") {
    auto cfg = pike::config::DefaultConfigDir();
    auto data = pike::config::DefaultDataDir();
    auto state = pike::config::DefaultStateDir();
    auto rt = pike::config::DefaultRuntimeDir();
    REQUIRE(cfg.has_value());
    REQUIRE(data.has_value());
    REQUIRE(state.has_value());
    REQUIRE(rt.has_value());
    CHECK(*cfg == tmp.Path() + "/.config/pike");
    CHECK(*data == tmp.Path() + "/.local/share/pike");
    CHECK(*state == tmp.Path() + "/.local/state/pike");
    CHECK(!rt->empty());
    CHECK(pike::config::UserConfigPath(*cfg) ==
          tmp.Path() + "/.config/pike/config.json");
    CHECK(pike::config::DatabasePath(*data) ==
          tmp.Path() + "/.local/share/pike/pike.db");
    CHECK(pike::config::McpCredentialsPath(*data) ==
          tmp.Path() + "/.local/share/pike/mcp-credentials.json");
    CHECK(pike::config::ProviderCredentialsPath(*data) ==
          tmp.Path() + "/.local/share/pike/provider-credentials.json");
    CHECK(pike::config::ArtifactsDir(*state) ==
          tmp.Path() + "/.local/state/pike/artifacts");
    CHECK(pike::config::SnapshotsDir(*state) ==
          tmp.Path() + "/.local/state/pike/snapshots");
    CHECK(pike::config::ModelCatalogCachePath(*state) ==
          tmp.Path() + "/.local/state/pike/model-catalog-cache.json");
    CHECK(pike::config::DaemonSocketPath(*rt) == *rt + "/daemon.sock");
  }

  SUBCASE("XDG_*_HOME overrides HOME defaults and PIKE_*_DIR overrides XDG") {
    xdg_cfg.Set(tmp.Path() + "/xdg-cfg");
    xdg_data.Set(tmp.Path() + "/xdg-data");
    xdg_state.Set(tmp.Path() + "/xdg-state");
    xdg_rt.Set(tmp.Path() + "/xdg-rt");

    CHECK(*pike::config::DefaultConfigDir() == tmp.Path() + "/xdg-cfg/pike");
    CHECK(*pike::config::DefaultDataDir() == tmp.Path() + "/xdg-data/pike");
    CHECK(*pike::config::DefaultStateDir() == tmp.Path() + "/xdg-state/pike");
    CHECK(*pike::config::DefaultRuntimeDir() == tmp.Path() + "/xdg-rt/pike");

    cfg_env.Set("~/custom-cfg");
    data_env.Set("~/custom-data");
    state_env.Set("~/custom-state");
    rt_env.Set("~/custom-rt");
    CHECK(*pike::config::DefaultConfigDir() == tmp.Path() + "/custom-cfg");
    CHECK(*pike::config::DefaultDataDir() == tmp.Path() + "/custom-data");
    CHECK(*pike::config::DefaultStateDir() == tmp.Path() + "/custom-state");
    CHECK(*pike::config::DefaultRuntimeDir() == tmp.Path() + "/custom-rt");
  }

  SUBCASE("explicit override wins over PIKE_CONFIG_DIR") {
    cfg_env.Set(tmp.Path() + "/env-cfg");
    auto dir = pike::config::ResolveConfigDir(tmp.Path() + "/explicit-cfg");
    REQUIRE(dir.has_value());
    CHECK(*dir == tmp.Path() + "/explicit-cfg");
  }
}

TEST_CASE(
    "Config AgentPaths: ResolveWorkspaceCandidatePath strips @, normalizes "
    "Unicode spaces, expands tilde, and resolves symlinks") {
  TempDir tmp;
  const std::string home_dir = tmp.Path() + "/home";
  const std::string ws_dir = tmp.Path() + "/workspace";
  const std::string outside_dir = tmp.Path() + "/outside";
  std::error_code ec;
  fs::create_directories(fs::path{home_dir + "/.ssh"}, ec);
  REQUIRE(!ec);
  fs::create_directories(fs::path{ws_dir + "/.git/hooks"}, ec);
  REQUIRE(!ec);
  fs::create_directories(fs::path{ws_dir + "/spaced dir"}, ec);
  REQUIRE(!ec);
  fs::create_directories(fs::path{outside_dir}, ec);
  REQUIRE(!ec);

  ScopedEnv home_env{"HOME", home_dir};
  const std::string canon_home = pike::config::CanonicalizePath(home_dir);
  const std::string canon_ws = pike::config::CanonicalizePath(ws_dir);
  const std::string canon_outside = pike::config::CanonicalizePath(outside_dir);

  // Leading `@` + `~/...` and `@.git/hooks/...` resolve to canonical protected
  // targets instead of workspace-relative literal `@...` paths.
  CHECK(pike::config::ResolveWorkspaceCandidatePath("@~/.ssh/id_rsa", ws_dir) ==
        canon_home + "/.ssh/id_rsa");
  CHECK_FALSE(pike::config::IsPathWithinCanonical(ws_dir, "@~/.ssh/id_rsa"));

  CHECK(pike::config::ResolveWorkspaceCandidatePath("@.git/hooks/pre-commit",
                                                    ws_dir) ==
        canon_ws + "/.git/hooks/pre-commit");
  CHECK(pike::config::IsPathWithinCanonical(ws_dir, "@.git/hooks/pre-commit"));

  // Unicode space code points (U+00A0, U+2000..U+200A, U+202F, U+205F, U+3000)
  // normalize to ASCII ' ' matching tool path resolution.
  CHECK(pike::config::ResolveWorkspaceCandidatePath(
            "\xC2\xA0@~/.ssh/id_rsa\xE3\x80\x80", ws_dir) ==
        canon_home + "/.ssh/id_rsa");
  CHECK(pike::config::ResolveWorkspaceCandidatePath("@spaced\xC2\xA0"
                                                    "dir/file\xE2\x80\xAF"
                                                    "a\xE2\x81\x9F"
                                                    "b\xE2\x80\x83"
                                                    "c.txt",
                                                    ws_dir) ==
        canon_ws + "/spaced dir/file a b c.txt");

  // Symlink inside workspace pointing to an outside directory resolves to the
  // real outside path (even when the leaf file does not yet exist!).
  const std::string escape_link = ws_dir + "/escape_dir";
  REQUIRE(::symlink(outside_dir.c_str(), escape_link.c_str()) == 0);
  CHECK(pike::config::ResolveWorkspaceCandidatePath("escape_dir/new_secret.txt",
                                                    ws_dir) ==
        canon_outside + "/new_secret.txt");
  CHECK(pike::config::ResolveWorkspaceCandidatePath(
            "@escape_dir/new_secret.txt", ws_dir) ==
        canon_outside + "/new_secret.txt");
  CHECK_FALSE(
      pike::config::IsPathWithinCanonical(ws_dir, "escape_dir/new_secret.txt"));
  CHECK_FALSE(pike::config::IsPathWithinCanonical(
      ws_dir, "@escape_dir/new_secret.txt"));

  // Symlink named with ASCII space accessed via Unicode NBSP still resolves
  // through the real symlink target outside workspace.
  const std::string spaced_escape = ws_dir + "/sneaky link";
  REQUIRE(::symlink(outside_dir.c_str(), spaced_escape.c_str()) == 0);
  CHECK(pike::config::ResolveWorkspaceCandidatePath(
            "sneaky\xC2\xA0link/payload.sh", ws_dir) ==
        canon_outside + "/payload.sh");
  CHECK_FALSE(pike::config::IsPathWithinCanonical(
      ws_dir, "sneaky\xC2\xA0link/payload.sh"));

  // Dangling symlink pointing to a non-existent file outside workspace also
  // resolves to the outside target.
  const std::string dangling_link = ws_dir + "/dangling_auth_keys";
  const std::string dangling_target = home_dir + "/.ssh/authorized_keys";
  REQUIRE(::symlink(dangling_target.c_str(), dangling_link.c_str()) == 0);
  CHECK(pike::config::ResolveWorkspaceCandidatePath("dangling_auth_keys",
                                                    ws_dir) ==
        canon_home + "/.ssh/authorized_keys");
  CHECK_FALSE(
      pike::config::IsPathWithinCanonical(ws_dir, "dangling_auth_keys"));
}

TEST_CASE(
    "Config Settings: merges user and trusted project snake_case config.json "
    "with providers, sandbox, tui, and global-only enforcement") {
  TempDir tmp;
  const std::string config_dir = tmp.Path() + "/config";
  const std::string project_dir = tmp.Path() + "/project";

  WriteFile(config_dir + "/config.json", R"({
    "$schema": "https://example.invalid/pike-config.schema.json",
    "default_model": "anthropic/claude-sonnet-4-5",
    "default_thinking": "medium",
    "default_project_trust": "never",
    "steering_mode": "all",
    "providers": {
      "anthropic": {
        "protocol": "anthropic_messages",
        "base_url": "https://api.anthropic.com",
        "api_key_env": "ANTHROPIC_API_KEY",
        "extra_headers": {"X-Org": "core"}
      }
    },
    "sandbox": {
      "enabled": true,
      "allow_network": false,
      "writable_paths": ["/tmp/cache"],
      "max_memory_mb": 4096,
      "max_pids": 256
    },
    "compaction": {
      "enabled": true,
      "reserve_tokens": 12000,
      "keep_recent_tokens": 15000
    },
    "retry": {
      "max_retries": 5,
      "base_delay_ms": 500
    },
    "tui": {
      "theme": "dark",
      "output_pad": 2
    },
    "default_tools": ["read", "bash", "edit", "write"]
  })");

  WriteFile(project_dir + "/.pike/config.json", R"({
    "default_model": "openai/gpt-5",
    "default_project_trust": "always",
    "providers": {
      "openai": {
        "protocol": "openai_responses",
        "base_url": "https://api.openai.com/v1",
        "api_key_env": "OPENAI_API_KEY"
      }
    },
    "sandbox": {
      "allow_network": true
    },
    "compaction": {
      "reserve_tokens": 8000
    },
    "tui": {
      "mode": "regular"
    },
    "default_tools": ["+grep", "-write"]
  })");

  ScopedEnv home_env{"HOME", tmp.Path()};

  SUBCASE("untrusted workspace ignores .pike/config.json") {
    const auto loaded = pike::config::LoadSettings(project_dir, config_dir,
                                                   /*project_trusted=*/false);
    CHECK(loaded.diagnostics.empty());
    CHECK_FALSE(loaded.project_loaded);
    CHECK(loaded.merged.default_model ==
          std::optional<std::string>{"anthropic/claude-sonnet-4-5"});
    CHECK(loaded.merged.default_thinking ==
          std::optional<std::string>{"medium"});
    CHECK(loaded.merged.compaction.reserve_tokens == 12000);
    CHECK(loaded.merged.compaction.keep_recent_tokens == 15000);
    CHECK(loaded.merged.retry.max_retries == 5);
    CHECK(loaded.merged.retry.base_delay_ms == 500);
    CHECK(loaded.merged.steering_mode == pike::config::QueueDeliveryMode::kAll);
    CHECK(loaded.merged.default_project_trust ==
          pike::config::DefaultProjectTrust::kNever);
    CHECK_FALSE(loaded.merged.sandbox.allow_network);
    CHECK(loaded.merged.sandbox.max_memory_mb == 4096);
    CHECK(loaded.merged.providers.size() == 1);
    CHECK(loaded.merged.tui.theme == std::optional<std::string>{"dark"});
    CHECK(loaded.merged.tui.output_pad == 2);
  }

  SUBCASE(
      "trusted workspace deep-merges project settings while preserving "
      "global-only keys") {
    const auto loaded = pike::config::LoadSettings(project_dir, config_dir,
                                                   /*project_trusted=*/true);
    CHECK(loaded.diagnostics.empty());
    CHECK(loaded.project_loaded);
    CHECK(loaded.merged.default_model ==
          std::optional<std::string>{"openai/gpt-5"});
    // Deep merge preserves untouched sibling fields across compaction, sandbox,
    // providers, and tui.
    CHECK(loaded.merged.compaction.reserve_tokens == 8000);
    CHECK(loaded.merged.compaction.keep_recent_tokens == 15000);
    CHECK(loaded.merged.sandbox.allow_network);
    CHECK(loaded.merged.sandbox.max_memory_mb == 4096);
    CHECK(loaded.merged.providers.size() == 2);
    CHECK(loaded.merged.providers.at("openai").protocol == "openai_responses");
    CHECK(loaded.merged.tui.theme == std::optional<std::string>{"dark"});
    CHECK(loaded.merged.tui.mode == "regular");
    CHECK(loaded.merged.tui.output_pad == 2);
    // Global-only keys are never overridden by project settings.
    CHECK(loaded.merged.default_project_trust ==
          pike::config::DefaultProjectTrust::kNever);
    // default_tools modifiers append/remove against inherited list cleanly.
    REQUIRE(loaded.merged.default_tools.has_value());
    CHECK(*loaded.merged.default_tools ==
          std::vector<std::string>{"read", "bash", "edit", "write", "+grep",
                                   "-write"});
    CHECK(pike::config::ApplyToolModifiers({"read", "bash", "edit", "write"},
                                           {"+grep", "-write"}) ==
          std::vector<std::string>{"read", "bash", "edit", "grep"});
  }

  SUBCASE("unknown keys emit high-SNR warnings without aborting load") {
    WriteFile(config_dir + "/config.json", R"({
      "default_model": "claude-sonnet",
      "defaultModle": "typo-value",
      "unknown_future_key": {"nested": [1, 2, 3]},
      "retry": {
        "provider": {"bad_provider_field": 1}
      },
      "compaction": {
        "reserve_toknes": 1000,
        "model_overrides": {"gpt-5": {"reserve_tokens": 500}}
      }
    })");
    const auto loaded =
        pike::config::LoadSettings(project_dir, config_dir, false);
    CHECK(loaded.merged.default_model ==
          std::optional<std::string>{"claude-sonnet"});
    REQUIRE(loaded.diagnostics.size() == 5);
    CHECK(loaded.diagnostics[0].severity ==
          pike::config::DiagnosticSeverity::kWarning);
    CHECK(loaded.diagnostics[0].scope == "config");
    CHECK(loaded.diagnostics[0].message.find("defaultModle") !=
          std::string::npos);
    CHECK(loaded.diagnostics[1].message.find("unknown_future_key") !=
          std::string::npos);
    CHECK(loaded.diagnostics[2].message.find("compaction.reserve_toknes") !=
          std::string::npos);
    CHECK(loaded.diagnostics[3].message.find("compaction.model_overrides") !=
          std::string::npos);
    CHECK(loaded.diagnostics[4].message.find("retry.provider") !=
          std::string::npos);
  }

  SUBCASE(
      "polymorphic union fields decode cleanly and invalid field types "
      "isolate with warnings") {
    WriteFile(config_dir + "/config.json", R"({
      "default_model": "gpt-5",
      "http_idle_timeout_ms": "disabled",
      "tui": {
        "quiet_startup": "header",
        "fullscreen_wheel_scroll_lines": 250,
        "terminal": {
          "hyperlinks": true,
          "images": false,
          "true_color": "auto"
        },
        "editor_padding_x": "not-a-number"
      }
    })");
    const auto loaded =
        pike::config::LoadSettings(project_dir, config_dir, false);
    CHECK(loaded.merged.default_model == std::optional<std::string>{"gpt-5"});
    CHECK(loaded.merged.tui.quiet_startup == "header");
    CHECK(loaded.merged.http_idle_timeout_ms ==
          std::optional<std::uint64_t>{0});
    CHECK(loaded.merged.tui.fullscreen_wheel_scroll_lines == "100");
    CHECK(loaded.merged.tui.terminal.hyperlinks ==
          std::optional<std::string>{"true"});
    CHECK(loaded.merged.tui.terminal.images ==
          std::optional<std::string>{"false"});
    CHECK(loaded.merged.tui.terminal.true_color ==
          std::optional<std::string>{"auto"});
    CHECK(loaded.merged.tui.editor_padding_x == 0);
    REQUIRE(loaded.diagnostics.size() == 1);
    CHECK(loaded.diagnostics[0].severity ==
          pike::config::DiagnosticSeverity::kWarning);
    CHECK(loaded.diagnostics[0].message.find("editor_padding_x") !=
          std::string::npos);
  }

  SUBCASE("malformed config.json emits diagnostic without failing") {
    WriteFile(config_dir + "/config.json", "{ broken json");
    const auto loaded =
        pike::config::LoadSettings(project_dir, config_dir, false);
    REQUIRE(loaded.diagnostics.size() == 1);
    CHECK(loaded.diagnostics[0].severity ==
          pike::config::DiagnosticSeverity::kError);
    CHECK(loaded.diagnostics[0].scope == "config");
  }
}

TEST_CASE(
    "Config UpdateUserSettings: creates, patches, and preserves untouched "
    "user and unknown keys in config.json") {
  TempDir tmp;
  const std::string config_dir = tmp.Path() + "/config";
  const std::string project_dir = tmp.Path() + "/project";

  // Empty config_dir is rejected with kInvalidArgument.
  const auto bad = pike::config::UpdateUserSettings("", {});
  CHECK_FALSE(bad.has_value());
  CHECK(bad.error().code == pike::ErrorCode::kInvalidArgument);

  WriteFile(config_dir + "/config.json", R"({
    "default_model": "claude-sonnet",
    "compaction": {"reserve_tokens": 12000},
    "custom_user_note": "keep-me"
  })");

  pike::config::UserSettingsPatch patch;
  patch.theme = "dark";
  patch.default_thinking = "high";
  patch.tui_mode = "regular";
  patch.hide_thinking_block = true;
  patch.steering_mode = pike::config::QueueDeliveryMode::kAll;
  patch.follow_up_mode = pike::config::QueueDeliveryMode::kAll;
  patch.auto_compaction_enabled = false;
  patch.auto_retry_enabled = false;
  patch.show_images = false;
  patch.clear_on_shrink = true;
  patch.show_hardware_cursor = true;
  patch.enabled_models = std::vector<std::string>{"anthropic/*", "openai/*"};

  const auto st = pike::config::UpdateUserSettings(config_dir, patch);
  REQUIRE(st.has_value());

  const auto loaded =
      pike::config::LoadSettings(project_dir, config_dir, false);
  CHECK(loaded.merged.default_model ==
        std::optional<std::string>{"claude-sonnet"});
  CHECK(loaded.merged.tui.theme == std::optional<std::string>{"dark"});
  CHECK(loaded.merged.default_thinking == std::optional<std::string>{"high"});
  CHECK(loaded.merged.tui.mode == "regular");
  CHECK(loaded.merged.tui.hide_thinking_block);
  CHECK(loaded.merged.steering_mode == pike::config::QueueDeliveryMode::kAll);
  CHECK(loaded.merged.follow_up_mode == pike::config::QueueDeliveryMode::kAll);
  CHECK_FALSE(loaded.merged.compaction.enabled);
  CHECK(loaded.merged.compaction.reserve_tokens == 12000);
  CHECK_FALSE(loaded.merged.retry.enabled);
  CHECK_FALSE(loaded.merged.tui.terminal.show_images);
  CHECK(loaded.merged.tui.terminal.clear_on_shrink);
  CHECK(loaded.merged.tui.show_hardware_cursor == std::optional<bool>{true});
  CHECK(loaded.merged.enabled_models ==
        std::vector<std::string>{"anthropic/*", "openai/*"});
  REQUIRE(loaded.diagnostics.size() == 1);
  CHECK(loaded.diagnostics[0].message.find("custom_user_note") !=
        std::string::npos);

  std::FILE* f = std::fopen((config_dir + "/config.json").c_str(), "rb");
  REQUIRE(f != nullptr);
  std::string raw(4096, '\0');
  const std::size_t n = std::fread(raw.data(), 1, raw.size(), f);
  REQUIRE(std::fclose(f) == 0);
  raw.resize(n);
  CHECK(raw.find("\"custom_user_note\"") != std::string::npos);
}

TEST_CASE(
    "Config Settings: parses providers.<name>.models Wire Struct and warns on "
    "unknown nested model keys") {
  TempDir tmp;
  const std::string config_dir = tmp.Path() + "/config";
  const std::string project_dir = tmp.Path() + "/project";

  SUBCASE(
      "parses declared models with full, omitted, and explicit-free pricing") {
    WriteFile(config_dir + "/config.json", R"({
      "providers": {
        "local_gw": {
          "protocol": "openai_chat_completions",
          "base_url": "http://127.0.0.1:4000/v1",
          "models": [
            {
              "id": "gw-pro",
              "name": "Gateway Pro",
              "context_window": 200000,
              "max_output_tokens": 16384,
              "input_modalities": ["text", "image"],
              "reasoning_levels": ["low", "medium", "high", "xhigh"],
              "pricing": {
                "input_per_million": 3.5,
                "output_per_million": 15.0,
                "cache_read_per_million": 0.3,
                "cache_write_per_million": 3.75,
                "cache_write_1h_per_million": 6.0
              }
            },
            {
              "id": "gw-unknown-price",
              "context_window": 128000
            },
            {
              "id": "gw-free",
              "name": "Gateway Free",
              "context_window": 65536,
              "max_output_tokens": 8192,
              "reasoning_levels": [],
              "pricing": {
                "input_per_million": 0.0,
                "output_per_million": 0.0
              }
            }
          ]
        }
      }
    })");

    const auto loaded =
        pike::config::LoadSettings(project_dir, config_dir, false);
    CHECK(loaded.diagnostics.empty());
    REQUIRE(loaded.merged.providers.count("local_gw") == 1);
    const auto& models = loaded.merged.providers.at("local_gw").models;
    REQUIRE(models.size() == 3);

    CHECK(models[0].id == "gw-pro");
    CHECK(models[0].name == "Gateway Pro");
    CHECK(models[0].context_window == 200000);
    CHECK(models[0].max_output_tokens == 16384);
    CHECK(models[0].input_modalities ==
          std::vector<std::string>{"text", "image"});
    REQUIRE(models[0].reasoning_levels.has_value());
    CHECK(*models[0].reasoning_levels ==
          std::vector<std::string>{"low", "medium", "high", "xhigh"});
    REQUIRE(models[0].pricing.has_value());
    CHECK(models[0].pricing->input_per_million == doctest::Approx(3.5));
    CHECK(models[0].pricing->output_per_million == doctest::Approx(15.0));
    CHECK(models[0].pricing->cache_read_per_million == doctest::Approx(0.3));
    CHECK(models[0].pricing->cache_write_per_million == doctest::Approx(3.75));
    REQUIRE(models[0].pricing->cache_write_1h_per_million.has_value());
    CHECK(*models[0].pricing->cache_write_1h_per_million ==
          doctest::Approx(6.0));

    CHECK(models[1].id == "gw-unknown-price");
    CHECK(models[1].name.empty());
    CHECK(models[1].context_window == 128000);
    CHECK(models[1].max_output_tokens == 0);
    CHECK(models[1].input_modalities.empty());
    // Absent in JSON -> std::nullopt (falls through to discovered/heuristic).
    CHECK_FALSE(models[1].reasoning_levels.has_value());
    CHECK_FALSE(models[1].pricing.has_value());

    CHECK(models[2].id == "gw-free");
    // Explicit `"reasoning_levels": []` -> engaged empty vector.
    REQUIRE(models[2].reasoning_levels.has_value());
    CHECK(models[2].reasoning_levels->empty());
    REQUIRE(models[2].pricing.has_value());
    CHECK(models[2].pricing->input_per_million == doctest::Approx(0.0));
    CHECK(models[2].pricing->output_per_million == doctest::Approx(0.0));
    CHECK_FALSE(models[2].pricing->cache_write_1h_per_million.has_value());
  }

  SUBCASE("emits warnings for unknown keys inside providers.<name>.models[]") {
    WriteFile(config_dir + "/config.json", R"({
      "providers": {
        "local_gw": {
          "protocol": "openai_chat_completions",
          "base_url": "http://127.0.0.1:4000/v1",
          "models": [
            {
              "id": "gw-pro",
              "contextWindow": 200000,
              "pricing": {
                "input_per_million": 1.0,
                "inputPerMillion": 2.0
              }
            }
          ]
        }
      }
    })");

    const auto loaded =
        pike::config::LoadSettings(project_dir, config_dir, false);
    REQUIRE(loaded.merged.providers.count("local_gw") == 1);
    REQUIRE(loaded.merged.providers.at("local_gw").models.size() == 1);
    CHECK(loaded.merged.providers.at("local_gw").models[0].id == "gw-pro");
    REQUIRE(loaded.diagnostics.size() == 2);
    CHECK(loaded.diagnostics[0].severity ==
          pike::config::DiagnosticSeverity::kWarning);
    CHECK(loaded.diagnostics[0].message.find(
              "providers.local_gw.models[0].contextWindow") !=
          std::string::npos);
    CHECK(loaded.diagnostics[1].severity ==
          pike::config::DiagnosticSeverity::kWarning);
    CHECK(loaded.diagnostics[1].message.find(
              "providers.local_gw.models[0].pricing.inputPerMillion") !=
          std::string::npos);
  }
}

TEST_CASE(
    "Config UpdateUserSettings: upserts and removes provider routes with "
    "declared models while preserving unrelated keys and writing no secrets") {
  TempDir tmp;
  const std::string config_dir = tmp.Path() + "/config";
  const std::string project_dir = tmp.Path() + "/project";

  WriteFile(config_dir + "/config.json", R"({
    "default_model": "keep_provider/m0",
    "custom_user_note": "keep-me",
    "providers": {
      "keep_provider": {
        "protocol": "anthropic_messages",
        "base_url": "http://127.0.0.1:8080"
      }
    }
  })");

  // 1. Add a new provider with declared models and pricing.
  pike::config::ProviderEndpointConfig gw_cfg{
      .protocol = "openai_chat_completions",
      .base_url = "http://127.0.0.1:4000/v1",
      .api_key_env = "LOCAL_GW_TOKEN",
      .extra_headers = {{"X-Gateway-Mode", "dev"}},
      .models =
          {
              pike::config::DeclaredModelConfig{
                  .id = "gw-pro",
                  .name = "Gateway Pro",
                  .context_window = 200000,
                  .max_output_tokens = 16384,
                  .input_modalities = {"text", "image"},
                  .reasoning_levels = std::vector<std::string>{"low", "medium",
                                                               "high", "xhigh"},
                  .pricing =
                      pike::config::DeclaredModelPricingConfig{
                          .input_per_million = 3.0,
                          .output_per_million = 15.0,
                          .cache_read_per_million = 0.3,
                          .cache_write_per_million = 3.75,
                          .cache_write_1h_per_million = 6.0,
                      },
              },
              pike::config::DeclaredModelConfig{
                  .id = "gw-bare",
                  .context_window = 64000,
              },
              pike::config::DeclaredModelConfig{
                  .id = "gw-no-reasoning",
                  .context_window = 64000,
                  .reasoning_levels = std::vector<std::string>{},
              },
          },
  };

  pike::config::UserSettingsPatch add_patch;
  add_patch.providers["local_gw"] = gw_cfg;
  REQUIRE(pike::config::UpdateUserSettings(config_dir, add_patch).has_value());

  const auto after_add =
      pike::config::LoadSettings(project_dir, config_dir, false);
  REQUIRE(after_add.merged.providers.count("keep_provider") == 1);
  REQUIRE(after_add.merged.providers.count("local_gw") == 1);
  CHECK(after_add.merged.providers.at("local_gw") == gw_cfg);
  // Only the unknown custom_user_note emits a warning; declared models are
  // clean.
  REQUIRE(after_add.diagnostics.size() == 1);
  CHECK(after_add.diagnostics[0].message.find("custom_user_note") !=
        std::string::npos);

  // Verify raw config.json preserves unrelated keys and contains no secret key
  // field.
  auto read_raw_config = [&]() {
    std::FILE* f = std::fopen((config_dir + "/config.json").c_str(), "rb");
    REQUIRE(f != nullptr);
    std::string raw(16384, '\0');
    const std::size_t n = std::fread(raw.data(), 1, raw.size(), f);
    REQUIRE(std::fclose(f) == 0);
    raw.resize(n);
    return raw;
  };
  const std::string raw_after_add = read_raw_config();
  CHECK(raw_after_add.find("\"custom_user_note\"") != std::string::npos);
  CHECK(raw_after_add.find("\"api_key_env\"") != std::string::npos);
  CHECK(raw_after_add.find("\"api_key\"") == std::string::npos);
  // Explicit empty `reasoning_levels: []` is serialized verbatim, while
  // omitted `reasoning_levels` (`std::nullopt`) round-trips as nullopt.
  CHECK(raw_after_add.find("\"reasoning_levels\": []") != std::string::npos);
  REQUIRE(after_add.merged.providers.at("local_gw").models.size() == 3);
  CHECK_FALSE(after_add.merged.providers.at("local_gw")
                  .models[1]
                  .reasoning_levels.has_value());
  REQUIRE(after_add.merged.providers.at("local_gw")
              .models[2]
              .reasoning_levels.has_value());
  CHECK(after_add.merged.providers.at("local_gw")
            .models[2]
            .reasoning_levels->empty());

  // 2. Update existing provider route (replaces fields cleanly).
  pike::config::ProviderEndpointConfig updated_gw{
      .protocol = "openai_responses",
      .base_url = "http://127.0.0.1:4001/v1",
      .models =
          {
              pike::config::DeclaredModelConfig{
                  .id = "gw-v2",
                  .context_window = 128000,
              },
          },
  };
  pike::config::UserSettingsPatch update_patch;
  update_patch.providers["local_gw"] = updated_gw;
  REQUIRE(
      pike::config::UpdateUserSettings(config_dir, update_patch).has_value());

  const auto after_update =
      pike::config::LoadSettings(project_dir, config_dir, false);
  REQUIRE(after_update.merged.providers.count("local_gw") == 1);
  CHECK(after_update.merged.providers.at("local_gw") == updated_gw);
  CHECK(after_update.merged.providers.count("keep_provider") == 1);

  // 3. Remove local_gw while keeping keep_provider.
  pike::config::UserSettingsPatch remove_one;
  remove_one.providers["local_gw"] = std::nullopt;
  REQUIRE(pike::config::UpdateUserSettings(config_dir, remove_one).has_value());

  const auto after_remove_one =
      pike::config::LoadSettings(project_dir, config_dir, false);
  CHECK(after_remove_one.merged.providers.count("local_gw") == 0);
  CHECK(after_remove_one.merged.providers.count("keep_provider") == 1);

  // 4. Remove last provider and clear default_model; unrelated keys survive.
  pike::config::UserSettingsPatch remove_last;
  remove_last.providers["keep_provider"] = std::nullopt;
  remove_last.clear_default_model = true;
  REQUIRE(
      pike::config::UpdateUserSettings(config_dir, remove_last).has_value());

  const auto after_remove_last =
      pike::config::LoadSettings(project_dir, config_dir, false);
  CHECK(after_remove_last.merged.providers.empty());
  CHECK_FALSE(after_remove_last.merged.default_model.has_value());
  const std::string raw_after_last = read_raw_config();
  CHECK(raw_after_last.find("\"providers\"") == std::string::npos);
  CHECK(raw_after_last.find("\"default_model\"") == std::string::npos);
  CHECK(raw_after_last.find("\"custom_user_note\"") != std::string::npos);
}

TEST_CASE(
    "Config ProjectTrust: trust.json, ancestor lookup, resource detection, and "
    "precedence") {
  TempDir tmp;
  ScopedEnv home_env{"HOME", tmp.Path() + "/home"};
  const std::string config_dir = tmp.Path() + "/config";
  const std::string parent = tmp.Path() + "/repos";
  const std::string proj = parent + "/app";
  const std::string sub = proj + "/src";
  std::error_code ec;
  fs::create_directories(fs::path{sub}, ec);
  REQUIRE(!ec);

  CHECK_FALSE(pike::config::HasTrustRequiringProjectResources(proj));
  {
    const auto res = pike::config::ResolveProjectTrust({
        .cwd = proj,
        .config_dir = config_dir,
        .default_project_trust = pike::config::DefaultProjectTrust::kAsk,
    });
    CHECK(res.trusted);
    CHECK_FALSE(res.has_trust_requiring_resources);
  }

  // $HOME/.agents/skills is a user resource, never triggers project trust.
  WriteFile(tmp.Path() + "/home/.agents/skills/user-skill/SKILL.md",
            "---\ndescription: user skill\n---\nbody\n");
  CHECK_FALSE(
      pike::config::HasTrustRequiringProjectResources(tmp.Path() + "/home"));

  // Adding .pike/config.json triggers trust gating.
  WriteFile(proj + "/.pike/config.json", R"({"default_model":"gpt-5"})");
  CHECK(pike::config::HasTrustRequiringProjectResources(proj));

  // Non-interactive ask -> untrusted by default.
  {
    const auto res = pike::config::ResolveProjectTrust({
        .cwd = proj,
        .config_dir = config_dir,
        .default_project_trust = pike::config::DefaultProjectTrust::kAsk,
        .has_ui = false,
    });
    CHECK_FALSE(res.trusted);
    CHECK(res.has_trust_requiring_resources);
  }

  // default_project_trust: "always" unlocks untrusted workspace.
  {
    const auto res = pike::config::ResolveProjectTrust({
        .cwd = proj,
        .config_dir = config_dir,
        .default_project_trust = pike::config::DefaultProjectTrust::kAlways,
    });
    CHECK(res.trusted);
  }

  // CLI --approve / --no-approve overrides everything.
  {
    const auto approve = pike::config::ResolveProjectTrust({
        .cwd = proj,
        .config_dir = config_dir,
        .trust_override = true,
        .default_project_trust = pike::config::DefaultProjectTrust::kNever,
    });
    CHECK(approve.trusted);

    const auto deny = pike::config::ResolveProjectTrust({
        .cwd = proj,
        .config_dir = config_dir,
        .trust_override = false,
        .default_project_trust = pike::config::DefaultProjectTrust::kAlways,
    });
    CHECK_FALSE(deny.trusted);
  }

  // Persisting trust on parent in trust.json applies to child directories.
  pike::config::ProjectTrustStore store{config_dir};
  REQUIRE(store.Set(parent, pike::config::TrustDecision::kTrusted).has_value());
  {
    const auto res = pike::config::ResolveProjectTrust({
        .cwd = proj,
        .config_dir = config_dir,
        .default_project_trust = pike::config::DefaultProjectTrust::kNever,
    });
    CHECK(res.trusted);
    CHECK(res.saved_decision == pike::config::TrustDecision::kTrusted);
  }

  // Explicit untrust on child overrides trusted parent.
  REQUIRE(store.Set(proj, pike::config::TrustDecision::kUntrusted).has_value());
  {
    const auto res = pike::config::ResolveProjectTrust({
        .cwd = proj,
        .config_dir = config_dir,
        .default_project_trust = pike::config::DefaultProjectTrust::kAlways,
    });
    CHECK_FALSE(res.trusted);
    CHECK(res.saved_decision == pike::config::TrustDecision::kUntrusted);
  }

  // Clearing child decision falls back to trusted parent.
  REQUIRE(store.Set(proj, pike::config::TrustDecision::kUndecided).has_value());
  {
    const auto res = pike::config::ResolveProjectTrust({
        .cwd = proj,
        .config_dir = config_dir,
    });
    CHECK(res.trusted);
  }
}

TEST_CASE(
    "Config ContextFiles & SystemPrompt: discovery precedence, trust gating, "
    "and section deltas") {
  TempDir tmp;
  const std::string config_dir = tmp.Path() + "/config";
  const std::string root_dir = tmp.Path() + "/ws";
  const std::string sub_dir = root_dir + "/pkg";

  WriteFile(config_dir + "/AGENTS.md", "global agents");
  WriteFile(root_dir + "/CLAUDE.md", "root claude");
  WriteFile(root_dir + "/AGENTS.md", "root agents");
  WriteFile(sub_dir + "/AGENTS.md", "sub agents");
  WriteFile(sub_dir + "/AGENTS.override.md", "sub override");

  const auto files = pike::config::DiscoverContextFiles(sub_dir, config_dir);
  REQUIRE(files.size() == 3);
  CHECK(files[0].path == config_dir + "/AGENTS.md");
  CHECK(files[0].content == "global agents");
  CHECK(files[1].path == root_dir + "/AGENTS.md");
  CHECK(files[1].content == "root agents");
  CHECK(files[2].path == sub_dir + "/AGENTS.override.md");
  CHECK(files[2].content == "sub override");

  WriteFile(config_dir + "/SYSTEM.md", "user system");
  WriteFile(sub_dir + "/.pike/SYSTEM.md", "project system");
  WriteFile(config_dir + "/APPEND_SYSTEM.md", "user append");
  WriteFile(sub_dir + "/.pike/APPEND_SYSTEM.md", "project append");

  CHECK(pike::config::DiscoverSystemPromptFile(sub_dir, config_dir, false) ==
        std::optional<std::string>{config_dir + "/SYSTEM.md"});
  CHECK(pike::config::DiscoverSystemPromptFile(sub_dir, config_dir, true) ==
        std::optional<std::string>{sub_dir + "/.pike/SYSTEM.md"});
  CHECK(pike::config::DiscoverAppendSystemPromptFile(sub_dir, config_dir,
                                                     false) ==
        std::optional<std::string>{config_dir + "/APPEND_SYSTEM.md"});
  CHECK(
      pike::config::DiscoverAppendSystemPromptFile(sub_dir, config_dir, true) ==
      std::optional<std::string>{sub_dir + "/.pike/APPEND_SYSTEM.md"});

  const auto sec1 = pike::config::BuildSystemPromptSections({
      .append_system_prompt = "extra v1",
      .cwd = sub_dir,
      .context_files = files,
  });
  const auto sec2 = pike::config::BuildSystemPromptSections({
      .append_system_prompt = "extra v2",
      .cwd = sub_dir,
      .context_files = files,
  });
  const auto deltas = pike::config::DiffSystemPromptSections(sec1, sec2);
  REQUIRE(deltas.size() == 1);
  CHECK(deltas[0].name == "addendum");
  REQUIRE(deltas[0].value.has_value());
  CHECK(deltas[0].value->find("extra v2") != std::string::npos);
}

TEST_CASE(
    "Config Skills: discovery, trust gating, XML prompt formatting, and "
    "/skill: expansion") {
  TempDir tmp;
  ScopedEnv home_env{"HOME", tmp.Path() + "/home"};
  const std::string config_dir = tmp.Path() + "/config";
  const std::string repo = tmp.Path() + "/repo";
  const std::string cwd = repo + "/sub";
  std::error_code ec;
  fs::create_directories(fs::path{repo + "/.git"}, ec);
  fs::create_directories(fs::path{cwd}, ec);

  WriteFile(config_dir + "/skills/user-tool/SKILL.md",
            "---\nname: user-tool\ndescription: User skill desc\n---\n# "
            "User\nDo user stuff.");
  WriteFile(cwd + "/.pike/skills/proj-tool/SKILL.md",
            "---\nname: proj-tool\ndescription: Project skill desc\n---\n# "
            "Project\nDo project stuff.");
  WriteFile(repo + "/.agents/skills/shared-agent/SKILL.md",
            "---\nname: shared-agent\ndescription: Ancestor agents "
            "skill\n---\n# Shared\nDo shared stuff.");
  WriteFile(config_dir + "/skills/hidden-skill/SKILL.md",
            "---\nname: hidden-skill\ndescription: Manual "
            "only\ndisable-model-invocation: true\n---\nManual body.");

  SUBCASE("untrusted excludes .pike/skills and ancestor .agents/skills") {
    const auto res = pike::config::LoadSkills({
        .cwd = cwd,
        .config_dir = config_dir,
        .project_trusted = false,
        .include_defaults = true,
    });
    REQUIRE(res.skills.size() == 2);
    CHECK(res.skills[0].name == "hidden-skill");
    CHECK(res.skills[1].name == "user-tool");

    const std::string xml = pike::config::FormatSkillsForPrompt(res.skills);
    CHECK(xml.find("<name>user-tool</name>") != std::string::npos);
    CHECK(xml.find("hidden-skill") == std::string::npos);
  }

  SUBCASE("trusted includes .pike/skills and ancestor .agents/skills") {
    const auto res = pike::config::LoadSkills({
        .cwd = cwd,
        .config_dir = config_dir,
        .project_trusted = true,
        .include_defaults = true,
    });
    REQUIRE(res.skills.size() == 4);
    CHECK(res.skills[0].name == "proj-tool");
    CHECK(res.skills[1].name == "shared-agent");

    const std::string expanded = pike::config::ExpandSkillCommand(
        "/skill:proj-tool fix tests", res.skills);
    CHECK(expanded.find("<skill name=\"proj-tool\"") != std::string::npos);
    CHECK(expanded.find("Do project stuff.") != std::string::npos);
    CHECK(expanded.find("fix tests") != std::string::npos);
    CHECK(expanded.find("description:") == std::string::npos);
  }

  SUBCASE("--no-skills still loads explicit --skill paths") {
    const auto res = pike::config::LoadSkills({
        .cwd = cwd,
        .config_dir = config_dir,
        .project_trusted = true,
        .include_defaults = false,
        .explicit_skill_paths = {cwd + "/.pike/skills/proj-tool"},
    });
    REQUIRE(res.skills.size() == 1);
    CHECK(res.skills[0].name == "proj-tool");
  }
}

TEST_CASE(
    "Config PromptTemplates: discovery, argument parsing, and non-recursive "
    "substitution") {
  TempDir tmp;
  const std::string config_dir = tmp.Path() + "/config";
  const std::string cwd = tmp.Path() + "/proj";

  WriteFile(
      config_dir + "/prompts/review.md",
      "---\ndescription: Review code\nargument-hint: <file> [focus]\n---\n"
      "Review $1 focusing on ${2:-correctness}. All: $ARGUMENTS. Rest: ${@:2}. "
      "Slice: ${@:1:2}.");
  WriteFile(cwd + "/.pike/prompts/deploy.md", "Deploy ${1:-staging} with $@");

  const auto untrusted = pike::config::LoadPromptTemplates({
      .cwd = cwd,
      .config_dir = config_dir,
      .project_trusted = false,
      .include_defaults = true,
  });
  REQUIRE(untrusted.templates.size() == 1);
  CHECK(untrusted.templates[0].name == "review");
  CHECK(untrusted.templates[0].description == "Review code");
  CHECK(untrusted.templates[0].argument_hint ==
        std::optional<std::string>{"<file> [focus]"});

  const auto trusted = pike::config::LoadPromptTemplates({
      .cwd = cwd,
      .config_dir = config_dir,
      .project_trusted = true,
      .include_defaults = true,
  });
  REQUIRE(trusted.templates.size() == 2);

  CHECK(pike::config::ExpandPromptTemplate("/review main.cpp",
                                           trusted.templates) ==
        "Review main.cpp focusing on correctness. All: main.cpp. Rest: . "
        "Slice: main.cpp.");
  CHECK(pike::config::ExpandPromptTemplate(
            R"(/review "src/a b.cpp" security perf)", trusted.templates) ==
        "Review src/a b.cpp focusing on security. All: src/a b.cpp security "
        "perf. Rest: security perf. Slice: src/a b.cpp security.");
  CHECK(pike::config::ExpandPromptTemplate(R"(/review "$2" second)",
                                           trusted.templates) ==
        "Review $2 focusing on second. All: $2 second. Rest: second. Slice: $2 "
        "second.");
}

TEST_CASE(
    "Config ResourceLoader: untrusted gating, always-on Context Files, and "
    "atomic Reload") {
  TempDir tmp;
  ScopedEnv home_env{"HOME", tmp.Path() + "/home"};
  const std::string config_dir = tmp.Path() + "/config";
  const std::string cwd = tmp.Path() + "/workspace";

  WriteFile(cwd + "/AGENTS.md", "workspace context v1");
  WriteFile(cwd + "/.pike/config.json", R"({"default_model":"project-model"})");
  WriteFile(cwd + "/.pike/SYSTEM.md", "project system");
  WriteFile(cwd + "/.pike/APPEND_SYSTEM.md", "project append");
  WriteFile(cwd + "/.pike/skills/p-skill/SKILL.md",
            "---\ndescription: project skill\n---\nbody");
  WriteFile(cwd + "/.pike/prompts/p-prompt.md", "project prompt $1");
  WriteFile(cwd + "/.pike/themes/p-theme.json", R"({"name":"proj-dark"})");
  WriteFile(cwd + "/.agents/skills/a-skill/SKILL.md",
            "---\ndescription: agents skill\n---\nbody");
  WriteFile(config_dir + "/keybindings.json", R"({"app.interrupt":"escape"})");

  pike::config::ResourceLoader loader({
      .cwd = cwd,
      .config_dir = config_dir,
  });

  auto snap1 = loader.Reload();
  REQUIRE(snap1.has_value());
  CHECK_FALSE(snap1->trust.trusted);
  REQUIRE(snap1->context_files.size() == 1);
  CHECK(snap1->context_files[0].content == "workspace context v1");
  CHECK_FALSE(snap1->settings.merged.default_model.has_value());
  CHECK_FALSE(snap1->system_prompt.has_value());
  CHECK(snap1->append_system_prompt.empty());
  CHECK(snap1->skills.empty());
  CHECK(snap1->prompt_templates.empty());
  CHECK(snap1->themes.empty());
  CHECK(snap1->keybindings.exists);

  pike::config::ProjectTrustStore store{config_dir};
  REQUIRE(store.Set(cwd, pike::config::TrustDecision::kTrusted).has_value());
  WriteFile(cwd + "/AGENTS.md", "workspace context v2");

  auto snap2 = loader.Reload();
  REQUIRE(snap2.has_value());
  CHECK(snap2->trust.trusted);
  REQUIRE(snap2->context_files.size() == 1);
  CHECK(snap2->context_files[0].content == "workspace context v2");
  CHECK(snap2->settings.merged.default_model ==
        std::optional<std::string>{"project-model"});
  CHECK(snap2->system_prompt == std::optional<std::string>{"project system"});
  REQUIRE(snap2->append_system_prompt.size() == 1);
  CHECK(snap2->append_system_prompt[0] == "project append");
  CHECK(snap2->skills.size() == 2);
  CHECK(snap2->prompt_templates.size() == 1);
  CHECK(snap2->themes.size() == 1);

  pike::config::ResourceLoader no_ctx_loader({
      .cwd = cwd,
      .config_dir = config_dir,
      .no_context_files = true,
  });
  auto snap3 = no_ctx_loader.Reload();
  REQUIRE(snap3.has_value());
  CHECK(snap3->context_files.empty());
}

TEST_CASE(
    "Config ResourceLoader: merges user and project config.json resource "
    "path arrays relative to each config base") {
  TempDir tmp;
  ScopedEnv home_env{"HOME", tmp.Path() + "/home"};
  const std::string config_dir = tmp.Path() + "/config";
  const std::string cwd = tmp.Path() + "/workspace";

  WriteFile(config_dir + "/extra-skills/u-extra/SKILL.md",
            "---\ndescription: user extra skill\n---\nbody");
  WriteFile(config_dir + "/extra-prompts/u-extra.md", "user extra prompt");
  WriteFile(
      config_dir + "/config.json",
      R"({"skill_dirs":["extra-skills"],"prompt_dirs":["extra-prompts"]})");

  WriteFile(cwd + "/.pike/extra-skills/p-extra/SKILL.md",
            "---\ndescription: project extra skill\n---\nbody");
  WriteFile(cwd + "/.pike/extra-prompts/p-extra.md", "project extra prompt");
  WriteFile(
      cwd + "/.pike/config.json",
      R"({"skill_dirs":["extra-skills"],"prompt_dirs":["extra-prompts"]})");

  pike::config::ResourceLoader loader({
      .cwd = cwd,
      .config_dir = config_dir,
      .project_trust_override = true,
  });
  auto snap = loader.Reload();
  REQUIRE(snap.has_value());

  bool has_user_skill = false;
  bool has_proj_skill = false;
  for (const auto& s : snap->skills) {
    if (s.name == "u-extra") has_user_skill = true;
    if (s.name == "p-extra") has_proj_skill = true;
  }
  CHECK(has_user_skill);
  CHECK(has_proj_skill);

  bool has_user_prompt = false;
  bool has_proj_prompt = false;
  for (const auto& p : snap->prompt_templates) {
    if (p.name == "u-extra") has_user_prompt = true;
    if (p.name == "p-extra") has_proj_prompt = true;
  }
  CHECK(has_user_prompt);
  CHECK(has_proj_prompt);
}

TEST_CASE("Config ProjectTrust: lock contention preserves kIoError") {
  TempDir tmp;
  const std::string config_dir = tmp.Path() + "/config";
  std::error_code ec;
  std::filesystem::create_directories(config_dir, ec);
  REQUIRE(!ec);

  auto held = pike::AdvisoryFileLock::Acquire(config_dir + "/trust.json.lock",
                                              {.exclusive = true});
  REQUIRE(held.has_value());

  pike::config::ProjectTrustStore store{config_dir};
  const auto res =
      store.Set(tmp.Path() + "/repo", pike::config::TrustDecision::kTrusted);
  REQUIRE(!res.has_value());
  CHECK(res.error().code == pike::ErrorCode::kIoError);
}
