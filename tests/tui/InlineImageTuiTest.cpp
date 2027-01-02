#include "ImageTestData.hpp"
#include "TestDsl.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/tui/TuiApp.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace pike;
using namespace pike::test;
using namespace pike::test::sse;
using pike::tui::ClipboardPaste;
using pike::tui::TuiOptions;

std::span<const std::uint8_t> AsU8Span(std::string_view s) noexcept {
  return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()};
}

std::string MakeRealJpeg(std::uint32_t w, std::uint32_t h) {
  const std::string noisy = MakeValidPng(w, h, false, true);
  const auto res =
      ResizeImageBytes(AsU8Span(noisy), "image/png",
                       ImageResizeOptions{.max_width = w,
                                          .max_height = h,
                                          .max_base64_bytes = 12U * 1024U,
                                          .jpeg_quality = 75});
  REQUIRE(res.has_value());
  REQUIRE(res->mime_type == "image/jpeg");
  return res->bytes;
}

// Extracts concatenated base64 payload from the first Kitty a=T sequence in
// `raw` (handling single- and multi-chunk m=1/m=0 transmissions).
std::optional<std::string> ExtractFirstKittyTransmitPayload(
    std::string_view raw) {
  constexpr std::string_view kPre = "\x1b_G";
  constexpr std::string_view kSt = "\x1b\\";
  for (std::size_t pos = 0U;
       (pos = raw.find(kPre, pos)) != std::string_view::npos;) {
    const std::size_t ctl_start = pos + kPre.size();
    const std::size_t semi = raw.find(';', ctl_start);
    const std::size_t st = raw.find(kSt, ctl_start);
    if (semi == std::string_view::npos || st == std::string_view::npos ||
        semi > st) {
      break;
    }
    const std::string_view ctl = raw.substr(ctl_start, semi - ctl_start);
    if (ctl.find("a=T") == std::string_view::npos) {
      pos = st + kSt.size();
      continue;
    }
    std::string b64{raw.substr(semi + 1U, st - (semi + 1U))};
    std::size_t cur = st + kSt.size();
    bool more = ctl.find("m=1") != std::string_view::npos;
    while (more && raw.substr(cur).starts_with(kPre)) {
      const std::size_t cs = cur + kPre.size();
      const std::size_t csemi = raw.find(';', cs);
      const std::size_t cst = raw.find(kSt, cs);
      if (csemi == std::string_view::npos || cst == std::string_view::npos ||
          csemi > cst) {
        break;
      }
      const std::string_view cctl = raw.substr(cs, csemi - cs);
      b64.append(raw.substr(csemi + 1U, cst - (csemi + 1U)));
      cur = cst + kSt.size();
      more = cctl.find("m=1") != std::string_view::npos;
    }
    return b64;
  }
  return std::nullopt;
}

}  // namespace

TEST_CASE(
    "InlineImageTui: Kitty PNG transcoding, WebP fallback, placement reuse, "
    "clipboard") {
  SUBCASE("Kitty transcodes JPEG attachment to valid PNG f=100") {
    ScopedEnv env_img{"PIKE_IMAGE_PROTOCOL", "kitty"};
    const std::string jpg = MakeRealJpeg(90, 72);
    const std::string jpg_b64 = Base64Encode(AsU8Span(jpg));

    TuiOptions opts;
    opts.tui_mode = "fullscreen";
    opts.initial_messages = {"inspect jpeg"};
    opts.initial_attachments = {AttachmentInput{
        .data = jpg_b64, .mime_type = "image/jpeg", .filename = "photo.jpg"}};

    TuiHarness h{{ChatTurn("jpeg seen")}, opts, 100, 30};
    h.WaitSettled("jpeg seen");

    const std::string raw = h.vt.RawOutput();
    CheckContainsAll(raw, {"\x1b_Ga=T,f=100,", "i=1"});
    const auto payload_b64 = ExtractFirstKittyTransmitPayload(raw);
    REQUIRE(payload_b64.has_value());
    const auto decoded = Base64Decode(*payload_b64);
    REQUIRE(decoded.has_value());
    CHECK(DetectSupportedImageMimeType(AsU8Span(*decoded)) == "image/png");
    const auto dims = ParseImageDimensions(AsU8Span(*decoded), "image/png");
    REQUIRE(dims.has_value());
    CHECK(dims->width == 90U);
    CHECK(dims->height == 72U);
  }

  SUBCASE("Kitty falls back to text label for WebP without emitting f=100") {
    ScopedEnv env_img{"PIKE_IMAGE_PROTOCOL", "kitty"};
    const std::string webp = MakeMinimalWebpVp8l(8, 5);
    const std::string webp_b64 = Base64Encode(AsU8Span(webp));

    TuiOptions opts;
    opts.tui_mode = "fullscreen";
    opts.initial_messages = {"inspect webp"};
    opts.initial_attachments = {AttachmentInput{
        .data = webp_b64, .mime_type = "image/webp", .filename = "pic.webp"}};

    TuiHarness h{{ChatTurn("webp seen")}, opts, 100, 30};
    h.WaitSettled("webp seen");

    CheckLacks(h.vt.RawOutput(), "f=100");
    CheckLacks(h.vt.RawOutput(), "\x1b_Ga=T");
    CHECK(h.vt.Contains("[image image/webp 8x5]"));
  }

  SUBCASE(
      "DifferentialRenderer emits a=T first, a=p on repaint/scroll, a=T after "
      "delete/reset") {
    ScopedEnv env_img{"PIKE_IMAGE_PROTOCOL", "kitty"};
    const std::string png = MakeValidPng(180, 180);
    const std::string png_b64 = Base64Encode(AsU8Span(png));

    TuiOptions opts;
    opts.tui_mode = "fullscreen";
    opts.initial_messages = {"show picture"};
    opts.initial_attachments = {AttachmentInput{
        .data = png_b64, .mime_type = "image/png", .filename = "pic.png"}};

    TuiHarness h{
        {ChatTurn("first reply"),
         ChatTurn("l1\nl2\nl3\nl4\nl5\nl6\nl7\nl8\nl9\nl10\nsecond reply")},
        opts,
        100,
        24};
    h.WaitSettled("first reply");

    // First frame transmits full image data with a=T, no a=p.
    CheckContainsAll(h.vt.RawOutput(), {"\x1b_Ga=T,f=100,", "c=20,r=10,i=1"});
    CheckLacks(h.vt.RawOutput(), "\x1b_Ga=p,");

    // Repaint with updated cell dimensions: reuses uploaded image ID via a=p.
    h.vt.ClearRawOutput();
    h.Type("\x1b[6;30;15t");
    CheckContainsAll(h.vt.RawOutput(),
                     {"\x1b_Ga=p,q=2,C=1,c=12,r=6,i=1;\x1b\\"});
    CheckLacks(h.vt.RawOutput(), "\x1b_Ga=T,");

    // Submitting a second turn shifts the image upward (scroll repaint):
    // still reuses uploaded image ID via lightweight a=p, no a=T.
    h.vt.ClearRawOutput();
    h.SubmitAndWait("follow up line", "second reply");
    CheckContainsAll(h.vt.RawOutput(),
                     {"\x1b_Ga=p,q=2,C=1,c=12,r=6,i=1;\x1b\\"});
    CheckLacks(h.vt.RawOutput(), "\x1b_Ga=T,");

    // Overlay hides image (emits a=d,d=I,i=1); closing overlay re-transmits
    // a=T.
    h.vt.ClearRawOutput();
    h.SubmitLine("/settings");
    REQUIRE(h.WaitUntil([&] { return h.vt.Contains("Settings"); }));
    CheckHas(h.vt.RawOutput(), "\x1b_Ga=d,d=I,i=1,q=2\x1b\\");

    h.vt.ClearRawOutput();
    h.Type("\x1b");
    REQUIRE(h.WaitUntil([&] { return !h.vt.Contains("Settings"); }));
    CheckContainsAll(h.vt.RawOutput(), {"\x1b_Ga=T,f=100,", "i=1"});

    // Terminal suspend/resume (external editor) resets uploaded Kitty IDs and
    // re-emits a=T on return.
    ScopedEnv env_ed{"EDITOR", "vi"};
    h.vt.SetEditResult(std::string{});
    h.vt.ClearRawOutput();
    h.Type("\x07");
    CheckContainsAll(h.vt.RawOutput(), {"\x1b_Ga=d,d=I,i=1,q=2\x1b\\",
                                        "\x1b_Ga=T,f=100,", "i=1"});
  }

  SUBCASE(
      "Clipboard paste transcodes BMP to PNG and auto-resizes >2000px PNG") {
    ScopedEnv env_img{"PIKE_IMAGE_PROTOCOL", "kitty"};
    TuiOptions opts;
    opts.tui_mode = "fullscreen";
    TuiHarness h{{ChatTurn("received bmp")}, opts, 100, 30};

    // Paste a 24-bit BMP: must transcode to image/png and render valid PNG in
    // Kitty.
    const std::string bmp = MakeValidBmp24(36, 36);
    std::vector<std::uint8_t> bmp_vec(bmp.begin(), bmp.end());
    h.vt.SetNextPaste(
        {.kind = ClipboardPaste::Kind::kImage, .bytes = std::move(bmp_vec)});
    h.Type("\x16");
    REQUIRE(h.WaitUntil([&] { return h.vt.Contains("image/png"); }));

    h.SubmitAndWait("here is bmp", "received bmp");
    const std::string raw = h.vt.RawOutput();
    CheckHas(raw, "\x1b_Ga=T,f=100,");
    const auto payload_b64 = ExtractFirstKittyTransmitPayload(raw);
    REQUIRE(payload_b64.has_value());
    const auto decoded = Base64Decode(*payload_b64);
    REQUIRE(decoded.has_value());
    CHECK(DetectSupportedImageMimeType(AsU8Span(*decoded)) == "image/png");

    // Paste an oversized 2400x400 PNG: must auto-resize to 2000x333 and report
    // the coordinate-mapping scale note in the status line.
    const std::string big_png = MakeValidPng(2400, 400);
    std::vector<std::uint8_t> big_vec(big_png.begin(), big_png.end());
    h.vt.SetNextPaste(
        {.kind = ClipboardPaste::Kind::kImage, .bytes = std::move(big_vec)});
    h.Type("\x16");
    REQUIRE(h.WaitUntil([&] { return h.vt.Contains("2000x333"); }));
  }
}
