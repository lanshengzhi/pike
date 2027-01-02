#pragma once

#include "pike/support/TimerHooks.hpp"

namespace pike::ai {

class ModelRuntime;

// Same-layer test seam: overrides AI valid-activity idle and semantic tail
// timer hooks for `runtime` (empty hooks restore EventLoop scheduling). Call
// before starting streams; affects subsequently started streams only.
void SetModelRuntimeTimerHooksForTests(ModelRuntime& runtime,
                                       pike::TimerHooks hooks);

}  // namespace pike::ai
