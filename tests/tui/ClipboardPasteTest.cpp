#include "ImageTestData.hpp"
#include "TuiTestHarness.hpp"

#include <doctest/doctest.h>

#include "DifferentialRenderer.hpp"
#include "OverlayController.hpp"
#include "TerminalHost.hpp"
#include "TerminalInput.hpp"
#include "TextLayout.hpp"
#include "TuiController.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/tui/TuiApp.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace {

using pike::test::FakeClipboardHost;
using pike::test::JoinScreenLines;
using pike::test::MockProviderEnvironment;
using pike::test::PressKey;
using pike::test::TuiTestSession;
using pike::test::TypeText;

using pike::test::TryWriteFileWithParents;

using pike::test::TempDir;

using pike::frontend::FrontendRuntime;
using pike::tui::DifferentialRenderer;
using pike::tui::InputEvent;
using pike::tui::Key;
using pike::tui::StripAnsi;
using pike::tui::TerminalCapabilities;
using pike::tui::TuiMode;
using pike::tui::TuiOptions;
using pike::tui::VisibleWidth;
using pike::tui::detail::BuildClipboardReadArgv;
using pike::tui::detail::BuildX11TextFallbackArgv;
using pike::tui::detail::ClipboardBackend;
using pike::tui::detail::ClipboardCommandPlan;
using pike::tui::detail::ClipboardEnvironment;
using pike::tui::detail::ClipboardReadResult;
using pike::tui::detail::DetectClipboardBackend;
using pike::tui::detail::IsEmptyClipboardOutput;
using pike::tui::detail::ListClipboardTargetsArgv;
using pike::tui::detail::OverlayKind;
using pike::tui::detail::ParseClipboardTargetList;
using pike::tui::detail::PlanClipboardProbe;
using pike::tui::detail::SelectedClipboardMime;
using pike::tui::detail::SelectPreferredClipboardMime;
using pike::tui::detail::TerminalHost;
using pike::tui::detail::TuiController;

std::vector<std::uint8_t> MakeTestPng(std::uint32_t width,
                                      std::uint32_t height) {
  const auto bytes = pike::test::MakeMinimalPng(width, height, 0, false);
  return {bytes.begin(), bytes.end()};
}

std::vector<std::uint8_t> MakeTestJpeg(std::uint16_t width,
                                       std::uint16_t height) {
  const auto bytes = pike::test::MakeMinimalJpeg(width, height, false);
  return {bytes.begin(), bytes.end()};
}

}  // namespace

TEST_CASE(
    "Clipboard helpers: backend detection, target parsing, MIME selection, and "
    "commands") {
  // Backend detection: Wayland wins over XWayland DISPLAY.
  CHECK(DetectClipboardBackend(ClipboardEnvironment{
            .wayland_display = "wayland-0", .display = ":0"}) ==
        ClipboardBackend::kWayland);
  CHECK(DetectClipboardBackend(ClipboardEnvironment{
            .xdg_session_type = "Wayland", .display = ":0"}) ==
        ClipboardBackend::kWayland);
  CHECK(DetectClipboardBackend(ClipboardEnvironment{.display = ":0"}) ==
        ClipboardBackend::kX11);
  CHECK(DetectClipboardBackend(ClipboardEnvironment{}) ==
        ClipboardBackend::kNone);

  // Target list parsing.
  CHECK(ParseClipboardTargetList(
            "image/png\r\n  text/plain;charset=utf-8 \n\nUTF8_STRING\n") ==
        std::vector<std::string>{"image/png", "text/plain;charset=utf-8",
                                 "UTF8_STRING"});

  // Preferred MIME selection: image priority png > jpeg > webp > gif over text.
  {
    const auto sel = SelectPreferredClipboardMime(
        {"text/plain;charset=utf-8", "image/webp", "image/jpeg", "image/png"});
    CHECK(sel.kind == SelectedClipboardMime::Kind::kImage);
    CHECK(sel.raw_target == "image/png");
    CHECK(sel.mime_type == "image/png");
  }
  {
    const auto sel = SelectPreferredClipboardMime(
        {"image/gif", "image/webp;foo=bar", "text/plain"});
    CHECK(sel.kind == SelectedClipboardMime::Kind::kImage);
    CHECK(sel.raw_target == "image/webp;foo=bar");
    CHECK(sel.mime_type == "image/webp");
  }
  {
    const auto sel = SelectPreferredClipboardMime(
        {"STRING", "text/plain", "UTF8_STRING", "text/plain; charset=utf-8"});
    CHECK(sel.kind == SelectedClipboardMime::Kind::kText);
    CHECK(sel.raw_target == "text/plain; charset=utf-8");
    CHECK(sel.mime_type == "text/plain");
  }
  {
    const auto sel = SelectPreferredClipboardMime({"STRING", "UTF8_STRING"});
    CHECK(sel.kind == SelectedClipboardMime::Kind::kText);
    CHECK(sel.raw_target == "UTF8_STRING");
  }
  {
    const auto sel = SelectPreferredClipboardMime({"image/bmp", "text/html"});
    CHECK(sel.kind == SelectedClipboardMime::Kind::kNone);
  }

  // Command builders.
  const ClipboardCommandPlan wl_plan = PlanClipboardProbe(
      ClipboardEnvironment{.wayland_display = "wayland-1", .display = ":0"});
  CHECK(wl_plan.backend == ClipboardBackend::kWayland);
  CHECK(wl_plan.list_targets_argv ==
        std::vector<std::string>{"wl-paste", "--list-types"});
  CHECK(wl_plan.allow_x11_fallback_on_spawn_failure);

  const ClipboardCommandPlan x11_plan =
      PlanClipboardProbe(ClipboardEnvironment{.display = ":0"});
  CHECK(x11_plan.backend == ClipboardBackend::kX11);
  CHECK(x11_plan.list_targets_argv ==
        std::vector<std::string>{"xclip", "-selection", "clipboard", "-t",
                                 "TARGETS", "-o"});
  CHECK_FALSE(x11_plan.allow_x11_fallback_on_spawn_failure);

  const SelectedClipboardMime png_sel{
      .kind = SelectedClipboardMime::Kind::kImage,
      .raw_target = "image/png",
      .mime_type = "image/png",
  };
  CHECK(BuildClipboardReadArgv(ClipboardBackend::kWayland, png_sel) ==
        std::vector<std::string>{"wl-paste", "--type", "image/png",
                                 "--no-newline"});
  CHECK(BuildClipboardReadArgv(ClipboardBackend::kX11, png_sel) ==
        std::vector<std::string>{"xclip", "-selection", "clipboard", "-t",
                                 "image/png", "-o"});

  const SelectedClipboardMime txt_sel{
      .kind = SelectedClipboardMime::Kind::kText,
      .raw_target = "UTF8_STRING",
      .mime_type = "text/plain",
  };
  CHECK(BuildClipboardReadArgv(ClipboardBackend::kWayland, txt_sel) ==
        std::vector<std::string>{"wl-paste", "--no-newline"});
  CHECK(BuildClipboardReadArgv(ClipboardBackend::kX11, txt_sel) ==
        std::vector<std::string>{"xclip", "-selection", "clipboard", "-o"});
  CHECK(BuildX11TextFallbackArgv() ==
        std::vector<std::string>{"xsel", "--clipboard", "--output"});
  CHECK(ListClipboardTargetsArgv(ClipboardBackend::kWayland) ==
        std::vector<std::string>{"wl-paste", "--list-types"});
  CHECK(ListClipboardTargetsArgv(ClipboardBackend::kX11) ==
        std::vector<std::string>{"xclip", "-selection", "clipboard", "-t",
                                 "TARGETS", "-o"});
  CHECK(ListClipboardTargetsArgv(ClipboardBackend::kNone).empty());

  // Empty clipboard detection (Wayland empty must be classified kEmpty, not
  // error).
  CHECK(IsEmptyClipboardOutput(ClipboardBackend::kWayland, 0, "", ""));
  CHECK(IsEmptyClipboardOutput(ClipboardBackend::kWayland, 1, "",
                               "Nothing is copied\n"));
  CHECK_FALSE(IsEmptyClipboardOutput(ClipboardBackend::kWayland, 1, "",
                                     "Failed to connect to compositor"));
  CHECK(IsEmptyClipboardOutput(ClipboardBackend::kX11, 1, "",
                               "Error: target TARGETS not available"));
  CHECK_FALSE(IsEmptyClipboardOutput(ClipboardBackend::kX11, 1, "",
                                     "Error: Can't open display"));
}

TEST_CASE(
    "TuiController: clipboard image chips, submission, text fallback, and "
    "removal") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());

  MockProviderEnvironment environment{dir.Path(), dir.Path() + "/agent"};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";

  TuiTestSession<FakeClipboardHost> test_session{opts};
  auto& renderer = test_session.renderer;
  auto& host = test_session.host;
  auto& ctrl = test_session.controller;
  ctrl.Start();

  SUBCASE(
      "paste PNG + JPEG -> chips wrap cleanly and attach ImageBlocks on "
      "submit") {
    const std::vector<std::uint8_t> png = MakeTestPng(800, 600);
    const std::vector<std::uint8_t> jpeg = MakeTestJpeg(320, 240);
    host.queued_results.push_back(ClipboardReadResult{
        .kind = ClipboardReadResult::Kind::kImage,
        .bytes = png,
        .mime_type = "image/png",
    });
    host.queued_results.push_back(ClipboardReadResult{
        .kind = ClipboardReadResult::Kind::kImage,
        .bytes = jpeg,
        .mime_type = "image/jpeg",
    });

    ctrl.HandleInputBytes("\x16");
    REQUIRE(ctrl.PendingImages().size() == 1);
    CHECK(ctrl.PendingImages()[0].mime_type == "image/png");
    CHECK(ctrl.PendingImages()[0].data == pike::Base64Encode(png));
    CHECK(ctrl.StatusMessage().find("800x600") != std::string_view::npos);

    ctrl.HandleInputBytes("\x16");
    REQUIRE(ctrl.PendingImages().size() == 2);
    CHECK(ctrl.PendingImages()[1].mime_type == "image/jpeg");
    CHECK(ctrl.PendingImages()[1].data == pike::Base64Encode(jpeg));

    // At 100 columns both chips render intact on the dock.
    const std::string wide_screen = JoinScreenLines(renderer.last_screen());
    CHECK(wide_screen.find("[image #1 png 800x600]") != std::string::npos);
    CHECK(wide_screen.find("[image #2 jpeg 320x240]") != std::string::npos);

    // Resize narrow to verify chip line wraps within layout_width (<= 42).
    ctrl.HandleResize(42, 24);
    bool saw_chip_row = false;
    for (const std::string& row : renderer.last_screen()) {
      const std::string plain_row = StripAnsi(row);
      CHECK(VisibleWidth(plain_row) <= 42);
      if (plain_row.find("[image #") != std::string::npos) {
        saw_chip_row = true;
      }
    }
    CHECK(saw_chip_row);
    const std::string narrow_screen = JoinScreenLines(renderer.last_screen());
    CHECK(narrow_screen.find("320x240]") != std::string::npos);

    TypeText(ctrl, "describe these images");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.PendingImages().empty());

    const pike::session::UserPromptRecord* submitted_user = nullptr;
    for (const auto& rec : ctrl.State().records) {
      if (const auto* u =
              std::get_if<pike::session::UserPromptRecord>(&rec.record)) {
        submitted_user = u;
      }
    }
    REQUIRE(submitted_user != nullptr);
    CHECK(submitted_user->text == "describe these images");
    REQUIRE(submitted_user->content_blocks.size() == 3);
    const auto* txt =
        std::get_if<pike::ai::TextBlock>(&submitted_user->content_blocks[0]);
    const auto* img1 =
        std::get_if<pike::ai::ImageBlock>(&submitted_user->content_blocks[1]);
    const auto* img2 =
        std::get_if<pike::ai::ImageBlock>(&submitted_user->content_blocks[2]);
    REQUIRE(txt != nullptr);
    REQUIRE(img1 != nullptr);
    REQUIRE(img2 != nullptr);
    CHECK(txt->text == "describe these images");
    CHECK(img1->mime_type == "image/png");
    CHECK(img1->data == pike::Base64Encode(png));
    CHECK(img2->mime_type == "image/jpeg");
    CHECK(img2->data == pike::Base64Encode(jpeg));
  }

  SUBCASE("image-only submission succeeds without editor text") {
    const std::vector<std::uint8_t> png = MakeTestPng(64, 64);
    host.queued_results.push_back(ClipboardReadResult{
        .kind = ClipboardReadResult::Kind::kImage,
        .bytes = png,
        .mime_type = "image/png",
    });

    PressKey(ctrl, Key::kCtrlV, /*shift=*/false, /*ctrl=*/true);
    REQUIRE(ctrl.PendingImages().size() == 1);
    CHECK(ctrl.EditorText().empty());

    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.PendingImages().empty());

    const pike::session::UserPromptRecord* submitted_user = nullptr;
    for (const auto& rec : ctrl.State().records) {
      if (const auto* u =
              std::get_if<pike::session::UserPromptRecord>(&rec.record)) {
        submitted_user = u;
      }
    }
    REQUIRE(submitted_user != nullptr);
    CHECK(submitted_user->text.empty());
    REQUIRE(submitted_user->content_blocks.size() == 1);
    const auto* img =
        std::get_if<pike::ai::ImageBlock>(&submitted_user->content_blocks[0]);
    REQUIRE(img != nullptr);
    CHECK(img->mime_type == "image/png");
    CHECK(img->data == pike::Base64Encode(png));
  }

  SUBCASE("backspace on empty removes last chip; Ctrl+C and /new clear chips") {
    host.queued_results.push_back(ClipboardReadResult{
        .kind = ClipboardReadResult::Kind::kImage,
        .bytes = MakeTestPng(100, 100),
    });
    host.queued_results.push_back(ClipboardReadResult{
        .kind = ClipboardReadResult::Kind::kImage,
        .bytes = MakeTestJpeg(200, 200),
    });

    PressKey(ctrl, Key::kCtrlV, false, true);
    PressKey(ctrl, Key::kCtrlV, false, true);
    REQUIRE(ctrl.PendingImages().size() == 2);

    // Non-empty text: Backspace deletes text, keeping both images.
    TypeText(ctrl, "a");
    PressKey(ctrl, Key::kBackspace);
    CHECK(ctrl.EditorText().empty());
    CHECK(ctrl.PendingImages().size() == 2);

    // Empty editor: Backspace removes last image chip only.
    PressKey(ctrl, Key::kBackspace);
    REQUIRE(ctrl.PendingImages().size() == 1);
    CHECK(ctrl.PendingImages()[0].mime_type == "image/png");

    // Ctrl+C clears staged image even when editor text is empty (without
    // exiting).
    PressKey(ctrl, Key::kCtrlC, false, true);
    CHECK(ctrl.PendingImages().empty());
    CHECK_FALSE(ctrl.ExitRequested());

    // /new clears staged draft images as well.
    host.queued_results.push_back(ClipboardReadResult{
        .kind = ClipboardReadResult::Kind::kImage,
        .bytes = MakeTestPng(50, 50),
    });
    PressKey(ctrl, Key::kCtrlV, false, true);
    REQUIRE(ctrl.PendingImages().size() == 1);
    TypeText(ctrl, "/new");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.PendingImages().empty());
  }

  SUBCASE(
      "text fallback uses InsertPaste, and empty/error/unavailable update "
      "status") {
    host.queued_results.push_back(ClipboardReadResult{
        .kind = ClipboardReadResult::Kind::kText,
        .text = "pasted text",
        .mime_type = "text/plain",
    });
    PressKey(ctrl, Key::kCtrlV, false, true);
    CHECK(ctrl.EditorText() == "pasted text");

    // Multi-line (>10 lines) paste creates atomic marker with full expansion.
    std::string large;
    for (int i = 0; i < 12; ++i) {
      large += "line " + std::to_string(i) + "\n";
    }
    host.queued_results.push_back(ClipboardReadResult{
        .kind = ClipboardReadResult::Kind::kText,
        .text = large,
        .mime_type = "text/plain",
    });
    PressKey(ctrl, Key::kCtrlV, false, true);
    CHECK(ctrl.EditorText().find("[paste #") != std::string_view::npos);
    CHECK(ctrl.EditorExpandedText().find("line 11") != std::string::npos);

    host.queued_results.push_back(ClipboardReadResult{
        .kind = ClipboardReadResult::Kind::kEmpty,
    });
    PressKey(ctrl, Key::kCtrlV, false, true);
    CHECK(ctrl.StatusMessage() == "clipboard is empty");

    host.queued_results.push_back(ClipboardReadResult{
        .kind = ClipboardReadResult::Kind::kUnavailable,
        .error_message = "install wl-clipboard",
    });
    PressKey(ctrl, Key::kCtrlV, false, true);
    CHECK(ctrl.StatusMessage() == "install wl-clipboard");

    host.queued_results.push_back(ClipboardReadResult{
        .kind = ClipboardReadResult::Kind::kError,
        .error_message = "boom",
    });
    PressKey(ctrl, Key::kCtrlV, false, true);
    CHECK(ctrl.StatusMessage() == "failed to read clipboard: boom");

    // Invalid image bytes are rejected cleanly.
    host.queued_results.push_back(ClipboardReadResult{
        .kind = ClipboardReadResult::Kind::kImage,
        .bytes = {0x01, 0x02, 0x03, 0x04},
        .mime_type = "image/png",
    });
    PressKey(ctrl, Key::kCtrlV, false, true);
    CHECK(ctrl.PendingImages().empty());
    CHECK(ctrl.StatusMessage().find("unsupported") != std::string_view::npos);
  }

  SUBCASE(
      "modal overlay blocks paste, completion closes first, overlapping read "
      "coalesces") {
    host.defer_reads = true;

    // Modal open (/model) ignores Ctrl+V.
    TypeText(ctrl, "/model");
    PressKey(ctrl, Key::kEnter);
    REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kModel);
    PressKey(ctrl, Key::kCtrlV, false, true);
    CHECK(host.read_calls == 0);
    PressKey(ctrl, Key::kEscape);
    REQUIRE_FALSE(ctrl.Overlays().IsOpen());

    // Completion open + Ctrl+V closes completion and starts async read.
    TypeText(ctrl, "/he");
    REQUIRE(ctrl.Overlays().IsCompletionOpen());
    PressKey(ctrl, Key::kCtrlV, false, true);
    CHECK_FALSE(ctrl.Overlays().IsCompletionOpen());
    CHECK(ctrl.ClipboardReadInFlight());
    CHECK(host.read_calls == 1);

    // Overlapping Ctrl+V while in-flight is coalesced.
    PressKey(ctrl, Key::kCtrlV, false, true);
    CHECK(host.read_calls == 1);

    host.ResolveNext(ClipboardReadResult{
        .kind = ClipboardReadResult::Kind::kImage,
        .bytes = MakeTestPng(40, 40),
        .mime_type = "image/png",
    });
    CHECK_FALSE(ctrl.ClipboardReadInFlight());
    CHECK(ctrl.PendingImages().size() == 1);
  }

  SUBCASE(
      "auto_resize notice on oversized image and stale callback after /new is "
      "ignored") {
    const std::vector<std::uint8_t> big_png = MakeTestPng(2500, 1600);
    host.queued_results.push_back(ClipboardReadResult{
        .kind = ClipboardReadResult::Kind::kImage,
        .bytes = big_png,
        .mime_type = "image/png",
    });
    PressKey(ctrl, Key::kCtrlV, false, true);
    CHECK(ctrl.StatusMessage().find("resize hint threshold") !=
          std::string_view::npos);
    CHECK(ctrl.PendingImages().size() == 1);

    // Deferred read superseded by /new does not attach to the new session.
    host.defer_reads = true;
    PressKey(ctrl, Key::kCtrlV, false, true);
    REQUIRE(host.pending_callbacks.size() == 1);
    TypeText(ctrl, "/new");
    PressKey(ctrl, Key::kEnter);
    CHECK_FALSE(ctrl.ClipboardReadInFlight());
    host.ResolveNext(ClipboardReadResult{
        .kind = ClipboardReadResult::Kind::kImage,
        .bytes = MakeTestPng(20, 20),
    });
    CHECK(ctrl.PendingImages().empty());
  }

  ctrl.Stop();
}

TEST_CASE(
    "TuiController: images.blockImages blocks pasted clipboard images and "
    "lifetime safety") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string agent_dir = dir.Path() + "/agent";
  REQUIRE(TryWriteFileWithParents(
      agent_dir + "/config.json",
      R"({"tui":{"images":{"block_images":true,"auto_resize":false}}})"));

  MockProviderEnvironment environment{dir.Path(), agent_dir};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";

  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());

  DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                [](std::string_view) {});
  renderer.SetSize(100, 24);
  FakeClipboardHost host;
  host.defer_reads = true;

  {
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();
    REQUIRE(ctrl.State().resources.settings.tui.images.block_images);

    PressKey(ctrl, Key::kCtrlV, false, true);
    REQUIRE(host.pending_callbacks.size() == 1);
    host.ResolveNext(ClipboardReadResult{
        .kind = ClipboardReadResult::Kind::kImage,
        .bytes = MakeTestPng(120, 90),
        .mime_type = "image/png",
    });
    CHECK(ctrl.PendingImages().empty());
    CHECK(ctrl.StatusMessage().find("block_images") != std::string_view::npos);

    // Queue another async read and destroy controller before callback resolves.
    PressKey(ctrl, Key::kCtrlV, false, true);
    REQUIRE(host.pending_callbacks.size() == 1);
    ctrl.Stop();
  }

  // Must be a safe no-op after Stop() and destruction of TuiController.
  host.ResolveNext(ClipboardReadResult{
      .kind = ClipboardReadResult::Kind::kImage,
      .bytes = MakeTestPng(120, 90),
      .mime_type = "image/png",
  });

  // Also verify auto_resize=false omits the resize hint threshold notice on
  // oversized images.
  REQUIRE(TryWriteFileWithParents(
      agent_dir + "/config.json",
      R"({"tui":{"images":{"block_images":false,"auto_resize":false}}})"));
  auto runtime2 = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime2.has_value());
  host.defer_reads = false;
  host.queued_results.push_back(ClipboardReadResult{
      .kind = ClipboardReadResult::Kind::kImage,
      .bytes = MakeTestPng(2500, 1600),
      .mime_type = "image/png",
  });
  TuiController ctrl2{**runtime2, renderer, host, opts};
  ctrl2.Start();
  REQUIRE_FALSE(ctrl2.State().resources.settings.tui.images.auto_resize);
  PressKey(ctrl2, Key::kCtrlV, false, true);
  REQUIRE(ctrl2.PendingImages().size() == 1);
  CHECK(ctrl2.StatusMessage().find("2500x1600") != std::string_view::npos);
  CHECK(ctrl2.StatusMessage().find("resize hint threshold") ==
        std::string_view::npos);
  ctrl2.Stop();
}
