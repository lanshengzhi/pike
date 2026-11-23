#include "CodemodeStoreState.hpp"

#include "ConversationHistory.hpp"
#include "pike/session/ConversationRecord.hpp"

#include <glaze/glaze.hpp>

#include <string>
#include <utility>
#include <variant>

namespace pike::session {
namespace {

void MergeCodemodeStoreObject(const glz::generic::object_t& obj,
                              glz::generic::object_t& merged_obj) {
  const auto set_it = obj.find("set");
  const auto del_it = obj.find("delete");
  const bool has_set = set_it != obj.end() && set_it->second.is_object();
  const bool has_del = del_it != obj.end() && del_it->second.is_array();
  if (has_set || has_del) {
    if (has_set) {
      for (const auto& [k, v] : set_it->second.get_object()) {
        merged_obj[k] = v;
      }
    }
    if (has_del) {
      for (const glz::generic& item : del_it->second.get_array()) {
        if (item.is_string()) {
          merged_obj.erase(item.get<std::string>());
        }
      }
    }
    return;
  }
  for (const auto& [k, v] : obj) {
    if (v.is_null()) {
      merged_obj.erase(k);
    } else {
      merged_obj[k] = v;
    }
  }
}

}  // namespace

std::string BuildCodemodeStoreJson(const ConversationHistory& history) {
  glz::generic merged = glz::generic::object_t{};
  constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};
  for (const HistoryEntry* entry : history.ActiveLineage()) {
    if (entry == nullptr) {
      continue;
    }
    const auto* custom = std::get_if<CustomEntryRecord>(&entry->record);
    if (custom == nullptr || custom->custom_type != "codemode-store" ||
        custom->data_json.empty()) {
      continue;
    }
    glz::generic parsed{};
    if (glz::read<kReadOpts>(parsed, custom->data_json) ||
        !parsed.is_object()) {
      continue;
    }
    MergeCodemodeStoreObject(parsed.get_object(), merged.get_object());
  }
  if (merged.get_object().empty()) {
    return "{}";
  }
  auto dumped = merged.dump();
  return dumped.has_value() ? std::move(*dumped) : std::string{"{}"};
}

}  // namespace pike::session
