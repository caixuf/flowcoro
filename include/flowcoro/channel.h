#pragma once

// =====================================================================
// flowcoro/channel.h — 协程有界/无界通道（mutex + FIFO 等待队列）
//
// 语义契约（2026-12-22 显式化，对齐 Kun message_bus 的实战教训：
// 满/关/丢弃必须显式可观测，绝不静默）：
//
//   · send() 返回 true ⇔ 元素已入队；返回 false ⇔ 通道已关闭。
//     **不会**因「满」或竞态被唤醒后虚假失败 —— 满时挂起等待，
//     被唤醒后若空间又被先到者占走，会重新排队继续等（FIFO 公平：
//     后到发送者不得插队到已排队发送者之前）。
//   · recv() 返回有值 ⇔ 取到元素；返回 nullopt ⇔ 通道已关闭且
//     缓冲已空。**不会**因竞态虚假返回 nullopt 冒充关闭 —— 多个
//     接收者竞争时落败者重新排队继续等。关闭后缓冲元素仍可取完，
//     取完才返回 nullopt（drain 语义）。
//   · close() 幂等，返回是否由本次调用完成关闭；唤醒全部等待者：
//     等待中的 send 返回 false（计入 send_rejected_closed），等待中
//     的 recv 先取完缓冲、空了返回 nullopt。
//   · capacity==0 表示无界（永不因满挂起），其余为有界背压。
//   · try_send/try_recv 非阻塞版：满/空/关闭立即返回，拒绝计数。
//   · stats() 暴露 sent/received/拒绝计数/高水位/等待者数，
//     背压与丢弃在运行期可观测，不靠猜。
//
// 已知边界（残差，明说）：
//   · 等待者协程帧必须存活到被唤醒：通道不感知外部取消，若协程
//     在排队等待期间被销毁，队列中句柄悬垂。取消集成需与结构化
//     并发模块统一设计，本模块不假装支持。
//   · 唤醒经 CoroutineManager::schedule_resume 投递（不在持锁状态
//     下 resume，避免重入死锁与回调风暴）。
// =====================================================================

#include "core.h"
#include "memory_pool.h"
#include <cstdint>
#include <deque>
#include <mutex>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace flowcoro {

template<typename T>
class Channel {
private:
    struct Waiter {
        std::coroutine_handle<> handle;
        // 已被唤醒投递、尚未重新判定。防重复 schedule_resume 同一
        // 句柄；也覆盖「已入队但 await_suspend 尚未设置 handle」的
        // 窗口：此时只置标志，await_suspend 见标志直接不挂起。
        bool wake_pending = false;
    };

    struct ChannelState {
        std::deque<T> buffer;
        mutable std::mutex mutex;
        bool closed = false;
        size_t capacity;  // 0 = 无界

        // FIFO 等待队列：节点由等待者协程帧持有（send/recv 局部变量），
        // 队列只存指针；仅队首等待者可消费新空间/新元素（防插队饿死）。
        // 等待者只由自己在消费/退出时摘队，唤醒方不摘队。
        std::deque<Waiter*> send_waiters;
        std::deque<Waiter*> recv_waiters;

        std::uint64_t sent = 0;
        std::uint64_t received = 0;
        std::uint64_t send_rejected_closed = 0;
        std::uint64_t send_rejected_full = 0;
        std::uint64_t recv_rejected_empty = 0;
        size_t high_watermark = 0;

        explicit ChannelState(size_t cap) : capacity(cap) {}

        bool has_space() const {
            return capacity == 0 || buffer.size() < capacity;
        }
    };

    std::shared_ptr<ChannelState> state_;

    // 持锁收集需唤醒句柄，解锁后统一投递。
    static void mark_wake(Waiter* w,
                          std::vector<std::coroutine_handle<>>& out) {
        if (w->wake_pending) return;
        w->wake_pending = true;
        if (w->handle) out.push_back(w->handle);
    }
    static void wake_all(const std::vector<std::coroutine_handle<>>& hs) {
        for (auto h : hs) {
            if (h) CoroutineManager::get_instance().schedule_resume(h);
        }
    }
    static void remove_waiter(std::deque<Waiter*>& q, Waiter* w) {
        for (auto it = q.begin(); it != q.end(); ++it) {
            if (*it == w) {
                q.erase(it);
                return;
            }
        }
    }

    // 等待挂起：handle 在此设置；若已被 mark_wake（wake_pending），
    // 直接返回 false 不挂起，回到循环重新判定 —— 唤醒竞态不丢失。
    struct WaitAwaiter {
        ChannelState* state;
        Waiter* waiter;
        bool await_ready() const noexcept { return false; }
        bool await_suspend(std::coroutine_handle<> h) {
            std::lock_guard<std::mutex> lock(state->mutex);
            waiter->handle = h;
            if (waiter->wake_pending) {
                waiter->wake_pending = false;
                return false;
            }
            return true;
        }
        void await_resume() const noexcept {}
    };

public:
    struct Stats {
        std::uint64_t sent = 0;
        std::uint64_t received = 0;
        std::uint64_t send_rejected_closed = 0;
        std::uint64_t send_rejected_full = 0;
        std::uint64_t recv_rejected_empty = 0;
        size_t size = 0;
        size_t capacity = 0;  // 0 = 无界
        size_t high_watermark = 0;
        size_t send_waiters = 0;
        size_t recv_waiters = 0;
        bool closed = false;
    };

    explicit Channel(size_t capacity = 0)
        : state_(std::allocate_shared<ChannelState>(
            flowcoro::PoolAllocator<ChannelState>{}, capacity)) {}

    // 发送：满时挂起（FIFO 排队），关闭时返回 false。见文件头契约。
    Task<bool> send(T value) {
        auto state = state_;  // 挂起期间保活状态
        Waiter waiter{};
        bool queued = false;
        for (;;) {
            std::vector<std::coroutine_handle<>> wake;
            bool done = false;
            bool result = false;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                waiter.wake_pending = false;
                if (state->closed) {
                    ++state->send_rejected_closed;
                    if (queued) remove_waiter(state->send_waiters, &waiter);
                    done = true;
                    result = false;
                } else {
                    // 仅无人排队、或自己是队首时可占用空间（防插队）
                    const bool my_turn = state->send_waiters.empty() ||
                        (queued && state->send_waiters.front() == &waiter);
                    if (my_turn && state->has_space()) {
                        if (queued) state->send_waiters.pop_front();
                        state->buffer.push_back(std::move(value));
                        ++state->sent;
                        if (state->buffer.size() > state->high_watermark)
                            state->high_watermark = state->buffer.size();
                        if (!state->recv_waiters.empty())
                            mark_wake(state->recv_waiters.front(), wake);
                        // 链式唤醒：仍有空间则叫醒下一个排队发送者
                        if (state->has_space() &&
                            !state->send_waiters.empty())
                            mark_wake(state->send_waiters.front(), wake);
                        done = true;
                        result = true;
                    } else if (!queued) {
                        state->send_waiters.push_back(&waiter);
                        queued = true;
                    }
                }
            }
            wake_all(wake);
            if (done) co_return result;
            co_await WaitAwaiter{state.get(), &waiter};
        }
    }

    // 接收：空时挂起（FIFO 排队），关闭且取空后返回 nullopt。
    Task<std::optional<T>> recv() {
        auto state = state_;
        Waiter waiter{};
        bool queued = false;
        for (;;) {
            std::vector<std::coroutine_handle<>> wake;
            std::optional<T> result;
            bool done = false;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                waiter.wake_pending = false;
                const bool my_turn = state->recv_waiters.empty() ||
                    (queued && state->recv_waiters.front() == &waiter);
                if (my_turn && !state->buffer.empty()) {
                    if (queued) state->recv_waiters.pop_front();
                    result = std::move(state->buffer.front());
                    state->buffer.pop_front();
                    ++state->received;
                    // 空间释放唤醒队首发送者（旧实现此处漏唤醒，
                    // 发送者会静默挂死到下一次 recv —— 本次修复点）
                    if (!state->send_waiters.empty())
                        mark_wake(state->send_waiters.front(), wake);
                    // 链式唤醒：缓冲仍有元素则叫醒下一个排队接收者
                    if (!state->buffer.empty() &&
                        !state->recv_waiters.empty())
                        mark_wake(state->recv_waiters.front(), wake);
                    done = true;
                } else if (state->closed && state->buffer.empty()) {
                    if (queued) remove_waiter(state->recv_waiters, &waiter);
                    // 链式唤醒剩余接收者逐个退出，不留挂死等待者
                    if (!state->recv_waiters.empty())
                        mark_wake(state->recv_waiters.front(), wake);
                    done = true;  // result 保持 nullopt
                } else if (!queued) {
                    state->recv_waiters.push_back(&waiter);
                    queued = true;
                }
            }
            wake_all(wake);
            if (done) co_return result;
            co_await WaitAwaiter{state.get(), &waiter};
        }
    }

    // 非阻塞发送：成功 true；满/关闭 false 并计数。拒绝时 value 析构。
    bool try_send(T value) {
        std::vector<std::coroutine_handle<>> wake;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (state_->closed) {
                ++state_->send_rejected_closed;
                return false;
            }
            if (!state_->send_waiters.empty() || !state_->has_space()) {
                ++state_->send_rejected_full;
                return false;
            }
            state_->buffer.push_back(std::move(value));
            ++state_->sent;
            if (state_->buffer.size() > state_->high_watermark)
                state_->high_watermark = state_->buffer.size();
            if (!state_->recv_waiters.empty())
                mark_wake(state_->recv_waiters.front(), wake);
        }
        wake_all(wake);
        return true;
    }

    // 非阻塞接收：有值取走；空返回 nullopt 并计数（关闭且空同样
    // nullopt，用 is_closed()/drained() 区分）。
    std::optional<T> try_recv() {
        std::vector<std::coroutine_handle<>> wake;
        std::optional<T> result;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (state_->buffer.empty() || !state_->recv_waiters.empty()) {
                ++state_->recv_rejected_empty;
                return std::nullopt;
            }
            result = std::move(state_->buffer.front());
            state_->buffer.pop_front();
            ++state_->received;
            if (!state_->send_waiters.empty())
                mark_wake(state_->send_waiters.front(), wake);
        }
        wake_all(wake);
        return result;
    }

    // 关闭：幂等，返回是否本次完成关闭。唤醒全部等待者（解锁后投递）；
    // 等待者自行摘队并按契约返回，缓冲元素仍可 drain。
    bool close() {
        std::vector<std::coroutine_handle<>> wake;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (state_->closed) return false;
            state_->closed = true;
            for (auto* w : state_->send_waiters) mark_wake(w, wake);
            for (auto* w : state_->recv_waiters) mark_wake(w, wake);
        }
        wake_all(wake);
        return true;
    }

    bool is_closed() const {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->closed;
    }

    bool drained() const {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->closed && state_->buffer.empty();
    }

    size_t size() const {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->buffer.size();
    }

    size_t capacity() const noexcept { return state_->capacity; }

    Stats stats() const {
        std::lock_guard<std::mutex> lock(state_->mutex);
        Stats s;
        s.sent = state_->sent;
        s.received = state_->received;
        s.send_rejected_closed = state_->send_rejected_closed;
        s.send_rejected_full = state_->send_rejected_full;
        s.recv_rejected_empty = state_->recv_rejected_empty;
        s.size = state_->buffer.size();
        s.capacity = state_->capacity;
        s.high_watermark = state_->high_watermark;
        s.send_waiters = state_->send_waiters.size();
        s.recv_waiters = state_->recv_waiters.size();
        s.closed = state_->closed;
        return s;
    }
};

// 便利函数 - 使用内存池优化
template<typename T>
auto make_channel(size_t capacity = 0) {
    return std::allocate_shared<Channel<T>>(
        flowcoro::PoolAllocator<Channel<T>>{}, capacity);
}

} // namespace flowcoro
