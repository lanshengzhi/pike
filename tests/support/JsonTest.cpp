#include "JsonTestHelpers.hpp"
#include "pike/support/Json.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

namespace {

using namespace pike;
using namespace pike::json;
using namespace pike::test;

}  // namespace

TEST_CASE(
    "Json: round-trip, RFC-8259 control escapes, Writer, RejectUnknownKeys") {
  SUBCASE("scalars, uint64 precision, and owned Value round-trip") {
    const auto doc = ParseDoc(
        R"({"neg":-42,"big":18446744073709551615,"pi":3.5,"ok":true,"nil":null,"s":"hi","arr":[1,"two",false]})");
    REQUIRE(doc.has_value());
    const View r = doc->Root();
    REQUIRE(r.IsObject());
    CHECK(r.GetInt64("neg") == -42);
    CHECK(r.GetUint64("big") == std::numeric_limits<std::uint64_t>::max());
    CHECK_FALSE(r.GetInt64("big").has_value());
    CHECK(r.GetDouble("pi") == doctest::Approx(3.5));
    CHECK(r.GetBool("ok") == true);
    CHECK(r.Find("nil").IsNull());
    CHECK(r.GetString("s") == "hi");
    const View arr = r.Find("arr");
    REQUIRE(arr.IsArray());
    CHECK(arr.Size() == 3U);
    CHECK(arr.At(0).AsInt64() == 1);
    CHECK(arr.At(1).AsString() == "two");
    CHECK(arr.At(2).AsBool() == false);

    const Value own = r.ToValue();
    CHECK(own.GetUint64("big") == std::numeric_limits<std::uint64_t>::max());
    CHECK_FALSE(own.Find("big")->AsInt64().has_value());
    CHECK_FALSE(own.Find("pi")->AsInt64().has_value());
    CHECK_FALSE(own.Find("ok")->AsInt64().has_value());
    CHECK_FALSE(own.Find("s")->AsInt64().has_value());
    CHECK_FALSE(own.Find("nil")->AsInt64().has_value());
    CHECK_FALSE(r.Find("pi").AsInt64().has_value());
    CHECK_FALSE(r.Find("ok").AsInt64().has_value());
    CHECK_FALSE(r.Find("s").AsInt64().has_value());
    const auto rep = Parse(Write(own));
    REQUIRE(rep.has_value());
    CHECK(*rep == own);
  }

  SUBCASE("escapes all ASCII control chars in QuoteString and Writer") {
    std::string ctrl;
    for (int c = 0; c < 0x20; ++c) ctrl.push_back(static_cast<char>(c));
    const std::string q = QuoteString(ctrl);
    for (char ch : q) {
      CAPTURE(static_cast<unsigned>(static_cast<unsigned char>(ch)));
      CHECK(static_cast<unsigned char>(ch) >= 0x20U);
    }
    const auto dec = Parse(q);
    REQUIRE(dec.has_value());
    REQUIRE(dec->AsString() != nullptr);
    CHECK(*dec->AsString() == ctrl);

    Writer w;
    w.BeginObject();
    w.Field("ansi", std::string_view{"\x1b[31mred\x1b[0m\n\t\x01"});
    w.EndObject();
    const std::string out = w.Finish();
    for (char ch : out) {
      CAPTURE(static_cast<unsigned>(static_cast<unsigned char>(ch)));
      CHECK(static_cast<unsigned char>(ch) >= 0x20U);
    }
    const auto p = Parse(out);
    REQUIRE(p.has_value());
    CHECK(p->GetString("ansi") ==
          std::string_view{"\x1b[31mred\x1b[0m\n\t\x01"});
  }

  SUBCASE("Writer helpers, Key binding, pretty, RejectUnknownKeys, parse err") {
    Writer w;
    w.BeginObject();
    w.Field("a", 7);
    w.OptField("absent", std::optional<int>{});
    w.OptField("present", std::optional<std::string>{"yes"});
    w.NullableField("empty", std::optional<std::string>{});
    w.RawField("raw", R"({"nested":[1,2]})");
    w.StrArrayField("tags", {"x", "y"});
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
    const View r = doc->Root();
    CHECK(r.GetInt64("a") == 7);
    CHECK_FALSE(r.Contains("absent"));
    CHECK(r.GetString("present") == "yes");
    CHECK(r.Find("empty").IsNull());
    CHECK(r.Find("raw").Find("nested").At(1).AsInt64() == 2);
    CHECK(r.Find("tags").At(0).AsString() == "x");
    CHECK(r.GetInt64("num") == 42);
    CHECK(r.Find("nil").IsNull());
    CHECK(r.Find("obj").GetBool("flag") == true);
    REQUIRE(r.Find("arr").IsArray());
    CHECK(r.Find("arr").Size() == 2U);
    CHECK(r.Find("arr").At(0).AsString() == "a");
    CHECK(r.Find("arr").At(1).AsString() == "b");
    CheckHas(WritePretty(Value::MakeObject({{"k", 1}})), "\n");

    const auto d2 = ParseDoc(R"({"a":1,"b":2})");
    REQUIRE(d2.has_value());
    constexpr std::array<std::string_view, 2> kA = {"a", "b"};
    constexpr std::array<std::string_view, 1> kS = {"a"};
    CHECK(d2->Root().RejectUnknownKeys(kA).has_value());
    CheckErr(d2->Root().RejectUnknownKeys(kS), ErrorCode::kInvalidArgument);
    CheckErr(ParseDoc("{not json"), ErrorCode::kInvalidArgument);
  }
}
