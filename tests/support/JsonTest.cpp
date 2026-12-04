#include "pike/support/Json.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

namespace {

using pike::json::Array;
using pike::json::Doc;
using pike::json::Object;
using pike::json::Parse;
using pike::json::ParseDoc;
using pike::json::QuoteString;
using pike::json::RawJson;
using pike::json::Value;
using pike::json::View;
using pike::json::Write;
using pike::json::WritePretty;
using pike::json::Writer;

}  // namespace

TEST_CASE(
    "Json parses and round-trips scalars, containers, and uint64 precision") {
  constexpr std::string_view kInput =
      R"({"neg":-42,"big":18446744073709551615,"pi":3.5,"ok":true,"nil":null,"s":"hi","arr":[1,"two",false]})";
  const auto doc = ParseDoc(kInput);
  REQUIRE(doc.has_value());
  const View root = doc->Root();
  REQUIRE(root.IsObject());
  CHECK(root.GetInt64("neg") == -42);
  CHECK(root.GetUint64("big") == std::numeric_limits<std::uint64_t>::max());
  CHECK_FALSE(root.GetInt64("big").has_value());
  CHECK(root.GetDouble("pi") == doctest::Approx(3.5));
  CHECK(root.GetBool("ok") == true);
  CHECK(root.Find("nil").IsNull());
  CHECK(root.GetString("s") == "hi");

  const View arr = root.Find("arr");
  REQUIRE(arr.IsArray());
  CHECK(arr.Size() == 3U);
  CHECK(arr.At(0).AsInt64() == 1);
  CHECK(arr.At(1).AsString() == "two");
  CHECK(arr.At(2).AsBool() == false);

  const Value owned = root.ToValue();
  CHECK(owned.GetUint64("big") == std::numeric_limits<std::uint64_t>::max());
  const auto reparsed = Parse(Write(owned));
  REQUIRE(reparsed.has_value());
  CHECK(*reparsed == owned);
}

TEST_CASE("Json escapes all RFC-8259 ASCII control characters") {
  std::string ctrl;
  for (int c = 0; c < 0x20; ++c) {
    ctrl.push_back(static_cast<char>(c));
  }
  const std::string quoted = QuoteString(ctrl);
  for (const char ch : quoted) {
    CAPTURE(static_cast<unsigned int>(static_cast<unsigned char>(ch)));
    CHECK(static_cast<unsigned char>(ch) >= 0x20U);
  }
  const auto decoded = Parse(quoted);
  REQUIRE(decoded.has_value());
  REQUIRE(decoded->AsString() != nullptr);
  CHECK(*decoded->AsString() == ctrl);

  Writer w;
  w.BeginObject();
  w.Field("ansi", std::string_view{"\x1b[31mred\x1b[0m\n\t\x01"});
  w.EndObject();
  const std::string out = w.Finish();
  for (const char ch : out) {
    CAPTURE(static_cast<unsigned int>(static_cast<unsigned char>(ch)));
    CHECK(static_cast<unsigned char>(ch) >= 0x20U);
  }
  const auto parsed = Parse(out);
  REQUIRE(parsed.has_value());
  CHECK(parsed->GetString("ansi") ==
        std::string_view{"\x1b[31mred\x1b[0m\n\t\x01"});
}

TEST_CASE(
    "Json Writer supports optional, nullable, raw fragments, and pretty "
    "output") {
  Writer w;
  w.BeginObject();
  w.Field("a", 7);
  w.OptField("absent", std::optional<int>{});
  w.OptField("present", std::optional<std::string>{"yes"});
  w.NullableField("empty", std::optional<std::string>{});
  w.RawField("raw", R"({"nested":[1,2]})");
  w.StrArrayField("tags", {"x", "y"});
  w.EndObject();

  const auto doc = ParseDoc(w.Finish());
  REQUIRE(doc.has_value());
  const View root = doc->Root();
  CHECK(root.GetInt64("a") == 7);
  CHECK_FALSE(root.Contains("absent"));
  CHECK(root.GetString("present") == "yes");
  CHECK(root.Find("empty").IsNull());
  CHECK(root.Find("raw").Find("nested").At(1).AsInt64() == 2);
  CHECK(root.Find("tags").At(0).AsString() == "x");

  const std::string pretty = WritePretty(Value::MakeObject({{"k", 1}}));
  CHECK(pretty.find('\n') != std::string::npos);
}

TEST_CASE(
    "Json View enforces RejectUnknownKeys and reports parse errors cleanly") {
  const auto doc = ParseDoc(R"({"a":1,"b":2})");
  REQUIRE(doc.has_value());
  constexpr std::array<std::string_view, 2> kAllowed = {"a", "b"};
  CHECK(doc->Root().RejectUnknownKeys(kAllowed).has_value());
  constexpr std::array<std::string_view, 1> kStrict = {"a"};
  const auto bad = doc->Root().RejectUnknownKeys(kStrict);
  CHECK_FALSE(bad.has_value());
  CHECK(bad.error().code == pike::ErrorCode::kInvalidArgument);

  const auto malformed = ParseDoc("{not json");
  CHECK_FALSE(malformed.has_value());
  CHECK(malformed.error().code == pike::ErrorCode::kInvalidArgument);
}

TEST_CASE("Json Writer Key binds subsequent element or container to object") {
  Writer w;
  w.BeginObject();
  w.Key("num");
  w.Elem(42);
  w.Key("nil");
  w.NullElem();
  w.Key("obj");
  w.BeginObject();
  w.Key("flag");
  w.Elem(true);
  w.EndObject();
  w.Key("arr");
  w.BeginArray();
  w.Elem("a");
  w.Elem("b");
  w.EndArray();
  w.EndObject();

  const auto doc = ParseDoc(w.Finish());
  REQUIRE(doc.has_value());
  const View root = doc->Root();
  CHECK(root.GetInt64("num") == 42);
  CHECK(root.Find("nil").IsNull());
  CHECK(root.Find("obj").GetBool("flag") == true);
  REQUIRE(root.Find("arr").IsArray());
  CHECK(root.Find("arr").Size() == 2U);
  CHECK(root.Find("arr").At(0).AsString() == "a");
  CHECK(root.Find("arr").At(1).AsString() == "b");
}
