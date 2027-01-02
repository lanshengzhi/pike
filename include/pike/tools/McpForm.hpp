#pragma once

#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tools {

// One field of the form an MCP server asks the operator to fill in, with the
// operator's answer so far. Every text in it but `text` as typed by the
// operator is untrusted.
struct ElicitationField {
  enum class Kind : std::uint8_t {
    kText = 0,
    kNumber,
    kInteger,
    kBoolean,
    kSelectOne,
    kSelectMany,
  };
  struct Option {
    std::string value{};
    std::string label{};
    bool chosen{false};
  };

  std::string name{};
  std::string label{};  // The title, or else the name.
  std::string description{};
  Kind kind{Kind::kText};
  bool required{false};

  // What the answer must be like.
  std::string format{};
  std::string pattern{};  // Shown only: the server's regex dialect is unknown.
  std::optional<std::uint64_t> min_size{};  // Characters, or chosen options.
  std::optional<std::uint64_t> max_size{};
  std::optional<long double> minimum{};
  std::optional<long double> maximum{};

  std::string text{};             // kText, kNumber, kInteger
  std::vector<Option> options{};  // The other kinds; kBoolean has two.

  [[nodiscard]] bool TakesText() const noexcept {
    return kind == Kind::kText || kind == Kind::kNumber ||
           kind == Kind::kInteger;
  }
  // Moves a kBoolean or kSelectOne on to another option. An optional field can
  // also go back to no answer at all.
  void Cycle(int delta);

  // The rules above in words, or empty.
  [[nodiscard]] std::string DescribeRules() const;
  // Why the server would refuse the answer.
  [[nodiscard]] std::optional<std::string> Problem() const;
};

// Reads the `requestedSchema` of an MCP `elicitation/create`, with its defaults
// filled in. The error says why this form cannot be shown.
[[nodiscard]] pike::Result<std::vector<ElicitationField>> ParseElicitationForm(
    std::string_view schema_json);

// The `content` of the answer. Leaves out what the operator left empty. Every
// field must be free of problems.
[[nodiscard]] std::string EncodeElicitationContent(
    const std::vector<ElicitationField>& fields);

// Check the original form before accepting an answer at either boundary.
[[nodiscard]] Status ValidateElicitationContent(std::string_view schema_json,
                                                std::string_view content_json);

}  // namespace pike::tools
