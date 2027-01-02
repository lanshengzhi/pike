#pragma once

#include "pike/support/TimerHooks.hpp"

namespace pike {

class HttpClient;

// Same-layer test seam: overrides the reactor transfer deadline timer hooks for
// `client` (empty hooks restore EventLoop scheduling). Call before starting
// transfers; affects subsequently started transfers only.
void SetHttpClientTimerHooksForTests(HttpClient& client, TimerHooks hooks);

}  // namespace pike
