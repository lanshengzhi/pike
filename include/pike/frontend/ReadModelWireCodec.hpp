#pragma once

#include "pike/session/ReadModel.hpp"
#include "pike/support/Result.hpp"

#include <string>
#include <string_view>

namespace pike::frontend {

// Compact single-line NDJSON codec for `ReadModelEvent` (`--mode json` and
// `--mode rpc`).

[[nodiscard]] std::string SerializeReadModelEventJson(
    const pike::session::ReadModelEvent& event);
[[nodiscard]] pike::Result<pike::session::ReadModelEvent>
ParseReadModelEventJson(std::string_view json);

}  // namespace pike::frontend
