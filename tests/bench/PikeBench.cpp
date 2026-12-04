#include "pike/ai/ModelRuntime.hpp"
#include "pike/config/Settings.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/SseParser.hpp"
#include "pike/support/UniqueFd.hpp"
#include "pike/tools/ToolPipeline.hpp"
#include "pike/tui/TuiApp.hpp"
#include "pike/tui/TuiSession.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

class TempDir {
 public:
  explicit TempDir(std::string_view prefix = "pike-bench-") {
    std::error_code ec;
    const auto base = std::filesystem::temp_directory_path(ec);
    const std::string dir_base =
        (!ec && !base.empty()) ? base.string() : std::string{"/tmp"};
    std::string tmpl = dir_base + "/" + std::string{prefix} + "XXXXXX";
    if (char* created = ::mkdtemp(tmpl.data()); created != nullptr) {
      path_ = created;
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

  [[nodiscard]] const std::string& Path() const noexcept { return path_; }
  [[nodiscard]] bool Valid() const noexcept { return !path_.empty(); }

 private:
  std::string path_{};
};

class ScopedEnv {
 public:
  ScopedEnv(std::string key, std::optional<std::string_view> value)
      : key_(std::move(key)) {
    if (const char* existing = std::getenv(key_.c_str()); existing != nullptr) {
      previous_ = existing;
    }
    if (value.has_value()) {
      const std::string v{*value};
      ::setenv(key_.c_str(), v.c_str(), 1);
    } else {
      ::unsetenv(key_.c_str());
    }
  }

  ~ScopedEnv() {
    if (previous_.has_value()) {
      ::setenv(key_.c_str(), previous_->c_str(), 1);
    } else {
      ::unsetenv(key_.c_str());
    }
  }

  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;

 private:
  std::string key_;
  std::optional<std::string> previous_{};
};

struct BenchResult {
  std::string name{};
  std::string unit{};  // "us/op" or "ms/op"
  std::size_t warmup{0};
  std::size_t iterations{0};
  double median_us{0.0};
  double mean_us{0.0};
  double min_us{0.0};
  double max_us{0.0};
  double throughput_mib_s{0.0};
  std::size_t payload_bytes{0};
  std::uint64_t sink{0};
};

BenchResult SummarizeSamples(std::string name, std::string unit,
                             std::size_t warmup, std::vector<double> samples_us,
                             std::uint64_t sink,
                             std::size_t payload_bytes = 0) {
  std::sort(samples_us.begin(), samples_us.end());
  const std::size_t n = samples_us.size();
  const double median =
      (n == 0)
          ? 0.0
          : ((n % 2 == 1) ? samples_us[n / 2]
                          : 0.5 * (samples_us[n / 2 - 1] + samples_us[n / 2]));
  const double total =
      std::accumulate(samples_us.begin(), samples_us.end(), 0.0);
  const double mean = (n == 0) ? 0.0 : (total / static_cast<double>(n));
  const double min_v = (n == 0) ? 0.0 : samples_us.front();
  const double max_v = (n == 0) ? 0.0 : samples_us.back();

  double mib_s = 0.0;
  if (payload_bytes > 0 && median > 0.0) {
    const double seconds = median / 1'000'000.0;
    const double mib = static_cast<double>(payload_bytes) / (1024.0 * 1024.0);
    mib_s = mib / seconds;
  }

  return BenchResult{
      .name = std::move(name),
      .unit = std::move(unit),
      .warmup = warmup,
      .iterations = n,
      .median_us = median,
      .mean_us = mean,
      .min_us = min_v,
      .max_us = max_v,
      .throughput_mib_s = mib_s,
      .payload_bytes = payload_bytes,
      .sink = sink,
  };
}

pike::Status WriteTextFile(const std::string& path, std::string_view content) {
  pike::AtomicWriteOptions opts;
  opts.create_parent_dirs = true;
  opts.fsync = false;
  return pike::WriteFileAtomically(path, content, opts);
}

// 1. JSON parse + write hot path (RFC-8259 DOM parse + compact serialize).
pike::Result<BenchResult> BenchJsonParseWrite(bool quick) {
  constexpr std::string_view kPayload = R"({
  "type": "message_end",
  "session_id": "sess_0195f2b4c7a07f119d2b",
  "revision": 42,
  "message": {
    "role": "assistant",
    "model": "anthropic/claude-sonnet-4",
    "stop_reason": "tool_use",
    "usage": {
      "input": 14820,
      "output": 412,
      "cacheRead": 12000,
      "cacheWrite": 1024,
      "totalTokens": 28256,
      "cost": {"total": 0.01842}
    },
    "content": [
      {"type": "thinking", "thinking": "Inspecting workspace configuration, checking tool schemas, and verifying read projection offsets before applying targeted edits."},
      {"type": "text", "text": "Checking files in src/session/ and include/pike/session/ with escaped \"quotes\", tabs\tand newlines\nfor RFC-8259 coverage."},
      {"type": "toolCall", "id": "call_01", "name": "read", "arguments": {"path": "include/pike/session/SessionCoordinator.hpp", "offset": 1, "limit": 200}},
      {"type": "toolCall", "id": "call_02", "name": "bash", "arguments": {"command": "cmake --build build/dev --target pike_tests", "timeout": 30000}}
    ]
  },
  "tags": ["refactor", "benchmark", "offline", "wire-struct"],
  "settled": false
})";

  const std::size_t warmup = quick ? 20 : 200;
  const std::size_t batch = quick ? 20 : 100;
  const std::size_t batches = quick ? 25 : 200;
  std::uint64_t sink = 0;

  for (std::size_t i = 0; i < warmup; ++i) {
    PIKE_ASSIGN_OR_RETURN(auto val, pike::json::Parse(kPayload));
    const std::string out = pike::json::Write(val);
    sink += out.size();
  }

  std::vector<double> samples_us;
  samples_us.reserve(batches);
  for (std::size_t b = 0; b < batches; ++b) {
    const auto t0 = Clock::now();
    for (std::size_t i = 0; i < batch; ++i) {
      PIKE_ASSIGN_OR_RETURN(auto val, pike::json::Parse(kPayload));
      const std::string out = pike::json::Write(val);
      sink += out.size();
    }
    const auto t1 = Clock::now();
    const double us =
        std::chrono::duration<double, std::micro>(t1 - t0).count() /
        static_cast<double>(batch);
    samples_us.push_back(us);
  }

  return SummarizeSamples("json_parse_write", "us/op", warmup,
                          std::move(samples_us), sink, kPayload.size());
}

// 2. Settings load hot path (user + trusted project config.json merge).
pike::Result<BenchResult> BenchSettingsLoad(bool quick) {
  TempDir workspace("pike-bench-settings-ws-");
  TempDir config_dir("pike-bench-settings-cfg-");
  if (!workspace.Valid() || !config_dir.Valid()) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "failed to create temp dirs for settings benchmark");
  }

  constexpr std::string_view kUserConfig = R"({
  "default_model": "anthropic/claude-sonnet-4",
  "default_thinking": "medium",
  "default_tools": ["read", "edit", "write", "bash", "grep", "find"],
  "enabled_models": ["anthropic/*", "openai/gpt-5*"],
  "default_project_trust": "ask",
  "steering_mode": "one_at_a_time",
  "follow_up_mode": "all",
  "http_idle_timeout_ms": 45000,
  "compaction": {
    "enabled": true,
    "reserve_tokens": 16384,
    "keep_recent_tokens": 20000,
    "model_overrides": {
      "anthropic/claude-sonnet-4": {"reserve_tokens": 24000, "keep_recent_tokens": 28000}
    }
  },
  "retry": {
    "enabled": true,
    "max_retries": 4,
    "base_delay_ms": 1500,
    "max_agent_delay_ms": 45000
  },
  "providers": {
    "local_gateway": {
      "protocol": "openai_chat_completions",
      "base_url": "http://127.0.0.1:8080/v1",
      "api_key_env": "LOCAL_GATEWAY_KEY",
      "prompt_cache_scope": "prefix",
      "extra_headers": {"X-Workspace": "pike-bench"},
      "models": [
        {
          "id": "bench-large",
          "name": "Bench Large",
          "context_window": 200000,
          "max_output_tokens": 16384,
          "input_modalities": ["text", "image"],
          "reasoning_levels": ["low", "medium", "high"],
          "pricing": {
            "input_per_million": 3.0,
            "output_per_million": 15.0,
            "cache_read_per_million": 0.3,
            "cache_write_per_million": 3.75
          }
        }
      ]
    }
  },
  "tui": {
    "theme": "tokyo-night",
    "mode": "fullscreen",
    "quiet_startup": "header",
    "hide_thinking_block": false,
    "show_cache_miss_notices": true,
    "enable_skill_commands": true,
    "double_escape_action": "tree",
    "editor_padding_x": 1,
    "output_pad": 1,
    "terminal": {"show_images": true, "image_width_cells": 60, "hyperlinks": "auto"},
    "markdown": {"code_block_indent": "  ", "mermaid": "streaming"}
  }
})";

  constexpr std::string_view kProjectConfig = R"({
  "default_tools": ["+codemode", "-write"],
  "compaction": {"keep_recent_tokens": 24000},
  "tui": {"theme": "catppuccin-mocha", "output_pad": 2}
})";

  PIKE_TRY(WriteTextFile(config_dir.Path() + "/config.json", kUserConfig));
  PIKE_TRY(
      WriteTextFile(workspace.Path() + "/.pike/config.json", kProjectConfig));

  const std::size_t warmup = quick ? 10 : 50;
  const std::size_t batch = quick ? 5 : 20;
  const std::size_t batches = quick ? 10 : 100;
  std::uint64_t sink = 0;

  for (std::size_t i = 0; i < warmup; ++i) {
    const auto loaded = pike::config::LoadSettings(
        workspace.Path(), config_dir.Path(), /*project_trusted=*/true);
    if (!loaded.project_loaded) {
      return pike::Fail(pike::ErrorCode::kInternal,
                        "settings benchmark failed to load project config");
    }
    sink += loaded.merged.providers.size() +
            loaded.merged.compaction.keep_recent_tokens;
  }

  std::vector<double> samples_us;
  samples_us.reserve(batches);
  for (std::size_t b = 0; b < batches; ++b) {
    const auto t0 = Clock::now();
    for (std::size_t i = 0; i < batch; ++i) {
      const auto loaded = pike::config::LoadSettings(
          workspace.Path(), config_dir.Path(), /*project_trusted=*/true);
      sink += loaded.merged.providers.size() +
              loaded.merged.compaction.keep_recent_tokens +
              loaded.merged.tui.output_pad;
    }
    const auto t1 = Clock::now();
    const double us =
        std::chrono::duration<double, std::micro>(t1 - t0).count() /
        static_cast<double>(batch);
    samples_us.push_back(us);
  }

  return SummarizeSamples("settings_load", "us/op", warmup,
                          std::move(samples_us), sink,
                          kUserConfig.size() + kProjectConfig.size());
}

// 3. 8 KiB SSE stream parsing hot path (chunked Feed + Complete).
pike::Result<BenchResult> BenchSseParse8K(bool quick) {
  std::string stream;
  stream.reserve(9000);
  int seq = 0;
  while (stream.size() < 8060) {
    stream += "event: message_delta\r\n";
    stream += "data: {\"index\":0,\"seq\":" + std::to_string(seq++) +
              ",\"delta\":{\"type\":\"text_delta\",\"text\":\"Streaming token "
              "chunk with unicode \\u2014 and structured metadata.\"}}\r\n\r\n";
  }
  stream += "data: [DONE]\n\n";

  const std::size_t warmup = quick ? 20 : 100;
  const std::size_t batch = quick ? 10 : 50;
  const std::size_t batches = quick ? 20 : 100;
  constexpr std::size_t kChunkBytes = 256;
  std::uint64_t sink = 0;

  auto parse_once = [&](std::uint64_t& out_sink) -> pike::Status {
    std::size_t events = 0;
    pike::SseParser parser([&](const pike::SseParser::Event& ev) {
      ++events;
      out_sink += ev.name.size() + ev.data.size();
    });
    for (std::size_t pos = 0; pos < stream.size(); pos += kChunkBytes) {
      const std::size_t len = std::min(kChunkBytes, stream.size() - pos);
      if (!parser.Feed(std::string_view{stream}.substr(pos, len))) {
        return parser.status();
      }
    }
    if (!parser.Complete()) {
      return parser.status();
    }
    if (events == 0) {
      return pike::Fail(pike::ErrorCode::kProtocolError,
                        "SSE parser emitted zero events");
    }
    return pike::Ok();
  };

  for (std::size_t i = 0; i < warmup; ++i) {
    PIKE_TRY(parse_once(sink));
  }

  std::vector<double> samples_us;
  samples_us.reserve(batches);
  for (std::size_t b = 0; b < batches; ++b) {
    const auto t0 = Clock::now();
    for (std::size_t i = 0; i < batch; ++i) {
      PIKE_TRY(parse_once(sink));
    }
    const auto t1 = Clock::now();
    const double us =
        std::chrono::duration<double, std::micro>(t1 - t0).count() /
        static_cast<double>(batch);
    samples_us.push_back(us);
  }

  return SummarizeSamples("sse_parse_8k", "us/op", warmup,
                          std::move(samples_us), sink, stream.size());
}

pike::Status SubmitPromptAndWait(pike::EventLoop& loop,
                                 pike::session::SessionCoordinator& coordinator,
                                 std::string prompt) {
  const pike::OpId done_op = loop.CreateOp();
  std::optional<pike::session::RunFinished> finished{};
  [[maybe_unused]] auto sub = coordinator.Subscribe(
      [&loop, done_op, &finished](const pike::session::ReadModelEvent& ev) {
        const auto* patch = std::get_if<pike::session::ReadModelPatch>(&ev);
        if (patch == nullptr) {
          return;
        }
        if (const auto* rf =
                std::get_if<pike::session::RunFinished>(&patch->payload)) {
          finished = *rf;
          loop.Complete(done_op);
        }
      });

  const pike::Status admitted = coordinator.Submit(
      pike::session::SessionCommand{pike::session::SubmitPrompt{
          .prompt = std::move(prompt),
      }});
  if (!admitted.has_value()) {
    loop.Complete(done_op);
    return admitted;
  }
  if (!finished.has_value()) {
    PIKE_TRY(loop.RunUntil(done_op,
                           pike::EventLoop::Now() + std::chrono::seconds{30}));
  }
  if (!finished.has_value() ||
      finished->outcome != pike::session::RunOutcome::kCompleted) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "benchmark prompt run did not complete cleanly");
  }
  return pike::Ok();
}

// 4. 15-turn JSONL Session Store persistence + reopen roundtrip.
pike::Result<BenchResult> BenchJsonlSessionRoundtrip(bool quick) {
  constexpr std::size_t kTurns = 15;
  TempDir workspace("pike-bench-sess-ws-");
  TempDir session_root("pike-bench-sess-dir-");
  if (!workspace.Valid() || !session_root.Valid()) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "failed to create temp dirs for session benchmark");
  }

  pike::EventLoop loop;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  std::vector<std::string> prompts;
  prompts.reserve(kTurns);
  std::vector<pike::ai::MockTurn> base_turns;
  base_turns.reserve(kTurns);
  for (std::size_t t = 0; t < kTurns; ++t) {
    prompts.push_back(
        "Turn " + std::to_string(t + 1) +
        ": summarize session state and verify persisted conversation history.");
    base_turns.push_back(pike::ai::MockTurn::Text(
        "Assistant response for turn " + std::to_string(t + 1) +
        " confirming append-only JSONL commit, branch cursor stability, and "
        "deterministic replay across reopen."));
  }

  const std::size_t warmup = quick ? 1 : 2;
  const std::size_t iterations = quick ? 3 : 15;
  std::uint64_t sink = 0;
  std::size_t last_file_bytes = 0;

  auto run_once = [&](std::size_t run_idx, double& out_us) -> pike::Status {
    const std::string iter_dir =
        session_root.Path() + "/run-" + std::to_string(run_idx);
    PIKE_TRY(pike::MakeDirectories(iter_dir));

    const auto t0 = Clock::now();
    std::string locator;
    {
      auto models = pike::ai::ModelRuntime::CreateMock(
          pike::ai::MockScript{.turns = base_turns});
      auto spec = pike::session::SessionOpenSpec::New("bench-15", iter_dir);
      spec.cwd = workspace.Path();
      PIKE_ASSIGN_OR_RETURN(auto coord,
                            pike::session::SessionCoordinator::Open(
                                loop, models, pipeline, {.model = "mock-model"},
                                std::move(spec)));
      for (std::size_t t = 0; t < kTurns; ++t) {
        PIKE_TRY(SubmitPromptAndWait(loop, *coord, prompts[t]));
      }
      locator = coord->Snapshot().session_locator;
      sink += coord->Snapshot().records.size();
    }

    {
      auto models = pike::ai::ModelRuntime::CreateMock(pike::ai::MockScript{});
      auto spec = pike::session::SessionOpenSpec::Open(locator, iter_dir);
      spec.cwd = workspace.Path();
      PIKE_ASSIGN_OR_RETURN(auto reopened,
                            pike::session::SessionCoordinator::Open(
                                loop, models, pipeline, {.model = "mock-model"},
                                std::move(spec)));
      if (reopened->Snapshot().records.size() < kTurns * 2) {
        return pike::Fail(pike::ErrorCode::kInternal,
                          "reopened session lost persisted turns");
      }
      sink += reopened->Snapshot().records.size();
    }
    const auto t1 = Clock::now();
    out_us = std::chrono::duration<double, std::micro>(t1 - t0).count();

    std::error_code ec;
    const auto sz = std::filesystem::file_size(locator, ec);
    if (!ec) {
      last_file_bytes = static_cast<std::size_t>(sz);
    }
    std::filesystem::remove_all(iter_dir, ec);
    return pike::Ok();
  };

  for (std::size_t i = 0; i < warmup; ++i) {
    double ignored = 0.0;
    PIKE_TRY(run_once(i, ignored));
  }

  std::vector<double> samples_us;
  samples_us.reserve(iterations);
  for (std::size_t i = 0; i < iterations; ++i) {
    double us = 0.0;
    PIKE_TRY(run_once(warmup + i, us));
    samples_us.push_back(us);
  }

  return SummarizeSamples("jsonl_session_roundtrip_15_turns", "ms/op", warmup,
                          std::move(samples_us), sink, last_file_bytes);
}

// 5. 1.5 MiB Bash Output Spill throughput via public ToolPipeline seam.
pike::Result<BenchResult> BenchBashOutputSpill(bool quick) {
  constexpr std::size_t kTargetBytes =
      std::size_t{3} * 512U * 1024U;  // 1.5 MiB
  TempDir workspace("pike-bench-bash-ws-");
  TempDir artifacts("pike-bench-bash-art-");
  if (!workspace.Valid() || !artifacts.Valid()) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "failed to create temp dirs for bash spill benchmark");
  }

  // Deterministic 64-byte lines (24,576 lines == exact 1,572,864 bytes).
  constexpr std::string_view kLine =
      "pike-bash-spill-benchmark-line-0123456789abcdef0123456789abcde\n";
  std::string payload;
  payload.reserve(kTargetBytes);
  while (payload.size() + kLine.size() <= kTargetBytes) {
    payload.append(kLine);
  }
  const std::string fixture_path = workspace.Path() + "/payload_1_5m.txt";
  PIKE_TRY(WriteTextFile(fixture_path, payload));

  pike::EventLoop loop;
  pike::tools::ToolPipeline::Config cfg;
  cfg.workspace_root = workspace.Path();
  cfg.artifacts_dir = artifacts.Path();
  pike::tools::ToolPipeline pipeline{loop, std::move(cfg)};

  pike::json::Writer args_writer;
  args_writer.BeginObject();
  args_writer.Field("command", "cat '" + fixture_path + "'");
  args_writer.EndObject();
  const std::string bash_args = args_writer.Finish();

  const std::size_t warmup = quick ? 1 : 2;
  const std::size_t iterations = quick ? 3 : 10;
  std::uint64_t sink = 0;

  auto run_once = [&](std::size_t idx, double& out_us) -> pike::Status {
    const std::vector<pike::tools::ToolCallRequest> calls = {{
        .id = "spill_" + std::to_string(idx),
        .name = "bash",
        .arguments = bash_args,
    }};
    std::vector<pike::tools::ToolOutcome> outcomes;

    const auto t0 = Clock::now();
    const pike::OpId op = pipeline.StartBatch(
        calls, [&](std::vector<pike::tools::ToolOutcome> result) {
          outcomes = std::move(result);
        });
    PIKE_TRY(
        loop.RunUntil(op, pike::EventLoop::Now() + std::chrono::seconds{30}));
    const auto t1 = Clock::now();
    out_us = std::chrono::duration<double, std::micro>(t1 - t0).count();

    if (outcomes.size() != 1 || !outcomes[0].success ||
        !outcomes[0].spilled_output_path.has_value() ||
        outcomes[0].raw_byte_size < payload.size()) {
      return pike::Fail(pike::ErrorCode::kInternal,
                        "bash output spill benchmark failed invariant check");
    }
    sink += outcomes[0].raw_byte_size + outcomes[0].content.size();

    std::error_code ec;
    std::filesystem::remove(*outcomes[0].spilled_output_path, ec);
    return pike::Ok();
  };

  for (std::size_t i = 0; i < warmup; ++i) {
    double ignored = 0.0;
    PIKE_TRY(run_once(i, ignored));
  }

  std::vector<double> samples_us;
  samples_us.reserve(iterations);
  for (std::size_t i = 0; i < iterations; ++i) {
    double us = 0.0;
    PIKE_TRY(run_once(warmup + i, us));
    samples_us.push_back(us);
  }

  return SummarizeSamples("bash_output_spill_1_5m", "ms/op", warmup,
                          std::move(samples_us), sink, payload.size());
}

class CountingTerminalPort final : public pike::tui::TerminalPort {
 public:
  CountingTerminalPort(int cols, int rows) : cols_(cols), rows_(rows) {}

  void SetSize(int cols, int rows) noexcept {
    cols_ = cols;
    rows_ = rows;
  }

  void WriteOutput(std::string_view bytes) override {
    output_bytes_ += bytes.size();
    ++write_count_;
  }

  [[nodiscard]] std::optional<pike::tui::TerminalSize> QuerySize()
      const override {
    return pike::tui::TerminalSize{.columns = cols_, .rows = rows_};
  }

  pike::Result<std::string> EditExternally(
      std::string_view /*editor_cmd*/, std::string_view initial_text) override {
    return std::string{initial_text};
  }

  void SetKeepAwake(bool /*active*/) override {}
  void NotifyTurnComplete() override {}
  void SuspendProcess() override {}
  void RequestExit(int code) override { exit_code_ = code; }

  [[nodiscard]] std::uint64_t OutputBytes() const noexcept {
    return output_bytes_;
  }
  [[nodiscard]] std::uint64_t WriteCount() const noexcept {
    return write_count_;
  }
  [[nodiscard]] std::optional<int> ExitCode() const noexcept {
    return exit_code_;
  }

 private:
  int cols_{120};
  int rows_{36};
  std::uint64_t output_bytes_{0};
  std::uint64_t write_count_{0};
  std::optional<int> exit_code_{};
};

// 6. Interactive TUI key/overlay/resize frame session throughput.
pike::Result<BenchResult> BenchTuiSessionFrames(bool quick) {
  TempDir workspace("pike-bench-tui-ws-");
  TempDir config_dir("pike-bench-tui-cfg-");
  TempDir data_dir("pike-bench-tui-data-");
  TempDir sse_dir("pike-bench-tui-sse-");
  if (!workspace.Valid() || !config_dir.Valid() || !data_dir.Valid() ||
      !sse_dir.Valid()) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "failed to create temp dirs for TUI benchmark");
  }

  const std::string sse_path = sse_dir.Path() + "/turn-0.sse";
  constexpr std::string_view kMockSse =
      "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"## "
      "Summary\\n\\n"
      "- Verified public seams\\n- Checked differential frame updates\\n\\n"
      "```cpp\\nint value = 42;\\n```\\n\"},\"finish_reason\":null}]}\n\n"
      "data: "
      "{\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}"
      "\n\n"
      "data: [DONE]\n\n";
  PIKE_TRY(WriteTextFile(sse_path, kMockSse));

  ScopedEnv env_provider("PIKE_PROVIDER", std::string_view{"mock"});
  ScopedEnv env_offline("PIKE_OFFLINE", std::string_view{"1"});
  ScopedEnv env_config("PIKE_CONFIG_DIR", std::string_view{config_dir.Path()});
  ScopedEnv env_data("PIKE_DATA_DIR", std::string_view{data_dir.Path()});
  ScopedEnv env_sse("PIKE_MOCK_SSE", std::string_view{sse_path});
  ScopedEnv env_clear_sse_dir("PIKE_MOCK_SSE_DIR", std::nullopt);

  const std::size_t warmup = quick ? 1 : 2;
  const std::size_t iterations = quick ? 3 : 15;
  std::uint64_t sink = 0;

  auto run_once = [&](double& out_us) -> pike::Status {
    pike::tui::TuiOptions opts;
    opts.tui_mode = "fullscreen";
    opts.runtime.session =
        pike::session::SessionOpenSpec::InMemory("tui-bench");
    opts.runtime.session.cwd = workspace.Path();
    opts.runtime.resources.cwd = workspace.Path();
    opts.runtime.resources.config_dir = config_dir.Path();
    opts.runtime.resources.project_trust_override = true;
    opts.runtime.resources.has_ui = true;
    opts.runtime.tools.no_mcp = true;
    opts.runtime.offline = true;
    opts.runtime.background_tasks_enabled = false;

    const auto t0 = Clock::now();
    CountingTerminalPort port(120, 36);
    PIKE_ASSIGN_OR_RETURN(auto channel,
                          pike::frontend::SessionChannel::Open(opts.runtime));
    pike::tui::TuiSession session(*channel, port, opts, 120, 36);
    session.Start();

    // Type, edit, and clear prompt characters.
    session.SendInputBytes("Analyze src/tui differential rendering frames");
    session.SendInputBytes("\x1b[D\x1b[D\x1b[D\x7f\x7f\x7f\x15");

    // Open and navigate overlays (settings + theme picker, model, tree) and
    // dismiss via unambiguous CSI-u Escape (`\x1b[27u`, zero disambiguation
    // wait).
    session.SendInputBytes("/settings\r");
    session.SendInputBytes("\r");  // Enter Theme picker sub-overlay
    session.SendInputBytes("\x1b[B\x1b[B\x1b[A\x1b[27u");  // Back to Settings
    session.SendInputBytes("\x1b[B\x1b[B\x1b[A\x1b[27u");  // Close Settings
    session.SendInputBytes("/model\r");
    session.SendInputBytes("\x1b[B\x1b[A\x1b[27u");
    session.SendInputBytes("/tree\r");
    session.SendInputBytes("\x1b[27u");

    // Submit a mock turn and pump the EventLoop until RunFinished.
    const pike::OpId done_op = channel->Loop().CreateOp();
    bool finished = false;
    [[maybe_unused]] auto sub =
        channel->Subscribe([&channel, done_op, &finished](
                               const pike::session::ReadModelEvent& ev) {
          const auto* patch = std::get_if<pike::session::ReadModelPatch>(&ev);
          if (patch == nullptr) {
            return;
          }
          if (std::holds_alternative<pike::session::RunFinished>(
                  patch->payload)) {
            finished = true;
            channel->Loop().Complete(done_op);
          }
        });
    session.SendInputBytes("Summarize layout\r");
    if (!finished) {
      PIKE_TRY(channel->Loop().RunUntil(
          done_op, pike::EventLoop::Now() + std::chrono::seconds{10}));
    }

    // Exercise responsive resize passes across multiple terminal geometries.
    constexpr std::pair<int, int> kSizes[] = {
        {100, 30}, {140, 42}, {80, 24}, {120, 36}};
    for (const auto [cols, rows] : kSizes) {
      port.SetSize(cols, rows);
      session.Resize(cols, rows);
    }

    // Clean exit via /quit.
    session.SendInputBytes("/quit\r");
    session.Stop();
    const auto t1 = Clock::now();
    out_us = std::chrono::duration<double, std::micro>(t1 - t0).count();

    if (!session.ExitRequested() || port.OutputBytes() == 0) {
      return pike::Fail(pike::ErrorCode::kInternal,
                        "TUI benchmark did not render or exit cleanly");
    }
    sink += port.OutputBytes() + port.WriteCount();
    return pike::Ok();
  };

  for (std::size_t i = 0; i < warmup; ++i) {
    double ignored = 0.0;
    PIKE_TRY(run_once(ignored));
  }

  std::vector<double> samples_us;
  samples_us.reserve(iterations);
  for (std::size_t i = 0; i < iterations; ++i) {
    double us = 0.0;
    PIKE_TRY(run_once(us));
    samples_us.push_back(us);
  }

  return SummarizeSamples("tui_session_frames", "ms/op", warmup,
                          std::move(samples_us), sink);
}

std::uint64_t ReadSelfVmHwmKb() {
  const auto content = pike::ReadFileToString("/proc/self/status");
  if (!content.has_value()) {
    return 0;
  }
  constexpr std::string_view kKey = "VmHWM:";
  const std::size_t pos = content->find(kKey);
  if (pos == std::string::npos) {
    return 0;
  }
  std::size_t i = pos + kKey.size();
  while (i < content->size() &&
         ((*content)[i] == ' ' || (*content)[i] == '\t')) {
    ++i;
  }
  std::uint64_t kb = 0;
  const auto [ptr, ec] = std::from_chars(content->data() + i,
                                         content->data() + content->size(), kb);
  return (ec == std::errc{}) ? kb : 0;
}

void PrintJsonReport(const std::vector<BenchResult>& results) {
  const std::uint64_t peak_rss_kb = ReadSelfVmHwmKb();
  pike::json::Writer w;
  w.BeginObject();
  w.Field("peak_rss_kb", peak_rss_kb);
  w.Field("peak_rss_mib", static_cast<double>(peak_rss_kb) / 1024.0);
  w.BeginArray("benchmarks");
  for (const auto& r : results) {
    w.BeginObject();
    w.Field("name", r.name);
    w.Field("unit", r.unit);
    w.Field("warmup", static_cast<std::uint64_t>(r.warmup));
    w.Field("iterations", static_cast<std::uint64_t>(r.iterations));
    w.Field("median_us", r.median_us);
    w.Field("mean_us", r.mean_us);
    w.Field("min_us", r.min_us);
    w.Field("max_us", r.max_us);
    w.Field("median_value",
            r.unit == "ms/op" ? (r.median_us / 1000.0) : r.median_us);
    w.Field("payload_bytes", static_cast<std::uint64_t>(r.payload_bytes));
    w.Field("throughput_mib_s", r.throughput_mib_s);
    w.Field("sink", r.sink);
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
  const std::string json_out = w.FinishPretty();
  std::fwrite(json_out.data(), 1, json_out.size(), stdout);
  std::fputc('\n', stdout);
}

void PrintHumanReport(const std::vector<BenchResult>& results) {
  for (const auto& r : results) {
    const double val =
        (r.unit == "ms/op") ? (r.median_us / 1000.0) : r.median_us;
    std::fprintf(
        stdout, "%-34s median=%8.2f %-5s (min=%8.2f, max=%8.2f, n=%zu)\n",
        r.name.c_str(), val, r.unit.c_str(),
        (r.unit == "ms/op") ? (r.min_us / 1000.0) : r.min_us,
        (r.unit == "ms/op") ? (r.max_us / 1000.0) : r.max_us, r.iterations);
  }
}

}  // namespace

int main(int argc, char** argv) {
  bool json_output = false;
  bool quick = false;
  std::string filter;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg{argv[i]};
    if (arg == "--json") {
      json_output = true;
    } else if (arg == "--quick") {
      quick = true;
    } else if (arg == "--filter" && i + 1 < argc) {
      filter = argv[++i];
    } else if (arg == "--help" || arg == "-h") {
      std::fprintf(
          stdout,
          "Usage: pike_bench [--json] [--quick] [--filter <substring>]\n");
      return 0;
    } else {
      std::fprintf(stderr, "pike_bench: unknown argument: %.*s\n",
                   static_cast<int>(arg.size()), arg.data());
      return 2;
    }
  }

  struct Entry {
    std::string_view name;
    pike::Result<BenchResult> (*fn)(bool);
  };
  constexpr Entry kBenchmarks[] = {
      {"json_parse_write", &BenchJsonParseWrite},
      {"settings_load", &BenchSettingsLoad},
      {"sse_parse_8k", &BenchSseParse8K},
      {"jsonl_session_roundtrip_15_turns", &BenchJsonlSessionRoundtrip},
      {"bash_output_spill_1_5m", &BenchBashOutputSpill},
      {"tui_session_frames", &BenchTuiSessionFrames},
  };

  std::vector<BenchResult> results;
  for (const auto& entry : kBenchmarks) {
    if (!filter.empty() && entry.name.find(filter) == std::string_view::npos) {
      continue;
    }
    auto res = entry.fn(quick);
    if (!res.has_value()) {
      std::fprintf(stderr, "pike_bench [%.*s] failed: %s\n",
                   static_cast<int>(entry.name.size()), entry.name.data(),
                   res.error().message.c_str());
      return 1;
    }
    results.push_back(std::move(*res));
  }

  if (results.empty()) {
    std::fprintf(stderr, "pike_bench: no benchmark matched filter '%s'\n",
                 filter.c_str());
    return 2;
  }

  if (json_output) {
    PrintJsonReport(results);
  } else {
    PrintHumanReport(results);
  }
  return 0;
}
