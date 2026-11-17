#pragma once

#include "pike/ai/Catalog.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

namespace pike::ai {

// Discovers the local gateway and reads its current chat model catalog.
[[nodiscard]] Result<Catalog> LoadMagpieCatalog(EventLoop& loop);

}  // namespace pike::ai
