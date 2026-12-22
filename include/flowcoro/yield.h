#pragma once
#include <atomic>
#include <coroutine>
#include <new>
#include "coroutine_manager.h"
#include "scheduler_api.h"

namespace flowcoro {

// yield：经跳板对称转移后把自己调度回 pool（不在 await_suspend
// 内直接自调度，避免 worker 与 await_suspend 尾部并发执行同一帧）。
// schedule 失败显式传导：pool 已停抛 TaskCancelledException
// （shutdown 语义），分配失败抛 bad_alloc，绝不静默挂死。
// 帧被取消时 await_resume 抛 TaskCancelledException（协作取消）。
struct YieldAwaiter {
    detail::FrameControlPtr control;
    // schedule 结果存回 awaiter（跳板在挂起线程写、恢复线程读；
    // 旧实现读恢复线程的 thread_local，可能读到别的帧的陈旧结果）。
    std::atomic<detail::ScheduleResult> result{
        detail::ScheduleResult::Scheduled};

    bool await_ready() const noexcept { return false; }

    std::coroutine_handle<> await_suspend(std::coroutine_handle<> h) {
        control = CoroutineManager::get_instance().lookup_control(h);
        return detail::trampoline_schedule(h, nullptr, &result);
    }

    void await_resume() {
        if (control && control->is_cancelled()) {
            throw TaskCancelledException("yield cancelled");
        }
        if (result.load(std::memory_order_acquire) ==
            detail::ScheduleResult::PoolStopped) {
            throw TaskCancelledException("yield: coroutine pool stopped");
        }
        if (result.load(std::memory_order_acquire) ==
            detail::ScheduleResult::AllocFailed) {
            throw std::bad_alloc();
        }
    }
};

inline YieldAwaiter yield() noexcept {
    return {};
}

class BatchYieldAwaiter {
private:
    size_t& counter_;
    const size_t yield_interval_;
    YieldAwaiter inner_;

public:
    BatchYieldAwaiter(size_t& counter, size_t yield_interval = 100)
        : counter_(counter),
          yield_interval_(yield_interval == 0 ? 1 : yield_interval) {}

    bool await_ready() const noexcept {
        return (++counter_ % yield_interval_) != 0;
    }
    std::coroutine_handle<> await_suspend(std::coroutine_handle<> h) {
        return inner_.await_suspend(h);
    }
    void await_resume() { inner_.await_resume(); }
};

} // namespace flowcoro
