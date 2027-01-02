#include <doctest/doctest.h>

#include "ImageTestData.hpp"
#include "PropertyTest.hpp"
#include "TestUtils.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/MediaBlobStore.hpp"
#include "pike/support/Sha256.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <vector>

namespace media_blob_store_test {

std::span<const std::uint8_t> AsBytes(std::string_view s) noexcept {
  return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()};
}

std::string MakeAnimatedPng() {
  std::string out;
  out.append("\x89PNG\r\n\x1a\n", 8U);
  pike::test::AppendBE(out, 13U, 4);
  out.append("IHDR", 4U);
  pike::test::AppendBE(out, 2U, 4);
  pike::test::AppendBE(out, 2U, 4);
  out.append("\x08\x02\x00\x00\x00", 5U);
  pike::test::AppendBE(out, 0U, 4);
  // acTL chunk before IDAT marks APNG.
  pike::test::AppendBE(out, 8U, 4);
  out.append("acTL", 4U);
  pike::test::AppendBE(out, 2U, 4);
  pike::test::AppendBE(out, 0U, 4);
  pike::test::AppendBE(out, 0U, 4);
  pike::test::AppendBE(out, 1U, 4);
  out.append("IDAT", 4U);
  out.push_back('\x00');
  pike::test::AppendBE(out, 0U, 4);
  out.append("\x00\x00\x00\x00IEND\xAE\x42\x60\x82", 12U);
  return out;
}

std::string MakeMinimalBmp() {
  std::string out;
  out.append("BM", 2U);
  pike::test::AppendLE(out, 58U, 4);
  pike::test::AppendLE(out, 0U, 4);
  pike::test::AppendLE(out, 54U, 4);
  pike::test::AppendLE(out, 40U, 4);
  pike::test::AppendLE(out, 1U, 4);
  pike::test::AppendLE(out, 1U, 4);
  pike::test::AppendLE(out, 1U, 2);
  pike::test::AppendLE(out, 24U, 2);
  out.append(24U, '\x00');
  out.append(4U, '\x00');
  return out;
}

std::string MakeSimplePdfWithPagesCount(int root_count, int child_count = 0) {
  std::string pdf = "%PDF-1.7\n";
  pdf += "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";
  pdf += "2 0 obj\n<< /Count " + std::to_string(root_count) +
         " /Type /Pages /Kids [3 0 R] >>\nendobj\n";
  if (child_count > 0) {
    pdf += "3 0 obj\n<< /Type /Pages /Count " + std::to_string(child_count) +
           " >>\nendobj\n";
  }
  pdf +=
      "4 0 obj\n<< /Type /Page /Parent 2 0 R /Resources << /Font << >> >> "
      ">>\nendobj\n";
  pdf += "%%EOF\n";
  return pdf;
}

}  // namespace media_blob_store_test

using namespace media_blob_store_test;

TEST_CASE("MediaBlobStore: magic-byte validation and size limits") {
  SUBCASE("accepts PNG, JPEG, GIF, WebP, and PDF") {
    const std::string png = pike::test::MakeMinimalPng(4, 4);
    const std::string jpg = pike::test::MakeMinimalJpeg(8, 6);
    const std::string gif = pike::test::MakeMinimalGif(3, 3);
    const std::string webp = pike::test::MakeMinimalWebpVp8l(5, 5);
    const std::string pdf = MakeSimplePdfWithPagesCount(3);

    CHECK(pike::DetectSupportedMediaMimeType(AsBytes(png)) == "image/png");
    CHECK(pike::DetectSupportedMediaMimeType(AsBytes(jpg)) == "image/jpeg");
    CHECK(pike::DetectSupportedMediaMimeType(AsBytes(gif)) == "image/gif");
    CHECK(pike::DetectSupportedMediaMimeType(AsBytes(webp)) == "image/webp");
    CHECK(pike::DetectSupportedMediaMimeType(AsBytes(pdf)) ==
          "application/pdf");

    const auto v_png = pike::ValidateMediaBytes(AsBytes(png));
    REQUIRE(v_png.has_value());
    CHECK(v_png->mime_type == "image/png");
    CHECK(v_png->sha256 == pike::Sha256Hex(png));
    CHECK(v_png->byte_size == png.size());
    CHECK_FALSE(v_png->page_count.has_value());

    const auto v_pdf = pike::ValidateMediaBytes(AsBytes(pdf));
    REQUIRE(v_pdf.has_value());
    CHECK(v_pdf->mime_type == "application/pdf");
    CHECK(v_pdf->sha256 == pike::Sha256Hex(pdf));
    CHECK(v_pdf->byte_size == pdf.size());
    REQUIRE(v_pdf->page_count.has_value());
    CHECK(*v_pdf->page_count == 3U);
  }

  SUBCASE("rejects APNG, BMP, empty, plain text, and oversized media") {
    CHECK_FALSE(pike::DetectSupportedMediaMimeType(AsBytes(MakeAnimatedPng()))
                    .has_value());
    CHECK_FALSE(pike::DetectSupportedMediaMimeType(AsBytes(MakeMinimalBmp()))
                    .has_value());
    CHECK_FALSE(
        pike::DetectSupportedMediaMimeType(AsBytes("hello world")).has_value());
    CHECK_FALSE(pike::DetectSupportedMediaMimeType({}).has_value());

    const auto empty_res = pike::ValidateMediaBytes({});
    REQUIRE_FALSE(empty_res.has_value());
    CHECK(empty_res.error().code == pike::ErrorCode::kInvalidArgument);

    // Oversized PNG (> 10 MiB) rejected.
    std::string huge_png =
        pike::test::MakeMinimalPng(1, 1, pike::kMaxImageAttachmentBytes + 1U);
    const auto huge_img_res = pike::ValidateMediaBytes(AsBytes(huge_png));
    REQUIRE_FALSE(huge_img_res.has_value());
    CHECK(huge_img_res.error().code == pike::ErrorCode::kInvalidArgument);

    // Oversized PDF (> 20 MiB) rejected.
    std::string huge_pdf = "%PDF-1.7\n";
    huge_pdf.append(pike::kMaxPdfAttachmentBytes, ' ');
    const auto huge_pdf_res = pike::ValidateMediaBytes(AsBytes(huge_pdf));
    REQUIRE_FALSE(huge_pdf_res.has_value());
    CHECK(huge_pdf_res.error().code == pike::ErrorCode::kInvalidArgument);
  }
}

TEST_CASE("MediaBlobStore: reuse and repair preserve content identity") {
  namespace property = pike::test::property;
  enum class Action { kStore, kReplace, kTruncate, kRemove };
  const property::Property<Action> integrity{
      .generate =
          [](property::Rng& rng) { return static_cast<Action>(rng.Below(4)); },
      .run =
          [](const std::vector<Action>& actions) -> std::optional<std::string> {
        pike::test::TempDir tmp;
        pike::MediaBlobStore store{tmp.Path()};
        const std::string original = MakeSimplePdfWithPagesCount(2);
        const std::string replacement = MakeSimplePdfWithPagesCount(3);
        const auto ref = store.StoreBytes(AsBytes(original));
        if (!ref) return "initial store failed";
        const auto path = store.BlobPath(ref->sha256);
        if (!path) return "missing blob path";
        bool intact = true;
        for (const Action action : actions) {
          if (action == Action::kStore) {
            if (store.StoreBytes(AsBytes(original)) != *ref)
              return "store failed";
            intact = true;
          } else if (action == Action::kRemove) {
            std::error_code ec;
            std::filesystem::remove(*path, ec);
            if (ec) return "remove failed";
            intact = false;
          } else {
            const std::string_view bytes =
                action == Action::kReplace
                    ? std::string_view{replacement}
                    : std::string_view{original}.substr(0, 8);
            if (!pike::test::TryWriteFile(*path, bytes))
              return "replacement failed";
            intact = false;
          }
          if (store.Contains(ref->sha256) != intact)
            return "wrong availability";
          const auto read = store.ReadBytes(ref->sha256);
          if (read.has_value() != intact || (read && *read != original)) {
            return "read did not match the original";
          }
        }
        return std::nullopt;
      },
      .print =
          [](Action action) {
            return std::string{
                std::array{"store", "replace", "truncate",
                           "remove"}[static_cast<std::size_t>(action)]};
          }};
  property::Check(integrity);
  property::CheckExhaustive(integrity, {Action::kStore, Action::kReplace,
                                        Action::kTruncate, Action::kRemove});
}

TEST_CASE("MediaBlobStore: oversized stored media is rejected before reading") {
  pike::test::TempDir tmp;
  pike::MediaBlobStore store{tmp.Path()};
  const auto ref = store.StoreBytes(AsBytes(MakeSimplePdfWithPagesCount(1)));
  REQUIRE(ref.has_value());
  const auto path = store.BlobPath(ref->sha256);
  REQUIRE(path.has_value());
  std::error_code ec;
  std::filesystem::resize_file(*path, pike::kMaxPdfAttachmentBytes + 1U, ec);
  REQUIRE_FALSE(ec);
  const auto read = store.ReadBytes(ref->sha256);
  REQUIRE_FALSE(read.has_value());
  CHECK(read.error().code == pike::ErrorCode::kInvalidArgument);
}

TEST_CASE("MediaBlobStore: EstimatePdfPageCount") {
  SUBCASE("prefers root /Pages /Count over smaller intermediate nodes") {
    const std::string pdf = MakeSimplePdfWithPagesCount(12, 4);
    const auto count = pike::EstimatePdfPageCount(AsBytes(pdf));
    REQUIRE(count.has_value());
    CHECK(*count == 12U);
  }

  SUBCASE(
      "falls back to counting /Type /Page leaves when /Count absent or "
      "indirect") {
    const std::string pdf =
        "%PDF-1.5\n"
        "1 0 obj << /Type /Pages /Count 99 0 R >> endobj\n"
        "2 0 obj << /Type /Page /Parent 1 0 R >> endobj\n"
        "3 0 obj << /Type/Page/Parent 1 0 R >> endobj\n"
        "4 0 obj << /Type /Page\n/Parent 1 0 R >> endobj\n"
        "%%EOF\n";
    const auto count = pike::EstimatePdfPageCount(AsBytes(pdf));
    REQUIRE(count.has_value());
    CHECK(*count == 3U);
  }

  SUBCASE("ignores tokens inside comments, literal strings, and streams") {
    const std::string pdf =
        "%PDF-1.7\n"
        "% << /Type /Pages /Count 999 >>\n"
        "1 0 obj << /Title (fake \\) << /Type /Pages /Count 888 >>) >> "
        "endobj\n"
        "2 0 obj << /Length 42 >>\n"
        "stream\n"
        "<< /Type /Pages /Count 777 >> << /Type /Page >>\n"
        "endstream\n"
        "endobj\n"
        "3 0 obj << /Type /Page >> endobj\n"
        "4 0 obj << /Type /Page >> endobj\n"
        "%%EOF\n";
    const auto count = pike::EstimatePdfPageCount(AsBytes(pdf));
    REQUIRE(count.has_value());
    CHECK(*count == 2U);
  }

  SUBCASE("returns nullopt for compressed object streams or non-PDF bytes") {
    const std::string compressed_only =
        "%PDF-1.7\n"
        "1 0 obj << /Type /ObjStm /N 2 /First 10 >>\n"
        "stream\n"
        "\x78\x9c\x01\x02\x03\x04\n"
        "endstream\n"
        "endobj\n";
    CHECK_FALSE(
        pike::EstimatePdfPageCount(AsBytes(compressed_only)).has_value());
    CHECK_FALSE(
        pike::EstimatePdfPageCount(AsBytes("not a pdf at all")).has_value());
  }
}

TEST_CASE(
    "MediaBlobStore: atomic persistence, 0600 permissions, dedup, and "
    "read-back") {
  pike::test::TempDir tmp;
  pike::MediaBlobStore store{tmp.Path()};

  const std::string png = pike::test::MakeMinimalPng(10, 20);
  const auto ref1 = store.StoreBytes(AsBytes(png), "shot.png");
  REQUIRE(ref1.has_value());
  CHECK(ref1->mime_type == "image/png");
  CHECK(ref1->sha256 == pike::Sha256Hex(png));
  CHECK(ref1->byte_size == png.size());
  CHECK(ref1->filename == "shot.png");
  CHECK_FALSE(ref1->page_count.has_value());
  CHECK(store.Contains(ref1->sha256));

  const auto blob_path = store.BlobPath(ref1->sha256);
  REQUIRE(blob_path.has_value());
  pike::test::CheckDirectoryHasPersistedFileWithoutTempArtifacts(
      store.BlobsDir(), *blob_path);

  // Verify 0600 file permissions and 0700 blobs dir permissions.
  struct stat st{};
  REQUIRE(::lstat(blob_path->c_str(), &st) == 0);
  CHECK((st.st_mode & 0777) == 0600);
  const ino_t first_inode = st.st_ino;

  struct stat dst{};
  REQUIRE(::lstat(store.BlobsDir().c_str(), &dst) == 0);
  CHECK((dst.st_mode & 0777) == 0700);

  // Idempotent deduplication: storing identical bytes reuses existing blob.
  const auto ref2 = store.StoreBytes(AsBytes(png), "copy.png");
  REQUIRE(ref2.has_value());
  CHECK(ref2->sha256 == ref1->sha256);
  CHECK(ref2->filename == "copy.png");
  REQUIRE(::lstat(blob_path->c_str(), &st) == 0);
  CHECK(st.st_ino == first_inode);

  // Read back exact bytes.
  const auto read_back = store.ReadBytes(ref1->sha256);
  REQUIRE(read_back.has_value());
  CHECK(*read_back == png);

  // StoreFile reads from disk and derives default filename.
  const std::string pdf = MakeSimplePdfWithPagesCount(5);
  const auto pdf_path = std::filesystem::path{tmp.Path()} / "spec.pdf";
  pike::test::WriteFile(pdf_path, pdf);
  const auto pdf_ref = store.StoreFile(pdf_path.string());
  REQUIRE(pdf_ref.has_value());
  CHECK(pdf_ref->filename == "spec.pdf");
  CHECK(pdf_ref->mime_type == "application/pdf");
  REQUIRE(pdf_ref->page_count.has_value());
  CHECK(*pdf_ref->page_count == 5U);
  const auto pdf_read = store.ReadBytes(pdf_ref->sha256);
  REQUIRE(pdf_read.has_value());
  CHECK(*pdf_read == pdf);

  // Missing blob returns kNotFound.
  const std::string missing_sha(64U, 'a');
  CHECK_FALSE(store.Contains(missing_sha));
  const auto missing = store.ReadBytes(missing_sha);
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().code == pike::ErrorCode::kNotFound);

  // Invalid/traversal sha256 fails with kInvalidArgument.
  const auto bad_sha = store.ReadBytes("../etc/passwd");
  REQUIRE_FALSE(bad_sha.has_value());
  CHECK(bad_sha.error().code == pike::ErrorCode::kInvalidArgument);

  // Wire structs round-trip cleanly through JsonCodec.
  const std::string ref_json = pike::json::ToJsonString(*pdf_ref);
  pike::MediaRef decoded_ref{};
  REQUIRE(pike::json::FromJsonString(ref_json, decoded_ref).has_value());
  CHECK(decoded_ref == *pdf_ref);

  const pike::AttachmentInput att_in{
      .path = pdf_path.string(),
      .mime_type = "application/pdf",
      .filename = "spec.pdf",
  };
  const std::string att_json = pike::json::ToJsonString(att_in);
  pike::AttachmentInput decoded_att{};
  REQUIRE(pike::json::FromJsonString(att_json, decoded_att).has_value());
  CHECK(decoded_att == att_in);
}
