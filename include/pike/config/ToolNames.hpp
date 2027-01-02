#pragma once

#include <array>
#include <string_view>

namespace pike::config::tool_names {

inline constexpr std::string_view kRead = "read";
inline constexpr std::string_view kBash = "bash";
inline constexpr std::string_view kEdit = "edit";
inline constexpr std::string_view kWrite = "write";
inline constexpr std::string_view kGrep = "grep";
inline constexpr std::string_view kFind = "find";
inline constexpr std::string_view kLs = "ls";
inline constexpr std::string_view kToolSearch = "tool_search";
inline constexpr std::string_view kToolCall = "tool_call";
inline constexpr std::string_view kCodemode = "codemode";
inline constexpr std::string_view kReadMany = "read_many";
inline constexpr std::string_view kEditMany = "edit_many";
inline constexpr std::string_view kListMcpResources = "list_mcp_resources";
inline constexpr std::string_view kListMcpResourceTemplates =
    "list_mcp_resource_templates";
inline constexpr std::string_view kReadMcpResource = "read_mcp_resource";

inline constexpr std::array kKnown = {kRead,
                                      kBash,
                                      kEdit,
                                      kWrite,
                                      kGrep,
                                      kFind,
                                      kLs,
                                      kToolSearch,
                                      kToolCall,
                                      kCodemode,
                                      kReadMany,
                                      kEditMany,
                                      kListMcpResources,
                                      kListMcpResourceTemplates,
                                      kReadMcpResource};

}  // namespace pike::config::tool_names
