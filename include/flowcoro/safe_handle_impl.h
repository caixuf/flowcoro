#pragma once
#include "safe_handle.h"
#include "coroutine_manager.h"

namespace flowcoro {

// safe_coroutine_handle的resume实现: the schedule result is
// propagated to the caller instead of being silently dropped
// (a dropped schedule failure is a coroutine that never resumes).
inline bool safe_coroutine_handle::resume() {
    if (!valid() || handle_.done()) return false;
    auto& manager = CoroutineManager::get_instance();
    return manager.schedule_resume(handle_);
}

} // namespace flowcoro
