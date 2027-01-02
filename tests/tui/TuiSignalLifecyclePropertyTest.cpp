#include "PropertyTest.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/tui/internal/TuiSession.hpp"

#include <csignal>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace pike;
using namespace pike::test;

// Test TerminalPort double that records the screen in a VirtualTerminal and
// simulates editor outcomes (success, failure, or a signal arriving while the
// editor is open and returning partial text).
class SignalLifecyclePort final : public pike::tui::TerminalPort {
 public:
  SignalLifecyclePort(int cols, int rows) : screen_(cols, rows) {}

  void WriteOutput(std::string_view bytes) override {
    screen_.WriteOutput(bytes);
  }

  std::optional<pike::tui::TerminalSize> QuerySize() const override {
    return pike::tui::TerminalSize{.columns = screen_.Columns(),
                                   .rows = screen_.Rows()};
  }

  pike::Result<std::string> EditExternally(std::string_view,
                                           std::string_view initial) override {
    ++edit_calls_;
    last_initial_ = std::string{initial};
    alt_screen_during_edit_ = screen_.AltScreen();
    const auto hook = on_edit_;
    if (hook) hook();
    if (fail_edit_) {
      return pike::Fail(pike::ErrorCode::kIoError, "simulated editor failure");
    }
    return edit_text_;
  }

  void SetKeepAwake(bool) override {}
  void Notify(std::string_view) override {}
  void SuspendProcess() override {}
  void RequestExit(int code) override { port_exit_code_ = code; }

  VirtualTerminal& screen() { return screen_; }
  [[nodiscard]] int edit_calls() const noexcept { return edit_calls_; }
  [[nodiscard]] const std::string& last_initial() const noexcept {
    return last_initial_;
  }
  [[nodiscard]] std::optional<bool> alt_screen_during_edit() const noexcept {
    return alt_screen_during_edit_;
  }
  [[nodiscard]] int port_exit_code() const noexcept { return port_exit_code_; }

  std::function<void()> on_edit_{};
  bool fail_edit_{false};
  std::string edit_text_{"edited-body"};

 private:
  VirtualTerminal screen_;
  int edit_calls_{0};
  std::string last_initial_{};
  std::optional<bool> alt_screen_during_edit_{};
  int port_exit_code_{0};
};

// Routes a process termination signal into the TUI session.
void DeliverSignal(pike::tui::TuiSession& session, int signo) {
  session.HandleTerminateSignal(signo);
}

struct LifecycleRig {
  TempDir workspace{}, config_dir{}, data_dir{}, state_dir{}, sse_dir{}, home{};
  IsolatedProviderEnv provider_env{};
  ScopedEnv env_home{"HOME", home.Path()};
  ScopedEnv env_config{"PIKE_CONFIG_DIR", config_dir.Path()};
  ScopedEnv env_data{"PIKE_DATA_DIR", data_dir.Path()};
  ScopedEnv env_state{"PIKE_STATE_DIR", state_dir.Path()};
  ScopedEnv env_editor{"EDITOR", "fake-external-editor"};
  std::optional<ScopedEnv> env_sse{};
  SignalLifecyclePort port;
  std::unique_ptr<frontend::SessionChannel> channel{};
  std::unique_ptr<pike::tui::TuiSession> session{};

  LifecycleRig(bool fullscreen, bool transcript_pref) : port(100, 30) {
    provider_env.provider.Set("mock");
    provider_env.offline.Set("1");
    const std::string cfg =
        std::string{"{\"tui\":{\"fullscreen_exit_output\":\""} +
        (transcript_pref ? "transcript" : "resume_hint") + "\"}}";
    WriteFile(config_dir.Path() + "/config.json", cfg);
    const std::string turn_path = sse_dir.Path() + "/turn-0.sse";
    WriteFile(turn_path, sse::ChatTurn("BODY_MARKER_306"));
    env_sse.emplace("PIKE_MOCK_SSE", turn_path);

    pike::tui::TuiOptions opts;
    opts.tui_mode = fullscreen ? "fullscreen" : "regular";
    opts.runtime.spec.cwd = workspace.Path();
    opts.runtime.spec.config_dir = config_dir.Path();
    opts.runtime.spec.project_trust_override = true;
    opts.runtime.spec.no_mcp = true;
    opts.runtime.spec.offline = true;
    opts.runtime.spec.session_name = "tui-signal-life";
    opts.runtime.has_ui = true;
    auto opened = frontend::SessionChannel::Open(opts.runtime);
    if (!opened.has_value()) return;
    channel = std::move(*opened);
    session =
        std::make_unique<pike::tui::TuiSession>(*channel, port, opts, 100, 30);
    session->Start();
  }

  bool SeedConversation() {
    if (!session || !channel) return false;
    session->SendInputBytes("seed turn\r");
    return PumpUntil(
        channel->Loop(),
        [&] {
          return channel->Snapshot().turn_settled() &&
                 port.screen().Contains("BODY_MARKER_306");
        },
        std::chrono::seconds{5});
  }

  ~LifecycleRig() {
    if (session) session->Stop();
  }
};

enum class LifeOpKind : std::uint8_t {
  kSigInt = 0,
  kSigTerm,
  kSigHup,
  kCtrlC,
  kQuit,
  kType,
  kEof,
  kEditorOk,
  kEditorFail,
  kEditorSignal,
  kStop,
  kCount,
};

struct LifeOp {
  LifeOpKind kind{LifeOpKind::kStop};
};

const char* OpName(LifeOpKind k) {
  switch (k) {
    case LifeOpKind::kSigInt:
      return "sig_int";
    case LifeOpKind::kSigTerm:
      return "sig_term";
    case LifeOpKind::kSigHup:
      return "sig_hup";
    case LifeOpKind::kCtrlC:
      return "ctrl_c";
    case LifeOpKind::kQuit:
      return "quit";
    case LifeOpKind::kType:
      return "type";
    case LifeOpKind::kEof:
      return "eof";
    case LifeOpKind::kEditorOk:
      return "editor_ok";
    case LifeOpKind::kEditorFail:
      return "editor_fail";
    case LifeOpKind::kEditorSignal:
      return "editor_signal";
    case LifeOpKind::kStop:
      return "stop";
    case LifeOpKind::kCount:
      return "count";
  }
  return "?";
}

enum class ExitKind : std::uint8_t { kRunning = 0, kOperator, kSignal, kEof };

// Independent specification model built directly from L1 §7, L4 Q233/Q237 and
// L6 Q112:
// - external INT/TERM/HUP exit 130/143/129 and never replay conversation;
// - operator quit / idle double Ctrl-C exit 0 normally;
// - EOF/disconnect never replays conversation;
// - editor failure or interruption preserves the draft; editor edits never
//   apply once exit was requested;
// - Stop always leaves main screen and a visible cursor.
struct ExitLifeModel {
  bool exited{false};
  bool stopped{false};
  int code{0};
  ExitKind kind{ExitKind::kRunning};
  std::string draft{};
  bool last_ctrl_c{false};

  void Signal(int signo) {
    if (!exited) {
      exited = true;
      code = 128 + signo;
      kind = ExitKind::kSignal;
    }
    last_ctrl_c = false;
  }
  void Eof(int exit_code) {
    if (!exited) {
      exited = true;
      code = exit_code;
      kind = ExitKind::kEof;
    }
    last_ctrl_c = false;
  }
  void Quit() {
    if (!exited) {
      exited = true;
      code = 0;
      kind = ExitKind::kOperator;
      draft.clear();
    }
    last_ctrl_c = false;
  }
};

// Runs one sequence against both the TuiSession seam and the independent model.
// Returns a violation description (never a fatal assertion) for shrinking.
std::optional<std::string> CheckLifeSequence(bool fullscreen,
                                             bool transcript_pref,
                                             const std::vector<LifeOp>& ops) {
  LifecycleRig rig{fullscreen, transcript_pref};
  if (!rig.SeedConversation()) return "seed conversation failed";
  pike::tui::TuiSession& sess = *rig.session;
  ExitLifeModel model;
  std::size_t signal_raw_offset = rig.port.screen().RawOutput().size();

  auto check_state = [&](std::string_view step) -> std::optional<std::string> {
    if (sess.ExitRequested() != model.exited) {
      return std::string{step} +
             ": ExitRequested=" + (sess.ExitRequested() ? "true" : "false") +
             " expected " + (model.exited ? "true" : "false");
    }
    if (sess.ExitCode() != model.code) {
      return std::string{step} +
             ": ExitCode=" + std::to_string(sess.ExitCode()) + " expected " +
             std::to_string(model.code);
    }
    return std::nullopt;
  };

  for (const LifeOp op : ops) {
    if (model.stopped) break;
    const bool prev_ctrl_c = model.last_ctrl_c;
    model.last_ctrl_c = false;
    const std::string step{OpName(op.kind)};

    switch (op.kind) {
      case LifeOpKind::kSigInt:
        DeliverSignal(sess, SIGINT);
        model.Signal(SIGINT);
        signal_raw_offset = rig.port.screen().RawOutput().size();
        break;
      case LifeOpKind::kSigTerm:
        DeliverSignal(sess, SIGTERM);
        model.Signal(SIGTERM);
        signal_raw_offset = rig.port.screen().RawOutput().size();
        break;
      case LifeOpKind::kSigHup:
        DeliverSignal(sess, SIGHUP);
        model.Signal(SIGHUP);
        signal_raw_offset = rig.port.screen().RawOutput().size();
        break;
      case LifeOpKind::kCtrlC:
        if (!model.exited) {
          if (prev_ctrl_c) {
            model.exited = true;
            model.code = 0;
            model.kind = ExitKind::kOperator;
            model.draft.clear();
          } else {
            model.draft.clear();
            model.last_ctrl_c = true;
          }
          sess.SendInputBytes("\x03");
        }
        break;
      case LifeOpKind::kQuit:
        if (!model.exited) {
          model.Quit();
          sess.SendInputBytes("\x15/quit\r");
        }
        break;
      case LifeOpKind::kType:
        if (!model.exited) {
          model.draft += "qzv";
          sess.SendInputBytes("qzv");
        }
        break;
      case LifeOpKind::kEof:
        sess.HandleEof(0);
        model.Eof(0);
        signal_raw_offset = rig.port.screen().RawOutput().size();
        break;
      case LifeOpKind::kEditorOk:
      case LifeOpKind::kEditorFail:
      case LifeOpKind::kEditorSignal: {
        if (model.exited) break;
        const std::string draft_before = model.draft;
        rig.port.fail_edit_ = op.kind == LifeOpKind::kEditorFail;
        rig.port.edit_text_ = "edited-body";
        if (op.kind == LifeOpKind::kEditorSignal) {
          rig.port.edit_text_ = "partial-editor-body";
          rig.port.on_edit_ = [&] {
            DeliverSignal(sess, SIGINT);
            signal_raw_offset = rig.port.screen().RawOutput().size();
          };
          model.Signal(SIGINT);
        } else {
          rig.port.on_edit_ = {};
        }
        sess.SendInputBytes("\x07");
        rig.port.on_edit_ = {};
        if (rig.port.last_initial() != draft_before) {
          return step + ": editor received wrong initial draft";
        }
        if (fullscreen && rig.port.alt_screen_during_edit() != false) {
          return step + ": alt screen not suspended for editor";
        }
        if (op.kind == LifeOpKind::kEditorOk) {
          model.draft = "edited-body";
        } else if (op.kind == LifeOpKind::kEditorSignal) {
          // Model already marked signal exit; draft in session must not take
          // partial editor output.
          model.last_ctrl_c = false;
        }
        break;
      }
      case LifeOpKind::kStop: {
        rig.port.screen().ClearRawOutput();
        sess.Stop();
        model.stopped = true;
        const std::string_view out = rig.port.screen().RawOutput();
        const bool replayed =
            out.find("BODY_MARKER_306") != std::string_view::npos ||
            out.find("seed turn") != std::string_view::npos;
        const bool expect_replay = (model.kind == ExitKind::kOperator ||
                                    model.kind == ExitKind::kRunning) &&
                                   fullscreen && transcript_pref;
        if (replayed != expect_replay) {
          return "Stop replayed transcript on non-operator/non-transcript "
                 "exit or suppressed normal replay";
        }
        if (rig.port.screen().AltScreen()) {
          return "Stop left terminal on alternate screen";
        }
        if (!rig.port.screen().CursorVisible()) {
          return "Stop left cursor hidden";
        }
        if (out.find("partial-editor-body") != std::string_view::npos) {
          return "Stop emitted partial editor draft";
        }
        break;
      }
      case LifeOpKind::kCount:
        break;
    }

    if (auto bad = check_state(step)) return bad;
    if (model.stopped) continue;

    if (op.kind == LifeOpKind::kQuit && !model.exited) {
      return "quit did not exit";
    }
    if (!model.exited) {
      const bool has_qzv = rig.port.screen().Contains("qzv");
      const bool has_edited = rig.port.screen().Contains("edited-body");
      if (model.draft.empty()) {
        if (has_qzv || has_edited) {
          return "screen draft not cleared after Ctrl-C";
        }
      } else {
        if (model.draft == "edited-body") {
          if (!has_edited) return "edited draft missing from screen";
        } else if (!has_qzv) {
          return "typed draft missing from screen";
        }
      }
      if (rig.port.screen().AltScreen() != fullscreen) {
        return "live session alt-screen state wrong after op";
      }
    } else {
      const std::string_view tail{
          rig.port.screen().RawOutput().data() + signal_raw_offset,
          rig.port.screen().RawOutput().size() - signal_raw_offset};
      if (tail.find("partial-editor-body") != std::string_view::npos) {
        return "partial editor text applied after signal exit";
      }
    }
  }
  return std::nullopt;
}

property::Property<LifeOp> LifeProperty(bool fullscreen, bool transcript_pref) {
  return {
      .generate =
          [](property::Rng& rng) {
            return LifeOp{.kind = static_cast<LifeOpKind>(rng.Below(
                              static_cast<std::uint32_t>(LifeOpKind::kCount)))};
          },
      .run =
          [fullscreen, transcript_pref](const std::vector<LifeOp>& ops) {
            return CheckLifeSequence(fullscreen, transcript_pref, ops);
          },
      .print = [](const LifeOp& op) { return std::string{OpName(op.kind)}; },
      .simplify =
          [](const LifeOp&) {
            return std::vector<LifeOp>{{LifeOpKind::kStop}};
          },
  };
}

}  // namespace

TEST_CASE(
    "TuiSession signal lifecycle: seeded model of exit, draft and screen") {
  property::Check(LifeProperty(true, true), {.runs = 80, .max_ops = 24});
  property::Check(LifeProperty(false, true), {.runs = 40, .max_ops = 24});
}

TEST_CASE("TuiSession signal lifecycle: short sequences satisfy invariants") {
  using K = LifeOpKind;
  property::CheckExhaustive<LifeOp>(LifeProperty(true, true),
                                    {{K::kSigInt},
                                     {K::kSigTerm},
                                     {K::kSigHup},
                                     {K::kCtrlC},
                                     {K::kType},
                                     {K::kEditorSignal},
                                     {K::kEditorFail},
                                     {K::kStop}},
                                    {.depth = 3});
  property::CheckExhaustive<LifeOp>(
      LifeProperty(true, false),
      {{K::kSigTerm}, {K::kQuit}, {K::kEof}, {K::kEditorOk}, {K::kStop}},
      {.depth = 3});
}

TEST_CASE("TuiSession editor failure or interruption keeps original draft") {
  LifecycleRig rig{true, true};
  REQUIRE(rig.SeedConversation());
  pike::tui::TuiSession& sess = *rig.session;
  sess.SendInputBytes("keep-me");
  REQUIRE(rig.port.screen().Contains("keep-me"));

  SUBCASE("editor non-zero exit keeps draft and resumes fullscreen") {
    rig.port.fail_edit_ = true;
    sess.SendInputBytes("\x07");
    CHECK(rig.port.last_initial().find("keep-me") != std::string::npos);
    CHECK(sess.ExitRequested() == false);
    CHECK(rig.port.screen().AltScreen());
    CHECK(rig.port.screen().Contains("keep-me"));
  }

  SUBCASE("signal during editor cancels edit without applying partial text") {
    rig.port.on_edit_ = [&] { DeliverSignal(sess, SIGINT); };
    rig.port.edit_text_ = "partial-override";
    sess.SendInputBytes("\x07");
    CHECK(sess.ExitRequested());
    CHECK(sess.ExitCode() == 130);
    rig.port.screen().ClearRawOutput();
    sess.Stop();
    CHECK(rig.port.screen().RawOutput().find("partial-override") ==
          std::string::npos);
    CHECK(rig.port.screen().RawOutput().find("BODY_MARKER_306") ==
          std::string::npos);
    CHECK_FALSE(rig.port.screen().AltScreen());
    CHECK(rig.port.screen().CursorVisible());
  }
}
