#pragma once
#include "awaiter.h"
#include "coroutine_manager.h"

namespace flowcoro {
namespace detail {
// ClockAwaiter 恢复调度：pool 已停时内联恢复（await_resume 抛
// 取消），帧已没了丢弃，绝不静默挂死。
inline void clock_schedule_resume(std::coroutine_handle<> h) noexcept {
    auto& manager = CoroutineManager::get_instance();
    auto result = manager.schedule_resume_ex(h);
    if (result == ScheduleResult::PoolStopped ||
        result == ScheduleResult::AllocFailed ||
        result == ScheduleResult::Unregistered) {
        manager.resume_inline(h);
    }
}
} // namespace detail

inline void ClockAwaiter::cleanup() noexcept {
    if (!state_) return;
    // 认领恢复权：之后定时器/取消都不得再调度本帧。
    state_->claim.exchange(1, std::memory_order_acq_rel);
    auto& manager = CoroutineManager::get_instance();
    if (auto id = state_->timer_id.load(std::memory_order_acquire)) {
        manager.cancel_timer(id);
    }
    if (state_->control && state_->cancel_cb) {
        state_->control->remove_cancel_callback(state_->cancel_cb);
        state_->cancel_cb = 0;
    }
}

inline ClockAwaiter::~ClockAwaiter() {
    // 帧被销毁时运行：摘定时器 + 取消回调，防恢复已销毁帧。
    cleanup();
}

inline bool ClockAwaiter::await_suspend(std::coroutine_handle<> h) {
    auto& manager = CoroutineManager::get_instance();
    state_->handle = h;
    state_->control = manager.lookup_control(h);
    detail::FrameTailGuard tail(state_->control);

    if (state_->control && state_->control->is_cancelled()) {
        state_->claim.store(1, std::memory_order_release);
        return false;  // await_resume 抛取消
    }

    auto state = state_;
    if (state_->control) {
        state_->cancel_cb = state_->control->on_cancel([state] {
            int expected = 0;
            if (!state->claim.compare_exchange_strong(
                    expected, 1, std::memory_order_acq_rel)) {
                return;
            }
            if (auto id = state->timer_id.load(std::memory_order_acquire)) {
                CoroutineManager::get_instance().cancel_timer(id);
            }
            if (state->committed.load(std::memory_order_acquire)) {
                // 与 await_suspend 尾部仲裁：CAS 1->3 成功才调度，
                // 失败说明 await_suspend 已返回 false 处置。
                int exp = 1;
                if (state->claim.compare_exchange_strong(
                        exp, 3, std::memory_order_acq_rel)) {
                    detail::clock_schedule_resume(state->handle);
                }
            }
            // 未 committed：await_suspend 尾部发现已认领，返回
            // false 不挂起，await_resume 抛取消。
        });
        if (state_->claim.load(std::memory_order_acquire) != 0) {
            return false;  // 注册期间已被取消同步认领
        }
    }

    auto when = std::chrono::steady_clock::now() + duration_;
    uint64_t timer_id = manager.add_timer_claim(when, h, [state] {
        int expected = 0;
        if (!state->claim.compare_exchange_strong(
                expected, 1, std::memory_order_acq_rel)) {
            return false;
        }
        // 未 committed 时不调度：await_suspend 返回 false 直接
        // await_resume（睡眠已到期）。committed 时 CAS 1->3
        // 与 await_suspend 尾部仲裁，成功才让 manager 调度。
        if (!state->committed.load(std::memory_order_acquire)) {
            return false;
        }
        int exp = 1;
        return state->claim.compare_exchange_strong(
            exp, 3, std::memory_order_acq_rel);
    });
    state_->timer_id.store(timer_id, std::memory_order_release);
    if (timer_id == 0) {
        // manager 已 shutdown：显式失败，不挂起。
        state_->stopped.store(true, std::memory_order_release);
        state_->claim.store(1, std::memory_order_release);
        return false;
    }
    // 若取消已认领，取消回调可能没看到 timer_id（当时为 0）：
    // 这里补摘定时器。
    if (state_->claim.load(std::memory_order_acquire) != 0) {
        manager.cancel_timer(timer_id);
        return false;
    }
    state_->committed.store(true, std::memory_order_release);
    // committed 置位与认领竞态：认领方若在 committed 前认领则
    // 不调度，靠这里返回 false；若在 committed 后认领则它调度。
    // claim 的 acq_rel 与 committed 的 release/acquire 保证
    // 至少一方看到对方状态，不会双漏/双跑（认领 CAS 唯一）。
    if (state_->claim.load(std::memory_order_acquire) != 0) {
        // 认领发生在 committed 之前（它没调度）或之后（它已调度）。
        // 区分：committed 置位后认领方读到 committed=true 才调度；
        // 本线程无法区分，故用调度认领二次 CAS 仲裁——
        // 这里尝试把 claim 从 1 改到 2 表示「由 await_suspend
        // 返回 false 处置」，认领方调度前须 CAS 1->3。
        int expected = 1;
        if (state_->claim.compare_exchange_strong(
                expected, 2, std::memory_order_acq_rel)) {
            return false;
        }
        // 认领方已 CAS 到 3 并负责调度：正常挂起等恢复。
        return true;
    }
    return true;
}

inline void ClockAwaiter::await_resume() {
    bool cancelled = state_->control && state_->control->is_cancelled();
    bool stopped = state_->stopped.load(std::memory_order_acquire);
    cleanup();
    if (cancelled) {
        throw TaskCancelledException("sleep cancelled");
    }
    if (stopped) {
        throw TaskCancelledException(
            "sleep: coroutine manager shut down");
    }
}

} // namespace flowcoro
