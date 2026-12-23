#include "pike/support/ImageUtils.hpp"
#include "pike/support/Zlib.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#define STBI_NO_STDIO
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_ONLY_BMP
#define STBI_ONLY_GIF
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_ASSERT(x) ((void)(x))

#define STBI_WRITE_NO_STDIO
#define STBIW_ASSERT(x) ((void)(x))

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wconversion"
#pragma clang diagnostic ignored "-Wsign-conversion"
#pragma clang diagnostic ignored "-Wshadow"
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#pragma clang diagnostic ignored "-Wdouble-promotion"
#pragma clang diagnostic ignored "-Wnull-dereference"
#pragma clang diagnostic ignored "-Wimplicit-fallthrough"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wdouble-promotion"
#pragma GCC diagnostic ignored "-Wnull-dereference"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#endif

#include <stb_image.h>
#include <stb_image_write.h>

#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace pike {
namespace {

constexpr std::uint32_t kMaxDecodeDimension = 16384U;
constexpr std::uint64_t kMaxDecodePixels = std::uint64_t{64} * 1024U * 1024U;
constexpr std::array<int, 4> kFallbackJpegQualities{85, 70, 55, 40};

struct StbiDeleter {
  void operator()(unsigned char* ptr) const noexcept {
    if (ptr != nullptr) {
      stbi_image_free(ptr);
    }
  }
};

using StbiPixels = std::unique_ptr<unsigned char, StbiDeleter>;

constexpr std::size_t EstimateBase64Bytes(std::size_t raw_bytes) noexcept {
  return ((raw_bytes + 2U) / 3U) * 4U;
}

constexpr bool IsPassthroughVisionMime(std::string_view mime_type) noexcept {
  return mime_type == "image/png" || mime_type == "image/jpeg" ||
         mime_type == "image/gif" || mime_type == "image/webp";
}

bool ExceedsDecodeLimits(std::uint32_t w, std::uint32_t h) noexcept {
  if (w == 0U || h == 0U || w > kMaxDecodeDimension ||
      h > kMaxDecodeDimension) {
    return true;
  }
  const std::uint64_t pixels =
      static_cast<std::uint64_t>(w) * static_cast<std::uint64_t>(h);
  return pixels > kMaxDecodePixels;
}

struct DecodedImage {
  std::vector<std::uint8_t> pixels{};
  std::uint32_t width{0};
  std::uint32_t height{0};
  int channels{3};
  bool has_alpha{false};
};

Result<DecodedImage> DecodeSafeWithStb(std::span<const std::uint8_t> bytes) {
  if (bytes.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "image data is empty");
  }
  if (bytes.size() >
      static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    return Fail(ErrorCode::kInvalidArgument,
                "image buffer exceeds maximum decodable size");
  }
  const int byte_len = static_cast<int>(bytes.size());
  int info_w = 0;
  int info_h = 0;
  int info_comp = 0;
  if (stbi_info_from_memory(bytes.data(), byte_len, &info_w, &info_h,
                            &info_comp) == 0) {
    return Fail(ErrorCode::kInvalidArgument,
                "unable to inspect image header for decoding");
  }
  if (info_w <= 0 || info_h <= 0 ||
      ExceedsDecodeLimits(static_cast<std::uint32_t>(info_w),
                          static_cast<std::uint32_t>(info_h))) {
    return Fail(ErrorCode::kInvalidArgument,
                "image dimensions exceed safe decode limit");
  }

  const int desired_channels = (info_comp == 2 || info_comp == 4) ? 4 : 3;
  int dec_w = 0;
  int dec_h = 0;
  int dec_comp = 0;
  StbiPixels raw{stbi_load_from_memory(bytes.data(), byte_len, &dec_w, &dec_h,
                                       &dec_comp, desired_channels)};
  if (!raw || dec_w <= 0 || dec_h <= 0) {
    const char* reason = stbi_failure_reason();
    return Fail(ErrorCode::kInvalidArgument,
                reason != nullptr
                    ? std::string{"failed to decode image: "} + reason
                    : std::string{"failed to decode image"});
  }
  const auto width = static_cast<std::uint32_t>(dec_w);
  const auto height = static_cast<std::uint32_t>(dec_h);
  if (ExceedsDecodeLimits(width, height)) {
    return Fail(ErrorCode::kInvalidArgument,
                "decoded image dimensions exceed safe decode limit");
  }

  const std::size_t pixel_count =
      static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  bool has_non_opaque_alpha = false;
  if (desired_channels == 4) {
    const unsigned char* src = raw.get();
    for (std::size_t i = 0U; i < pixel_count; ++i) {
      if (src[i * 4U + 3U] < 255U) {
        has_non_opaque_alpha = true;
        break;
      }
    }
  }

  DecodedImage out;
  out.width = width;
  out.height = height;
  if (desired_channels == 4 && has_non_opaque_alpha) {
    out.channels = 4;
    out.has_alpha = true;
    const std::size_t total_bytes = pixel_count * 4U;
    out.pixels.resize(total_bytes);
    std::memcpy(out.pixels.data(), raw.get(), total_bytes);
  } else if (desired_channels == 4) {
    out.channels = 3;
    out.has_alpha = false;
    out.pixels.resize(pixel_count * 3U);
    const unsigned char* src = raw.get();
    for (std::size_t i = 0U; i < pixel_count; ++i) {
      out.pixels[i * 3U] = src[i * 4U];
      out.pixels[i * 3U + 1U] = src[i * 4U + 1U];
      out.pixels[i * 3U + 2U] = src[i * 4U + 2U];
    }
  } else {
    out.channels = 3;
    out.has_alpha = false;
    const std::size_t total_bytes = pixel_count * 3U;
    out.pixels.resize(total_bytes);
    std::memcpy(out.pixels.data(), raw.get(), total_bytes);
  }
  return out;
}

void AppendEncodedChunk(void* context, void* data, int size) {
  if (context == nullptr || data == nullptr || size <= 0) {
    return;
  }
  auto* out = static_cast<std::string*>(context);
  out->append(static_cast<const char*>(data), static_cast<std::size_t>(size));
}

Result<std::string> EncodePngBuffer(std::span<const std::uint8_t> pixels,
                                    std::uint32_t width, std::uint32_t height,
                                    int channels) {
  std::string out;
  const int stride = static_cast<int>(width) * channels;
  const int ok = stbi_write_png_to_func(
      AppendEncodedChunk, &out, static_cast<int>(width),
      static_cast<int>(height), channels, pixels.data(), stride);
  if (ok == 0 || out.empty()) {
    return Fail(ErrorCode::kInternal, "failed to encode PNG image");
  }
  return out;
}

Result<std::string> EncodeJpegBuffer(std::span<const std::uint8_t> rgb_pixels,
                                     std::uint32_t width, std::uint32_t height,
                                     int quality) {
  std::string out;
  const int clamped_quality = std::clamp(quality, 1, 100);
  const int ok = stbi_write_jpg_to_func(
      AppendEncodedChunk, &out, static_cast<int>(width),
      static_cast<int>(height), 3, rgb_pixels.data(), clamped_quality);
  if (ok == 0 || out.empty()) {
    return Fail(ErrorCode::kInternal, "failed to encode JPEG image");
  }
  return out;
}

std::vector<std::uint8_t> CompositeRgbaOverWhite(
    std::span<const std::uint8_t> rgba, std::uint32_t width,
    std::uint32_t height) {
  const std::size_t pixel_count =
      static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  std::vector<std::uint8_t> rgb(pixel_count * 3U);
  for (std::size_t i = 0U; i < pixel_count; ++i) {
    const std::uint32_t a = rgba[i * 4U + 3U];
    const std::uint32_t inv_a = 255U - a;
    rgb[i * 3U] = static_cast<std::uint8_t>(
        (static_cast<std::uint32_t>(rgba[i * 4U]) * a + 255U * inv_a + 127U) /
        255U);
    rgb[i * 3U + 1U] = static_cast<std::uint8_t>(
        (static_cast<std::uint32_t>(rgba[i * 4U + 1U]) * a + 255U * inv_a +
         127U) /
        255U);
    rgb[i * 3U + 2U] = static_cast<std::uint8_t>(
        (static_cast<std::uint32_t>(rgba[i * 4U + 2U]) * a + 255U * inv_a +
         127U) /
        255U);
  }
  return rgb;
}

float MitchellWeight(float x) noexcept {
  const float ax = std::fabs(x);
  if (ax >= 2.0F) {
    return 0.0F;
  }
  // Mitchell-Netravali cubic filter with B = 1/3, C = 1/3.
  const float ax2 = ax * ax;
  const float ax3 = ax2 * ax;
  if (ax < 1.0F) {
    return ((7.0F * ax3) - (12.0F * ax2) + (16.0F / 3.0F)) * (1.0F / 6.0F);
  }
  return ((-7.0F / 3.0F) * ax3 + (12.0F * ax2) - (20.0F * ax) +
          (32.0F / 3.0F)) *
         (1.0F / 6.0F);
}

std::array<float, 256> BuildSrgbToLinearLut() noexcept {
  std::array<float, 256> lut{};
  for (std::size_t i = 0U; i < 256U; ++i) {
    const float c = static_cast<float>(i) / 255.0F;
    lut[i] =
        (c <= 0.04045F) ? (c / 12.92F) : std::pow((c + 0.055F) / 1.055F, 2.4F);
  }
  return lut;
}

std::uint8_t LinearToSrgb8(float v) noexcept {
  const float clamped = std::clamp(v, 0.0F, 1.0F);
  const float srgb = (clamped <= 0.0031308F)
                         ? (clamped * 12.92F)
                         : (1.055F * std::pow(clamped, 1.0F / 2.4F) - 0.055F);
  const int rounded = static_cast<int>(std::lround(srgb * 255.0F));
  return static_cast<std::uint8_t>(std::clamp(rounded, 0, 255));
}

struct AxisTap {
  std::uint32_t first{0};
  std::uint32_t count{0};
  std::uint32_t weight_offset{0};
};

struct AxisPlan {
  std::vector<AxisTap> taps{};
  std::vector<float> weights{};
};

AxisPlan BuildAxisPlan(std::uint32_t src_len, std::uint32_t dst_len) {
  AxisPlan plan;
  plan.taps.resize(dst_len);
  const float scale = static_cast<float>(dst_len) / static_cast<float>(src_len);
  const float filter_scale = (scale < 1.0F) ? scale : 1.0F;
  const float support = 2.0F / filter_scale;
  const auto max_taps =
      static_cast<std::size_t>(std::ceil(support * 2.0F)) + 2U;
  plan.weights.reserve(static_cast<std::size_t>(dst_len) * max_taps);

  for (std::uint32_t dst_i = 0U; dst_i < dst_len; ++dst_i) {
    const float center = (static_cast<float>(dst_i) + 0.5F) / scale - 0.5F;
    const int left =
        std::max(0, static_cast<int>(std::floor(center - support)));
    const int right = std::min(static_cast<int>(src_len) - 1,
                               static_cast<int>(std::ceil(center + support)));
    const auto w_offset = static_cast<std::uint32_t>(plan.weights.size());
    float sum = 0.0F;
    for (int s = left; s <= right; ++s) {
      const float w =
          MitchellWeight((static_cast<float>(s) - center) * filter_scale);
      plan.weights.push_back(w);
      sum += w;
    }
    const auto count = static_cast<std::uint32_t>(right - left + 1);
    if (sum != 0.0F) {
      const float inv = 1.0F / sum;
      for (std::uint32_t k = 0U; k < count; ++k) {
        plan.weights[w_offset + k] *= inv;
      }
    } else if (count > 0U) {
      plan.weights[w_offset] = 1.0F;
    }
    plan.taps[dst_i] = AxisTap{
        .first = static_cast<std::uint32_t>(left),
        .count = count,
        .weight_offset = w_offset,
    };
  }
  return plan;
}

Result<std::vector<std::uint8_t>> ResizePixels(
    std::span<const std::uint8_t> src, std::uint32_t src_w, std::uint32_t src_h,
    std::uint32_t dst_w, std::uint32_t dst_h, int channels) {
  if (src_w == dst_w && src_h == dst_h) {
    return std::vector<std::uint8_t>(src.begin(), src.end());
  }
  if (src_w == 0U || src_h == 0U || dst_w == 0U || dst_h == 0U ||
      (channels != 3 && channels != 4)) {
    return Fail(ErrorCode::kInternal, "failed to resize image pixels");
  }
  const auto ch = static_cast<std::size_t>(channels);
  const auto srgb_lut = BuildSrgbToLinearLut();
  const AxisPlan x_plan = BuildAxisPlan(src_w, dst_w);
  const AxisPlan y_plan = BuildAxisPlan(src_h, dst_h);

  // Horizontal pass: sRGB uint8 -> linear float (premultiplied RGB for RGBA).
  std::vector<float> tmp(static_cast<std::size_t>(src_h) *
                         static_cast<std::size_t>(dst_w) * ch);
  std::vector<float> row_lin(static_cast<std::size_t>(src_w) * ch);
  for (std::uint32_t y = 0U; y < src_h; ++y) {
    const std::size_t src_row =
        static_cast<std::size_t>(y) * static_cast<std::size_t>(src_w) * ch;
    for (std::uint32_t x = 0U; x < src_w; ++x) {
      const std::size_t idx = static_cast<std::size_t>(x) * ch;
      if (ch == 4U) {
        const float a = static_cast<float>(src[src_row + idx + 3U]) / 255.0F;
        row_lin[idx] = srgb_lut[src[src_row + idx]] * a;
        row_lin[idx + 1U] = srgb_lut[src[src_row + idx + 1U]] * a;
        row_lin[idx + 2U] = srgb_lut[src[src_row + idx + 2U]] * a;
        row_lin[idx + 3U] = a;
      } else {
        row_lin[idx] = srgb_lut[src[src_row + idx]];
        row_lin[idx + 1U] = srgb_lut[src[src_row + idx + 1U]];
        row_lin[idx + 2U] = srgb_lut[src[src_row + idx + 2U]];
      }
    }
    const std::size_t dst_row =
        static_cast<std::size_t>(y) * static_cast<std::size_t>(dst_w) * ch;
    for (std::uint32_t dx = 0U; dx < dst_w; ++dx) {
      const AxisTap& tap = x_plan.taps[dx];
      std::array<float, 4> acc{0.0F, 0.0F, 0.0F, 0.0F};
      for (std::uint32_t k = 0U; k < tap.count; ++k) {
        const float w = x_plan.weights[tap.weight_offset + k];
        const std::size_t sidx = static_cast<std::size_t>(tap.first + k) * ch;
        for (std::size_t c = 0U; c < ch; ++c) {
          acc[c] += row_lin[sidx + c] * w;
        }
      }
      const std::size_t didx = dst_row + static_cast<std::size_t>(dx) * ch;
      for (std::size_t c = 0U; c < ch; ++c) {
        tmp[didx + c] = acc[c];
      }
    }
  }

  // Vertical pass: linear float -> sRGB uint8.
  std::vector<std::uint8_t> dst(static_cast<std::size_t>(dst_h) *
                                static_cast<std::size_t>(dst_w) * ch);
  const std::size_t dst_stride = static_cast<std::size_t>(dst_w) * ch;
  for (std::uint32_t dy = 0U; dy < dst_h; ++dy) {
    const AxisTap& tap = y_plan.taps[dy];
    const std::size_t out_row = static_cast<std::size_t>(dy) * dst_stride;
    for (std::uint32_t dx = 0U; dx < dst_w; ++dx) {
      const std::size_t col = static_cast<std::size_t>(dx) * ch;
      std::array<float, 4> acc{0.0F, 0.0F, 0.0F, 0.0F};
      for (std::uint32_t k = 0U; k < tap.count; ++k) {
        const float w = y_plan.weights[tap.weight_offset + k];
        const std::size_t tidx =
            static_cast<std::size_t>(tap.first + k) * dst_stride + col;
        for (std::size_t c = 0U; c < ch; ++c) {
          acc[c] += tmp[tidx + c] * w;
        }
      }
      const std::size_t oidx = out_row + col;
      if (ch == 4U) {
        const float a = std::clamp(acc[3], 0.0F, 1.0F);
        const float inv_a = (a > 1e-6F) ? (1.0F / a) : 0.0F;
        dst[oidx] = LinearToSrgb8(acc[0] * inv_a);
        dst[oidx + 1U] = LinearToSrgb8(acc[1] * inv_a);
        dst[oidx + 2U] = LinearToSrgb8(acc[2] * inv_a);
        dst[oidx + 3U] = static_cast<std::uint8_t>(
            std::clamp(static_cast<int>(std::lround(a * 255.0F)), 0, 255));
      } else {
        dst[oidx] = LinearToSrgb8(acc[0]);
        dst[oidx + 1U] = LinearToSrgb8(acc[1]);
        dst[oidx + 2U] = LinearToSrgb8(acc[2]);
      }
    }
  }
  return dst;
}

ImageDimensions ComputeFittedDimensions(std::uint32_t orig_w,
                                        std::uint32_t orig_h,
                                        std::uint32_t max_w,
                                        std::uint32_t max_h) noexcept {
  std::uint32_t target_w = orig_w;
  std::uint32_t target_h = orig_h;
  if (target_w > max_w) {
    const double scaled_h = static_cast<double>(target_h) *
                            static_cast<double>(max_w) /
                            static_cast<double>(target_w);
    target_h = std::max<std::uint32_t>(
        1U, static_cast<std::uint32_t>(std::llround(scaled_h)));
    target_w = max_w;
  }
  if (target_h > max_h) {
    const double scaled_w = static_cast<double>(target_w) *
                            static_cast<double>(max_h) /
                            static_cast<double>(target_h);
    target_w = std::max<std::uint32_t>(
        1U, static_cast<std::uint32_t>(std::llround(scaled_w)));
    target_h = max_h;
  }
  target_w = std::clamp<std::uint32_t>(target_w, 1U, max_w);
  target_h = std::clamp<std::uint32_t>(target_h, 1U, max_h);
  return ImageDimensions{.width = target_w, .height = target_h};
}

struct EncodedCandidate {
  std::string bytes{};
  std::string mime_type{};
};

Result<EncodedCandidate> EncodeInitialCandidate(
    std::span<const std::uint8_t> pixels, std::uint32_t width,
    std::uint32_t height, int channels, bool has_alpha, int jpeg_quality) {
  PIKE_ASSIGN_OR_RETURN(std::string png_bytes,
                        EncodePngBuffer(pixels, width, height, channels));
  if (has_alpha) {
    return EncodedCandidate{.bytes = std::move(png_bytes),
                            .mime_type = "image/png"};
  }
  auto jpg_bytes = EncodeJpegBuffer(pixels, width, height, jpeg_quality);
  if (jpg_bytes.has_value() && jpg_bytes->size() < png_bytes.size()) {
    return EncodedCandidate{.bytes = std::move(*jpg_bytes),
                            .mime_type = "image/jpeg"};
  }
  return EncodedCandidate{.bytes = std::move(png_bytes),
                          .mime_type = "image/png"};
}

std::optional<EncodedCandidate> TryFitJpegQualities(
    std::span<const std::uint8_t> rgb_pixels, std::uint32_t width,
    std::uint32_t height, std::size_t max_base64_bytes, int skip_quality) {
  for (const int q : kFallbackJpegQualities) {
    if (q == skip_quality) {
      continue;
    }
    auto jpg = EncodeJpegBuffer(rgb_pixels, width, height, q);
    if (jpg.has_value() &&
        EstimateBase64Bytes(jpg->size()) < max_base64_bytes) {
      return EncodedCandidate{.bytes = std::move(*jpg),
                              .mime_type = "image/jpeg"};
    }
  }
  return std::nullopt;
}

}  // namespace

Result<ResizedImage> ResizeImageBytes(std::span<const std::uint8_t> bytes,
                                      std::string_view mime_type,
                                      const ImageResizeOptions& options) {
  if (bytes.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "image data is empty");
  }
  if (options.max_width == 0U || options.max_height == 0U ||
      options.max_base64_bytes == 0U) {
    return Fail(ErrorCode::kInvalidArgument,
                "image resize options must have positive limits");
  }

  const auto header_dims = ParseImageDimensions(bytes, mime_type);
  if (header_dims.has_value() &&
      ExceedsDecodeLimits(header_dims->width, header_dims->height)) {
    return Fail(ErrorCode::kInvalidArgument,
                "image dimensions exceed safe decode limit");
  }

  const bool within_base64 =
      EstimateBase64Bytes(bytes.size()) < options.max_base64_bytes;
  if (IsPassthroughVisionMime(mime_type) && header_dims.has_value() &&
      header_dims->width <= options.max_width &&
      header_dims->height <= options.max_height && within_base64) {
    return ResizedImage{
        .bytes = std::string{reinterpret_cast<const char*>(bytes.data()),
                             bytes.size()},
        .mime_type = std::string{mime_type},
        .original_width = header_dims->width,
        .original_height = header_dims->height,
        .width = header_dims->width,
        .height = header_dims->height,
        .was_resized = false,
    };
  }

  if (mime_type == "image/webp") {
    return Fail(ErrorCode::kInvalidArgument, "WebP resizing is not supported");
  }

  PIKE_ASSIGN_OR_RETURN(DecodedImage decoded, DecodeSafeWithStb(bytes));
  const std::uint32_t orig_w = decoded.width;
  const std::uint32_t orig_h = decoded.height;

  // Re-check passthrough in case ParseImageDimensions could not parse a valid
  // non-BMP header that stb_image understood.
  if (IsPassthroughVisionMime(mime_type) && orig_w <= options.max_width &&
      orig_h <= options.max_height && within_base64) {
    return ResizedImage{
        .bytes = std::string{reinterpret_cast<const char*>(bytes.data()),
                             bytes.size()},
        .mime_type = std::string{mime_type},
        .original_width = orig_w,
        .original_height = orig_h,
        .width = orig_w,
        .height = orig_h,
        .was_resized = false,
    };
  }

  const ImageDimensions fitted = ComputeFittedDimensions(
      orig_w, orig_h, options.max_width, options.max_height);
  PIKE_ASSIGN_OR_RETURN(
      std::vector<std::uint8_t> initial_pixels,
      ResizePixels(decoded.pixels, orig_w, orig_h, fitted.width, fitted.height,
                   decoded.channels));

  const int initial_jpeg_q = std::clamp(options.jpeg_quality, 1, 100);
  PIKE_ASSIGN_OR_RETURN(
      EncodedCandidate initial,
      EncodeInitialCandidate(initial_pixels, fitted.width, fitted.height,
                             decoded.channels, decoded.has_alpha,
                             initial_jpeg_q));

  const bool is_bmp = (mime_type == "image/bmp");
  if (EstimateBase64Bytes(initial.bytes.size()) < options.max_base64_bytes) {
    const bool dims_changed =
        (fitted.width != orig_w || fitted.height != orig_h);
    return ResizedImage{
        .bytes = std::move(initial.bytes),
        .mime_type = std::move(initial.mime_type),
        .original_width = orig_w,
        .original_height = orig_h,
        .width = fitted.width,
        .height = fitted.height,
        .was_resized = is_bmp ? dims_changed : true,
    };
  }

  // Fallback path: composite alpha over white if needed, try lower JPEG
  // qualities at current dimensions, then progressively downscale by 0.75x.
  const std::vector<std::uint8_t> orig_rgb =
      decoded.has_alpha ? CompositeRgbaOverWhite(decoded.pixels, orig_w, orig_h)
                        : std::vector<std::uint8_t>{};
  const std::span<const std::uint8_t> source_rgb =
      decoded.has_alpha ? std::span<const std::uint8_t>{orig_rgb}
                        : std::span<const std::uint8_t>{decoded.pixels};

  std::vector<std::uint8_t> cur_rgb =
      decoded.has_alpha
          ? CompositeRgbaOverWhite(initial_pixels, fitted.width, fitted.height)
          : std::move(initial_pixels);
  if (auto fit = TryFitJpegQualities(cur_rgb, fitted.width, fitted.height,
                                     options.max_base64_bytes,
                                     decoded.has_alpha ? -1 : initial_jpeg_q)) {
    const bool dims_changed =
        (fitted.width != orig_w || fitted.height != orig_h);
    return ResizedImage{
        .bytes = std::move(fit->bytes),
        .mime_type = std::move(fit->mime_type),
        .original_width = orig_w,
        .original_height = orig_h,
        .width = fitted.width,
        .height = fitted.height,
        .was_resized = is_bmp ? dims_changed : true,
    };
  }

  std::uint32_t cur_w = fitted.width;
  std::uint32_t cur_h = fitted.height;
  while (cur_w > 1U || cur_h > 1U) {
    std::uint32_t next_w = std::max<std::uint32_t>(
        1U, static_cast<std::uint32_t>(
                std::floor(static_cast<double>(cur_w) * 0.75)));
    std::uint32_t next_h = std::max<std::uint32_t>(
        1U, static_cast<std::uint32_t>(
                std::floor(static_cast<double>(cur_h) * 0.75)));
    if (next_w == cur_w && cur_w > 1U) {
      --next_w;
    }
    if (next_h == cur_h && cur_h > 1U) {
      --next_h;
    }
    cur_w = next_w;
    cur_h = next_h;

    PIKE_ASSIGN_OR_RETURN(
        cur_rgb, ResizePixels(source_rgb, orig_w, orig_h, cur_w, cur_h, 3));
    if (auto fit = TryFitJpegQualities(cur_rgb, cur_w, cur_h,
                                       options.max_base64_bytes, -1)) {
      return ResizedImage{
          .bytes = std::move(fit->bytes),
          .mime_type = std::move(fit->mime_type),
          .original_width = orig_w,
          .original_height = orig_h,
          .width = cur_w,
          .height = cur_h,
          .was_resized = true,
      };
    }
    if (static_cast<std::uint64_t>(cur_w) * static_cast<std::uint64_t>(cur_h) <=
        64U) {
      if (auto png = EncodePngBuffer(cur_rgb, cur_w, cur_h, 3);
          png.has_value() &&
          EstimateBase64Bytes(png->size()) < options.max_base64_bytes) {
        return ResizedImage{
            .bytes = std::move(*png),
            .mime_type = "image/png",
            .original_width = orig_w,
            .original_height = orig_h,
            .width = cur_w,
            .height = cur_h,
            .was_resized = true,
        };
      }
    }
  }

  return Fail(ErrorCode::kInvalidArgument,
              "unable to resize image within max_base64_bytes limit");
}

Result<std::string> TranscodeImageToPng(std::span<const std::uint8_t> bytes,
                                        std::string_view mime_type) {
  if (bytes.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "image data is empty");
  }
  if (mime_type == "image/png") {
    return std::string{reinterpret_cast<const char*>(bytes.data()),
                       bytes.size()};
  }
  if (mime_type == "image/webp") {
    return Fail(ErrorCode::kInvalidArgument,
                "WebP transcoding to PNG is not supported");
  }
  PIKE_ASSIGN_OR_RETURN(DecodedImage decoded, DecodeSafeWithStb(bytes));
  return EncodePngBuffer(decoded.pixels, decoded.width, decoded.height,
                         decoded.channels);
}

Result<std::string> ZlibDecompress(std::span<const std::uint8_t> compressed) {
  if (compressed.empty() ||
      compressed.size() >
          static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    return Fail(ErrorCode::kInvalidArgument,
                "invalid compressed payload length");
  }
  int out_len = 0;
  char* raw =
      stbi_zlib_decode_malloc(reinterpret_cast<const char*>(compressed.data()),
                              static_cast<int>(compressed.size()), &out_len);
  if (raw == nullptr || out_len < 0) {
    if (raw != nullptr) {
      stbi_image_free(raw);
    }
    return Fail(ErrorCode::kInternal, "failed to decompress zlib asset");
  }
  StbiPixels guard{reinterpret_cast<unsigned char*>(raw)};
  return std::string{raw, static_cast<std::size_t>(out_len)};
}

}  // namespace pike
