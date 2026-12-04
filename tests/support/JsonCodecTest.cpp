#include "pike/support/JsonCodec.hpp"

#include <doctest/doctest.h>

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

struct InnerRecord {
  std::string label{};
  std::int32_t count{7};
  bool enabled{true};

  bool operator==(const InnerRecord&) const = default;

  static constexpr auto JsonFields() {
    return std::tuple{
        pike::json::Field("label", &InnerRecord::label, {.required = true}),
        pike::json::Field("count", &InnerRecord::count),
        pike::json::Field("enabled", &InnerRecord::enabled),
    };
  }
};

struct OuterRecord {
  std::string name{};
  std::int64_t signed_val{-10};
  std::uint64_t unsigned_val{42};
  double ratio{0.5};
  InnerRecord inner{};

  bool operator==(const OuterRecord&) const = default;
};

}  // namespace

template <>
struct pike::json::JsonStruct<OuterRecord> {
  static constexpr auto Fields() {
    return std::tuple{
        Field("name", &OuterRecord::name, {.required = true}),
        Field("signed_val", &OuterRecord::signed_val),
        Field("unsigned_val", &OuterRecord::unsigned_val),
        Field("ratio", &OuterRecord::ratio),
        Field("inner", &OuterRecord::inner),
    };
  }
};

static_assert(pike::json::JsonWireStruct<InnerRecord>);
static_assert(pike::json::JsonWireStruct<OuterRecord>);
static_assert(pike::json::IsValidWireStruct<InnerRecord>());
static_assert(pike::json::IsValidWireStruct<OuterRecord>());

TEST_CASE(
    "JsonCodec round-trips scalars, defaults, and nested Wire Structs via "
    "Writer") {
  OuterRecord input{
      .name = "alpha",
      .signed_val = -9'000'000'000LL,
      .unsigned_val = std::numeric_limits<std::uint64_t>::max(),
      .ratio = 2.25,
      .inner =
          InnerRecord{
              .label = "child",
              .count = -3,
              .enabled = false,
          },
  };

  pike::json::Writer writer;
  pike::json::ToJson(writer, input);
  const std::string encoded = writer.Finish();
  CHECK(encoded == pike::json::ToJsonString(input));

  const auto decoded = pike::json::FromJsonString<OuterRecord>(encoded);
  REQUIRE(decoded.has_value());
  CHECK(*decoded == input);

  // Omitted non-required fields preserve C++ default member initializers.
  const auto defaulted = pike::json::FromJsonString<OuterRecord>(
      R"({"name":"defaults","inner":{"label":"ok"}})");
  REQUIRE(defaulted.has_value());
  CHECK(defaulted->name == "defaults");
  CHECK(defaulted->signed_val == -10);
  CHECK(defaulted->unsigned_val == 42U);
  CHECK(defaulted->ratio == doctest::Approx(0.5));
  CHECK(defaulted->inner.label == "ok");
  CHECK(defaulted->inner.count == 7);
  CHECK(defaulted->inner.enabled == true);

  // Missing required field fails cleanly with ErrorCode::kInvalidArgument.
  const auto missing =
      pike::json::FromJsonString<OuterRecord>(R"({"inner":{"label":"ok"}})");
  CHECK_FALSE(missing.has_value());
  CHECK(missing.error().code == pike::ErrorCode::kInvalidArgument);
  CHECK(missing.error().message.find("name") != std::string::npos);

  // Missing nested required field includes dotted path in error diagnostic.
  const auto missing_nested =
      pike::json::FromJsonString<OuterRecord>(R"({"name":"x","inner":{}})");
  CHECK_FALSE(missing_nested.has_value());
  CHECK(missing_nested.error().code == pike::ErrorCode::kInvalidArgument);
  CHECK(missing_nested.error().message.find("inner.label") !=
        std::string::npos);
}

namespace {

enum class ModeKind : std::uint8_t {
  kFast = 0,
  kSafe,
};

struct ContainerRecord {
  std::optional<std::string> opt_tag{};
  std::optional<std::string> nullable_tag{};
  std::optional<InnerRecord> opt_nested{};
  std::string omitted_when_empty{};
  std::string nullable_default{"fallback"};
  std::vector<std::string> tags{};
  std::vector<InnerRecord> children{};
  std::map<std::string, std::int64_t> counters{};
  std::map<std::string, InnerRecord> keyed_children{};
  std::unordered_map<std::string, std::string> labels{};
  ModeKind mode{ModeKind::kFast};
  pike::json::Value opaque_dom{};
  pike::json::RawJson raw_payload{};

  static constexpr auto JsonFields() {
    return std::tuple{
        pike::json::Field("opt_tag", &ContainerRecord::opt_tag),
        pike::json::Field("nullable_tag", &ContainerRecord::nullable_tag,
                          {.nullable = true, .emit_null = true}),
        pike::json::Field("opt_nested", &ContainerRecord::opt_nested),
        pike::json::Field("omitted_when_empty",
                          &ContainerRecord::omitted_when_empty,
                          {.omit_empty = true}),
        pike::json::Field("nullable_default",
                          &ContainerRecord::nullable_default,
                          {.nullable = true}),
        pike::json::Field("tags", &ContainerRecord::tags),
        pike::json::Field("children", &ContainerRecord::children),
        pike::json::Field("counters", &ContainerRecord::counters),
        pike::json::Field("keyed_children", &ContainerRecord::keyed_children),
        pike::json::Field("labels", &ContainerRecord::labels),
        pike::json::Field("mode", &ContainerRecord::mode),
        pike::json::Field("opaque_dom", &ContainerRecord::opaque_dom),
        pike::json::Field("raw_payload", &ContainerRecord::raw_payload),
    };
  }
};

}  // namespace

template <>
struct pike::json::JsonValueCodec<ModeKind> {
  static pike::Status Decode(pike::json::View val, ModeKind& out) {
    const auto s = val.AsString();
    if (!s.has_value()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "mode must be a string");
    }
    if (*s == "fast") {
      out = ModeKind::kFast;
      return pike::Ok();
    }
    if (*s == "safe") {
      out = ModeKind::kSafe;
      return pike::Ok();
    }
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "unknown mode '" + std::string{*s} + "'");
  }

  static void Encode(pike::json::Writer& writer, ModeKind val) {
    writer.Elem(val == ModeKind::kSafe ? "safe" : "fast");
  }

  static void WriteSchema(pike::json::Writer& writer,
                          const pike::json::FieldOptions& opts) {
    writer.Field("type", "string");
    writer.BeginArray("enum");
    writer.Elem("fast");
    writer.Elem("safe");
    writer.EndArray();
    if (!opts.description.empty()) {
      writer.Field("description", opts.description);
    }
  }
};

TEST_CASE(
    "JsonCodec supports optionals, nullable, omit_empty, containers, Value, "
    "RawJson, and custom JsonValueCodec") {
  ContainerRecord input;
  input.opt_tag = "v1";
  input.nullable_tag = std::nullopt;
  input.opt_nested = InnerRecord{.label = "opt", .count = 2, .enabled = true};
  input.omitted_when_empty = "";
  input.nullable_default = "custom";
  input.tags = {"one", "two"};
  input.children = {InnerRecord{.label = "c0", .count = 0, .enabled = true},
                    InnerRecord{.label = "c1", .count = 1, .enabled = false}};
  input.counters = {{"a", -1}, {"b", 99}};
  input.keyed_children = {
      {"first", InnerRecord{.label = "k1", .count = 5, .enabled = true}}};
  input.labels = {{"env", "prod"}};
  input.mode = ModeKind::kSafe;
  input.opaque_dom = pike::json::Value::MakeObject({{"nested", 123}});
  input.raw_payload = pike::json::RawJson{R"([1,true,"raw"])"};

  const std::string encoded = pike::json::ToJsonString(input);
  const auto raw_doc = pike::json::ParseDoc(encoded);
  REQUIRE(raw_doc.has_value());
  CHECK(raw_doc->Root().Find("nullable_tag").IsNull());
  CHECK_FALSE(raw_doc->Root().Contains("omitted_when_empty"));
  CHECK(raw_doc->Root().GetString("mode") == "safe");

  // Absent optional is omitted when emit_null == false.
  input.opt_tag.reset();
  const auto encoded_no_opt =
      pike::json::ParseDoc(pike::json::ToJsonString(input));
  REQUIRE(encoded_no_opt.has_value());
  CHECK_FALSE(encoded_no_opt->Root().Contains("opt_tag"));
  CHECK(encoded_no_opt->Root().Find("nullable_tag").IsNull());

  const auto decoded = pike::json::FromJsonString<ContainerRecord>(encoded);
  REQUIRE(decoded.has_value());
  CHECK(decoded->opt_tag == "v1");
  CHECK_FALSE(decoded->nullable_tag.has_value());
  REQUIRE(decoded->opt_nested.has_value());
  CHECK(*decoded->opt_nested == *input.opt_nested);
  CHECK(decoded->nullable_default == "custom");
  CHECK(decoded->tags == input.tags);
  CHECK(decoded->children == input.children);
  CHECK(decoded->counters == input.counters);
  CHECK(decoded->keyed_children == input.keyed_children);
  CHECK(decoded->labels == input.labels);
  CHECK(decoded->mode == ModeKind::kSafe);
  CHECK(decoded->opaque_dom.GetInt64("nested") == 123);
  CHECK(decoded->raw_payload.str == R"([1,true,"raw"])");

  // Explicit null resets optional fields and restores default on nullable
  // non-optional fields.
  ContainerRecord prefilled;
  prefilled.opt_tag = "old";
  prefilled.nullable_default = "modified";
  const auto st = pike::json::FromJsonString(
      R"({"opt_tag":null,"nullable_default":null,"mode":"fast"})", prefilled);
  REQUIRE(st.has_value());
  CHECK_FALSE(prefilled.opt_tag.has_value());
  CHECK(prefilled.nullable_default == "fallback");
  CHECK(prefilled.mode == ModeKind::kFast);

  // Invalid custom enum reports path + error message.
  const auto bad_enum =
      pike::json::FromJsonString<ContainerRecord>(R"({"mode":"turbo"})");
  CHECK_FALSE(bad_enum.has_value());
  CHECK(bad_enum.error().code == pike::ErrorCode::kInvalidArgument);
  CHECK(bad_enum.error().message.find("mode") != std::string::npos);

  // Nested vector element error includes indexed path.
  const auto bad_vec = pike::json::FromJsonString<ContainerRecord>(
      R"({"children":[{"label":"ok"},{"count":1}]})");
  CHECK_FALSE(bad_vec.has_value());
  CHECK(bad_vec.error().message.find("children[1].label") != std::string::npos);

  // ToJsonFields embeds struct fields into an outer object without extra
  // allocations.
  pike::json::Writer embedded;
  embedded.BeginObject();
  embedded.Field("type", "event");
  pike::json::ToJsonFields(embedded, InnerRecord{.label = "emb", .count = 9});
  embedded.EndObject();
  const auto emb_doc = pike::json::ParseDoc(embedded.Finish());
  REQUIRE(emb_doc.has_value());
  CHECK(emb_doc->Root().GetString("type") == "event");
  CHECK(emb_doc->Root().GetString("label") == "emb");
  CHECK(emb_doc->Root().GetInt64("count") == 9);
}

namespace {

constexpr std::array<std::string_view, 3> kColorValues = {"red", "green",
                                                          "blue"};

struct ConstrainedRecord {
  std::string name{};
  std::string color{"red"};
  std::int64_t offset{0};
  std::uint64_t limit{10};
  std::optional<double> timeout{};
  std::vector<std::string> items{};
  std::optional<bool> background{};

  static constexpr auto JsonFields() {
    return std::tuple{
        pike::json::Field("name", &ConstrainedRecord::name,
                          {.required = true, .non_empty = true}),
        pike::json::Field("color", &ConstrainedRecord::color,
                          {.allowed_values = kColorValues}),
        pike::json::Field("offset", &ConstrainedRecord::offset,
                          {.minimum = -100, .maximum = 100}),
        pike::json::Field("limit", &ConstrainedRecord::limit,
                          {.minimum = 1, .maximum = 500}),
        pike::json::Field("timeout", &ConstrainedRecord::timeout,
                          {.min_number = 0.5, .max_number = 60.0}),
        pike::json::Field("items", &ConstrainedRecord::items,
                          {.min_items = 1, .max_items = 3}),
        pike::json::Field("background", &ConstrainedRecord::background),
    };
  }
};

struct SettingsLikeLeaf {
  std::uint32_t retries{3};
  std::string scope{"prefix"};

  static constexpr auto JsonFields() {
    return std::tuple{
        pike::json::Field("retries", &SettingsLikeLeaf::retries,
                          {.minimum = 0, .maximum = 10}),
        pike::json::Field("scope", &SettingsLikeLeaf::scope,
                          {.allowed_values = kColorValues}),
    };
  }
};

struct SettingsLikeRoot {
  std::string theme{"dark"};
  SettingsLikeLeaf nested{};
  std::map<std::string, SettingsLikeLeaf> providers{};
  std::vector<SettingsLikeLeaf> entries{};

  static constexpr auto JsonFields() {
    return std::tuple{
        pike::json::Field("theme", &SettingsLikeRoot::theme),
        pike::json::Field("nested", &SettingsLikeRoot::nested),
        pike::json::Field("providers", &SettingsLikeRoot::providers),
        pike::json::Field("entries", &SettingsLikeRoot::entries),
    };
  }
};

constexpr bool ExcludeBackground(std::string_view key) noexcept {
  return key != "background";
}

}  // namespace

TEST_CASE(
    "JsonCodec enforces strict, warning, and ignore unknown-key policies and "
    "warn-and-keep-default invalid fields") {
  // Strict mode rejects unknown keys at root and nested levels with path.
  const auto strict_root = pike::json::FromJsonString<SettingsLikeRoot>(
      R"({"theme":"light","bogus":1})");
  CHECK_FALSE(strict_root.has_value());
  CHECK(strict_root.error().code == pike::ErrorCode::kInvalidArgument);
  CHECK(strict_root.error().message.find("bogus") != std::string::npos);

  const auto strict_nested = pike::json::FromJsonString<SettingsLikeRoot>(
      R"({"nested":{"retries":2,"extra":true}})");
  CHECK_FALSE(strict_nested.has_value());
  CHECK(strict_nested.error().message.find("nested.extra") !=
        std::string::npos);

  // Ignore mode silently drops unknown keys at all depths.
  const auto ignored = pike::json::FromJsonString<SettingsLikeRoot>(
      R"({"theme":"light","bogus":1,"nested":{"retries":4,"extra":true}})",
      pike::json::DecodePolicy{.unknown_keys =
                                   pike::json::UnknownKeyPolicy::kIgnore});
  REQUIRE(ignored.has_value());
  CHECK(ignored->theme == "light");
  CHECK(ignored->nested.retries == 4U);

  // Warning mode records dotted/indexed paths for unknown keys and invalid
  // fields while preserving defaults and respecting ignored_root_keys.
  constexpr std::array<std::string_view, 1> kIgnoredRoot = {"$schema"};
  std::vector<pike::json::DecodeWarning> warnings;
  const pike::json::DecodePolicy warn_policy{
      .unknown_keys = pike::json::UnknownKeyPolicy::kWarn,
      .invalid_fields = pike::json::InvalidFieldPolicy::kWarnAndKeepDefault,
      .ignored_root_keys = kIgnoredRoot,
      .warnings = &warnings,
  };

  const auto warn_res = pike::json::FromJsonString<SettingsLikeRoot>(
      R"({
        "$schema": "https://pike.example/schema.json",
        "theme": "nord",
        "unknown_top": 123,
        "nested": {"retries": 999, "bad_nested": true},
        "providers": {
          "openai": {"retries": 5, "unknown_prov": "x"}
        },
        "entries": [
          {"retries": "not_a_number", "extra_elem": 1}
        ]
      })",
      warn_policy);
  REQUIRE(warn_res.has_value());
  CHECK(warn_res->theme == "nord");
  // Out-of-range retries kept its default 3.
  CHECK(warn_res->nested.retries == 3U);
  CHECK(warn_res->providers.at("openai").retries == 5U);
  REQUIRE(warn_res->entries.size() == 1U);
  CHECK(warn_res->entries[0].retries == 3U);

  auto has_warning = [&](pike::json::DecodeWarningKind kind,
                         std::string_view path) {
    return std::ranges::any_of(warnings, [&](const auto& w) {
      return w.kind == kind && w.path == path;
    });
  };
  CHECK_FALSE(
      has_warning(pike::json::DecodeWarningKind::kUnknownKey, "$schema"));
  CHECK(has_warning(pike::json::DecodeWarningKind::kUnknownKey, "unknown_top"));
  CHECK(has_warning(pike::json::DecodeWarningKind::kUnknownKey,
                    "nested.bad_nested"));
  CHECK(has_warning(pike::json::DecodeWarningKind::kInvalidField,
                    "nested.retries"));
  CHECK(has_warning(pike::json::DecodeWarningKind::kUnknownKey,
                    "providers.openai.unknown_prov"));
  CHECK(has_warning(pike::json::DecodeWarningKind::kUnknownKey,
                    "entries[0].extra_elem"));
  CHECK(has_warning(pike::json::DecodeWarningKind::kInvalidField,
                    "entries[0].retries"));
}

TEST_CASE(
    "JsonCodec enforces numeric, string, array constraints and "
    "include_root_field gating") {
  // Valid constrained payload succeeds.
  const auto ok = pike::json::FromJsonString<ConstrainedRecord>(
      R"({"name":"job","color":"green","offset":-50,"limit":25,"timeout":12.5,"items":["a","b"]})");
  REQUIRE(ok.has_value());
  CHECK(ok->name == "job");
  CHECK(ok->color == "green");
  CHECK(ok->offset == -50);
  CHECK(ok->limit == 25U);
  CHECK(ok->timeout == doctest::Approx(12.5));
  CHECK(ok->items.size() == 2U);

  // non_empty string constraint
  CHECK_FALSE(pike::json::FromJsonString<ConstrainedRecord>(R"({"name":""})")
                  .has_value());
  // allowed_values string constraint
  CHECK_FALSE(pike::json::FromJsonString<ConstrainedRecord>(
                  R"({"name":"ok","color":"yellow"})")
                  .has_value());
  // signed integer min/max
  CHECK_FALSE(pike::json::FromJsonString<ConstrainedRecord>(
                  R"({"name":"ok","offset":-101})")
                  .has_value());
  CHECK_FALSE(pike::json::FromJsonString<ConstrainedRecord>(
                  R"({"name":"ok","offset":101})")
                  .has_value());
  // unsigned integer min/max
  CHECK_FALSE(pike::json::FromJsonString<ConstrainedRecord>(
                  R"({"name":"ok","limit":0})")
                  .has_value());
  CHECK_FALSE(pike::json::FromJsonString<ConstrainedRecord>(
                  R"({"name":"ok","limit":501})")
                  .has_value());
  // floating-point min_number/max_number (optional engaged)
  CHECK_FALSE(pike::json::FromJsonString<ConstrainedRecord>(
                  R"({"name":"ok","timeout":0.1})")
                  .has_value());
  CHECK_FALSE(pike::json::FromJsonString<ConstrainedRecord>(
                  R"({"name":"ok","timeout":61.0})")
                  .has_value());
  // array min_items/max_items
  CHECK_FALSE(pike::json::FromJsonString<ConstrainedRecord>(
                  R"({"name":"ok","items":[]})")
                  .has_value());
  CHECK_FALSE(pike::json::FromJsonString<ConstrainedRecord>(
                  R"({"name":"ok","items":["1","2","3","4"]})")
                  .has_value());

  // include_root_field disables gated root field (e.g. bash "background").
  const pike::json::DecodePolicy gated{
      .unknown_keys = pike::json::UnknownKeyPolicy::kReject,
      .include_root_field = ExcludeBackground,
  };
  CHECK(pike::json::FromJsonString<ConstrainedRecord>(R"({"name":"ok"})", gated)
            .has_value());
  const auto blocked = pike::json::FromJsonString<ConstrainedRecord>(
      R"({"name":"ok","background":true})", gated);
  CHECK_FALSE(blocked.has_value());
  CHECK(blocked.error().message.find("background") != std::string::npos);
}

namespace {

struct BadDuplicateKeys {
  std::string a{};
  std::string b{};
  static constexpr auto JsonFields() {
    return std::tuple{
        pike::json::Field("same", &BadDuplicateKeys::a),
        pike::json::Field("same", &BadDuplicateKeys::b),
    };
  }
};

struct BadEmptyKey {
  std::string a{};
  static constexpr auto JsonFields() {
    return std::tuple{
        pike::json::Field("", &BadEmptyKey::a),
    };
  }
};

struct BadInvertedBounds {
  std::int64_t n{0};
  static constexpr auto JsonFields() {
    return std::tuple{
        pike::json::Field("n", &BadInvertedBounds::n,
                          {.minimum = 10, .maximum = 5}),
    };
  }
};

struct BadConstraintType {
  std::string s{};
  static constexpr auto JsonFields() {
    return std::tuple{
        pike::json::Field("s", &BadConstraintType::s, {.minimum = 1}),
    };
  }
};

static_assert(!pike::json::IsValidWireStruct<BadDuplicateKeys>());
static_assert(!pike::json::IsValidWireStruct<BadEmptyKey>());
static_assert(!pike::json::IsValidWireStruct<BadInvertedBounds>());
static_assert(!pike::json::IsValidWireStruct<BadConstraintType>());

struct SchemaEditPair {
  std::string old_text{};
  std::string new_text{};

  static constexpr auto JsonFields() {
    return std::tuple{
        pike::json::Field(
            "old_text", &SchemaEditPair::old_text,
            {.description = "Exact text to replace", .required = true}),
        pike::json::Field(
            "new_text", &SchemaEditPair::new_text,
            {.description = "Replacement text", .required = true}),
    };
  }
};

struct SchemaToolArgs {
  std::string path{};
  std::vector<SchemaEditPair> edits{};
  std::optional<std::uint64_t> limit{};
  std::optional<double> timeout{};
  std::optional<bool> background{};
  std::optional<std::string> nullable_note{};
  std::string color{"red"};
  std::map<std::string, std::string> headers{};

  static constexpr auto JsonFields() {
    return std::tuple{
        pike::json::Field("path", &SchemaToolArgs::path,
                          {.description = "Target file path",
                           .required = true,
                           .non_empty = true}),
        pike::json::Field("edits", &SchemaToolArgs::edits,
                          {.description = "Targeted replacements",
                           .required = true,
                           .min_items = 1,
                           .max_items = 50}),
        pike::json::Field(
            "limit", &SchemaToolArgs::limit,
            {.description = "Max entries", .minimum = 1, .maximum = 1000}),
        pike::json::Field("timeout", &SchemaToolArgs::timeout,
                          {.description = "Timeout seconds",
                           .min_number = 0.5,
                           .max_number = 1800.0}),
        pike::json::Field("background", &SchemaToolArgs::background,
                          {.description = "Run in background"}),
        pike::json::Field("nullable_note", &SchemaToolArgs::nullable_note,
                          {.description = "Optional note", .nullable = true}),
        pike::json::Field(
            "color", &SchemaToolArgs::color,
            {.description = "Accent color", .allowed_values = kColorValues}),
        pike::json::Field("headers", &SchemaToolArgs::headers,
                          {.description = "Extra HTTP headers"}),
    };
  }
};

}  // namespace

TEST_CASE(
    "JsonCodec BuildJsonSchema derives complete JSON Schema from Wire Struct "
    "descriptors") {
  const std::string full_schema = pike::json::BuildJsonSchema<SchemaToolArgs>();
  const auto doc = pike::json::ParseDoc(full_schema);
  REQUIRE(doc.has_value());
  const pike::json::View root = doc->Root();

  CHECK(root.GetString("type") == "object");
  CHECK(root.GetBool("additionalProperties") == false);

  // required array contains only required fields in declaration order.
  const pike::json::View req = root.Find("required");
  REQUIRE(req.IsArray());
  REQUIRE(req.Size() == 2U);
  CHECK(req.At(0).AsString() == "path");
  CHECK(req.At(1).AsString() == "edits");

  const pike::json::View props = root.Find("properties");
  REQUIRE(props.IsObject());

  const pike::json::View path_s = props.Find("path");
  CHECK(path_s.GetString("type") == "string");
  CHECK(path_s.GetString("description") == "Target file path");
  CHECK(path_s.GetUint64("minLength") == 1U);

  const pike::json::View edits_s = props.Find("edits");
  CHECK(edits_s.GetString("type") == "array");
  CHECK(edits_s.GetUint64("minItems") == 1U);
  CHECK(edits_s.GetUint64("maxItems") == 50U);
  const pike::json::View item_s = edits_s.Find("items");
  CHECK(item_s.GetString("type") == "object");
  CHECK(item_s.GetBool("additionalProperties") == false);
  CHECK(item_s.Find("properties").Find("old_text").GetString("type") ==
        "string");
  CHECK(item_s.Find("required").Size() == 2U);

  const pike::json::View limit_s = props.Find("limit");
  CHECK(limit_s.GetString("type") == "integer");
  CHECK(limit_s.GetInt64("minimum") == 1);
  CHECK(limit_s.GetInt64("maximum") == 1000);

  const pike::json::View timeout_s = props.Find("timeout");
  CHECK(timeout_s.GetString("type") == "number");
  CHECK(timeout_s.GetDouble("minimum") == doctest::Approx(0.5));
  CHECK(timeout_s.GetDouble("maximum") == doctest::Approx(1800.0));

  CHECK(props.Find("background").GetString("type") == "boolean");

  const pike::json::View note_s = props.Find("nullable_note");
  REQUIRE(note_s.Find("type").IsArray());
  CHECK(note_s.Find("type").At(0).AsString() == "string");
  CHECK(note_s.Find("type").At(1).AsString() == "null");

  const pike::json::View color_s = props.Find("color");
  CHECK(color_s.GetString("type") == "string");
  REQUIRE(color_s.Find("enum").IsArray());
  CHECK(color_s.Find("enum").Size() == 3U);
  CHECK(color_s.Find("enum").At(0).AsString() == "red");

  const pike::json::View headers_s = props.Find("headers");
  CHECK(headers_s.GetString("type") == "object");
  CHECK(headers_s.Find("additionalProperties").GetString("type") == "string");

  // include_root_field excludes gated fields from the derived schema.
  const std::string gated_schema = pike::json::BuildJsonSchema<SchemaToolArgs>(
      pike::json::SchemaOptions{.include_root_field = ExcludeBackground});
  const auto gated_doc = pike::json::ParseDoc(gated_schema);
  REQUIRE(gated_doc.has_value());
  CHECK_FALSE(gated_doc->Root().Find("properties").Contains("background"));
  CHECK(gated_doc->Root().Find("properties").Contains("path"));
}

namespace {

struct EmptyRecord {
  static constexpr auto JsonFields() { return std::tuple{}; }
};

struct EdgeCaseRecord {
  std::int32_t small_signed{0};
  std::uint32_t small_unsigned{0};
  std::optional<std::string> req_non_null{};
  std::optional<std::string> req_nullable{};
  ModeKind mode{ModeKind::kFast};

  static constexpr auto JsonFields() {
    return std::tuple{
        pike::json::Field("small_signed", &EdgeCaseRecord::small_signed),
        pike::json::Field("small_unsigned", &EdgeCaseRecord::small_unsigned),
        pike::json::Field("req_non_null", &EdgeCaseRecord::req_non_null,
                          {.required = true}),
        pike::json::Field("req_nullable", &EdgeCaseRecord::req_nullable,
                          {.required = true, .nullable = true}),
        pike::json::Field("mode", &EdgeCaseRecord::mode,
                          {.description = "Execution mode"}),
    };
  }
};

}  // namespace

TEST_CASE(
    "JsonCodec handles empty structs, integer overflow, required-nullable "
    "semantics, pretty printing, and custom schema hooks") {
  static_assert(pike::json::IsValidWireStruct<EmptyRecord>());
  CHECK(pike::json::ToJsonString(EmptyRecord{}) == "{}");
  CHECK(pike::json::FromJsonString<EmptyRecord>("{}").has_value());
  CHECK_FALSE(
      pike::json::FromJsonString<EmptyRecord>(R"({"x":1})").has_value());
  const auto empty_schema =
      pike::json::ParseDoc(pike::json::BuildJsonSchema<EmptyRecord>());
  REQUIRE(empty_schema.has_value());
  CHECK(empty_schema->Root().GetString("type") == "object");
  CHECK(empty_schema->Root().Find("properties").Size() == 0U);
  CHECK(empty_schema->Root().Find("required").Size() == 0U);

  // Integer range checks for 32-bit signed/unsigned members.
  CHECK_FALSE(
      pike::json::FromJsonString<EdgeCaseRecord>(
          R"({"req_non_null":"a","req_nullable":null,"small_signed":3000000000})")
          .has_value());
  CHECK_FALSE(
      pike::json::FromJsonString<EdgeCaseRecord>(
          R"({"req_non_null":"a","req_nullable":null,"small_unsigned":5000000000})")
          .has_value());
  CHECK_FALSE(
      pike::json::FromJsonString<EdgeCaseRecord>(
          R"({"req_non_null":"a","req_nullable":null,"small_unsigned":-1})")
          .has_value());

  // required + non-nullable rejects null; required + nullable accepts null.
  CHECK_FALSE(pike::json::FromJsonString<EdgeCaseRecord>(
                  R"({"req_non_null":null,"req_nullable":null})")
                  .has_value());
  const auto ok = pike::json::FromJsonString<EdgeCaseRecord>(
      R"({"req_non_null":"ok","req_nullable":null})");
  REQUIRE(ok.has_value());
  CHECK(ok->req_non_null == "ok");
  CHECK_FALSE(ok->req_nullable.has_value());

  // Pretty JSON output and ToJsonField helper.
  const std::string pretty = pike::json::ToPrettyJsonString(*ok);
  CHECK(pretty.find('\n') != std::string::npos);

  pike::json::Writer w;
  w.BeginObject();
  pike::json::ToJsonField(w, "edge", *ok);
  w.EndObject();
  const auto wrapped = pike::json::ParseDoc(w.Finish());
  REQUIRE(wrapped.has_value());
  CHECK(wrapped->Root().Find("edge").GetString("req_non_null") == "ok");

  // Custom JsonValueCodec::WriteSchema hook is used by BuildJsonSchema.
  const auto edge_schema =
      pike::json::ParseDoc(pike::json::BuildJsonSchema<EdgeCaseRecord>());
  REQUIRE(edge_schema.has_value());
  const pike::json::View mode_s =
      edge_schema->Root().Find("properties").Find("mode");
  CHECK(mode_s.GetString("type") == "string");
  CHECK(mode_s.GetString("description") == "Execution mode");
  REQUIRE(mode_s.Find("enum").IsArray());
  CHECK(mode_s.Find("enum").Size() == 2U);
}
