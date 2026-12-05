#include "JsonTestHelpers.hpp"
#include "pike/support/JsonCodec.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace {

using namespace pike;
using namespace pike::json;
using namespace pike::test;

struct InnerRec {
  std::string label{};
  std::int32_t count{7};
  bool enabled{true};
  bool operator==(const InnerRec&) const = default;
  static constexpr auto JsonFields() {
    return std::tuple{Field("label", &InnerRec::label, {.required = true}),
                      Field("count", &InnerRec::count),
                      Field("enabled", &InnerRec::enabled)};
  }
};

struct OuterRec {
  std::string name{};
  std::int64_t signed_val{-10};
  std::uint64_t unsigned_val{42};
  double ratio{0.5};
  InnerRec inner{};
  bool operator==(const OuterRec&) const = default;
};

enum class ModeKind : std::uint8_t { kFast = 0, kSafe };

struct ContainerRec {
  std::optional<std::string> opt_tag{}, nullable_tag{};
  std::optional<InnerRec> opt_nested{};
  std::string omitted_when_empty{}, nullable_default{"fallback"};
  std::vector<std::string> tags{};
  std::vector<InnerRec> children{};
  std::map<std::string, std::int64_t> counters{};
  std::map<std::string, InnerRec> keyed_children{};
  std::unordered_map<std::string, std::string> labels{};
  ModeKind mode{ModeKind::kFast};
  Value opaque_dom{};
  RawJson raw_payload{};

  static constexpr auto JsonFields() {
    return std::tuple{
        Field("opt_tag", &ContainerRec::opt_tag),
        Field("nullable_tag", &ContainerRec::nullable_tag,
              {.nullable = true, .emit_null = true}),
        Field("opt_nested", &ContainerRec::opt_nested),
        Field("omitted_when_empty", &ContainerRec::omitted_when_empty,
              {.omit_empty = true}),
        Field("nullable_default", &ContainerRec::nullable_default,
              {.nullable = true}),
        Field("tags", &ContainerRec::tags),
        Field("children", &ContainerRec::children),
        Field("counters", &ContainerRec::counters),
        Field("keyed_children", &ContainerRec::keyed_children),
        Field("labels", &ContainerRec::labels),
        Field("mode", &ContainerRec::mode),
        Field("opaque_dom", &ContainerRec::opaque_dom),
        Field("raw_payload", &ContainerRec::raw_payload)};
  }
};

constexpr std::array<std::string_view, 3> kColors = {"red", "green", "blue"};

struct ConstrainedRec {
  std::string name{}, color{"red"};
  std::int64_t offset{0};
  std::uint64_t limit{10};
  std::optional<double> timeout{};
  std::vector<std::string> items{};
  std::optional<bool> background{};
  static constexpr auto JsonFields() {
    return std::tuple{
        Field("name", &ConstrainedRec::name,
              {.required = true, .non_empty = true}),
        Field("color", &ConstrainedRec::color, {.allowed_values = kColors}),
        Field("offset", &ConstrainedRec::offset,
              {.minimum = -100, .maximum = 100}),
        Field("limit", &ConstrainedRec::limit, {.minimum = 1, .maximum = 500}),
        Field("timeout", &ConstrainedRec::timeout,
              {.min_number = 0.5, .max_number = 60.0}),
        Field("items", &ConstrainedRec::items,
              {.min_items = 1, .max_items = 3}),
        Field("background", &ConstrainedRec::background)};
  }
};

struct Leaf {
  std::uint32_t retries{3};
  std::string scope{"prefix"};
  static constexpr auto JsonFields() {
    return std::tuple{
        Field("retries", &Leaf::retries, {.minimum = 0, .maximum = 10}),
        Field("scope", &Leaf::scope, {.allowed_values = kColors})};
  }
};

struct OptOutStructRec {
  static constexpr bool kAllowNonSnakeCase = true;
  std::string parent_id{};
  static constexpr auto JsonFields() {
    return std::tuple{Field("parentId", &OptOutStructRec::parent_id)};
  }
};

struct Root {
  std::string theme{"dark"};
  Leaf nested{};
  std::map<std::string, Leaf> providers{};
  std::vector<Leaf> entries{};
  static constexpr auto JsonFields() {
    return std::tuple{
        Field("theme", &Root::theme), Field("nested", &Root::nested),
        Field("providers", &Root::providers), Field("entries", &Root::entries)};
  }
};

constexpr bool ExclBg(std::string_view k) noexcept { return k != "background"; }

struct BadDup {
  std::string a{}, b{};
  static constexpr auto JsonFields() {
    return std::tuple{Field("same", &BadDup::a), Field("same", &BadDup::b)};
  }
};
struct BadEmpty {
  std::string a{};
  static constexpr auto JsonFields() {
    return std::tuple{Field("", &BadEmpty::a)};
  }
};
struct BadInv {
  std::int64_t n{0};
  static constexpr auto JsonFields() {
    return std::tuple{Field("n", &BadInv::n, {.minimum = 10, .maximum = 5})};
  }
};
struct BadType {
  std::string s{};
  static constexpr auto JsonFields() {
    return std::tuple{Field("s", &BadType::s, {.minimum = 1})};
  }
};

struct EditPair {
  std::string old_text{}, new_text{};
  static constexpr auto JsonFields() {
    return std::tuple{
        Field("old_text", &EditPair::old_text,
              {.description = "Exact text to replace", .required = true}),
        Field("new_text", &EditPair::new_text,
              {.description = "Replacement text", .required = true})};
  }
};

struct ToolArgs {
  std::string path{};
  std::vector<EditPair> edits{};
  std::optional<std::uint64_t> limit{};
  std::optional<double> timeout{};
  std::optional<bool> background{};
  std::optional<std::string> nullable_note{};
  std::string color{"red"};
  std::map<std::string, std::string> headers{};
  static constexpr auto JsonFields() {
    return std::tuple{
        Field("path", &ToolArgs::path,
              {.description = "Target file path",
               .required = true,
               .non_empty = true}),
        Field("edits", &ToolArgs::edits,
              {.description = "Targeted replacements",
               .required = true,
               .min_items = 1,
               .max_items = 50}),
        Field("limit", &ToolArgs::limit,
              {.description = "Max entries", .minimum = 1, .maximum = 1000}),
        Field("timeout", &ToolArgs::timeout,
              {.description = "Timeout seconds",
               .min_number = 0.5,
               .max_number = 1800.0}),
        Field("background", &ToolArgs::background,
              {.description = "Run in background"}),
        Field("nullable_note", &ToolArgs::nullable_note,
              {.description = "Optional note", .nullable = true}),
        Field("color", &ToolArgs::color,
              {.description = "Accent color", .allowed_values = kColors}),
        Field("headers", &ToolArgs::headers,
              {.description = "Extra HTTP headers"})};
  }
};

struct EmptyRec {
  static constexpr auto JsonFields() { return std::tuple{}; }
};

struct EdgeRec {
  std::int32_t small_signed{0};
  std::uint32_t small_unsigned{0};
  float narrow_float{0.0f};
  std::optional<std::string> req_non_null{}, req_nullable{};
  ModeKind mode{ModeKind::kFast};
  static constexpr auto JsonFields() {
    return std::tuple{
        Field("small_signed", &EdgeRec::small_signed),
        Field("small_unsigned", &EdgeRec::small_unsigned),
        Field("narrow_float", &EdgeRec::narrow_float),
        Field("req_non_null", &EdgeRec::req_non_null, {.required = true}),
        Field("req_nullable", &EdgeRec::req_nullable,
              {.required = true, .nullable = true}),
        Field("mode", &EdgeRec::mode, {.description = "Execution mode"})};
  }
};

}  // namespace

template <>
struct pike::json::JsonStruct<OuterRec> {
  static constexpr auto Fields() {
    return std::tuple{Field("name", &OuterRec::name, {.required = true}),
                      Field("signed_val", &OuterRec::signed_val),
                      Field("unsigned_val", &OuterRec::unsigned_val),
                      Field("ratio", &OuterRec::ratio),
                      Field("inner", &OuterRec::inner)};
  }
};

template <>
struct pike::json::JsonValueCodec<ModeKind> {
  static Status Decode(View val, ModeKind& out) {
    const auto s = val.AsString();
    if (!s) return Fail(ErrorCode::kInvalidArgument, "mode must be a string");
    if (*s == "fast") {
      out = ModeKind::kFast;
      return Ok();
    }
    if (*s == "safe") {
      out = ModeKind::kSafe;
      return Ok();
    }
    return Fail(ErrorCode::kInvalidArgument,
                "unknown mode '" + std::string{*s} + "'");
  }
  static void Encode(Writer& w, ModeKind v) {
    w.Elem(v == ModeKind::kSafe ? "safe" : "fast");
  }
  static void WriteSchema(Writer& w, const FieldOptions& o) {
    w.Field("type", "string");
    w.BeginArray("enum");
    w.Elem("fast");
    w.Elem("safe");
    w.EndArray();
    if (!o.description.empty()) w.Field("description", o.description);
  }
};

static_assert(JsonWireStruct<InnerRec> && JsonWireStruct<OuterRec>);
static_assert(IsValidWireStruct<InnerRec>() && IsValidWireStruct<OuterRec>());
static_assert(IsValidWireStruct<EmptyRec>());
static_assert(!IsValidWireStruct<BadDup>() && !IsValidWireStruct<BadEmpty>() &&
              !IsValidWireStruct<BadInv>() && !IsValidWireStruct<BadType>());

TEST_CASE("JsonCodec: round-trip, containers, policies, constraints, schema") {
  SUBCASE("scalars, defaults, nested structs, and required-field diagnostics") {
    OuterRec in{.name = "alpha",
                .signed_val = -9'000'000'000LL,
                .unsigned_val = std::numeric_limits<std::uint64_t>::max(),
                .ratio = 2.25,
                .inner = {.label = "child", .count = -3, .enabled = false}};
    Writer w;
    ToJson(w, in);
    const std::string enc = w.Finish();
    CHECK(enc == ToJsonString(in));
    const auto dec = FromJsonString<OuterRec>(enc);
    REQUIRE(dec.has_value());
    CHECK(*dec == in);

    const auto def = FromJsonString<OuterRec>(
        R"({"name":"defaults","inner":{"label":"ok"}})");
    REQUIRE(def.has_value());
    CHECK(def->name == "defaults");
    CHECK(def->signed_val == -10);
    CHECK(def->unsigned_val == 42U);
    CHECK(def->ratio == doctest::Approx(0.5));
    CHECK(def->inner == InnerRec{.label = "ok", .count = 7, .enabled = true});

    for (const auto& [raw, needle] :
         std::array<std::pair<const char*, const char*>, 2>{
             {{R"({"inner":{"label":"ok"}})", "name"},
              {R"({"name":"x","inner":{}})", "inner.label"}}}) {
      CAPTURE(raw);
      const auto r = FromJsonString<OuterRec>(raw);
      CheckErr(r, ErrorCode::kInvalidArgument);
      CheckHas(r.error().message, needle);
    }
  }

  SUBCASE(
      "optionals, nullable, omit_empty, containers, Value, RawJson, custom") {
    ContainerRec in;
    in.opt_tag = "v1";
    in.opt_nested = {.label = "opt", .count = 2, .enabled = true};
    in.nullable_default = "custom";
    in.tags = {"one", "two"};
    in.children = {{.label = "c0", .count = 0, .enabled = true},
                   {.label = "c1", .count = 1, .enabled = false}};
    in.counters = {{"a", -1}, {"b", 99}};
    in.keyed_children = {
        {"first", {.label = "k1", .count = 5, .enabled = true}}};
    in.labels = {{"env", "prod"}};
    in.mode = ModeKind::kSafe;
    in.opaque_dom = Value::MakeObject({{"nested", 123}});
    in.raw_payload = RawJson{R"([1,true,"raw"])"};

    const std::string enc = ToJsonString(in);
    const auto doc = ParseDoc(enc);
    REQUIRE(doc.has_value());
    CHECK(doc->Root().Find("nullable_tag").IsNull());
    CHECK_FALSE(doc->Root().Contains("omitted_when_empty"));
    CHECK(doc->Root().GetString("mode") == "safe");

    in.opt_tag.reset();
    const auto no_opt = ParseDoc(ToJsonString(in));
    REQUIRE(no_opt.has_value());
    CHECK_FALSE(no_opt->Root().Contains("opt_tag"));
    CHECK(no_opt->Root().Find("nullable_tag").IsNull());

    const auto dec = FromJsonString<ContainerRec>(enc);
    REQUIRE(dec.has_value());
    CHECK(dec->opt_tag == "v1");
    CHECK_FALSE(dec->nullable_tag.has_value());
    REQUIRE(dec->opt_nested.has_value());
    CHECK(*dec->opt_nested == *in.opt_nested);
    CHECK(dec->nullable_default == "custom");
    CHECK(dec->tags == in.tags);
    CHECK(dec->children == in.children);
    CHECK(dec->counters == in.counters);
    CHECK(dec->keyed_children == in.keyed_children);
    CHECK(dec->labels == in.labels);
    CHECK(dec->mode == ModeKind::kSafe);
    CHECK(dec->opaque_dom.GetInt64("nested") == 123);
    CHECK(dec->raw_payload.str == R"([1,true,"raw"])");

    ContainerRec pre;
    pre.opt_tag = "old";
    pre.nullable_default = "modified";
    REQUIRE(
        FromJsonString(
            R"({"opt_tag":null,"nullable_default":null,"mode":"fast"})", pre)
            .has_value());
    CHECK_FALSE(pre.opt_tag.has_value());
    CHECK(pre.nullable_default == "fallback");
    CHECK(pre.mode == ModeKind::kFast);

    const auto be = FromJsonString<ContainerRec>(R"({"mode":"turbo"})");
    CheckErr(be, ErrorCode::kInvalidArgument);
    CheckHas(be.error().message, "mode");
    const auto bv = FromJsonString<ContainerRec>(
        R"({"children":[{"label":"ok"},{"count":1}]})");
    CHECK_FALSE(bv.has_value());
    CheckHas(bv.error().message, "children[1].label");

    Writer emb;
    emb.BeginObject();
    emb.Field("type", "event");
    ToJsonFields(emb, InnerRec{.label = "emb", .count = 9});
    emb.EndObject();
    const auto ed = ParseDoc(emb.Finish());
    REQUIRE(ed.has_value());
    CHECK(ed->Root().GetString("type") == "event");
    CHECK(ed->Root().GetString("label") == "emb");
    CHECK(ed->Root().GetInt64("count") == 9);
  }

  SUBCASE(
      "unknown-key policies, warnings, constraints, and include_root_field") {
    for (const auto& [raw, needle] :
         std::array<std::pair<const char*, const char*>, 2>{
             {{R"({"theme":"light","bogus":1})", "bogus"},
              {R"({"nested":{"retries":2,"extra":true}})", "nested.extra"}}}) {
      CAPTURE(raw);
      const auto r = FromJsonString<Root>(raw);
      CheckErr(r, ErrorCode::kInvalidArgument);
      CheckHas(r.error().message, needle);
    }

    const auto ign = FromJsonString<Root>(
        R"({"theme":"light","bogus":1,"nested":{"retries":4,"extra":true}})",
        {.unknown_keys = UnknownKeyPolicy::kIgnore});
    REQUIRE(ign.has_value());
    CHECK(ign->theme == "light");
    CHECK(ign->nested.retries == 4U);

    constexpr std::array<std::string_view, 1> kIgn = {"$schema"};
    std::vector<DecodeWarning> ws;
    const auto wr = FromJsonString<Root>(
        R"({"$schema":"https://pike.example/s.json","theme":"nord","unknown_top":123,
            "nested":{"retries":999,"bad_nested":true},
            "providers":{"openai":{"retries":5,"unknown_prov":"x"}},
            "entries":[{"retries":"not_a_number","extra_elem":1}]})",
        {.unknown_keys = UnknownKeyPolicy::kWarn,
         .invalid_fields = InvalidFieldPolicy::kWarnAndKeepDefault,
         .ignored_root_keys = kIgn,
         .warnings = &ws});
    REQUIRE(wr.has_value());
    CHECK(wr->theme == "nord");
    CHECK(wr->nested.retries == 3U);
    CHECK(wr->providers.at("openai").retries == 5U);
    REQUIRE(wr->entries.size() == 1U);
    CHECK(wr->entries[0].retries == 3U);
    auto has_w = [&](DecodeWarningKind k, std::string_view p) {
      return std::ranges::any_of(
          ws, [&](const auto& w) { return w.kind == k && w.path == p; });
    };
    CHECK_FALSE(has_w(DecodeWarningKind::kUnknownKey, "$schema"));
    for (const auto& [k, p] :
         std::array<std::pair<DecodeWarningKind, const char*>, 6>{
             {{DecodeWarningKind::kUnknownKey, "unknown_top"},
              {DecodeWarningKind::kUnknownKey, "nested.bad_nested"},
              {DecodeWarningKind::kInvalidField, "nested.retries"},
              {DecodeWarningKind::kUnknownKey, "providers.openai.unknown_prov"},
              {DecodeWarningKind::kUnknownKey, "entries[0].extra_elem"},
              {DecodeWarningKind::kInvalidField, "entries[0].retries"}}}) {
      CAPTURE(p);
      CHECK(has_w(k, p));
    }

    const auto ok = FromJsonString<ConstrainedRec>(
        R"({"name":"job","color":"green","offset":-50,"limit":25,"timeout":12.5,"items":["a","b"]})");
    REQUIRE(ok.has_value());
    CHECK(ok->name == "job");
    CHECK(ok->color == "green");
    CHECK(ok->offset == -50);
    CHECK(ok->limit == 25U);
    CHECK(ok->timeout == doctest::Approx(12.5));
    CHECK(ok->items.size() == 2U);

    for (const char* bad :
         {R"({"name":""})", R"({"name":"ok","color":"yellow"})",
          R"({"name":"ok","offset":-101})", R"({"name":"ok","offset":101})",
          R"({"name":"ok","limit":0})", R"({"name":"ok","limit":501})",
          R"({"name":"ok","timeout":0.1})", R"({"name":"ok","timeout":61.0})",
          R"({"name":"ok","items":[]})",
          R"({"name":"ok","items":["1","2","3","4"]})"}) {
      CAPTURE(bad);
      CHECK_FALSE(FromJsonString<ConstrainedRec>(bad).has_value());
    }

    const DecodePolicy gated{.unknown_keys = UnknownKeyPolicy::kReject,
                             .include_root_field = ExclBg};
    CHECK(
        FromJsonString<ConstrainedRec>(R"({"name":"ok"})", gated).has_value());
    const auto blk = FromJsonString<ConstrainedRec>(
        R"({"name":"ok","background":true})", gated);
    CHECK_FALSE(blk.has_value());
    CheckHas(blk.error().message, "background");
  }

  SUBCASE("BuildJsonSchema, empty/edge structs, overflow, pretty, and hooks") {
    const auto doc = ParseDoc(BuildJsonSchema<ToolArgs>());
    REQUIRE(doc.has_value());
    const View root = doc->Root();
    CHECK(root.GetString("type") == "object");
    CHECK(root.GetBool("additionalProperties") == false);
    const View req = root.Find("required"), props = root.Find("properties");
    REQUIRE(req.IsArray());
    REQUIRE(req.Size() == 2U);
    CHECK(req.At(0).AsString() == "path");
    CHECK(req.At(1).AsString() == "edits");
    REQUIRE(props.IsObject());

    const View ps = props.Find("path"), es = props.Find("edits"),
               is = es.Find("items"), ls = props.Find("limit"),
               ts = props.Find("timeout"), ns = props.Find("nullable_note"),
               cs = props.Find("color"), hs = props.Find("headers");
    CHECK(ps.GetString("type") == "string");
    CHECK(ps.GetString("description") == "Target file path");
    CHECK(ps.GetUint64("minLength") == 1U);
    CHECK(es.GetString("type") == "array");
    CHECK(es.GetUint64("minItems") == 1U);
    CHECK(es.GetUint64("maxItems") == 50U);
    CHECK(is.GetString("type") == "object");
    CHECK(is.GetBool("additionalProperties") == false);
    CHECK(is.Find("properties").Find("old_text").GetString("type") == "string");
    CHECK(is.Find("required").Size() == 2U);
    CHECK(ls.GetString("type") == "integer");
    CHECK(ls.GetInt64("minimum") == 1);
    CHECK(ls.GetInt64("maximum") == 1000);
    CHECK(ts.GetString("type") == "number");
    CHECK(ts.GetDouble("minimum") == doctest::Approx(0.5));
    CHECK(ts.GetDouble("maximum") == doctest::Approx(1800.0));
    CHECK(props.Find("background").GetString("type") == "boolean");
    REQUIRE(ns.Find("type").IsArray());
    CHECK(ns.Find("type").At(0).AsString() == "string");
    CHECK(ns.Find("type").At(1).AsString() == "null");
    CHECK(cs.GetString("type") == "string");
    REQUIRE(cs.Find("enum").IsArray());
    CHECK(cs.Find("enum").Size() == 3U);
    CHECK(cs.Find("enum").At(0).AsString() == "red");
    CHECK(hs.GetString("type") == "object");
    CHECK(hs.Find("additionalProperties").GetString("type") == "string");

    const auto gd =
        ParseDoc(BuildJsonSchema<ToolArgs>({.include_root_field = ExclBg}));
    REQUIRE(gd.has_value());
    CHECK_FALSE(gd->Root().Find("properties").Contains("background"));
    CHECK(gd->Root().Find("properties").Contains("path"));

    CHECK(ToJsonString(EmptyRec{}) == "{}");
    CHECK(FromJsonString<EmptyRec>("{}").has_value());
    CHECK_FALSE(FromJsonString<EmptyRec>(R"({"x":1})").has_value());
    const auto ems = ParseDoc(BuildJsonSchema<EmptyRec>());
    REQUIRE(ems.has_value());
    CHECK(ems->Root().GetString("type") == "object");
    CHECK(ems->Root().Find("properties").Size() == 0U);
    CHECK(ems->Root().Find("required").Size() == 0U);

    for (
        const char* bad :
        {R"({"req_non_null":"a","req_nullable":null,"small_signed":3000000000})",
         R"({"req_non_null":"a","req_nullable":null,"small_unsigned":5000000000})",
         R"({"req_non_null":"a","req_nullable":null,"small_unsigned":-1})",
         R"({"req_non_null":"a","req_nullable":null,"narrow_float":1e300})",
         R"({"req_non_null":"a","req_nullable":null,"narrow_float":-1e300})",
         R"({"req_non_null":null,"req_nullable":null})"}) {
      CAPTURE(bad);
      CHECK_FALSE(FromJsonString<EdgeRec>(bad).has_value());
    }
    const auto ok = FromJsonString<EdgeRec>(
        R"({"req_non_null":"ok","req_nullable":null,"narrow_float":1.5})");
    REQUIRE(ok.has_value());
    CHECK(ok->narrow_float == doctest::Approx(1.5f));
    CHECK(ok->req_non_null == "ok");
    CHECK_FALSE(ok->req_nullable.has_value());
    CheckHas(ToPrettyJsonString(*ok), "\n");

    Writer w;
    w.BeginObject();
    ToJsonField(w, "edge", *ok);
    w.EndObject();
    const auto wrp = ParseDoc(w.Finish());
    REQUIRE(wrp.has_value());
    CHECK(wrp->Root().Find("edge").GetString("req_non_null") == "ok");

    const auto eds = ParseDoc(BuildJsonSchema<EdgeRec>());
    REQUIRE(eds.has_value());
    const View ms = eds->Root().Find("properties").Find("mode");
    CHECK(ms.GetString("type") == "string");
    CHECK(ms.GetString("description") == "Execution mode");
    REQUIRE(ms.Find("enum").IsArray());
    CHECK(ms.Find("enum").Size() == 2U);
  }

  SUBCASE("compile-time snake_case key enforcement and explicit opt-out") {
    struct BadCamelRec {
      std::string model_id{};
      static constexpr auto JsonFields() {
        return std::tuple{Field("modelId", &BadCamelRec::model_id)};
      }
    };
    struct BadDoubleUnderscoreRec {
      std::string x{};
      static constexpr auto JsonFields() {
        return std::tuple{Field("a__b", &BadDoubleUnderscoreRec::x)};
      }
    };
    struct BadLeadingUnderscoreRec {
      std::string x{};
      static constexpr auto JsonFields() {
        return std::tuple{Field("_x", &BadLeadingUnderscoreRec::x)};
      }
    };
    struct OptOutFieldRec {
      std::string model_id{};
      static constexpr auto JsonFields() {
        return std::tuple{Field("modelId", &OptOutFieldRec::model_id,
                                {.allow_non_snake_case = true})};
      }
    };
    static_assert(!IsValidWireStruct<BadCamelRec>());
    static_assert(!IsValidWireStruct<BadDoubleUnderscoreRec>());
    static_assert(!IsValidWireStruct<BadLeadingUnderscoreRec>());
    static_assert(IsValidWireStruct<OptOutFieldRec>());
    static_assert(IsValidWireStruct<OptOutStructRec>());
    CHECK(ToJsonString(OptOutStructRec{.parent_id = "p1"}) ==
          R"({"parentId":"p1"})");
  }
}
