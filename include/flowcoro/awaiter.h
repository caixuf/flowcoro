#pragma once
#include <atomic>
#include <chrono>
#include <coroutine>
#include <memory>

namespace flowcoro {

class CoroutineManager;
namespace detail {
struct FrameControl;
}

// 时钟等待器（sleep）。协作取消语义：帧被取消时立即唤醒，
// await_resume 抛 TaskCancelledException（不再睡满全程）。
// 定时器触发 / 取消 / 析构三方一次性认领恢复，杜绝双重 resume；
// manager 已 shutdown 时显式抛取消，不永久挂起。
class ClockAwaiter {
public:
    struct State {
        std::atomic<int> claim{0};        // 0=未认领 1=已认领恢复
        std::atomic<bool> committed{false}; // await_suspend 已承诺挂起
        std::atomic<bool> stopped{false};   // manager shutdown
        std::coroutine_handle<> handle{};
        std::shared_ptr<detail::FrameControl> control;
        std::atomic<uint64_t> timer_id{0};
        uint64_t cancel_cb{0};
    };

private:
    std::chrono::milliseconds duration_;
    std::shared_ptr<State> state_ = std::make_shared<State>();

public:
    explicit ClockAwaiter(std::chrono::milliseconds duration)
        : duration_(duration) {}

    template<typename Rep, typename Period>
    explicit ClockAwaiter(std::chrono::duration<Rep, Period> duration)
        : ClockAwaiter(
              std::chrono::duration_cast<std::chrono::milliseconds>(duration)) {}

    ~ClockAwaiter();

    ClockAwaiter(const ClockAwaiter&) = delete;
    ClockAwaiter& operator=(const ClockAwaiter&) = delete;
    ClockAwaiter(ClockAwaiter&& other) noexcept
        : duration_(other.duration_), state_(std::move(other.state_)) {}
    ClockAwaiter& operator=(ClockAwaiter&& other) noexcept {
        if (this != &other) {
            cleanup();
            duration_ = other.duration_;
            state_ = std::move(other.state_);
        }
        return *this;
    }

    bool await_ready() const noexcept {
        return duration_.count() <= 0;
    }
    bool await_suspend(std::coroutine_handle<> h);
    void await_resume();

private:
    void cleanup() noexcept;
};

using SleepAwaiter = ClockAwaiter;
using CoroutineFriendlySleepAwaiter = ClockAwaiter;
using EnhancedSleepAwaiter = ClockAwaiter;

} // namespace flowcoro

#include "awaiter_impl.h"
