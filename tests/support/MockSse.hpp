#pragma once

#include <string>
#include <string_view>

namespace pike::test {

inline constexpr std::string_view kSseDone = "data: [DONE]\n\n";

inline std::string OpenAiChunk(std::string_view id, std::string_view delta,
                               std::string_view finish = "null") {
  std::string chunk = R"(data: {"id":")";
  chunk += id;
  chunk +=
      R"(","object":"chat.completion.chunk","choices":[{"index":0,"delta":)";
  chunk += delta;
  chunk += R"(,"finish_reason":)";
  chunk += finish;
  chunk += "}]}\n\n";
  return chunk;
}

inline std::string OpenAiTurn(std::string_view id, std::string_view delta,
                              std::string_view finish = R"("stop")") {
  return OpenAiChunk(id, delta, finish).append(kSseDone);
}

inline std::string OpenAiToolTurn(std::string_view id, std::string_view call_id,
                                  std::string_view tool,
                                  std::string_view arguments_json) {
  std::string delta = R"({"role":"assistant","tool_calls":[{"index":0,"id":")";
  delta += call_id;
  delta += R"(","type":"function","function":{"name":")";
  delta += tool;
  delta += R"(","arguments":")";
  for (const char ch : arguments_json) {
    if (ch == '"' || ch == '\\') {
      delta.push_back('\\');
    }
    delta.push_back(ch);
  }
  delta += R"("}}]})";
  return OpenAiChunk(id, delta) + OpenAiTurn(id, "{}", R"("tool_calls")");
}

}  // namespace pike::test
