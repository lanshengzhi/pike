#include "ImageTestData.hpp"
#include "pike/support/ImageUtils.hpp"

#include <doctest/doctest.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace {

std::span<const std::uint8_t> AsU8Span(std::string_view s) noexcept {
  return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()};
}

std::size_t Base64Len(std::size_t raw_bytes) noexcept {
  return ((raw_bytes + 2U) / 3U) * 4U;
}

}  // namespace

TEST_CASE("ImageResize: passthrough, resize, backoff, transcode, and guards") {
  SUBCASE("small supported vision images pass through unchanged") {
    const std::string png = pike::test::MakeValidPng(32, 24);
    const auto res = pike::ResizeImageBytes(AsU8Span(png), "image/png");
    REQUIRE(res.has_value());
    CHECK_FALSE(res->was_resized);
    CHECK(res->mime_type == "image/png");
    CHECK(res->original_width == 32U);
    CHECK(res->original_height == 24U);
    CHECK(res->width == 32U);
    CHECK(res->height == 24U);
    CHECK(res->bytes == png);

    const std::string webp = pike::test::MakeMinimalWebpVp8l(16, 12);
    const auto webp_res = pike::ResizeImageBytes(AsU8Span(webp), "image/webp");
    REQUIRE(webp_res.has_value());
    CHECK_FALSE(webp_res->was_resized);
    CHECK(webp_res->mime_type == "image/webp");
    CHECK(webp_res->bytes == webp);
  }

  SUBCASE("oversized PNG and JPEG resize proportionally within max bounds") {
    const std::string big_png = pike::test::MakeValidPng(2400, 400);
    const auto png_res = pike::ResizeImageBytes(AsU8Span(big_png), "image/png");
    REQUIRE(png_res.has_value());
    CHECK(png_res->was_resized);
    CHECK(png_res->original_width == 2400U);
    CHECK(png_res->original_height == 400U);
    CHECK(png_res->width == 2000U);
    CHECK(png_res->height == 333U);
    CHECK((png_res->mime_type == "image/png" ||
           png_res->mime_type == "image/jpeg"));
    const auto detected =
        pike::DetectSupportedImageMimeType(AsU8Span(png_res->bytes));
    REQUIRE(detected.has_value());
    CHECK(*detected == png_res->mime_type);
    const auto parsed =
        pike::ParseImageDimensions(AsU8Span(png_res->bytes), *detected);
    REQUIRE(parsed.has_value());
    CHECK(parsed->width == png_res->width);
    CHECK(parsed->height == png_res->height);

    // Produce a real >2000px JPEG via a noisy BMP/PNG first, then resize it
    // under a tighter dimension bound to exercise JPEG decode + resize.
    const std::string noisy_png =
        pike::test::MakeValidPng(320, 160, false, true);
    const auto made_jpg = pike::ResizeImageBytes(
        AsU8Span(noisy_png), "image/png",
        pike::ImageResizeOptions{.max_width = 320,
                                 .max_height = 160,
                                 .max_base64_bytes = 40U * 1024U,
                                 .jpeg_quality = 80});
    REQUIRE(made_jpg.has_value());
    REQUIRE(made_jpg->mime_type == "image/jpeg");

    const auto resized_jpg = pike::ResizeImageBytes(
        AsU8Span(made_jpg->bytes), "image/jpeg",
        pike::ImageResizeOptions{.max_width = 160,
                                 .max_height = 160,
                                 .max_base64_bytes = 200U * 1024U});
    REQUIRE(resized_jpg.has_value());
    CHECK(resized_jpg->was_resized);
    CHECK(resized_jpg->original_width == 320U);
    CHECK(resized_jpg->original_height == 160U);
    CHECK(resized_jpg->width == 160U);
    CHECK(resized_jpg->height == 80U);
  }

  SUBCASE("high-entropy noisy image backs off JPEG quality and dimensions") {
    const std::string noisy = pike::test::MakeValidPng(400, 400, false, true);
    constexpr std::size_t kTightBase64Limit = 18U * 1024U;
    const auto res = pike::ResizeImageBytes(
        AsU8Span(noisy), "image/png",
        pike::ImageResizeOptions{.max_width = 2000,
                                 .max_height = 2000,
                                 .max_base64_bytes = kTightBase64Limit,
                                 .jpeg_quality = 90});
    REQUIRE(res.has_value());
    CHECK(res->was_resized);
    CHECK(res->mime_type == "image/jpeg");
    CHECK(Base64Len(res->bytes.size()) < kTightBase64Limit);
    CHECK(res->width <= 400U);
    CHECK(res->height <= 400U);
    const auto parsed =
        pike::ParseImageDimensions(AsU8Span(res->bytes), res->mime_type);
    REQUIRE(parsed.has_value());
    CHECK(parsed->width == res->width);
    CHECK(parsed->height == res->height);
  }

  SUBCASE(
      "RGBA transparency preserves PNG when under budget and composites if "
      "tight") {
    const std::string rgba = pike::test::MakeValidPng(320, 160, true, false);
    const auto keep_png = pike::ResizeImageBytes(
        AsU8Span(rgba), "image/png",
        pike::ImageResizeOptions{.max_width = 160,
                                 .max_height = 160,
                                 .max_base64_bytes = 500U * 1024U});
    REQUIRE(keep_png.has_value());
    CHECK(keep_png->was_resized);
    CHECK(keep_png->mime_type == "image/png");
    CHECK(keep_png->width == 160U);
    CHECK(keep_png->height == 80U);

    const std::string noisy_rgba =
        pike::test::MakeValidPng(300, 300, true, true);
    constexpr std::size_t kTightBase64Limit = 14U * 1024U;
    const auto fallback_jpg = pike::ResizeImageBytes(
        AsU8Span(noisy_rgba), "image/png",
        pike::ImageResizeOptions{.max_width = 300,
                                 .max_height = 300,
                                 .max_base64_bytes = kTightBase64Limit});
    REQUIRE(fallback_jpg.has_value());
    CHECK(fallback_jpg->was_resized);
    CHECK(fallback_jpg->mime_type == "image/jpeg");
    CHECK(Base64Len(fallback_jpg->bytes.size()) < kTightBase64Limit);
  }

  SUBCASE("BMP transcodes to vision format, WebP oversized fails gracefully") {
    const std::string bmp = pike::test::MakeValidBmp24(24, 16);
    const auto bmp_res = pike::ResizeImageBytes(AsU8Span(bmp), "image/bmp");
    REQUIRE(bmp_res.has_value());
    CHECK_FALSE(bmp_res->was_resized);
    CHECK((bmp_res->mime_type == "image/png" ||
           bmp_res->mime_type == "image/jpeg"));
    CHECK(bmp_res->width == 24U);
    CHECK(bmp_res->height == 16U);

    const std::string webp_big = pike::test::MakeMinimalWebpVp8x(2500, 1200);
    const auto webp_res =
        pike::ResizeImageBytes(AsU8Span(webp_big), "image/webp");
    CHECK_FALSE(webp_res.has_value());
    CHECK(webp_res.error().message.find("WebP") != std::string::npos);
  }

  SUBCASE("dimension bomb rejected before pixel allocation") {
    const std::string bomb_dim = pike::test::MakeMinimalPng(20000, 20000);
    const auto r1 = pike::ResizeImageBytes(AsU8Span(bomb_dim), "image/png");
    CHECK_FALSE(r1.has_value());
    CHECK(r1.error().message.find("safe decode limit") != std::string::npos);

    const std::string bomb_pixels = pike::test::MakeMinimalPng(10000, 10000);
    const auto r2 = pike::ResizeImageBytes(AsU8Span(bomb_pixels), "image/png");
    CHECK_FALSE(r2.has_value());
    CHECK(r2.error().message.find("safe decode limit") != std::string::npos);
  }

  SUBCASE("TranscodeImageToPng handles PNG, JPEG, BMP, and rejects WebP") {
    const std::string bmp = pike::test::MakeValidBmp24(20, 12);
    const auto bmp_png = pike::TranscodeImageToPng(AsU8Span(bmp), "image/bmp");
    REQUIRE(bmp_png.has_value());
    CHECK(pike::DetectSupportedImageMimeType(AsU8Span(*bmp_png)) ==
          "image/png");
    const auto bmp_dims =
        pike::ParseImageDimensions(AsU8Span(*bmp_png), "image/png");
    REQUIRE(bmp_dims.has_value());
    CHECK(bmp_dims->width == 20U);
    CHECK(bmp_dims->height == 12U);

    // PNG passthrough returns exact bytes.
    const auto png_same =
        pike::TranscodeImageToPng(AsU8Span(*bmp_png), "image/png");
    REQUIRE(png_same.has_value());
    CHECK(*png_same == *bmp_png);

    // Create a real JPEG and transcode it to PNG.
    const std::string noisy = pike::test::MakeValidPng(120, 80, false, true);
    const auto jpg = pike::ResizeImageBytes(
        AsU8Span(noisy), "image/png",
        pike::ImageResizeOptions{.max_width = 120,
                                 .max_height = 80,
                                 .max_base64_bytes = 12U * 1024U});
    REQUIRE(jpg.has_value());
    REQUIRE(jpg->mime_type == "image/jpeg");

    const auto jpg_png =
        pike::TranscodeImageToPng(AsU8Span(jpg->bytes), "image/jpeg");
    REQUIRE(jpg_png.has_value());
    CHECK(pike::DetectSupportedImageMimeType(AsU8Span(*jpg_png)) ==
          "image/png");
    const auto jpg_dims =
        pike::ParseImageDimensions(AsU8Span(*jpg_png), "image/png");
    REQUIRE(jpg_dims.has_value());
    CHECK(jpg_dims->width == jpg->width);
    CHECK(jpg_dims->height == jpg->height);

    // WebP returns an error cleanly.
    const std::string webp = pike::test::MakeMinimalWebpVp8l(10, 10);
    CHECK_FALSE(
        pike::TranscodeImageToPng(AsU8Span(webp), "image/webp").has_value());
  }

  SUBCASE("FormatResizedImageDimensionNote formats coordinate scale note") {
    CHECK(pike::FormatResizedImageDimensionNote(100, 100, 100, 100).empty());
    CHECK(pike::FormatResizedImageDimensionNote(0, 100, 50, 50).empty());
    CHECK(pike::FormatResizedImageDimensionNote(4000, 2000, 2000, 1000) ==
          "[Image: original 4000x2000, displayed at 2000x1000. Multiply "
          "coordinates by 2.00 to map to original image.]");
  }
}
