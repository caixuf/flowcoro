#pragma once

// =====================================================================
// flowcoro/cancellation.h
//
// 结构化取消支持：CancellationToken + 取消点 + CancellationTokenSource
// + TaskGroup（nursery 风格取消域 / join 域）。
//
// =====================================================================
// 回调契约（类级契约，CancellationToken / Source / TaskGroup /
// CoroutineScope 全部适用，2026-12-22 评审修复波升为类级）：
//
//   线程与顺序：
//   - cancel() 可在任意线程调用；回调在调用 cancel() 的线程上同步执行。
//   - 同一次 cancel() 触发的回调按注册逆序（LIFO）执行；但取消进行中
//     并发 register_callback 的回调会立即在注册线程同步执行，可能与
//     既有回调并发、顺序不保证。回调之间不得假设互斥或顺序。
//   - 回调必须 noexcept 语义且不得长时间阻塞：cancel() 同步等全部
//     回调返回，unregister_callback() 会等正在执行的回调结束。
//     回调抛出的异常被 containment（吞掉），不影响其余回调，
//     cancel() 本身不抛。
//
//   重入与销毁（共享状态守卫，评审 UAF 两条的真修）：
//   - 回调内可重入 cancel() / register_callback() /
//     unregister_callback()，不死锁。
//   - 回调内销毁唯一持有者 CancellationTokenSource、销毁
//     TaskGroup / CoroutineScope 均安全：cancel/register/unregister
//     与 group/scope 的每个入口都先把共享 Impl/state 拷贝到局部
//     shared_ptr，回调返回后不再解引用已销毁的 this。注意这只保证
//     本库内部状态不 UAF；回调之后若用户代码再访问已销毁对象本身
//     （裸指针成员等）仍是用户 UB。
//   - 回调内销毁正在被 cancel 的 group/scope 时，其余已登记帧仍会
//     被销毁（scope）/ 子任务仍收到取消（group），语义不因销毁中断。
//
//   ctx 与 handle 生命周期：
//   - ctx 必须活到 unregister_callback() 返回之后（或回调已执行完
//     之后）才能释放。unregister 返回保证：回调不会再执行，或已
//     执行完毕。唯一例外：回调在自身线程内重入 unregister 同一
//     handle 时不等待（不能等自己），此时 ctx 的释放本来就在回调
//     栈内，由调用方负责。
//   - handle 被 unregister 消费：同一 handle 不得 unregister 两次
//     （第二次是 UB，node 已回收）。nullptr handle 的 unregister
//     是 no-op（表示回调已同步执行）。
//   - 不 unregister 的注册：node 保留到 token 状态销毁为止。
//     长寿 token 上反复 register+unregister 的 node 会被摘链回收，
//     保留量只与当前活注册数成正比（见 registered_callback_count）。
//   - 调用 unregister 时必须持有 token 拷贝活过调用本身。
//
//   默认 token：
//   - 默认构造的 token 永不取消（is_valid()==false）。对它
//     register_callback 不再静默吞掉：回调被真实登记（返回有效
//     handle、registered_callback_count 可见）、永不触发，
//     unregister 时回收。attach 默认 token 等价于“无取消源”。
//
//   noexcept：
//   - register_callback / unregister_callback / cancel 均为
//     noexcept。register 的 node 分配失败是显式致命错误
//     （打印后 abort），不静默丢回调——这使 Task::
//     attach_cancellation_token 的 noexcept 成为真话（此前 new
//     可抛 bad_alloc 穿过 noexcept 直接 terminate 且无诊断）。
// =====================================================================

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include "cancelled_exception.h"

namespace flowcoro {

// 取消时抛出的异常。继承核心的 TaskCancelledException（集成对账）：
// 核心 sleep/await 取消抛基类、本文件 token 检查抛本类，
// TaskGroup 认基类即可统一判定「本组取消引起」。
class CancellationTokenException : public TaskCancelledException {
public:
    CancellationTokenException()
        : TaskCancelledException("operation was cancelled") {}
    explicit CancellationTokenException(const char* msg)
        : TaskCancelledException(msg) {}
};

namespace detail {

struct CancellationState {
    std::atomic<bool> cancelled{false};

    // CallbackNode 生命周期（评审第 2 条：只增不减的真修）：
    //   - cb 链表：待触发回调（头插，fire 时 LIFO）。
    //   - all 链表：全部未 unregister 的 node 注册表，state 析构时
    //     清理从未 unregister 的 node。
    //   - refs：注册表持 1 份（unregister 或 state 析构时放掉），
    //     fire 摘链遍历时每 node 再持 1 份。unregister 摘链 +
    //     放注册表引用后，refs 归零即 delete——长寿 token 上
    //     register/unregister 循环不再无界保留死 node。
    //   - 状态机 Pending -> Firing -> Done / Pending -> Unregistered：
    //     fire 与 unregister 用 CAS 抢 Pending，只有一方赢：
    //       unregister 赢：回调保证不再执行，立即返回；
    //       fire 赢：unregister 自旋等到 Done 才返回（回调自身
    //       线程内重入除外），此后释放 ctx 才安全。
    struct CallbackNode {
        void (*fn)(void*);
        void* ctx;
        enum class State : int { Pending, Firing, Done, Unregistered };
        std::atomic<State> state{State::Pending};
        std::atomic<std::thread::id> firing_thread{};
        std::atomic<int> refs{1};  // 注册表引用
        CallbackNode* cb_prev{nullptr};
        CallbackNode* cb_next{nullptr};
        CallbackNode* all_prev{nullptr};
        CallbackNode* all_next{nullptr};
        bool in_cb_list{false};   // 以下两标志只在 lock 内读写
        bool in_all_list{false};
    };

    CallbackNode* callbacks_head{nullptr};
    CallbackNode* all_head{nullptr};
    std::atomic<std::size_t> registered_count{0};
    // 自旋锁保护链表（临界区极短、锁内从不调回调；保持 cancel/
    // register/unregister 的 noexcept 为真）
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
            // 见文件头回调契约：contained，保证其余取消通知不丢失。
        }
    }

    static void release_ref(CallbackNode* node) noexcept {
        if (node->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            delete node;
        }
    }

    // 返回 handle（node 指针）用于后续 unregister，handle 被
    // unregister 消费。已取消时同步执行回调并返回 nullptr。
    void* register_callback(void (*fn)(void*), void* ctx) noexcept {
        lock_list();
        const bool already = cancelled.load(std::memory_order_acquire);
        unlock_list();
        if (already) {
            // 已取消：立即同步执行，不分配 node、不入链。
            // 调用方（token/source）已把 state 拷贝到局部，
            // 回调销毁唯一持有者也不会 UAF 本函数。
            invoke_contained(fn, ctx);
            return nullptr;
        }
        auto* node = new (std::nothrow) CallbackNode{fn, ctx};
        if (!node) {
            std::fprintf(stderr,
                         "flowcoro: CancellationToken::register_callback "
                         "allocation failed (fatal, callback not dropped "
                         "silently)\n");
            std::abort();
        }
        lock_list();
        // 锁内复查 cancelled：与 fire 摘链串行化，保证不漏取消——
        // 要么 node 入链被 fire 摘走，要么这里看到已取消走同步路径。
        if (cancelled.load(std::memory_order_acquire)) {
            unlock_list();
            delete node;
            invoke_contained(fn, ctx);
            return nullptr;
        }
        node->cb_next = callbacks_head;
        if (callbacks_head) callbacks_head->cb_prev = node;
        callbacks_head = node;
        node->in_cb_list = true;
        node->all_next = all_head;
        if (all_head) all_head->all_prev = node;
        all_head = node;
        node->in_all_list = true;
        registered_count.fetch_add(1, std::memory_order_relaxed);
        unlock_list();
        return node;
    }

    // 注销回调并回收 node。返回后保证回调不会再执行、或已执行
    // 完毕，此后释放 ctx 才安全（回调自身线程内重入除外）。
    // handle 被本调用消费，不得重复 unregister。
    void unregister_callback(void* handle) noexcept {
        if (!handle) return;
        auto* node = static_cast<CallbackNode*>(handle);
        // 先摘链（O(1)）：cb 链若已被 fire 摘走则 in_cb_list=false，
        // 不触碰 fire 正在遍历的 cb_next。
        lock_list();
        if (node->in_cb_list) {
            if (node->cb_prev) node->cb_prev->cb_next = node->cb_next;
            else callbacks_head = node->cb_next;
            if (node->cb_next) node->cb_next->cb_prev = node->cb_prev;
            node->in_cb_list = false;
        }
        if (node->in_all_list) {
            if (node->all_prev) node->all_prev->all_next = node->all_next;
            else all_head = node->all_next;
            if (node->all_next) node->all_next->all_prev = node->all_prev;
            node->in_all_list = false;
            registered_count.fetch_sub(1, std::memory_order_relaxed);
        }
        unlock_list();

        auto expected = CallbackNode::State::Pending;
        if (!node->state.compare_exchange_strong(
                expected, CallbackNode::State::Unregistered,
                std::memory_order_acq_rel)) {
            if (expected == CallbackNode::State::Firing &&
                node->firing_thread.load(std::memory_order_acquire) !=
                    std::this_thread::get_id()) {
                while (node->state.load(std::memory_order_acquire) ==
                       CallbackNode::State::Firing) {
                    std::this_thread::yield();
                }
            }
            // Done / Unregistered / 自身回调内重入：无事可等
        }
        // 放掉注册表引用：fire 遍历引用还在则由 fire 最后 delete。
        release_ref(node);
    }

    void fire_callbacks() noexcept {
        // 锁内摘下整条 cb 链并给每 node 加遍历引用：此后 register
        // 只走已取消同步路径，遍历无需持锁，回调重入不死锁；
        // 并发 unregister 摘 all 链 + 放注册表引用也不会 delete
        // 正在遍历的 node。
        lock_list();
        CallbackNode* cur = callbacks_head;
        callbacks_head = nullptr;
        for (CallbackNode* n = cur; n; n = n->cb_next) {
            n->in_cb_list = false;
            n->refs.fetch_add(1, std::memory_order_relaxed);
        }
        unlock_list();

        while (cur) {
            CallbackNode* next = cur->cb_next;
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
            release_ref(cur);  // 放遍历引用
            cur = next;
        }
    }

    ~CancellationState() {
        // state 引用归零才进这里：所有 token/source 与进行中的
        // cancel/register/unregister（都持 state 局部拷贝）已释放，
        // 无遍历在飞。清理从未 unregister 的 node。
        CallbackNode* cur = all_head;
        while (cur) {
            CallbackNode* next = cur->all_next;
            delete cur;
            cur = next;
        }
    }
};

// 默认 token 的永不取消状态：进程级单例，故意不释放（一个状态对象）。
inline std::shared_ptr<CancellationState> never_cancelled_state() {
    static auto* state = new std::shared_ptr<CancellationState>(
        std::make_shared<CancellationState>());
    return *state;
}

// spawn/register_task 的取消接线：Task<void> 特化没有
// attach_cancellation_token，统一走 token 回调 ->
// promise.request_cancellation()，由接线方负责 unregister
// （帧销毁前摘除恢复源，共性病②）。
struct PromiseCancelCtx {
    void* promise;
    void (*request)(void*);
    static void fire(void* p) {
        auto* ctx = static_cast<PromiseCancelCtx*>(p);
        ctx->request(ctx->promise);
    }
};

template <typename TaskLike>
bool task_has_promise_cancel(TaskLike& task) {
    return task.handle && task.handle.address() != nullptr;
}

template <typename TaskLike>
PromiseCancelCtx make_promise_cancel_ctx(TaskLike& task) {
    using Promise = std::remove_reference_t<decltype(task.handle.promise())>;
    return {&task.handle.promise(), [](void* p) {
                static_cast<Promise*>(p)->request_cancellation();
            }};
}

} // namespace detail

// =====================================================================
// CancellationToken — 值类型，可拷贝共享同一状态。
// 默认构造 = 永不取消（is_valid()==false），见文件头契约。
// =====================================================================
class CancellationTokenSource; // 前向声明

class CancellationToken {
public:
    CancellationToken()
        : state_(detail::never_cancelled_state()), has_source_(false) {}

    explicit CancellationToken(std::shared_ptr<detail::CancellationState> state)
        : state_(std::move(state)), has_source_(true) {}

    // 是否来自某个 CancellationTokenSource（默认 token 为 false）。
    bool is_valid() const noexcept { return has_source_; }
    explicit operator bool() const noexcept { return has_source_; }

    bool is_cancelled() const noexcept {
        return state_->cancelled.load(std::memory_order_acquire);
    }

    void throw_if_cancellation_requested() const {
        if (is_cancelled()) {
            throw CancellationTokenException();
        }
    }

    // 注册回调（契约见文件头）。返回 handle 被 unregister 消费；
    // nullptr 表示已取消、回调已同步执行。noexcept：分配失败
    // 显式 abort，不静默丢回调。
    void* register_callback(void (*fn)(void*), void* ctx) const noexcept {
        auto state = state_;  // 守卫：回调销毁唯一持有者不 UAF
        return state->register_callback(fn, ctx);
    }

    void unregister_callback(void* handle) const noexcept {
        if (!handle) return;
        auto state = state_;
        state->unregister_callback(handle);
    }

    // 当前已登记未注销的回调数（诊断/上界验证：register+unregister
    // 循环后应回到基线，不随历史注册总数增长）。
    std::size_t registered_callback_count() const noexcept {
        return state_->registered_count.load(std::memory_order_acquire);
    }

    bool operator==(const CancellationToken& other) const noexcept {
        return state_ == other.state_;
    }
    bool operator!=(const CancellationToken& other) const noexcept {
        return !(*this == other);
    }

private:
    std::shared_ptr<detail::CancellationState> state_;
    bool has_source_;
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

    // 取消：原子置标志并同步触发全部回调（契约见文件头）。
    // 回调内销毁本 source（唯一持有者）安全：state 先拷贝到局部。
    void cancel() const noexcept {
        auto state = state_;
        if (!state->cancelled.exchange(true, std::memory_order_acq_rel)) {
            state->fire_callbacks();
        }
    }

    bool is_cancelled() const noexcept {
        return state_->cancelled.load(std::memory_order_acquire);
    }

    std::size_t registered_callback_count() const noexcept {
        return state_->registered_count.load(std::memory_order_acquire);
    }

private:
    std::shared_ptr<detail::CancellationState> state_;
};

// =====================================================================
// 取消点 Awaiter：co_await cancellation_point(token);
// 已取消 -> 抛 CancellationTokenException；未取消 -> 直接通过。
// =====================================================================
class CancellationTokenAwaiter {
public:
    explicit CancellationTokenAwaiter(CancellationToken token)
        : token_(std::move(token)) {}

    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<>) const noexcept {}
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
// TaskGroup — nursery 风格结构化并发域（取消域 + 真 join）
//
// 用法：
//   TaskGroup group;                    // 或 TaskGroup group(parent);
//   group.spawn(make_child(group.token()));  // 所有权归组，自动 attach
//   group.cancel_all();                 // 取消全部子任务（幂等）
//   group.join();                       // 等全部子任务退出并回收帧；
//                                       // 首个子任务异常在此重抛
//   co_await group.join_async();        // 协程内等齐（spawn 子任务）
//
// 语义：
//   - 每组自有 CancellationTokenSource；parent 取消级联本组，
//     本组取消不反向影响 parent（嵌套互不误伤）。
//   - spawn(TaskLike&&)：接管所有权并接线本组 token 取消到子任务
//     promise（Task<void> 无 attach 接口，统一走回调路由）。
//     TaskLike 须可移动、可 co_await，且提供
//     handle.promise().request_cancellation() 或
//     attach_cancellation_token(token)（flowcoro::Task<T>/Task<void>
//     均满足前者）。组已取消时 spawn 返回 false 且
//     子任务被取消并回收，绝不静默丢弃。子任务抛异常（非本组
//     取消引起的 CancellationTokenException）时自动 cancel_all
//     兄弟任务，首个异常由 join()/join_async() 重抛一次。
//   - track(handle)：非所有权记账（不 destroy）。owner 销毁帧前
//     必须 untrack（否则 cleanup/join 读 done() 是 UAF）。与 cancel_all
//     串行化：track 返回 true 保证取消闸门当时未关、之后的
//     cancel_all 必触发 token；闸门已关返回 false。tracked 子任务
//     完成须 untrack() 或 cleanup_completed() 摘除，tracked_count
//     只数当前在册者（不再说谎累计）。join() 也会等 tracked 句柄
//     done 并摘除——done() 跨线程读帧的 caveat 见 cleanup_completed。
//   - join() 真等子任务退出并回收 spawn 帧；join_async() 挂起等齐，
//     由最后子任务完成时在完成线程内联 resume。join 不得在子任务
//     自身内调用（自等死锁）。join_async 等待帧被销毁时 waiter
//     自动摘除，不会 resume 已销毁帧（共性病②）。
//   - 析构：摘 parent 回调；未 join 且仍有子任务（或从未 join）时
//     cancel_all 并回收已完成帧，但不阻塞等待——析构不是 join，
//     未退出子任务的帧保留到其退出后由最后引用回收，调用方应
//     显式 join()。这是 nursery 全体化的已知残差（见报告）。
//   - mark_joined() 为兼容旧代码保留（抑制析构自动取消），新代码
//     用 join()；joined() 在 join 真等齐后也为 true。
//   - 回调内销毁本组安全（Impl 共享守卫，见文件头契约）。
// =====================================================================
class TaskGroup {
    struct Impl {
        CancellationTokenSource source;
        std::mutex mu;
        std::condition_variable cv;
        bool gate_closed{false};        // mu 保护：cancel 闸门
        bool joined_flag{false};        // mu 保护
        std::size_t owned_active{0};    // mu 保护：spawn 未完成数
        struct OwnedFrame {
            std::coroutine_handle<> handle;
            bool finished{false};       // mu 保护
        };
        std::vector<OwnedFrame> owned_frames;          // mu 保护
        std::vector<std::coroutine_handle<>> tracked;  // mu 保护
        std::exception_ptr first_exception;            // mu 保护
        int notify_in_progress{0};                     // mu 保护

        struct JoinWaiter {
            std::coroutine_handle<> handle;
            bool linked{false};         // mu 保护
            JoinWaiter* prev{nullptr};
            JoinWaiter* next{nullptr};
        };
        JoinWaiter* waiters_head{nullptr};  // mu 保护

        bool empty_locked() const {
            return owned_active == 0 && tracked.empty();
        }

        // 关闸门（与 track/spawn 串行化）后触发 token。
        // 锁外 fire：回调可重入本组、可销毁本组对象（Impl 由
        // 调用方局部 shared_ptr 守卫）。
        void request_cancel() {
            {
                std::lock_guard<std::mutex> lock(mu);
                gate_closed = true;
            }
            source.cancel();
            cv.notify_all();
        }

        void child_done(std::coroutine_handle<> self,
                        std::exception_ptr exc, bool counted = true) {
            bool cancel_siblings = false;
            {
                std::lock_guard<std::mutex> lock(mu);
                for (auto& f : owned_frames) {
                    if (f.handle == self) f.finished = true;
                }
                if (counted && owned_active > 0) --owned_active;
                if (counted && exc && !first_exception) {
                    // 本组取消引起的取消异常不算子任务失败。
                    bool caused_by_group_cancel = false;
                    try {
                        std::rethrow_exception(exc);
                    } catch (const TaskCancelledException&) {
                        // 含 CancellationTokenException（子类）与核心
                        // sleep/await 取消抛的基类，统一认。
                        caused_by_group_cancel = gate_closed;
                    } catch (...) {
                    }
                    if (!caused_by_group_cancel) {
                        first_exception = exc;
                        cancel_siblings = !gate_closed;
                    }
                }
            }
            cv.notify_all();
            if (cancel_siblings) request_cancel();
            notify_waiters_if_empty();
        }

        void notify_waiters_if_empty() {
            std::vector<std::coroutine_handle<>> to_resume;
            {
                std::lock_guard<std::mutex> lock(mu);
                if (!empty_locked() || !waiters_head) return;
                for (JoinWaiter* w = waiters_head; w; w = w->next) {
                    w->linked = false;
                    to_resume.push_back(w->handle);
                }
                waiters_head = nullptr;
                ++notify_in_progress;
            }
            for (auto h : to_resume) {
                // 内联 resume（完成线程）；joiner 抛异常不连累其余
                // waiter，也不穿透到子任务完成路径。
                try {
                    h.resume();
                } catch (...) {
                }
            }
            {
                std::lock_guard<std::mutex> lock(mu);
                --notify_in_progress;
            }
            cv.notify_all();
        }

        // 摘除已完成 spawn 帧账目（帧已在 final_suspend 自销毁，
        // 这里绝不 destroy）+ 摘除已 done 的 tracked 句柄。
        // 返回摘除总数。
        // check_tracked=false 时不读 tracked 句柄 done()（析构路径：
        // owner 可能已销毁 tracked 帧，读 done() 即 UAF）。
        std::size_t reap(bool check_tracked = true) {
            std::size_t removed = 0;
            {
                std::lock_guard<std::mutex> lock(mu);
                auto it = owned_frames.begin();
                while (it != owned_frames.end()) {
                    if (it->finished) {
                        it = owned_frames.erase(it);
                        ++removed;
                    } else {
                        ++it;
                    }
                }
                auto tit = tracked.begin();
                while (check_tracked && tit != tracked.end()) {
                    if (!*tit || tit->done()) {
                        tit = tracked.erase(tit);
                        ++removed;
                    } else {
                        ++tit;
                    }
                }
            }
            if (removed) {
                cv.notify_all();
                notify_waiters_if_empty();
            }
            return removed;
        }

        std::exception_ptr take_first_exception() {
            std::lock_guard<std::mutex> lock(mu);
            auto exc = first_exception;
            first_exception = nullptr;
            return exc;
        }
    };

    struct ParentReg {
        std::shared_ptr<Impl> impl;
    };

    // spawn 包装协程：co_await 子任务，退出时通知 Impl。
    struct ChildRunner {
        struct promise_type {
            ChildRunner get_return_object() {
                return {std::coroutine_handle<promise_type>::from_promise(
                    *this)};
            }
            std::suspend_always initial_suspend() noexcept { return {}; }
            // 帧自销毁：join/reap 在 child_done 通知后可能立即运行，
            // 若由 reap destroy 帧，会与本帧 child_done 返回/
            // final_suspend 执行竞态（heap corruption 实测）。
            // 自销毁后 reap 只摘账、不再 destroy。
            auto final_suspend() noexcept {
                struct SelfDestroy {
                    bool await_ready() const noexcept { return false; }
                    std::coroutine_handle<> await_suspend(
                        std::coroutine_handle<> h) const noexcept {
                        h.destroy();
                        return std::noop_coroutine();
                    }
                    void await_resume() const noexcept {}
                };
                return SelfDestroy{};
            }
            void return_void() noexcept {}
            void unhandled_exception() noexcept {}
        };
        std::coroutine_handle<> handle{};
    };

    template <typename TaskLike>
    static ChildRunner run_child(std::shared_ptr<Impl> impl,
                                 CancellationToken token, TaskLike task,
                                 bool counted = true) {
        // 捕获自身 handle 供 child_done 标记 finished 帧。
        struct SelfHandle {
            std::coroutine_handle<>* out;
            bool await_ready() const noexcept { return false; }
            bool await_suspend(std::coroutine_handle<> h) const noexcept {
                *out = h;
                return false;  // 不挂起
            }
            void await_resume() const noexcept {}
        };
        std::coroutine_handle<> self;
        co_await SelfHandle{&self};
        // 取消接线：回调 -> promise.request_cancellation()。
        // token 已取消时 register 同步触发，不漏取消；
        // co_await 结束后先 unregister 再让 task 析构，
        // 帧销毁前摘除恢复源。
        detail::PromiseCancelCtx cancel_ctx{nullptr, nullptr};
        void* cancel_handle = nullptr;
        if constexpr (requires { task.handle.promise().request_cancellation(); }) {
            if (detail::task_has_promise_cancel(task)) {
                cancel_ctx = detail::make_promise_cancel_ctx(task);
                cancel_handle = token.register_callback(
                    &detail::PromiseCancelCtx::fire, &cancel_ctx);
            }
        } else if constexpr (requires { task.attach_cancellation_token(token); }) {
            task.attach_cancellation_token(token);
        }
        std::exception_ptr exc;
        try {
            co_await task;
        } catch (...) {
            exc = std::current_exception();
        }
        token.unregister_callback(cancel_handle);
        impl->child_done(self, exc, counted);
        co_return;
    }

public:
    explicit TaskGroup(CancellationToken parent = CancellationToken{})
        : parent_(std::move(parent)), impl_(std::make_shared<Impl>()) {
        if (parent_.is_valid()) {
            if (parent_.is_cancelled()) {
                impl_->request_cancel();
            } else {
                auto* reg = new ParentReg{impl_};
                parent_reg_ = reg;
                parent_handle_ = parent_.register_callback(
                    [](void* p) {
                        auto* r = static_cast<ParentReg*>(p);
                        auto impl = r->impl;  // 守卫拷贝
                        impl->request_cancel();
                        // 此后不触碰 r：回调链中本组可能已被销毁，
                        // reg 已由析构释放。
                    },
                    reg);
                if (!parent_handle_) {
                    // 注册竞态中 parent 已取消：回调已同步执行。
                    delete reg;
                    parent_reg_ = nullptr;
                }
            }
        }
    }

    ~TaskGroup() {
        auto impl = impl_;
        // 先摘 parent 回调（返回后保证不再访问 reg/impl 的注册方），
        // 再按 joined/在册状态决定是否取消。回调内销毁本组时
        // unregister 重入不等待，reg 在此释放、回调帧持 Impl 拷贝。
        parent_.unregister_callback(parent_handle_);
        delete parent_reg_;
        parent_reg_ = nullptr;
        bool need_cancel;
        {
            std::lock_guard<std::mutex> lock(impl->mu);
            need_cancel = !impl->joined_flag;
        }
        if (need_cancel) impl->request_cancel();
        impl->reap(false);  // 摘已完成 spawn 账目；未退出者保留（残差）
    }

    TaskGroup(const TaskGroup&) = delete;
    TaskGroup& operator=(const TaskGroup&) = delete;
    TaskGroup(TaskGroup&&) = delete;
    TaskGroup& operator=(TaskGroup&&) = delete;

    CancellationToken token() const noexcept { return impl_->source.token(); }
    CancellationToken parent_token() const noexcept { return parent_; }

    // 接管子任务所有权并 attach 本组 token（语义见类注释）。
    // 组已取消返回 false 且子任务被取消回收。
    template <typename TaskLike>
    bool spawn(TaskLike&& task) {
        auto impl = impl_;
        bool accepted = false;
        {
            std::lock_guard<std::mutex> lock(impl->mu);
            if (!impl->gate_closed) {
                ++impl->owned_active;
                accepted = true;
            }
        }
        if (!accepted) {
            // 组已取消：拒绝但不立即销毁子任务——子帧可能挂起在
            // timer/调度队列上，立即 safe_destroy 会与已入队的
            // resume 竞态（worker 对已销毁帧 done() UAF，ASan 实测）。
            // 改走不计数的 wrapper：接线取消（token 已取消，register
            // 同步触发 request_cancellation）、等子任务真退出后
            // 自销毁回收。join() 不等被拒绝的子任务。
            try {
                auto runner = run_child(impl, impl->source.token(),
                                        std::forward<TaskLike>(task),
                                        /*counted=*/false);
                runner.handle.resume();
            } catch (...) {
                // wrapper 帧分配失败：task 已随参数销毁，无路可退，
                // 显式吞掉并仍返回 false（拒绝语义不变）。
            }
            return false;
        }
        ChildRunner runner;
        try {
            runner = run_child(impl, impl->source.token(),
                               std::forward<TaskLike>(task));
        } catch (...) {
            std::lock_guard<std::mutex> lock(impl->mu);
            --impl->owned_active;
            throw;
        }
        {
            std::lock_guard<std::mutex> lock(impl->mu);
            impl->owned_frames.push_back({runner.handle, false});
        }
        // 锁外启动：子任务可能同步完成并重入本组/销毁本组对象，
        // impl 局部拷贝守卫本帧。
        runner.handle.resume();
        return true;
    }

    // 非所有权记账（语义见类注释）。与 cancel_all 闸门串行化。
    bool track(std::coroutine_handle<> h) {
        if (!h) return false;
        auto impl = impl_;
        std::lock_guard<std::mutex> lock(impl->mu);
        if (impl->gate_closed) return false;
        impl->tracked.push_back(h);
        return true;
    }

    // 摘除一个 tracked 句柄（子任务完成时调用）。返回是否在册。
    bool untrack(std::coroutine_handle<> h) {
        auto impl = impl_;
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(impl->mu);
            for (auto it = impl->tracked.begin(); it != impl->tracked.end();
                 ++it) {
                if (*it == h) {
                    impl->tracked.erase(it);
                    found = true;
                    break;
                }
            }
        }
        if (found) {
            impl->cv.notify_all();
            impl->notify_waiters_if_empty();
        }
        return found;
    }

    std::size_t tracked_count() const {
        std::lock_guard<std::mutex> lock(impl_->mu);
        return impl_->tracked.size();
    }
    std::size_t owned_count() const {
        std::lock_guard<std::mutex> lock(impl_->mu);
        return impl_->owned_active;
    }
    std::size_t active_count() const {
        std::lock_guard<std::mutex> lock(impl_->mu);
        return impl_->owned_active + impl_->tracked.size();
    }

    // 回收已完成 spawn 帧、摘除已 done tracked 句柄，返回总数。
    // 注意：tracked handle.done() 读帧内部状态，调用方须保证这些
    // 协程不会被其他线程并发 resume（spawn 子任务无此限制，
    // 其完成由 child_done 标记）。完成应优先 untrack 通知。
    std::size_t cleanup_completed() {
        auto impl = impl_;
        return impl->reap();
    }

    // 取消本组全部子任务。不影响 parent。幂等、线程安全。
    // 回调内销毁本组安全（Impl 守卫）。
    void cancel_all() {
        auto impl = impl_;
        impl->request_cancel();
    }

    bool is_cancelled() const noexcept { return impl_->source.is_cancelled(); }

    // 真 join：等全部 spawn/tracked 子任务退出、回收帧。
    // 首个子任务异常在此重抛一次。不得在子任务自身内调用。
    void join() {
        auto impl = impl_;
        join_impl(impl, std::nullopt);
        if (auto exc = impl->take_first_exception()) {
            std::rethrow_exception(exc);
        }
    }

    // 带超时 join：等齐返回 true（异常仍保留待 join/join_async
    // 重抛）；超时返回 false，子任务不受影响。
    bool try_join_for(std::chrono::milliseconds timeout) {
        auto impl = impl_;
        return join_impl(impl, timeout);
    }

    // 协程内等齐。spawn 子任务完成时内联 resume；tracked 句柄须
    // untrack/cleanup_completed 通知（无完成钩子时不自动醒）。
    // 等待帧被销毁时 waiter 自动摘除。首个子任务异常在
    // await_resume 重抛一次。
    auto join_async() {
        struct JoinAwaiter {
            std::shared_ptr<Impl> impl;
            std::unique_ptr<Impl::JoinWaiter> waiter =
                std::make_unique<Impl::JoinWaiter>();
            explicit JoinAwaiter(std::shared_ptr<Impl> i)
                : impl(std::move(i)) {}

            ~JoinAwaiter() {
                // 帧销毁摘除恢复源：仍 linked 则摘链，之后子任务
                // 完成不会 resume 已销毁帧。
                if (!waiter || !impl) return;
                std::lock_guard<std::mutex> lock(impl->mu);
                if (waiter->linked) {
                    if (waiter->prev) waiter->prev->next = waiter->next;
                    else impl->waiters_head = waiter->next;
                    if (waiter->next) waiter->next->prev = waiter->prev;
                    waiter->linked = false;
                }
            }
            JoinAwaiter(const JoinAwaiter&) = delete;
            JoinAwaiter& operator=(const JoinAwaiter&) = delete;
            JoinAwaiter(JoinAwaiter&&) = default;

            bool await_ready() {
                impl->reap();
                std::lock_guard<std::mutex> lock(impl->mu);
                return impl->empty_locked();
            }
            bool await_suspend(std::coroutine_handle<> h) {
                std::lock_guard<std::mutex> lock(impl->mu);
                if (impl->empty_locked()) return false;
                waiter->handle = h;
                waiter->next = impl->waiters_head;
                if (impl->waiters_head) impl->waiters_head->prev = waiter.get();
                impl->waiters_head = waiter.get();
                waiter->linked = true;
                return true;
            }
            void await_resume() {
                if (auto exc = impl->take_first_exception()) {
                    std::rethrow_exception(exc);
                }
            }
        };
        return JoinAwaiter{impl_};
    }

    // 兼容旧代码：子任务已由外部等齐，析构不再自动取消。
    // 新代码用 join()（真等齐后 joined() 同样为 true）。
    void mark_joined() {
        auto impl = impl_;
        std::lock_guard<std::mutex> lock(impl->mu);
        impl->joined_flag = true;
    }
    bool joined() const {
        std::lock_guard<std::mutex> lock(impl_->mu);
        return impl_->joined_flag;
    }

private:
    static bool join_impl(const std::shared_ptr<Impl>& impl,
                          std::optional<std::chrono::milliseconds> timeout) {
        const auto deadline = timeout
            ? std::chrono::steady_clock::now() + *timeout
            : std::chrono::steady_clock::time_point::max();
        for (;;) {
            impl->reap();
            std::unique_lock<std::mutex> lock(impl->mu);
            if (impl->empty_locked() && impl->owned_frames.empty()) {
                impl->joined_flag = true;
                return true;
            }
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return false;
            // child_done/untrack 会 notify；tracked done 无钩子，
            // 靠短轮询 reap 摘除（上限 1ms，不忙等）。
            auto slice = std::chrono::milliseconds(1);
            if (deadline - now < slice) {
                slice = std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - now);
                if (slice.count() == 0) slice = std::chrono::milliseconds(1);
            }
            impl->cv.wait_for(lock, slice);
        }
    }

    CancellationToken parent_;
    std::shared_ptr<Impl> impl_;
    void* parent_handle_{nullptr};
    ParentReg* parent_reg_{nullptr};
};

} // namespace flowcoro
