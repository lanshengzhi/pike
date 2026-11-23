#pragma once

#include "CodemodeJsMarshalling.hpp"
#include "pike/support/Result.hpp"

#include <quickjs.h>

#include <string>

namespace pike::tools::detail {

[[nodiscard]] pike::Status InstallSandboxPrelude(
    JSContext* ctx, const RunState& state,
    const std::string& initial_store_json);

}  // namespace pike::tools::detail
