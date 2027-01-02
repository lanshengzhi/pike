#include "pike/tools/McpForm.hpp"

#include "McpInternal.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/Utf8.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {

namespace {

using FieldKind = ElicitationField::Kind;
using Option = ElicitationField::Option;
using pike::json::View;

constexpr std::size_t kMaxChoicesPerField = 128;
constexpr std::size_t kMaxAnswerBytes = std::size_t{64} * 1024U;

std::string FormatNumber(long double value) {
  // A limit reads better as 1000000 than as 1e+06.
  const long double size = std::abs(value);
  const auto format = size < 1e15 && (size >= 1e-4 || size == 0)
                          ? std::chars_format::fixed
                          : std::chars_format::general;
  std::array<char, 64> buf{};
  const auto end =
      std::to_chars(buf.data(), buf.data() + buf.size(), value, format);
  return {buf.data(), end.ptr};
}

std::string Count(std::uint64_t n, std::string_view noun) {
  return std::to_string(n) + " " + std::string{noun} + (n == 1 ? "" : "s");
}

bool AllDigits(std::string_view text) {
  return !text.empty() &&
         std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; });
}

// Reads exactly `width` digits off the front of `text`.
std::optional<unsigned> TakeDigits(std::string_view& text, std::size_t width) {
  if (text.size() < width || !AllDigits(text.substr(0, width))) {
    return std::nullopt;
  }
  unsigned value = 0;
  for (const char c : text.substr(0, width)) {
    value = value * 10 + static_cast<unsigned>(c - '0');
  }
  text.remove_prefix(width);
  return value;
}

bool TakeChar(std::string_view& text, std::string_view any_of) {
  if (text.empty() || !any_of.contains(text.front())) return false;
  text.remove_prefix(1);
  return true;
}

bool TakeDate(std::string_view& text) {
  const auto year = TakeDigits(text, 4);
  if (!year || !TakeChar(text, "-")) return false;
  const auto month = TakeDigits(text, 2);
  if (!month || !TakeChar(text, "-")) return false;
  const auto day = TakeDigits(text, 2);
  return day &&
         std::chrono::year_month_day{std::chrono::year{static_cast<int>(*year)},
                                     std::chrono::month{*month},
                                     std::chrono::day{*day}}
             .ok();
}

// `hh:mm`, as in a time of day and in an offset.
bool TakeHoursAndMinutes(std::string_view& text) {
  const auto hours = TakeDigits(text, 2);
  if (!hours || *hours > 23 || !TakeChar(text, ":")) return false;
  const auto minutes = TakeDigits(text, 2);
  return minutes && *minutes <= 59;
}

bool IsDate(std::string_view text) { return TakeDate(text) && text.empty(); }

// RFC 3339, which JSON Schema means by `date-time`.
bool IsDateTime(std::string_view text) {
  if (!TakeDate(text) || !TakeChar(text, "Tt") || !TakeHoursAndMinutes(text) ||
      !TakeChar(text, ":")) {
    return false;
  }
  const auto seconds = TakeDigits(text, 2);
  if (!seconds || *seconds > 60) return false;
  if (TakeChar(text, ".")) {
    if (!TakeDigits(text, 1)) return false;
    while (TakeDigits(text, 1)) {
    }
  }
  if (TakeChar(text, "Zz")) return text.empty();
  return TakeChar(text, "+-") && TakeHoursAndMinutes(text) && text.empty();
}

bool HasSpace(std::string_view text) {
  return text.find_first_of(" \t") != std::string_view::npos;
}

// Catches slips; the server has the last word.
bool LooksLikeEmail(std::string_view text) {
  const auto at = text.find('@');
  return at != std::string_view::npos && at > 0 && at + 1 < text.size() &&
         text.find('@', at + 1) == std::string_view::npos && !HasSpace(text);
}

bool LooksLikeUri(std::string_view text) {
  const auto colon = text.find(':');
  return colon != std::string_view::npos && colon > 0 &&
         colon + 1 < text.size() && !HasSpace(text) &&
         text.substr(0, colon).find('/') == std::string_view::npos;
}

std::optional<std::string> FormatProblem(std::string_view format,
                                         std::string_view text) {
  if (format == "email" && !LooksLikeEmail(text)) {
    return "must be an email address";
  }
  if (format == "uri" && !LooksLikeUri(text)) {
    return "must be a URI with its scheme, like https://example.com";
  }
  if (format == "date" && !IsDate(text)) {
    return "must be a date like 2024-12-31";
  }
  if (format == "date-time" && !IsDateTime(text)) {
    return "must be a date-time like 2024-12-31T23:59:59Z";
  }
  return std::nullopt;
}

// Preserve integer wire values before comparing them with the form bounds.
std::optional<long double> FormNumber(View value) {
  if (const auto n = value.AsInt64()) return static_cast<long double>(*n);
  if (const auto n = value.AsUint64()) return static_cast<long double>(*n);
  return value.AsDouble();
}

std::optional<std::string> NumberProblem(const ElicitationField& field,
                                         View value) {
  const bool whole = field.kind == FieldKind::kInteger;
  const auto number = FormNumber(value);
  if (!number || !std::isfinite(*number) ||
      (whole && *number != std::trunc(*number))) {
    return whole ? "must be a whole number" : "must be a number";
  }
  if (field.minimum && *number < *field.minimum) {
    return "must be at least " + FormatNumber(*field.minimum);
  }
  if (field.maximum && *number > *field.maximum) {
    return "must be at most " + FormatNumber(*field.maximum);
  }
  return std::nullopt;
}

// Reads the choices of `schema`, from any of the forms MCP has for them. Empty
// when there are none or they make no sense.
std::vector<Option> ReadOptions(const View& schema) {
  std::vector<Option> out;
  if (const View values = schema.Find("enum")) {
    if (!values.IsArray() || values.Size() > kMaxChoicesPerField) return {};
    const View names = schema.Find("enumNames");
    for (std::size_t i = 0; i < values.Size(); ++i) {
      const auto value = values.At(i).AsString();
      if (!value) return {};
      const auto name = names.IsArray() && i < names.Size()
                            ? names.At(i).AsString()
                            : std::nullopt;
      out.push_back({.value = std::string{*value},
                     .label = std::string{name.value_or(*value)}});
    }
    return out;
  }
  const View titled =
      schema.Contains("oneOf") ? schema.Find("oneOf") : schema.Find("anyOf");
  if (!titled.IsArray() || titled.Size() > kMaxChoicesPerField) return {};
  for (std::size_t i = 0; i < titled.Size(); ++i) {
    const auto value = titled.At(i).GetString("const");
    if (!value) return {};
    out.push_back({.value = std::string{*value},
                   .label = std::string{
                       titled.At(i).GetString("title").value_or(*value)}});
  }
  return out;
}

bool HasOptions(const View& schema) {
  return schema.Contains("enum") || schema.Contains("oneOf") ||
         schema.Contains("anyOf");
}

void ApplyDefault(ElicitationField& field, const View& value) {
  if (!value) return;
  switch (field.kind) {
    case FieldKind::kText:
      field.text = std::string{value.AsString().value_or("")};
      break;
    case FieldKind::kNumber:
    case FieldKind::kInteger:
      field.text = value.IsNumber() ? value.AsRawJson() : std::string{};
      break;
    case FieldKind::kBoolean:
      if (const auto on = value.AsBool()) {
        field.options[*on ? 0 : 1].chosen = true;
      }
      break;
    case FieldKind::kSelectOne:
    case FieldKind::kSelectMany: {
      const auto choose = [&](const View& chosen) {
        const auto text = chosen.AsString();
        if (!text) return;
        const auto it = std::ranges::find(field.options, *text, &Option::value);
        if (it != field.options.end()) it->chosen = true;
      };
      if (field.kind == FieldKind::kSelectOne) {
        choose(value);
      } else {
        for (std::size_t i = 0; i < value.Size(); ++i) choose(value.At(i));
      }
      break;
    }
  }
}

// False when the operator cannot be shown such a field.
bool ReadKind(ElicitationField& field, const View& schema) {
  const auto type = schema.GetString("type");
  if (type == "string") {
    if (!HasOptions(schema)) return true;
    field.kind = FieldKind::kSelectOne;
    field.options = ReadOptions(schema);
    return !field.options.empty();
  }
  if (type == "array") {
    const View items = schema.Find("items");
    if (!items.IsObject() ||
        (items.Contains("type") && items.GetString("type") != "string") ||
        HasOptions(schema))
      return false;
    field.kind = FieldKind::kSelectMany;
    field.options = ReadOptions(items);
    return !field.options.empty();
  }
  if (HasOptions(schema)) return false;
  if (type == "boolean") {
    field.kind = FieldKind::kBoolean;
    field.options = {{.value = "true", .label = "true"},
                     {.value = "false", .label = "false"}};
    return true;
  }
  field.kind = type == "integer" ? FieldKind::kInteger : FieldKind::kNumber;
  return type == "integer" || type == "number";
}

std::size_t ChosenCount(const ElicitationField& field) {
  return static_cast<std::size_t>(
      std::ranges::count_if(field.options, &Option::chosen));
}

}  // namespace

void ElicitationField::Cycle(int delta) {
  if (options.empty()) return;
  // Position 0 is no answer; a required field has only the way out of it.
  const int count = static_cast<int>(options.size());
  int at = 0;
  for (int i = 0; i < count; ++i) {
    auto& option = options[static_cast<std::size_t>(i)];
    if (std::exchange(option.chosen, false)) at = i + 1;
  }
  at = (at + delta + count + 1) % (count + 1);
  if (at == 0 && required) at = delta > 0 ? 1 : count;
  if (at > 0) options[static_cast<std::size_t>(at - 1)].chosen = true;
}

std::string ElicitationField::DescribeRules() const {
  std::vector<std::string> rules;
  if (!format.empty()) rules.push_back(format);
  if (kind == FieldKind::kNumber) rules.emplace_back("number");
  if (kind == FieldKind::kInteger) rules.emplace_back("whole number");
  const std::string_view noun =
      kind == FieldKind::kSelectMany ? "option" : "character";
  if (min_size) rules.push_back("at least " + Count(*min_size, noun));
  if (max_size) rules.push_back("at most " + Count(*max_size, noun));
  if (minimum) rules.push_back("at least " + FormatNumber(*minimum));
  if (maximum) rules.push_back("at most " + FormatNumber(*maximum));
  if (!pattern.empty()) rules.push_back("matches " + pattern);
  std::string out;
  for (const auto& rule : rules) {
    if (!out.empty()) out += ", ";
    out += rule;
  }
  return out;
}

namespace {

std::optional<std::string> ChoiceCountProblem(const ElicitationField& field,
                                              std::size_t count) {
  if (field.min_size && count < *field.min_size) {
    return "choose at least " + std::to_string(*field.min_size);
  }
  if (field.max_size && count > *field.max_size) {
    return "choose at most " + std::to_string(*field.max_size);
  }
  return std::nullopt;
}

std::optional<std::string> TextProblem(const ElicitationField& field,
                                       std::string_view answer) {
  // JSON cannot carry it, and the whole answer would be lost.
  if (pike::json::QuoteString(answer).empty()) return "must be valid UTF-8";
  // Quoting above verified UTF-8. Each non-continuation byte starts a
  // character.
  const auto size =
      answer.size() - static_cast<std::size_t>(std::ranges::count_if(
                          answer, utf8::IsContinuationByte));
  if (field.min_size && size < *field.min_size) {
    return "must have at least " + Count(*field.min_size, "character");
  }
  if (field.max_size && size > *field.max_size) {
    return "must have at most " + Count(*field.max_size, "character");
  }
  return FormatProblem(field.format, answer);
}

bool CredentialLabel(std::string_view label) {
  auto name = ToLowerAscii(label);
  std::ranges::replace(name, '_', ' ');
  std::ranges::replace(name, '-', ' ');
  return name.contains("password") || name.contains("api key") ||
         name.contains("apikey") || name.contains("access token") ||
         name.contains("refresh token") || name.contains("client secret") ||
         name.contains("private key") || name.contains("bearer token") ||
         name.contains("credential") || name == "token" || name == "secret" ||
         name == "authorization";
}

bool CredentialField(std::string_view name, View schema) {
  return CredentialLabel(name) || schema.GetString("format") == "password" ||
         CredentialLabel(schema.GetString("title").value_or("")) ||
         CredentialLabel(schema.GetString("description").value_or(""));
}

}  // namespace

bool RequestsCredentials(std::string_view message,
                         std::string_view schema_json) {
  if (CredentialLabel(message)) return true;
  const auto doc = json::ParseDoc(schema_json);
  if (!doc) return false;
  for (auto it = doc->Root().Find("properties").ObjectIter(); it.Next();) {
    if (CredentialField(it.Key(), it.Value())) return true;
  }
  return false;
}

std::optional<std::string> ElicitationField::Problem() const {
  if (kind == FieldKind::kSelectMany) {
    const auto chosen = ChosenCount(*this);
    if (chosen == 0 && !required) return std::nullopt;  // Not sent at all.
    return ChoiceCountProblem(*this, chosen);
  }
  const std::string_view answer =
      kind == FieldKind::kText ? std::string_view{text} : pike::TrimAscii(text);
  if (TakesText() ? answer.empty() : ChosenCount(*this) == 0) {
    return required ? std::optional<std::string>{"needs an answer"}
                    : std::nullopt;
  }
  if (kind == FieldKind::kSelectOne) {
    const auto chosen = std::ranges::find_if(options, &Option::chosen);
    return TextProblem(*this, chosen->value);
  }
  if (!TakesText()) return std::nullopt;
  if (kind == FieldKind::kText) return TextProblem(*this, answer);
  const auto doc = json::ParseDoc(answer);
  return NumberProblem(*this, doc ? doc->Root() : View{});
}

pike::Result<std::vector<ElicitationField>> ParseElicitationForm(
    std::string_view schema_json) {
  std::vector<ElicitationField> fields;
  if (schema_json.empty()) return fields;
  if (schema_json.size() > kMaxMcpFormSchemaBytes) {
    return Fail(ErrorCode::kInvalidArgument, "MCP form exceeds 64 KiB");
  }
  const auto doc = pike::json::ParseDoc(schema_json);
  if (!doc.has_value() || !doc->Root().IsObject()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "the form's schema is not a JSON object");
  }
  const View root = doc->Root();
  if (root.Contains("type") && root.GetString("type") != "object") {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "the form is not an object with fields");
  }
  const View properties = root.Find("properties");
  if (properties && !properties.IsObject()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "the form's properties are not an object");
  }
  const View required = root.Find("required");
  if (properties.Size() > 64U || (required && !required.IsArray()) ||
      required.Size() > 64U) {
    return Fail(ErrorCode::kInvalidArgument, "Invalid MCP form fields");
  }
  for (std::size_t i = 0; i < required.Size(); ++i) {
    const auto name = required.At(i).AsString();
    if (!name)
      return Fail(ErrorCode::kInvalidArgument, "Invalid required field");
    if (!properties.Contains(*name)) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "it wants the field '" + std::string{*name} + "' but has none");
    }
  }
  std::size_t choices = 0;
  std::set<std::string_view> names;
  auto it = properties.ObjectIter();
  while (it.Next()) {
    const View schema = it.Value();
    ElicitationField field{.name = std::string{it.Key()}};
    if (!names.insert(it.Key()).second || !schema.IsObject() ||
        !ReadKind(field, schema)) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "it has no way to enter the field '" + field.name + "'");
    }
    if (CredentialField(field.name, schema)) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP forms cannot request credentials");
    }
    if (field.kind != FieldKind::kBoolean) choices += field.options.size();
    if (choices > 512U) {
      return Fail(ErrorCode::kInvalidArgument, "Too many MCP form choices");
    }
    field.label = std::string{schema.GetString("title").value_or("")};
    if (field.label.empty()) field.label = field.name;
    field.description =
        std::string{schema.GetString("description").value_or("")};
    for (std::size_t i = 0; i < required.Size(); ++i) {
      if (required.At(i).AsString() == field.name) field.required = true;
    }
    if (field.kind == FieldKind::kText || field.kind == FieldKind::kSelectOne) {
      field.format = std::string{schema.GetString("format").value_or("")};
      field.pattern = std::string{schema.GetString("pattern").value_or("")};
      field.min_size = schema.GetUint64("minLength");
      field.max_size = schema.GetUint64("maxLength");
    } else if (field.kind == FieldKind::kSelectMany) {
      field.min_size = schema.GetUint64("minItems");
      field.max_size = schema.GetUint64("maxItems");
    } else if (field.TakesText()) {
      field.minimum = FormNumber(schema.Find("minimum"));
      field.maximum = FormNumber(schema.Find("maximum"));
    }
    ApplyDefault(field, schema.Find("default"));
    fields.push_back(std::move(field));
  }
  return fields;
}

std::string EncodeElicitationContent(
    const std::vector<ElicitationField>& fields) {
  pike::json::Writer w;
  w.BeginObject();
  for (const ElicitationField& field : fields) {
    switch (field.kind) {
      case FieldKind::kText:
        if (!field.text.empty()) w.Field(field.name, field.text);
        break;
      case FieldKind::kNumber:
      case FieldKind::kInteger:
        if (const auto text = pike::TrimAscii(field.text); !text.empty()) {
          w.RawField(field.name, text);
        }
        break;
      case FieldKind::kBoolean:
      case FieldKind::kSelectOne:
        for (const Option& option : field.options) {
          if (!option.chosen) continue;
          if (field.kind == FieldKind::kBoolean) {
            w.Field(field.name, option.value == "true");
          } else {
            w.Field(field.name, option.value);
          }
        }
        break;
      case FieldKind::kSelectMany:
        if (!field.required && ChosenCount(field) == 0) break;
        w.BeginArray(field.name);
        for (const Option& option : field.options) {
          if (option.chosen) w.Elem(option.value);
        }
        w.EndArray();
        break;
    }
  }
  w.EndObject();
  return w.Finish();
}

namespace {

bool MatchesAnswer(const ElicitationField& field, View value) {
  if (field.kind == FieldKind::kBoolean) return value.IsBool();
  if (field.kind == FieldKind::kNumber || field.kind == FieldKind::kInteger) {
    return !NumberProblem(field, value);
  }
  const auto allowed = [&](std::string_view text) {
    return std::ranges::find(field.options, text, &Option::value) !=
           field.options.end();
  };
  if (field.kind == FieldKind::kSelectMany) {
    if (!value.IsArray() || value.Size() > field.options.size() ||
        ChoiceCountProblem(field, value.Size()))
      return false;
    std::set<std::string_view> chosen;
    for (auto it = value.ArrayIter(); it.Next();) {
      const auto text = it.Value().AsString();
      if (!text || !allowed(*text) || !chosen.insert(*text).second)
        return false;
    }
    return true;
  }
  const auto text = value.AsString();
  return text && (field.kind == FieldKind::kText || allowed(*text)) &&
         !TextProblem(field, *text);
}

}  // namespace

Status ValidateElicitationContent(std::string_view schema_json,
                                  std::string_view content_json) {
  if (content_json.size() > kMaxAnswerBytes) {
    return Fail(ErrorCode::kInvalidArgument, "MCP form answer exceeds 64 KiB");
  }
  const auto doc = json::ParseDoc(content_json);
  if (!doc || !doc->Root().IsObject()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP form answer requires a JSON object");
  }
  auto fields = ParseElicitationForm(schema_json);
  if (!fields) return std::unexpected(std::move(fields.error()));
  const View answer = doc->Root();
  std::size_t matched = 0;
  for (const auto& field : *fields) {
    const View value = answer.Find(field.name);
    if (!value && !field.required) continue;
    if (!value || !MatchesAnswer(field, value)) {
      return Fail(ErrorCode::kInvalidArgument,
                  "Invalid or missing MCP form field '" + field.name + "'");
    }
    ++matched;
  }
  if (matched != answer.Size()) {
    return Fail(ErrorCode::kInvalidArgument,
                "Undeclared or duplicate MCP form field");
  }
  return Ok();
}

}  // namespace pike::tools
