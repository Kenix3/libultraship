#pragma once

#include <functional>

namespace Ship::Detail {
// Launch a process-owned worker whose captured state supplies its own stop and
// completion protocol. The coordinator keeps the future alive until the worker
// has returned, including when its last application owner is released by that
// same worker.
void RunOffPoolWorker(std::function<void()> work);
bool IsOffPoolFinalizerThread();
} // namespace Ship::Detail
