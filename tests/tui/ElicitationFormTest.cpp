// The form an MCP server describes with a JSON Schema, without a terminal.
#include "TestDsl.hpp"
#include "pike/tui/internal/ElicitationForm.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace pike;
using namespace pike::test;
using tui::ElicitationField;
using tui::EncodeElicitationContent;
using tui::ParseElicitationForm;
using Kind = ElicitationField::Kind;

// A form with the single field `f`.
ElicitationField Field(std::string_view schema, bool required = false) {
  auto fields = ParseElicitationForm(
      R"({"type":"object","properties":{"f":)" + std::string{schema} + "}" +
      (required ? R"(,"required":["f"]})" : "}"));
  REQUIRE_MESSAGE(fields.has_value(), schema);
  REQUIRE(fields->size() == 1U);
  return fields->front();
}

std::string Refusal(std::string_view schema) {
  auto fields = ParseElicitationForm(schema);
  return fields.has_value() ? "" : fields.error().message;
}

}  // namespace

TEST_CASE("Elicitation form: it reads every kind of field MCP allows") {
  const auto fields = ParseElicitationForm(R"({
    "type": "object",
    "properties": {
      "name": {"type": "string", "title": "Your name", "description": "Full"},
      "size": {"type": "number"},
      "count": {"type": "integer", "default": 3},
      "sure": {"type": "boolean", "default": true},
      "plain": {"type": "string", "enum": ["a", "b"], "default": "b"},
      "named": {"type": "string", "enum": ["a", "b"], "enumNames": ["A", "B"]},
      "titled": {"type": "string",
                 "oneOf": [{"const": "x", "title": "Ex"}, {"const": "y"}]},
      "many": {"type": "array", "items": {"type": "string", "enum": ["p", "q"]},
               "default": ["q"]},
      "many_titled": {"type": "array",
                      "items": {"anyOf": [{"const": "m", "title": "Em"}]}}
    },
    "required": ["name", "many"]
  })");
  REQUIRE(fields.has_value());
  REQUIRE(fields->size() == 9U);
  const auto& f = *fields;
  CHECK(f[0].kind == Kind::kText);
  CHECK(f[0].label == "Your name");
  CHECK(f[0].description == "Full");
  CHECK(f[0].required);
  CHECK(f[1].kind == Kind::kNumber);
  CHECK(f[1].label == "size");
  CHECK_FALSE(f[1].required);
  CHECK(f[2].kind == Kind::kInteger);
  CHECK(f[2].text == "3");
  CHECK(f[3].kind == Kind::kBoolean);
  CHECK(f[3].options.at(0).label == "true");
  CHECK(f[3].options.at(0).chosen);
  CHECK(f[4].kind == Kind::kSelectOne);
  CHECK(f[4].options.at(1).chosen);
  CHECK(f[5].options.at(1).value == "b");
  CHECK(f[5].options.at(1).label == "B");
  CHECK(f[6].options.at(0).label == "Ex");
  CHECK(f[6].options.at(1).label == "y");
  CHECK(f[7].kind == Kind::kSelectMany);
  CHECK(f[7].required);
  CHECK_FALSE(f[7].options.at(0).chosen);
  CHECK(f[7].options.at(1).chosen);
  CHECK(f[8].options.at(0).label == "Em");

  // Only what has an answer is sent, and each value as its own type.
  CHECK(EncodeElicitationContent(f) ==
        R"({"count":3,"sure":true,"plain":"b","many":["q"]})");
}

TEST_CASE("Elicitation form: no schema and no properties mean no fields") {
  for (const std::string_view schema :
       {"", "{}", R"({"type":"object"})",
        R"({"type":"object","properties":{}})"}) {
    CAPTURE(schema);
    const auto fields = ParseElicitationForm(schema);
    REQUIRE(fields.has_value());
    CHECK(fields->empty());
    CHECK(EncodeElicitationContent(*fields) == "{}");
  }
}

TEST_CASE("Elicitation form: it refuses what it cannot show") {
  const auto of = [](std::string_view field) {
    return Refusal(R"({"type":"object","properties":{"f":)" +
                   std::string{field} + "}}");
  };
  CheckHas(of(R"({"type":"object","properties":{}})"), "f");
  CheckHas(of(R"({"type":"array","items":{"type":"object"}})"), "f");
  CheckHas(of(R"({"type":["string","null"]})"), "f");
  CheckHas(of(R"({"type":"string","enum":[]})"), "f");
  CheckHas(of(R"({"type":"string","enum":["a",1]})"), "f");
  CheckHas(of(R"({"type":"array","items":{"type":"string"}})"), "f");
  CheckHas(of("7"), "f");
  CHECK_FALSE(Refusal(R"({"type":"array"})").empty());
  CHECK_FALSE(Refusal(R"({"type":"object","properties":[]})").empty());
  CheckHas(Refusal(R"({"type":"object","properties":{},"required":["gone"]})"),
           "gone");
  CHECK_FALSE(Refusal("not json").empty());
}

TEST_CASE("Elicitation form: a wrong default is no answer") {
  CHECK(Field(R"({"type":"integer","default":"three"})").text.empty());
  CHECK(Field(R"({"type":"string","default":3})").text.empty());
  for (const auto& option :
       Field(R"({"type":"string","enum":["a"],"default":"z"})").options) {
    CHECK_FALSE(option.chosen);
  }
}

TEST_CASE("Elicitation form: it names the problem of an answer") {
  struct Case {
    std::string_view schema, text;
    std::string_view problem;  // Empty: the answer is fine.
  };
  for (const Case& c : std::vector<Case>{
           {R"({"type":"string"})", "", ""},
           {R"({"type":"string","minLength":2})", "", ""},
           {R"({"type":"string","minLength":2})", "a", "at least 2"},
           {R"({"type":"string","minLength":2})", "日本", ""},
           {R"({"type":"string","maxLength":2})", "日本", ""},
           {R"({"type":"string","maxLength":2})", "abc", "at most 2"},
           {R"({"type":"string","pattern":"^x$"})", "abc", ""},
           {R"({"type":"string","format":"email"})", "a@b.c", ""},
           {R"({"type":"string","format":"email"})", "a@", "email"},
           {R"({"type":"string","format":"email"})", "a b@c", "email"},
           {R"({"type":"string","format":"uri"})", "https://x.y/z", ""},
           {R"({"type":"string","format":"uri"})", "x.y/z", "URI"},
           {R"({"type":"string","format":"date"})", "2024-02-29", ""},
           {R"({"type":"string","format":"date"})", "2023-02-29", "date"},
           {R"({"type":"string","format":"date"})", "2023-2-9", "date"},
           {R"({"type":"string","format":"date-time"})", "2024-02-29T10:20:30Z",
            ""},
           {R"({"type":"string","format":"date-time"})",
            "2024-02-29T10:20:30.5+09:00", ""},
           {R"({"type":"string","format":"date-time"})", "2024-02-29T10:20:30",
            "date-time"},
           {R"({"type":"string","format":"date-time"})", "2024-02-29T25:20:30Z",
            "date-time"},
           {R"({"type":"string","format":"unheard-of"})", "x", ""},
           {R"({"type":"number"})", "-1.5e3", ""},
           {R"({"type":"number"})", "1,5", "number"},
           {R"({"type":"number"})", "true", "number"},
           {R"({"type":"number"})", "1 2", "number"},
           {R"({"type":"number","minimum":0.5})", "0.4", "at least 0.5"},
           {R"({"type":"integer"})", "12", ""},
           {R"({"type":"integer"})", " 12 ", ""},
           {R"({"type":"integer"})", "3.0", ""},
           {R"({"type":"integer"})", "1.5", "whole number"},
           {R"({"type":"integer","maximum":1000000})", "1000001",
            "at most 1000000"},
           {R"({"type":"string"})", "bad \xff byte", "UTF-8"},
           {R"({"type":"integer","maximum":10})", "11", "at most 10"},
       }) {
    CAPTURE(c.schema);
    CAPTURE(c.text);
    auto field = Field(c.schema);
    field.text = c.text;
    const auto problem = field.Problem();
    CHECK(problem.has_value() == !c.problem.empty());
    if (problem) CheckHas(*problem, c.problem);
  }
}

TEST_CASE("Elicitation form: a required field needs an answer") {
  for (const std::string_view schema :
       {R"({"type":"string"})", R"({"type":"number"})", R"({"type":"boolean"})",
        R"({"type":"string","enum":["a","b"]})"}) {
    CAPTURE(schema);
    CHECK_FALSE(Field(schema).Problem().has_value());
    CHECK(Field(schema, true).Problem().has_value());
  }
}

TEST_CASE("Elicitation form: how many options may be chosen") {
  auto field = Field(
      R"({"type":"array","minItems":1,"maxItems":2,
          "items":{"type":"string","enum":["a","b","c"]}})",
      true);
  CheckHas(field.Problem().value_or(""), "at least 1");
  field.options[0].chosen = field.options[2].chosen = true;
  CHECK_FALSE(field.Problem().has_value());
  CHECK(EncodeElicitationContent({field}) == R"({"f":["a","c"]})");
  field.options[1].chosen = true;
  CheckHas(field.Problem().value_or(""), "at most 2");

  // Without minItems, a required list may be empty but is still sent.
  auto any =
      Field(R"({"type":"array","items":{"type":"string","enum":["a"]}})", true);
  CHECK_FALSE(any.Problem().has_value());
  CHECK(EncodeElicitationContent({any}) == R"({"f":[]})");
}

TEST_CASE("Elicitation form: cycling through a choice") {
  const auto chosen = [](const ElicitationField& field) -> std::string {
    for (const auto& option : field.options) {
      if (option.chosen) return option.value;
    }
    return "none";
  };
  const auto walk = [&](ElicitationField field, int delta) {
    std::string seen = chosen(field);
    for (int i = 0; i < 3; ++i) {
      field.Cycle(delta);
      seen += " " + chosen(field);
    }
    return seen;
  };
  constexpr std::string_view kSchema = R"({"type":"string","enum":["a","b"]})";
  CHECK(walk(Field(kSchema), 1) == "none a b none");
  CHECK(walk(Field(kSchema), -1) == "none b a none");
  // A required field has no way back to no answer.
  CHECK(walk(Field(kSchema, true), 1) == "none a b a");
  CHECK(walk(Field(kSchema, true), -1) == "none b a b");
}

TEST_CASE("Elicitation form: text reaches the server exactly") {
  auto field = Field(R"({"type":"string"})");
  field.text = "say \"hi\" \\ 日本";
  const auto content = ParseJson(EncodeElicitationContent({field}));
  CHECK(content.GetString("f") == "say \"hi\" \\ 日本");
}
