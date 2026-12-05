#include "pike/ai/ModelRuntime.hpp"
#include "pike/config/Settings.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/SseParser.hpp"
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
  explicit TempDir(std::string_view pfx = "pike-bench-") {
    std::error_code ec;
    const auto base = std::filesystem::temp_directory_path(ec);
    std::string tmpl = ((!ec && !base.empty()) ? base.string() : "/tmp") + "/" +
                       std::string{pfx} + "XXXXXX";
    if (char* p = ::mkdtemp(tmpl.data())) path_ = p;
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
  ScopedEnv(std::string k, std::optional<std::string_view> v)
      : key_(std::move(k)) {
    if (const char* old = std::getenv(key_.c_str())) prev_ = old;
    if (v) {
      const std::string s{*v};
      ::setenv(key_.c_str(), s.c_str(), 1);
    } else {
      ::unsetenv(key_.c_str());
    }
  }
  ~ScopedEnv() {
    if (prev_)
      ::setenv(key_.c_str(), prev_->c_str(), 1);
    else
      ::unsetenv(key_.c_str());
  }
  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;

 private:
  std::string key_;
  std::optional<std::string> prev_{};
};

struct BenchResult {
  std::string name{}, unit{};
  std::size_t warmup{0}, iterations{0}, payload_bytes{0};
  double median_us{0}, mean_us{0}, min_us{0}, max_us{0}, throughput_mib_s{0};
  std::uint64_t sink{0};
};

BenchResult Summarize(std::string name, std::string unit, std::size_t warmup,
                      std::vector<double> xs, std::uint64_t sink,
                      std::size_t payload = 0) {
  std::sort(xs.begin(), xs.end());
  const std::size_t n = xs.size();
  const double med =
      n == 0 ? 0.0 : (n % 2 ? xs[n / 2] : 0.5 * (xs[n / 2 - 1] + xs[n / 2]));
  const double mean = n == 0 ? 0.0
                             : std::accumulate(xs.begin(), xs.end(), 0.0) /
                                   static_cast<double>(n);
  const double mib_s =
      (payload > 0 && med > 0.0)
          ? (static_cast<double>(payload) / (1024.0 * 1024.0)) /
                (med / 1'000'000.0)
          : 0.0;
  return {std::move(name),
          std::move(unit),
          warmup,
          n,
          payload,
          med,
          mean,
          n ? xs.front() : 0.0,
          n ? xs.back() : 0.0,
          mib_s,
          sink};
}

template <typename Fn>
pike::Result<BenchResult> MeasureBatched(std::string name, std::string unit,
                                         std::size_t warmup, std::size_t batch,
                                         std::size_t batches,
                                         std::size_t payload, Fn&& fn) {
  std::uint64_t sink = 0;
  for (std::size_t i = 0; i < warmup; ++i) PIKE_TRY(fn(sink));
  std::vector<double> samples;
  samples.reserve(batches);
  for (std::size_t b = 0; b < batches; ++b) {
    const auto t0 = Clock::now();
    for (std::size_t i = 0; i < batch; ++i) PIKE_TRY(fn(sink));
    samples.push_back(
        std::chrono::duration<double, std::micro>(Clock::now() - t0).count() /
        static_cast<double>(batch));
  }
  return Summarize(std::move(name), std::move(unit), warmup, std::move(samples),
                   sink, payload);
}

pike::Status WriteTextFile(const std::string& p, std::string_view c) {
  return pike::WriteFileAtomically(
      p, c, {.create_parent_dirs = true, .fsync = false});
}

pike::Result<BenchResult> BenchJsonParseWrite(bool quick) {
  constexpr std::string_view kPayload = R"({
  "type":"message_end","session_id":"sess_0195f2b4c7a07f119d2b","revision":42,
  "message":{"role":"assistant","model":"anthropic/claude-sonnet-4","stop_reason":"tool_use",
    "usage":{"input":14820,"output":412,"cacheRead":12000,"cacheWrite":1024,"totalTokens":28256,"cost":{"total":0.01842}},
    "content":[
      {"type":"thinking","thinking":"Inspecting workspace configuration, checking tool schemas, and verifying read projection offsets before applying targeted edits."},
      {"type":"text","text":"Checking files in src/session/ and include/pike/session/ with escaped \"quotes\", tabs\tand newlines\nfor RFC-8259 coverage."},
      {"type":"toolCall","id":"call_01","name":"read","arguments":{"path":"include/pike/session/SessionCoordinator.hpp","offset":1,"limit":200}},
      {"type":"toolCall","id":"call_02","name":"bash","arguments":{"command":"cmake --build build/dev --target pike_tests","timeout":30000}}
    ]},
  "tags":["refactor","benchmark","offline","wire-struct"],"settled":false})";
  return MeasureBatched("json_parse_write", "us/op", quick ? 20 : 200,
                        quick ? 20 : 100, quick ? 25 : 200, kPayload.size(),
                        [&](std::uint64_t& sink) -> pike::Status {
                          PIKE_ASSIGN_OR_RETURN(auto v,
                                                pike::json::Parse(kPayload));
                          sink += pike::json::Write(v).size();
                          return pike::Ok();
                        });
}

pike::Result<BenchResult> BenchSettingsLoad(bool quick) {
  TempDir ws("pike-bench-settings-ws-"), cfg("pike-bench-settings-cfg-");
  if (!ws.Valid() || !cfg.Valid())
    return pike::Fail(pike::ErrorCode::kIoError, "temp dir failed");
  constexpr std::string_view kUser = R"({
    "default_model":"anthropic/claude-sonnet-4","default_thinking":"medium",
    "default_tools":["read","edit","write","bash","grep","find"],
    "enabled_models":["anthropic/*","openai/gpt-5*"],
    "default_project_trust":"ask","steering_mode":"one_at_a_time","follow_up_mode":"all",
    "http_idle_timeout_ms":45000,
    "compaction":{"enabled":true,"reserve_tokens":16384,"keep_recent_tokens":20000,
      "model_overrides":{"anthropic/claude-sonnet-4":{"reserve_tokens":24000,"keep_recent_tokens":28000}}},
    "retry":{"enabled":true,"max_retries":4,"base_delay_ms":1500,"max_agent_delay_ms":45000},
    "providers":{"local_gateway":{"protocol":"openai_chat_completions","base_url":"http://127.0.0.1:8080/v1",
      "api_key_env":"LOCAL_GATEWAY_KEY","prompt_cache_scope":"prefix","extra_headers":{"X-Workspace":"pike-bench"},
      "models":[{"id":"bench-large","name":"Bench Large","context_window":200000,"max_output_tokens":16384,
        "input_modalities":["text","image"],"reasoning_levels":["low","medium","high"],
        "pricing":{"input_per_million":3.0,"output_per_million":15.0,"cache_read_per_million":0.3,"cache_write_per_million":3.75}}]}},
    "tui":{"theme":"tokyo-night","mode":"fullscreen","quiet_startup":"header","hide_thinking_block":false,
      "show_cache_miss_notices":true,"enable_skill_commands":true,"double_escape_action":"tree",
      "editor_padding_x":1,"output_pad":1,"terminal":{"show_images":true,"image_width_cells":60,"hyperlinks":"auto"},
      "markdown":{"code_block_indent":"  ","mermaid":"streaming"}}})";
  constexpr std::string_view kProj = R"({
    "default_tools":["+codemode","-write"],"compaction":{"keep_recent_tokens":24000},
    "tui":{"theme":"catppuccin-mocha","output_pad":2}})";
  PIKE_TRY(WriteTextFile(cfg.Path() + "/config.json", kUser));
  PIKE_TRY(WriteTextFile(ws.Path() + "/.pike/config.json", kProj));
  return MeasureBatched(
      "settings_load", "us/op", quick ? 10 : 50, quick ? 5 : 20,
      quick ? 10 : 100, kUser.size() + kProj.size(),
      [&](std::uint64_t& sink) -> pike::Status {
        const auto l = pike::config::LoadSettings(ws.Path(), cfg.Path(), true);
        if (!l.project_loaded)
          return pike::Fail(pike::ErrorCode::kInternal,
                            "settings benchmark failed to load project config");
        sink += l.merged.providers.size() +
                l.merged.compaction.keep_recent_tokens +
                l.merged.tui.output_pad;
        return pike::Ok();
      });
}

pike::Result<BenchResult> BenchSseParse8K(bool quick) {
  std::string stream;
  stream.reserve(9000);
  for (int seq = 0; stream.size() < 8060; ++seq)
    stream +=
        "event: message_delta\r\ndata: {\"index\":0,\"seq\":" +
        std::to_string(seq) +
        ",\"delta\":{\"type\":\"text_delta\",\"text\":\"Streaming token chunk "
        "with unicode \\u2014 and structured metadata.\"}}\r\n\r\n";
  stream += "data: [DONE]\n\n";
  return MeasureBatched(
      "sse_parse_8k", "us/op", quick ? 20 : 100, quick ? 10 : 50,
      quick ? 20 : 100, stream.size(),
      [&](std::uint64_t& sink) -> pike::Status {
        std::size_t evs = 0;
        pike::SseParser p([&](const pike::SseParser::Event& ev) {
          ++evs;
          sink += ev.name.size() + ev.data.size();
        });
        for (std::size_t pos = 0; pos < stream.size(); pos += 256)
          if (!p.Feed(std::string_view{stream}.substr(
                  pos, std::min<std::size_t>(256, stream.size() - pos))))
            return p.status();
        if (!p.Complete()) return p.status();
        return evs ? pike::Ok()
                   : pike::Fail(pike::ErrorCode::kProtocolError,
                                "SSE parser emitted zero events");
      });
}

pike::Status SubmitPromptSync(pike::EventLoop& loop,
                              pike::session::SessionCoordinator& coord,
                              std::string prompt) {
  const pike::OpId done = loop.CreateOp();
  std::optional<pike::session::RunFinished> fin{};
  [[maybe_unused]] auto sub =
      coord.Subscribe([&](const pike::session::ReadModelEvent& ev) {
        if (const auto* p = std::get_if<pike::session::ReadModelPatch>(&ev))
          if (const auto* rf =
                  std::get_if<pike::session::RunFinished>(&p->payload)) {
            fin = *rf;
            loop.Complete(done);
          }
      });
  if (const auto adm = coord.Submit(pike::session::SessionCommand{
          pike::session::SubmitPrompt{.prompt = std::move(prompt)}});
      !adm.has_value()) {
    loop.Complete(done);
    return adm;
  }
  if (!fin)
    PIKE_TRY(
        loop.RunUntil(done, pike::EventLoop::Now() + std::chrono::seconds{30}));
  return (fin && fin->outcome == pike::session::RunOutcome::kCompleted)
             ? pike::Ok()
             : pike::Fail(pike::ErrorCode::kInternal,
                          "benchmark prompt run did not complete cleanly");
}

pike::Result<BenchResult> BenchJsonlSessionRoundtrip(bool quick) {
  constexpr std::size_t kTurns = 15;
  TempDir ws("pike-bench-sess-ws-"), root("pike-bench-sess-dir-");
  if (!ws.Valid() || !root.Valid())
    return pike::Fail(pike::ErrorCode::kIoError, "temp dir failed");
  pike::EventLoop loop;
  pike::tools::ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
  std::vector<std::string> prompts;
  std::vector<pike::ai::MockTurn> turns;
  for (std::size_t t = 0; t < kTurns; ++t) {
    prompts.push_back(
        "Turn " + std::to_string(t + 1) +
        ": summarize session state and verify persisted history.");
    turns.push_back(pike::ai::MockTurn::Text(
        "Assistant response for turn " + std::to_string(t + 1) +
        " confirming append-only JSONL commit and deterministic replay."));
  }
  const std::size_t warmup = quick ? 1 : 2, iters = quick ? 3 : 15;
  std::uint64_t sink = 0;
  std::size_t last_bytes = 0;
  auto run_once = [&](std::size_t idx, double& out_us) -> pike::Status {
    const std::string dir = root.Path() + "/run-" + std::to_string(idx);
    PIKE_TRY(pike::MakeDirectories(dir));
    const auto t0 = Clock::now();
    std::string loc;
    {
      auto m = pike::ai::ModelRuntime::CreateMock({.turns = turns});
      auto sp = pike::session::SessionOpenSpec::New("bench-15", dir);
      sp.cwd = ws.Path();
      PIKE_ASSIGN_OR_RETURN(
          auto c, pike::session::SessionCoordinator::Open(
                      loop, m, pipe, {.model = "mock-model"}, std::move(sp)));
      for (std::size_t t = 0; t < kTurns; ++t)
        PIKE_TRY(SubmitPromptSync(loop, *c, prompts[t]));
      loc = c->Snapshot().session_locator;
      sink += c->Snapshot().records.size();
    }
    {
      auto m = pike::ai::ModelRuntime::CreateMock({});
      auto sp = pike::session::SessionOpenSpec::Open(loc, dir);
      sp.cwd = ws.Path();
      PIKE_ASSIGN_OR_RETURN(
          auto r, pike::session::SessionCoordinator::Open(
                      loop, m, pipe, {.model = "mock-model"}, std::move(sp)));
      if (r->Snapshot().records.size() < kTurns * 2)
        return pike::Fail(pike::ErrorCode::kInternal,
                          "reopened session lost persisted turns");
      sink += r->Snapshot().records.size();
    }
    out_us =
        std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
    std::error_code ec;
    if (const auto sz = std::filesystem::file_size(loc, ec); !ec)
      last_bytes = static_cast<std::size_t>(sz);
    std::filesystem::remove_all(dir, ec);
    return pike::Ok();
  };
  for (std::size_t i = 0; i < warmup; ++i) {
    double ign = 0;
    PIKE_TRY(run_once(i, ign));
  }
  std::vector<double> samples;
  samples.reserve(iters);
  for (std::size_t i = 0; i < iters; ++i) {
    double us = 0;
    PIKE_TRY(run_once(warmup + i, us));
    samples.push_back(us);
  }
  return Summarize("jsonl_session_roundtrip_15_turns", "ms/op", warmup,
                   std::move(samples), sink, last_bytes);
}

pike::Result<BenchResult> BenchBashOutputSpill(bool quick) {
  constexpr std::size_t kTarget = std::size_t{3} * 512U * 1024U;
  TempDir ws("pike-bench-bash-ws-"), art("pike-bench-bash-art-");
  if (!ws.Valid() || !art.Valid())
    return pike::Fail(pike::ErrorCode::kIoError, "temp dir failed");
  constexpr std::string_view kLine =
      "pike-bash-spill-benchmark-line-0123456789abcdef0123456789abcde\n";
  std::string payload;
  payload.reserve(kTarget);
  while (payload.size() + kLine.size() <= kTarget) payload.append(kLine);
  const std::string fpath = ws.Path() + "/payload_1_5m.txt";
  PIKE_TRY(WriteTextFile(fpath, payload));
  pike::EventLoop loop;
  pike::tools::ToolPipeline pipe{
      loop, {.workspace_root = ws.Path(), .artifacts_dir = art.Path()}};
  pike::json::Writer aw;
  aw.BeginObject();
  aw.Field("command", "cat '" + fpath + "'");
  aw.EndObject();
  const std::string args = aw.Finish();

  const std::size_t warmup = quick ? 1 : 2, iters = quick ? 3 : 10;
  std::uint64_t sink = 0;
  auto run_once = [&](std::size_t idx, double& out_us) -> pike::Status {
    const std::vector<pike::tools::ToolCallRequest> calls{
        {.id = "spill_" + std::to_string(idx),
         .name = "bash",
         .arguments = args}};
    std::vector<pike::tools::ToolOutcome> out;
    const auto t0 = Clock::now();
    const pike::OpId op = pipe.StartBatch(
        calls,
        [&](std::vector<pike::tools::ToolOutcome> r) { out = std::move(r); });
    PIKE_TRY(
        loop.RunUntil(op, pike::EventLoop::Now() + std::chrono::seconds{30}));
    out_us =
        std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
    if (out.size() != 1 || !out[0].success || !out[0].spilled_output_path ||
        out[0].raw_byte_size < payload.size())
      return pike::Fail(pike::ErrorCode::kInternal,
                        "bash output spill benchmark failed invariant check");
    sink += out[0].raw_byte_size + out[0].content.size();
    std::error_code ec;
    std::filesystem::remove(*out[0].spilled_output_path, ec);
    return pike::Ok();
  };
  for (std::size_t i = 0; i < warmup; ++i) {
    double ign = 0;
    PIKE_TRY(run_once(i, ign));
  }
  std::vector<double> samples;
  samples.reserve(iters);
  for (std::size_t i = 0; i < iters; ++i) {
    double us = 0;
    PIKE_TRY(run_once(warmup + i, us));
    samples.push_back(us);
  }
  return Summarize("bash_output_spill_1_5m", "ms/op", warmup,
                   std::move(samples), sink, payload.size());
}

class CountingTerminalPort final : public pike::tui::TerminalPort {
 public:
  CountingTerminalPort(int c, int r) : cols_(c), rows_(r) {}
  void SetSize(int c, int r) noexcept {
    cols_ = c;
    rows_ = r;
  }
  void WriteOutput(std::string_view b) override {
    bytes_ += b.size();
    ++writes_;
  }
  [[nodiscard]] std::optional<pike::tui::TerminalSize> QuerySize()
      const override {
    return pike::tui::TerminalSize{.columns = cols_, .rows = rows_};
  }
  pike::Result<std::string> EditExternally(std::string_view,
                                           std::string_view init) override {
    return std::string{init};
  }
  void SetKeepAwake(bool) override {}
  void NotifyTurnComplete() override {}
  void SuspendProcess() override {}
  void RequestExit(int c) override { exit_ = c; }
  [[nodiscard]] std::uint64_t OutputBytes() const noexcept { return bytes_; }
  [[nodiscard]] std::uint64_t WriteCount() const noexcept { return writes_; }

 private:
  int cols_, rows_;
  std::uint64_t bytes_{0}, writes_{0};
  std::optional<int> exit_{};
};

pike::Result<BenchResult> BenchTuiSessionFrames(bool quick) {
  TempDir ws("pike-bench-tui-ws-"), cfg("pike-bench-tui-cfg-"),
      data("pike-bench-tui-data-"), sdir("pike-bench-tui-sse-");
  if (!ws.Valid() || !cfg.Valid() || !data.Valid() || !sdir.Valid())
    return pike::Fail(pike::ErrorCode::kIoError, "temp dir failed");
  const std::string sse = sdir.Path() + "/turn-0.sse";
  PIKE_TRY(WriteTextFile(
      sse,
      "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"## "
      "Summary\\n\\n- Verified public seams\\n- Checked differential frame "
      "updates\\n\\n```cpp\\nint value = 42;\\n```\\n\"},\"finish_reason\":"
      "null}]}\n\ndata: "
      "{\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}"
      "\n\ndata: [DONE]\n\n"));
  ScopedEnv ep("PIKE_PROVIDER", "mock"), eo("PIKE_OFFLINE", "1"),
      ec("PIKE_CONFIG_DIR", cfg.Path()), ed("PIKE_DATA_DIR", data.Path()),
      es("PIKE_MOCK_SSE", sse), esd("PIKE_MOCK_SSE_DIR", std::nullopt);

  const std::size_t warmup = quick ? 1 : 2, iters = quick ? 3 : 15;
  std::uint64_t sink = 0;
  auto run_once = [&](double& out_us) -> pike::Status {
    pike::tui::TuiOptions opts;
    opts.tui_mode = "fullscreen";
    opts.runtime.session =
        pike::session::SessionOpenSpec::InMemory("tui-bench");
    opts.runtime.session.cwd = ws.Path();
    opts.runtime.resources.cwd = ws.Path();
    opts.runtime.resources.config_dir = cfg.Path();
    opts.runtime.resources.project_trust_override = true;
    opts.runtime.resources.has_ui = true;
    opts.runtime.tools.no_mcp = true;
    opts.runtime.offline = true;
    opts.runtime.background_tasks_enabled = false;
    const auto t0 = Clock::now();
    CountingTerminalPort port(120, 36);
    PIKE_ASSIGN_OR_RETURN(auto ch,
                          pike::frontend::SessionChannel::Open(opts.runtime));
    pike::tui::TuiSession sess(*ch, port, opts, 120, 36);
    sess.Start();
    sess.SendInputBytes(
        "Analyze src/tui differential rendering frames"
        "\x1b[D\x1b[D\x1b[D\x7f\x7f\x7f\x15"
        "/settings\r\r\x1b[B\x1b[B\x1b[A\x1b[27u\x1b[B\x1b[B\x1b[A\x1b[27u"
        "/model\r\x1b[B\x1b[A\x1b[27u/tree\r\x1b[27u");
    const pike::OpId done = ch->Loop().CreateOp();
    bool fin = false;
    [[maybe_unused]] auto sub =
        ch->Subscribe([&](const pike::session::ReadModelEvent& ev) {
          if (const auto* p = std::get_if<pike::session::ReadModelPatch>(&ev);
              p &&
              std::holds_alternative<pike::session::RunFinished>(p->payload)) {
            fin = true;
            ch->Loop().Complete(done);
          }
        });
    sess.SendInputBytes("Summarize layout\r");
    if (!fin)
      PIKE_TRY(ch->Loop().RunUntil(
          done, pike::EventLoop::Now() + std::chrono::seconds{10}));
    for (const auto [c, r] : std::initializer_list<std::pair<int, int>>{
             {100, 30}, {140, 42}, {80, 24}, {120, 36}}) {
      port.SetSize(c, r);
      sess.Resize(c, r);
    }
    sess.SendInputBytes("/quit\r");
    sess.Stop();
    out_us =
        std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
    if (!sess.ExitRequested() || port.OutputBytes() == 0)
      return pike::Fail(pike::ErrorCode::kInternal,
                        "TUI benchmark did not render or exit cleanly");
    sink += port.OutputBytes() + port.WriteCount();
    return pike::Ok();
  };
  for (std::size_t i = 0; i < warmup; ++i) {
    double ign = 0;
    PIKE_TRY(run_once(ign));
  }
  std::vector<double> samples;
  samples.reserve(iters);
  for (std::size_t i = 0; i < iters; ++i) {
    double us = 0;
    PIKE_TRY(run_once(us));
    samples.push_back(us);
  }
  return Summarize("tui_session_frames", "ms/op", warmup, std::move(samples),
                   sink);
}

std::uint64_t ReadSelfVmHwmKb() {
  const auto c = pike::ReadFileToString("/proc/self/status");
  if (!c) return 0;
  const auto p = c->find("VmHWM:");
  if (p == std::string::npos) return 0;
  std::size_t i = p + 6;
  while (i < c->size() && ((*c)[i] == ' ' || (*c)[i] == '\t')) ++i;
  std::uint64_t kb = 0;
  const auto [ptr, ec] =
      std::from_chars(c->data() + i, c->data() + c->size(), kb);
  return ec == std::errc{} ? kb : 0;
}

void PrintReport(const std::vector<BenchResult>& rs, bool as_json) {
  if (!as_json) {
    for (const auto& r : rs) {
      const double d = r.unit == "ms/op" ? 1000.0 : 1.0;
      std::fprintf(stdout,
                   "%-34s median=%8.2f %-5s (min=%8.2f, max=%8.2f, n=%zu)\n",
                   r.name.c_str(), r.median_us / d, r.unit.c_str(),
                   r.min_us / d, r.max_us / d, r.iterations);
    }
    return;
  }
  const std::uint64_t kb = ReadSelfVmHwmKb();
  pike::json::Writer w;
  w.BeginObject();
  w.Field("peak_rss_kb", kb);
  w.Field("peak_rss_mib", static_cast<double>(kb) / 1024.0);
  w.BeginArray("benchmarks");
  for (const auto& r : rs) {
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
            r.unit == "ms/op" ? r.median_us / 1000.0 : r.median_us);
    w.Field("payload_bytes", static_cast<std::uint64_t>(r.payload_bytes));
    w.Field("throughput_mib_s", r.throughput_mib_s);
    w.Field("sink", r.sink);
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
  const std::string out = w.FinishPretty();
  std::fwrite(out.data(), 1, out.size(), stdout);
  std::fputc('\n', stdout);
}

}  // namespace

int main(int argc, char** argv) {
  bool as_json = false, quick = false;
  std::string filter;
  for (int i = 1; i < argc; ++i) {
    const std::string_view a{argv[i]};
    if (a == "--json")
      as_json = true;
    else if (a == "--quick")
      quick = true;
    else if (a == "--filter" && i + 1 < argc)
      filter = argv[++i];
    else if (a == "--help" || a == "-h") {
      std::fprintf(
          stdout,
          "Usage: pike_bench [--json] [--quick] [--filter <substring>]\n");
      return 0;
    } else {
      std::fprintf(stderr, "pike_bench: unknown argument: %.*s\n",
                   static_cast<int>(a.size()), a.data());
      return 2;
    }
  }
  struct Entry {
    std::string_view name;
    pike::Result<BenchResult> (*fn)(bool);
  };
  constexpr Entry kBenches[] = {
      {"json_parse_write", &BenchJsonParseWrite},
      {"settings_load", &BenchSettingsLoad},
      {"sse_parse_8k", &BenchSseParse8K},
      {"jsonl_session_roundtrip_15_turns", &BenchJsonlSessionRoundtrip},
      {"bash_output_spill_1_5m", &BenchBashOutputSpill},
      {"tui_session_frames", &BenchTuiSessionFrames},
  };
  std::vector<BenchResult> rs;
  for (const auto& e : kBenches) {
    if (!filter.empty() && e.name.find(filter) == std::string_view::npos)
      continue;
    auto res = e.fn(quick);
    if (!res.has_value()) {
      std::fprintf(stderr, "pike_bench [%.*s] failed: %s\n",
                   static_cast<int>(e.name.size()), e.name.data(),
                   res.error().message.c_str());
      return 1;
    }
    rs.push_back(std::move(*res));
  }
  if (rs.empty()) {
    std::fprintf(stderr, "pike_bench: no benchmark matched filter '%s'\n",
                 filter.c_str());
    return 2;
  }
  PrintReport(rs, as_json);
  return 0;
}
