#pragma once

/**
 * @file coroutine_task.h
 * @brief BusAwaitable — C 风格回调消息总线与 C++20 协程的桥。
 *
 * Bus 概念：
 * @code
 *   SubscriptionHandle Bus::subscribe(void(*cb)(const Message*, void*), void*);
 *   void Bus::unsubscribe(SubscriptionHandle);
 * @endcode
 * unsubscribe() 必须同步：返回后不再投递、在途回调已完成。
 *
 * 评审修复（核心 #7 subscribed 窗口竞态 + #6 schedule 失败传导）：
 * 订阅状态机 Idle -> Subscribing -> Subscribed -> Unsubscribed，
 * mutex+cv 串行化 await_suspend / 析构 / await_resume：
 *   - subscribe() 期间同步投递：只存消息不调度，await_suspend
 *     发现已认领后返回 false 不挂起（旧实现调度恢复尚未挂起的帧）。
 *   - 帧在 subscribe() 进行中被销毁：析构等状态离开 Subscribing
 *     后再退订，不再因 subscribed=false 跳过退订导致订阅泄漏 +
 *     user_data 悬垂。
 *   - 消息 / 取消 / 析构三方一次性认领恢复；schedule 失败按原因
 *     处置（帧已没了丢弃，pool 已停内联恢复），不静默挂死。
 *   - 帧取消时唤醒并在 await_resume 抛 TaskCancelledException。
 */

#include <atomic>
#include <condition_variable>
#include <coroutine>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include "coroutine_manager.h"

namespace flowcoro {

template<typename Message, typename Bus>
class BusAwaitable {
public:
    using CallbackFn = void (*)(const Message*, void*);
    using SubscriptionHandle = decltype(std::declval<Bus&>().subscribe(
        std::declval<CallbackFn>(), std::declval<void*>()));

    explicit BusAwaitable(Bus& bus)
        : bus_(bus), state_(std::make_shared<State>()) {}

    BusAwaitable(const BusAwaitable&) = delete;
    BusAwaitable& operator=(const BusAwaitable&) = delete;
    BusAwaitable(BusAwaitable&&) = delete;
    BusAwaitable& operator=(BusAwaitable&&) = delete;

    ~BusAwaitable() { unsubscribe_once(); }

    bool await_ready() const noexcept { return false; }

    bool await_suspend(std::coroutine_handle<> h) {
        auto& manager = CoroutineManager::get_instance();
        auto control = manager.lookup_control(h);
        detail::FrameTailGuard tail(control);
        {
            std::lock_guard<std::mutex> lock(state_->mtx);
            state_->handle = h;
            state_->control = control;
            state_->phase = Phase::Subscribing;
        }
        if (control) {
            auto state = state_;
            state_->cancel_cb = control->on_cancel([state] {
                claim_and_maybe_schedule(state);
            });
        }
        // subscribe 可能同步投递（on_message 只存消息，见下），
        // 也可能在其他线程投递。sub_handle 回填与 phase 推进在
        // 锁内完成，析构等待此窗口关闭。
        SubscriptionHandle sub{};
        bool subscribe_threw = false;
        try {
            sub = bus_.subscribe(&BusAwaitable::on_message, state_.get());
        } catch (...) {
            subscribe_threw = true;
        }
        bool already_claimed = false;
        {
            std::lock_guard<std::mutex> lock(state_->mtx);
            state_->sub_handle = sub;
            state_->phase = subscribe_threw ? Phase::Idle
                                            : Phase::Subscribed;
            already_claimed =
                state_->claim_source.load(std::memory_order_acquire) != 0;
        }
        state_->cv.notify_all();
        if (subscribe_threw) {
            // 订阅失败显式传导：不挂起，await_resume 抛错。
            state_->subscribe_failed.store(true,
                                           std::memory_order_release);
            state_->claim.store(1, std::memory_order_release);
            return false;
        }
        if (already_claimed) {
            // 同步投递/取消已认领：不挂起，await_resume 取消息/抛取消。
            return false;
        }
        // committed 与认领仲裁同 ClockAwaiter：认领方 committed
        // 后 CAS 1->3 才调度，这里 CAS 1->2 成功则返回 false。
        state_->committed.store(true, std::memory_order_release);
        if (state_->claim.load(std::memory_order_acquire) != 0) {
            int expected = 1;
            if (state_->claim.compare_exchange_strong(
                    expected, 2, std::memory_order_acq_rel)) {
                return false;
            }
            return true;  // 认领方已调度，挂起等恢复
        }
        return true;
    }

    const Message& await_resume() {
        unsubscribe_once();
        if (state_->subscribe_failed.load(std::memory_order_acquire)) {
            throw std::runtime_error("BusAwaitable: subscribe failed");
        }
        if (state_->claim_source.load(std::memory_order_acquire) == 1) {
            // 消息认领赢家正在写 msg：等写完（短临界区）。
            while (!state_->msg_ready.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            return *state_->msg;
        }
        throw TaskCancelledException("bus wait cancelled");
    }

private:
    enum class Phase { Idle, Subscribing, Subscribed, Unsubscribed };

    struct State {
        std::mutex mtx;
        std::condition_variable cv;
        Phase phase{Phase::Idle};
        // 0=未认领 1=已认领待仲裁 2=await_suspend 返回 false 处置
        // 3=认领方已调度恢复
        std::atomic<int> claim{0};
        std::atomic<int> claim_source{0};  // 1=消息 2=取消
        std::atomic<bool> msg_ready{false};
        std::atomic<bool> committed{false};
        std::atomic<bool> subscribe_failed{false};
        std::optional<Message> msg;
        std::coroutine_handle<> handle{};
        detail::FrameControlPtr control;
        SubscriptionHandle sub_handle{};
        uint64_t cancel_cb{0};
    };

    // 认领恢复并在已 committed 时调度。消息/取消共用。
    static void claim_and_maybe_schedule(
            const std::shared_ptr<State>& state) noexcept {
        int src = 0;
        if (!state->claim_source.compare_exchange_strong(
                src, 2, std::memory_order_acq_rel)) {
            return;
        }
        int expected = 0;
        if (!state->claim.compare_exchange_strong(
                expected, 1, std::memory_order_acq_rel)) {
            return;
        }
        if (!state->committed.load(std::memory_order_acquire)) {
            return;  // await_suspend 尾部返回 false 处置
        }
        int exp = 1;
        if (!state->claim.compare_exchange_strong(
                exp, 3, std::memory_order_acq_rel)) {
            return;
        }
        auto& manager = CoroutineManager::get_instance();
        auto result = manager.schedule_resume_ex(state->handle);
        if (result == detail::ScheduleResult::PoolStopped ||
            result == detail::ScheduleResult::AllocFailed) {
            manager.resume_inline(state->handle);
        }
        // FrameGone：帧已销毁认领，丢弃正确。
    }

    void unsubscribe_once() noexcept {
        SubscriptionHandle sub{};
        bool do_unsubscribe = false;
        {
            std::unique_lock<std::mutex> lock(state_->mtx);
            // 等订阅窗口关闭：subscribe() 进行中时 sub_handle
            // 尚未回填，此时跳过退订会泄漏订阅且 user_data 悬垂。
            state_->cv.wait(lock, [this] {
                return state_->phase != Phase::Subscribing;
            });
            if (state_->phase == Phase::Subscribed) {
                state_->phase = Phase::Unsubscribed;
                sub = state_->sub_handle;
                do_unsubscribe = true;
            }
        }
        // 认领恢复权，防退订后回调再调度已销毁帧。
        state_->claim.exchange(1, std::memory_order_acq_rel);
        if (state_->control && state_->cancel_cb) {
            state_->control->remove_cancel_callback(state_->cancel_cb);
            state_->cancel_cb = 0;
        }
        if (do_unsubscribe) {
            try { bus_.unsubscribe(sub); } catch (...) {}
        }
    }

    static void on_message(const Message* msg, void* user_data) {
        auto* state = static_cast<State*>(user_data);
        // 先认领再写消息：只有认领赢家写 msg，杜绝双投递竞写。
        // 但认领后 await_suspend 可能返回 false 并在 await_resume
        // 读 msg——msg 写入必须在认领可见之前完成，故顺序为：
        // CAS 0->1（占位）-> 写 msg -> release 置 claim=1 已由
        // CAS 表达；读侧 await_resume 发生在调度恢复之后，
        // 调度队列同步保证 msg 写入可见。同步投递路径下
        // await_suspend 在 subscribe 返回后才查 claim，同线程
        // 程序顺序保证 msg 已写完。
        int src = 0;
        if (!state->claim_source.compare_exchange_strong(
                src, 1, std::memory_order_acq_rel)) {
            return;  // 已认领（重复投递/取消/析构）：丢弃
        }
        state->msg = *msg;
        state->msg_ready.store(true, std::memory_order_release);
        int expected = 0;
        if (!state->claim.compare_exchange_strong(
                expected, 1, std::memory_order_acq_rel)) {
            return;  // 析构已认领：不调度
        }
        if (!state->committed.load(std::memory_order_acquire)) {
            return;  // await_suspend 返回 false 处置
        }
        int exp = 1;
        if (!state->claim.compare_exchange_strong(
                exp, 3, std::memory_order_acq_rel)) {
            return;
        }
        auto& manager = CoroutineManager::get_instance();
        auto result = manager.schedule_resume_ex(state->handle);
        if (result == detail::ScheduleResult::PoolStopped ||
            result == detail::ScheduleResult::AllocFailed) {
            manager.resume_inline(state->handle);
        }
    }

    Bus& bus_;
    std::shared_ptr<State> state_;
};

} // namespace flowcoro
