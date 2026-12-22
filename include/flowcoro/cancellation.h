#pragma once

// =====================================================================
// flowcoro/cancellation.h
//
// 结构化取消支持：CancellationToken + 取消点 + CancellationTokenSource。
//
// 解决原 Task 取消机制的两个缺陷：
//   1) 取消标志嵌在 promise 里，无法跨多个子任务共享；
//   2) 没有协作式取消检查点，co_await 一个长任务时无法被取消。
//
// 设计要点：
//   - CancellationToken 是值类型，可拷贝、可传递（共享同一份状态）
//   - CancellationTokenSource 持有真正的状态，通过 token() 派发多个 token
//   - cancel() 是线程安全的（原子 release store）
//   - 取消点 awaiter 把取消检查嵌入到 co_await 路径上
// =====================================================================

#include <atomic>
#include <memory>
#include <chrono>
#include <coroutine>
#include <stdexcept>
#include <thread>
#include <utility>
#include <mutex>
#include <vector>

namespace flowcoro {

// 取消时抛出的异常
class CancellationTokenException : public std::runtime_error {
public:
    CancellationTokenException()
        : std::runtime_error("operation was cancelled") {}
    explicit CancellationTokenException(const char* msg)
        : std::runtime_error(msg) {}
};

namespace detail {

struct CancellationState {
    std::atomic<bool> cancelled{false};

    // 注册的回调，用于级联取消子 token / 唤醒等待者。
    // 若取消已发生，新注册的回调会立即同步执行。
    //
    // 回调契约：fn 必须 noexcept 语义（内部不得抛异常）。即便抛了，
    // 本实现也会 containment 住，保证其余回调照常触发、cancel() 不抛，
    // 避免一个坏回调让后面的取消通知全部丢失。
    //
    // 注销竞态（FC-3 续）：旧实现 fire 时在锁外先 load unregistered
    // 再调 fn(ctx)，unregister 恰好插在这两步之间时，注册者以为已摘除、
    // 随即释放 ctx，fire 仍会解引用已释放内存（UAF 窗口）。
    // 现在每个 node 有状态机 Pending -> Firing -> Done / Pending ->
    // Unregistered，fire 与 unregister 用 CAS 抢 Pending，只有一方赢：
    //   - unregister 赢：回调保证不再执行，unregister 立即返回；
    //   - fire 赢：unregister 自旋等到 Done 才返回，注册者在此之后
    //     释放 ctx 才安全（回调在自身线程内重入 unregister 除外，
    //     那时 ctx 的释放本来就在回调栈内，由调用方负责）。
    // node 不在 fire/unregister 时 delete（并发遍历安全），
    // 由 ~CancellationState 统一清理。
    struct CallbackNode {
        void (*fn)(void*);
        void* ctx;
        enum class State : int { Pending, Firing, Done, Unregistered };
        std::atomic<State> state{State::Pending};
        std::atomic<std::thread::id> firing_thread{};
        CallbackNode* next{nullptr};
    };

    CallbackNode* callbacks_head{nullptr};
    // 自旋锁保护 callbacks 链表
    std::atomic<bool> lock{false};

    void lock_list() noexcept {
        bool expected = false;
        while (!lock.compare_exchange_weak(
                expected, true, std::memory_order_acquire)) {
            expected = false;
            std::this_thread::yield();
        }
    }
    void unlock_list() noexcept {
        lock.store(false, std::memory_order_release);
    }

    static void invoke_contained(void (*fn)(void*), void* ctx) noexcept {
        try {
            fn(ctx);
        } catch (...) {
            // 见上方回调契约：contained，保证其余取消通知不丢失。
        }
    }

    // 返回 handle（node 指针）用于后续 unregister。
    // 若已取消，同步执行后返回 nullptr（无需 unregister）。
    void* register_callback(void (*fn)(void*), void* ctx) {
        auto* node = new CallbackNode{fn, ctx};

        lock_list();
        // 在锁内检查 cancelled（避免漏掉已发生的取消）
        if (cancelled.load(std::memory_order_acquire)) {
            unlock_list();
            // 已取消：立即同步执行回调，不入链
            invoke_contained(fn, ctx);
            delete node;
            return nullptr;
        }

        node->next = callbacks_head;
        callbacks_head = node;
        unlock_list();
        return node;
    }

    // 注销回调。返回后保证：回调不会再被执行，或已执行完毕
    // （回调在自身线程内重入调用本函数时不等待，见上方说明）。
    // handle 为 nullptr（已同步执行）时是 no-op。
    void unregister_callback(void* handle) noexcept {
        if (!handle) return;
        auto* node = static_cast<CallbackNode*>(handle);
        auto expected = CallbackNode::State::Pending;
        if (node->state.compare_exchange_strong(
                expected, CallbackNode::State::Unregistered,
                std::memory_order_acq_rel)) {
            return;  // 赢了：回调保证不再执行
        }
        if (expected == CallbackNode::State::Firing) {
            if (node->firing_thread.load(std::memory_order_acquire) ==
                std::this_thread::get_id()) {
                return;  // 回调内重入：不能等自己
            }
            while (node->state.load(std::memory_order_acquire) ==
                   CallbackNode::State::Firing) {
                std::this_thread::yield();
            }
        }
        // Done / Unregistered：无事可做
    }

    void fire_callbacks() noexcept {
        // 锁内摘下整条链：此后 register 只会走已取消同步路径，不入链，
        // 遍历无需再持锁，回调里调 cancel/register/unregister 不死锁。
        lock_list();
        CallbackNode* cur = callbacks_head;
        callbacks_head = nullptr;
        unlock_list();

        CallbackNode* chain_head = cur;
        while (cur) {
            CallbackNode* next = cur->next;
            auto expected = CallbackNode::State::Pending;
            if (cur->state.compare_exchange_strong(
                    expected, CallbackNode::State::Firing,
                    std::memory_order_acq_rel)) {
                cur->firing_thread.store(std::this_thread::get_id(),
                                         std::memory_order_release);
                invoke_contained(cur->fn, cur->ctx);
                cur->state.store(CallbackNode::State::Done,
                                 std::memory_order_release);
            }
            // CAS 输 = 已被 unregister，跳过
            cur = next;
        }
        // node 的回收：unregister 可能仍持有 handle 并在等 Done，
        // 不能在此 delete。整条链移入 retired 列表，由 ~CancellationState
        // 在引用计数归零（所有 token/handle 持有者都已释放）时清理。
        // 注：unregister 的调用方必须持有 token 拷贝（promise 里存了
        // attached_token_），保证 state 活过 unregister 调用本身。
        if (chain_head) {
            CallbackNode* tail = chain_head;
            while (tail->next) tail = tail->next;
            lock_list();
            tail->next = retired_head;
            retired_head = chain_head;
            unlock_list();
        }
    }

    CallbackNode* retired_head{nullptr};

    ~CancellationState() {
        // state 引用归零才进这里：所有 token 与 unregister 调用方
        // （持有 token 拷贝）都已释放，node 可安全清理。
        for (CallbackNode* head : {callbacks_head, retired_head}) {
            while (head) {
                CallbackNode* next = head->next;
                delete head;
                head = next;
            }
        }
    }
};

} // namespace detail

// =====================================================================
// CancellationToken — 值类型，可拷贝共享同一状态
// =====================================================================
class CancellationTokenSource; // 前向声明

class CancellationToken {
public:
    CancellationToken() = default;  // 默认构造的 token 永不取消

    explicit CancellationToken(std::shared_ptr<detail::CancellationState> state)
        : state_(std::move(state)) {}

    bool is_cancelled() const noexcept {
        return state_ && state_->cancelled.load(std::memory_order_acquire);
    }

    // 显式协作式取消检查点
    void throw_if_cancellation_requested() const {
        if (is_cancelled()) {
            throw CancellationTokenException();
        }
    }

    // 注册一个回调，在取消发生时被调用一次（若已取消则立即同步调用）。
    // 回调必须 noexcept 语义；抛出的异常会被 containment，
    // 不影响其余回调触发、cancel() 也不抛。
    // 返回 handle 用于后续 unregister（nullptr 表示已同步执行，无需 unregister）。
    // 注意：取消进行中并发 register 的回调可能与既有回调并发执行，
    // 回调之间不保证顺序。
    void* register_callback(void (*fn)(void*), void* ctx) const {
        if (state_) {
            return state_->register_callback(fn, ctx);
        }
        return nullptr;
    }

    // 注销回调。在 promise 析构前调用：返回后保证回调不会再执行、
    // 或已执行完毕，此后释放 ctx 才安全（回调自身线程内重入除外）。
    // 调用方必须持有本 token 拷贝活过 unregister 调用本身。
    void unregister_callback(void* handle) const {
        if (state_ && handle) {
            state_->unregister_callback(handle);
        }
    }

    bool operator==(const CancellationToken& other) const noexcept {
        return state_ == other.state_;
    }

    bool operator!=(const CancellationToken& other) const noexcept {
        return !(*this == other);
    }

private:
    std::shared_ptr<detail::CancellationState> state_;
};

// =====================================================================
// CancellationTokenSource — 取消的源头，可创建多个共享同一状态的 token
// =====================================================================
class CancellationTokenSource {
public:
    CancellationTokenSource()
        : state_(std::make_shared<detail::CancellationState>()) {}

    CancellationToken token() const noexcept {
        return CancellationToken(state_);
    }

    // 取消：原子地设置标志并触发所有已注册回调
    void cancel() const noexcept {
        if (!state_->cancelled.exchange(true, std::memory_order_acq_rel)) {
            state_->fire_callbacks();
        }
    }

    bool is_cancelled() const noexcept {
        return state_->cancelled.load(std::memory_order_acquire);
    }

private:
    std::shared_ptr<detail::CancellationState> state_;
};

// =====================================================================
// 取消点 Awaiter：把 CancellationToken 检查嵌入到 co_await 路径
//
// 用法：
//   co_await cancellation_point(token);
//
// 行为：
//   - 已取消 -> 立即抛 CancellationTokenException
//   - 未取消 -> 立即返回，不挂起
// =====================================================================
class CancellationTokenAwaiter {
public:
    explicit CancellationTokenAwaiter(CancellationToken token)
        : token_(std::move(token)) {}

    bool await_ready() const {
        // 已取消或无效 token 直接 ready（resume 时抛出）
        // 未取消也 ready（resume 直接返回）
        return true;
    }

    void await_suspend(std::coroutine_handle<>) const noexcept {
        // 永不挂起
    }

    void await_resume() const {
        token_.throw_if_cancellation_requested();
    }

private:
    CancellationToken token_;
};

inline CancellationTokenAwaiter cancellation_point(CancellationToken token) {
    return CancellationTokenAwaiter(std::move(token));
}

// =====================================================================
// TaskGroup（nursery 风格）— 结构化并发的取消域
//
// 用法：
//   TaskGroup group;                    // 或 TaskGroup group(parent_token);
//   auto token = group.token();         // 派发给子任务（attach / 取消点）
//   group.cancel_all();                 // 真正取消本组全部子任务
//   group.mark_joined();                // 子任务已全部等齐后调用
//
// 语义（对标 folly CancellationSource 链 / libcoro 取消传播）：
//   - 每组自有 CancellationTokenSource，token() 派发的是本组 token；
//   - 构造时传 parent token 则级联：parent 取消 -> 本组自动取消；
//     本组 cancel_all 不反向影响 parent（嵌套作用域互不误伤）；
//   - 析构时若未 mark_joined，自动 cancel_all（子任务收到取消，
//     不会静默悬空）；析构前先摘除 parent 回调，不留悬空 this；
//   - track() 仅做非所有权记账（计数/清理），不 destroy handle——
//     handle 的生命周期归其所有者（如 Task），组不越权销毁。
//     等齐子任务仍由调用方用 when_all / sync_wait 等完成，
//     完成后 mark_joined() 告知本组。
//
// 旧实现缺陷（已修）：cancel_all 只置一个 bool、从不触发 token，
// 子任务根本收不到取消，是假结构化并发。
// =====================================================================
class TaskGroup {
public:
    explicit TaskGroup(CancellationToken parent = CancellationToken{})
        : parent_(std::move(parent)) {
        if (parent_.is_cancelled()) {
            source_.cancel();
        } else {
            parent_handle_ = parent_.register_callback(
                [](void* self) {
                    static_cast<TaskGroup*>(self)->source_.cancel();
                },
                this);
        }
    }

    ~TaskGroup() {
        // 先摘 parent 回调（unregister 返回后保证不再访问 this），
        // 再按 joined 状态决定是否取消本组。
        parent_.unregister_callback(parent_handle_);
        if (!joined_.load(std::memory_order_acquire)) {
            source_.cancel();
        }
    }

    TaskGroup(const TaskGroup&) = delete;
    TaskGroup& operator=(const TaskGroup&) = delete;
    TaskGroup(TaskGroup&&) = delete;
    TaskGroup& operator=(TaskGroup&&) = delete;

    // 本组 token：派发给子任务。cancel_all / parent 取消都会触发它。
    CancellationToken token() const noexcept { return source_.token(); }
    CancellationToken parent_token() const noexcept { return parent_; }

    // 非所有权记账：记录一个子任务 handle（不取得所有权、不 destroy）。
    // 组已取消时返回 false，提示调用方不要再派发新子任务。
    bool track(std::coroutine_handle<> h) {
        if (!h) return false;
        if (source_.is_cancelled()) return false;
        std::lock_guard<std::mutex> lock(mu_);
        if (source_.is_cancelled()) return false;
        handles_.push_back(h);
        return true;
    }

    std::size_t tracked_count() const {
        std::lock_guard<std::mutex> lock(mu_);
        return handles_.size();
    }

    // 取消本组全部子任务（触发本组 token 的全部回调与取消点）。
    // 不影响 parent。幂等、线程安全。
    void cancel_all() noexcept { source_.cancel(); }

    bool is_cancelled() const noexcept { return source_.is_cancelled(); }

    // 子任务已全部等齐：析构时不再自动取消。
    void mark_joined() noexcept {
        joined_.store(true, std::memory_order_release);
    }
    bool joined() const noexcept {
        return joined_.load(std::memory_order_acquire);
    }

private:
    CancellationToken parent_;
    CancellationTokenSource source_;
    void* parent_handle_{nullptr};
    std::atomic<bool> joined_{false};
    mutable std::mutex mu_;
    std::vector<std::coroutine_handle<>> handles_;
};

} // namespace flowcoro
