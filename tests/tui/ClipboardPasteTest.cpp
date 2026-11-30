#include "ImageTestData.hpp"
#include "TuiTestHarness.hpp"

#include <doctest/doctest.h>

#include "OverlayController.hpp"
#include "TerminalHost.hpp"
#include "TextLayout.hpp"
#include "pike/support/ImageUtils.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using pike::test::FakeClipboardHost;
using pike::test::JoinScreenLines;
using pike::test::MockProviderEnvironment;
using pike::test::PressKey;
using pike::test::TempDir;
using pike::test::TryWriteFileWithParents;
using pike::test::TuiTestSession;
using pike::test::TypeText;
using pike::tui::Key;
using pike::tui::StripAnsi;
using pike::tui::TuiOptions;
using pike::tui::VisibleWidth;
using pike::tui::detail::BuildClipboardReadArgv;
using pike::tui::detail::ClipboardBackend;
using pike::tui::detail::ClipboardEnvironment;
using pike::tui::detail::ClipboardReadResult;
using pike::tui::detail::DetectClipboardBackend;
using pike::tui::detail::IsEmptyClipboardOutput;
using pike::tui::detail::OverlayKind;
using pike::tui::detail::ParseClipboardTargetList;
using pike::tui::detail::PlanClipboardProbe;
using pike::tui::detail::SelectedClipboardMime;
using pike::tui::detail::SelectPreferredClipboardMime;

std::vector<std::uint8_t> MakePngBytes(std::uint32_t w, std::uint32_t h) {
  const auto b = pike::test::MakeMinimalPng(w, h, 0, false);
  return {b.begin(), b.end()};
}

std::vector<std::uint8_t> MakeJpegBytes(std::uint16_t w, std::uint16_t h) {
  const auto b = pike::test::MakeMinimalJpeg(w, h, false);
  return {b.begin(), b.end()};
}

}  // namespace

TEST_CASE(
    "Clipboard helpers: backend detection, MIME priority, command plans, and "
    "empty output") {
  CHECK(DetectClipboardBackend({.wayland_display = "w0", .display = ":0"}) ==
        ClipboardBackend::kWayland);
  CHECK(DetectClipboardBackend({.display = ":0"}) == ClipboardBackend::kX11);
  CHECK(DetectClipboardBackend({}) == ClipboardBackend::kNone);

  CHECK(ParseClipboardTargetList("image/png\r\n  UTF8_STRING \n\n") ==
        std::vector<std::string>{"image/png", "UTF8_STRING"});
  CHECK(SelectPreferredClipboardMime({"text/plain", "image/webp", "image/png"})
            .mime_type == "image/png");
  CHECK(SelectPreferredClipboardMime({"STRING", "text/plain; charset=utf-8"})
            .mime_type == "text/plain");
  CHECK(SelectPreferredClipboardMime({"image/bmp"}).kind ==
        SelectedClipboardMime::Kind::kNone);

  const auto wl =
      PlanClipboardProbe({.wayland_display = "w1", .display = ":0"});
  CHECK(wl.backend == ClipboardBackend::kWayland);
  CHECK(wl.allow_x11_fallback_on_spawn_failure);
  CHECK(BuildClipboardReadArgv(ClipboardBackend::kWayland,
                               {.kind = SelectedClipboardMime::Kind::kImage,
                                .raw_target = "image/png",
                                .mime_type = "image/png"}) ==
        std::vector<std::string>{"wl-paste", "--type", "image/png",
                                 "--no-newline"});
  CHECK(IsEmptyClipboardOutput(ClipboardBackend::kWayland, 1, "",
                               "Nothing is copied\n"));
  CHECK_FALSE(IsEmptyClipboardOutput(ClipboardBackend::kX11, 1, "",
                                     "Can't open display"));
}

TEST_CASE(
    "TuiController clipboard paste: image chips, text fallback, coalescing, "
    "and block_images") {
  TempDir dir;
  const std::string agent_dir = dir.Path() + "/agent";
  MockProviderEnvironment env{dir.Path(), agent_dir};
  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";

  SUBCASE(
      "image chips wrap, attach ImageBlocks, remove on Backspace/Ctrl+C//new, "
      "and text fallback") {
    TuiTestSession<FakeClipboardHost> session{opts};
    auto& host = session.host;
    auto& ctrl = session.controller;
    ctrl.Start();

    const auto png = MakePngBytes(800, 600);
    const auto jpg = MakeJpegBytes(320, 240);
    host.queued_results.push_back({.kind = ClipboardReadResult::Kind::kImage,
                                   .bytes = png,
                                   .mime_type = "image/png"});
    host.queued_results.push_back({.kind = ClipboardReadResult::Kind::kImage,
                                   .bytes = jpg,
                                   .mime_type = "image/jpeg"});
    ctrl.HandleInputBytes("\x16");
    ctrl.HandleInputBytes("\x16");
    REQUIRE(ctrl.PendingImages().size() == 2);
    CHECK(JoinScreenLines(session.renderer.last_screen())
              .find("[image #1 png 800x600]") != std::string::npos);

    ctrl.HandleResize(42, 24);
    for (const auto& row : session.renderer.last_screen()) {
      CHECK(VisibleWidth(StripAnsi(row)) <= 42);
    }

    // Submit attaches TextBlock + 2 ImageBlocks; image-only submit also works.
    TypeText(ctrl, "describe");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.PendingImages().empty());
    const pike::session::UserPromptRecord* user = nullptr;
    for (const auto& rec : ctrl.State().records) {
      if (const auto* u =
              std::get_if<pike::session::UserPromptRecord>(&rec.record)) {
        user = u;
      }
    }
    REQUIRE(user != nullptr);
    REQUIRE(user->content_blocks.size() == 3);

    // Backspace on empty removes last chip; Ctrl+C clears without exit;
    // text/empty/invalid status.
    host.queued_results.push_back({.kind = ClipboardReadResult::Kind::kImage,
                                   .bytes = MakePngBytes(40, 40)});
    host.queued_results.push_back({.kind = ClipboardReadResult::Kind::kImage,
                                   .bytes = MakeJpegBytes(40, 40)});
    PressKey(ctrl, Key::kCtrlV, false, true);
    PressKey(ctrl, Key::kCtrlV, false, true);
    PressKey(ctrl, Key::kBackspace);
    CHECK(ctrl.PendingImages().size() == 1);
    PressKey(ctrl, Key::kCtrlC, false, true);
    CHECK(ctrl.PendingImages().empty());
    CHECK_FALSE(ctrl.ExitRequested());

    host.queued_results.push_back({.kind = ClipboardReadResult::Kind::kText,
                                   .text = "pasted",
                                   .mime_type = "text/plain"});
    host.queued_results.push_back({.kind = ClipboardReadResult::Kind::kEmpty});
    host.queued_results.push_back({.kind = ClipboardReadResult::Kind::kImage,
                                   .bytes = {1, 2, 3, 4},
                                   .mime_type = "image/png"});
    PressKey(ctrl, Key::kCtrlV, false, true);
    CHECK(ctrl.EditorText() == "pasted");
    PressKey(ctrl, Key::kCtrlV, false, true);
    CHECK(ctrl.StatusMessage() == "clipboard is empty");
    PressKey(ctrl, Key::kCtrlV, false, true);
    CHECK(ctrl.PendingImages().empty());

    // Modal blocks paste; overlapping async reads coalesce; /new drops stale
    // callback.
    PressKey(ctrl, Key::kCtrlU);
    host.defer_reads = true;
    const int calls_before = host.read_calls;
    TypeText(ctrl, "/model");
    PressKey(ctrl, Key::kEnter);
    REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kModel);
    PressKey(ctrl, Key::kCtrlV, false, true);
    CHECK(host.read_calls == calls_before);
    PressKey(ctrl, Key::kEscape);

    PressKey(ctrl, Key::kCtrlV, false, true);
    PressKey(ctrl, Key::kCtrlV, false, true);
    CHECK(host.read_calls == calls_before + 1);
    TypeText(ctrl, "/new");
    PressKey(ctrl, Key::kEnter);
    host.ResolveNext({.kind = ClipboardReadResult::Kind::kImage,
                      .bytes = MakePngBytes(20, 20)});
    CHECK(ctrl.PendingImages().empty());
    ctrl.Stop();
  }

  SUBCASE(
      "images.block_images blocks images and stale callback after controller "
      "teardown is safe") {
    REQUIRE(TryWriteFileWithParents(
        agent_dir + "/config.json",
        R"({"tui":{"images":{"block_images":true,"auto_resize":false}}})"));
    FakeClipboardHost host;
    host.defer_reads = true;
    auto runtime = pike::frontend::FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());
    pike::tui::DifferentialRenderer renderer(
        -1, pike::tui::TuiMode::kFullscreen, [](std::string_view) {});
    renderer.SetSize(100, 24);
    {
      pike::tui::detail::TuiController ctrl{**runtime, renderer, host, opts};
      ctrl.Start();
      PressKey(ctrl, Key::kCtrlV, false, true);
      host.ResolveNext({.kind = ClipboardReadResult::Kind::kImage,
                        .bytes = MakePngBytes(120, 90),
                        .mime_type = "image/png"});
      CHECK(ctrl.PendingImages().empty());
      CHECK(ctrl.StatusMessage().find("block_images") !=
            std::string_view::npos);
      PressKey(ctrl, Key::kCtrlV, false, true);
      ctrl.Stop();
    }
    // Safe no-op after controller destruction.
    host.ResolveNext({.kind = ClipboardReadResult::Kind::kImage,
                      .bytes = MakePngBytes(120, 90),
                      .mime_type = "image/png"});
  }
}
