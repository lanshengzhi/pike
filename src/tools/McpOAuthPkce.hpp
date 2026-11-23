#pragma once

#include "pike/support/Result.hpp"

#include <string>
#include <string_view>

namespace pike::tools::detail {

[[nodiscard]] std::string PkceCodeChallenge(std::string_view code_verifier);

[[nodiscard]] Result<std::string> GenerateCodeVerifier();

[[nodiscard]] Result<std::string> GenerateOAuthState();

[[nodiscard]] std::string PercentEncode(std::string_view text);

[[nodiscard]] Result<std::string> PercentDecode(std::string_view text);

void AppendQuery(std::string& url, std::string_view key, std::string_view value,
                 bool first);

void AppendFormField(std::string& body, std::string_view key,
                     std::string_view value, bool first);

}  // namespace pike::tools::detail
