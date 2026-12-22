#pragma once

// =====================================================================
// flowcoro/coroutine_scope.h
//
// RAII 协程作用域：作用域退出（或显式 cancel_all）时，
//   1) 先关闸门并触发本作用域的 CancellationToken，子任务在
//      取消点协作退出；
//   2) 再销毁仍登记在册的协程帧：register_task 的 Task 帧走核心
//      claim_destroy_frame 协议（集成对账：取消会把唤醒调度到池
//      worker，硬 destroy 与 worker resume 竞态 UAF；认领后 resume
//      变 FrameGone，帧由 reaper 在 pin/executing 归零后回收，
//      析构是异步到账、不是同步完成）。register_coroutine 的 raw
//      帧无控制块，仍同步 destroy（契约：挂起且无并发 resume）。
//
// 所有权契约：
//   - register_coroutine / register_task 转移 handle 所有权给作用域；
//     登记后调用方不得再 resume / destroy 同一 handle（double-
//     destroy）。release(handle) 把所有权交还调用方（摘除登记、
//     不 destroy），此后帧的 resume/destroy 归调用方。
//   - 被登记的协程必须处于挂起状态、且不会被其他线程并发 resume；
//     作用域无法安全销毁正在运行的帧——需要协作取消的场景请让
//     子任务 attach 本作用域 token()，先 cancel、join() 等齐、
//     再退出作用域；或用 TaskGroup::spawn（所有权+join 一体）。
//   - register 与 cancel_all 闸门串行化：register 返回 true 保证
//     帧已入册、之后的 cancel_all/析构必 destroy 它；闸门已关
//     返回 false 且帧被立即 destroy，绝不静默丢弃泄漏。
//   - 嵌套：构造时传 parent token，parent 取消级联取消本作用域；
//     本作用域取消不反向影响 parent。
//   - 回调/帧析构内销毁本作用域安全（Impl 共享守卫，见
//     cancellation.h 文件头类级回调契约）：其余登记帧仍被销毁，
//     内部状态不 UAF；帧析构再访问已销毁的作用域对象本身仍是
//     用户 UB。帧析构重入 register 走已取消路径立即销毁新帧。
//   - join() 等登记帧全部 done 并回收；done() 读帧内部状态，
//     调用方须保证帧不会被其他线程并发 resume（同 cleanup_completed）。
// =====================================================================

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "cancellation.h"
#include "coroutine_manager.h"  // claim_destroy_frame 核心销毁协议

namespace flowcoro {

class CoroutineScope {
    struct Impl {
        CancellationTokenSource source;
        std::mutex mu;
        std::condition_variable cv;
        bool gate_closed{false};  // mu 保护
        struct Entry {
            std::coroutine_handle<> handle;
            // register_task 的取消接线（register_coroutine 为空）：
            // 帧 destroy 前必须 unregister，摘除恢复源（共性病②），
            // 否则 token 后续 fire 解引用已销毁 promise。
            void* cancel_handle{nullptr};
            std::unique_ptr<detail::PromiseCancelCtx> cancel_ctx;
            bool task_frame{false};  // register_task: 走核心销毁协议
        };

        static void destroy_entry(Entry& e) {
            if (!e.handle) return;
            if (e.task_frame) {
                // 已被认领（false）说明别处已接管销毁，不二次 destroy。
                CoroutineManager::get_instance().claim_destroy_frame(e.handle);
            } else {
                e.handle.destroy();
            }
        }
        std::vector<Entry> entries;  // mu 保护

        // 关闸门 -> 触发 token -> 摘登记 -> unregister 接线 ->
        // 锁外 destroy 帧。幂等、线程安全；并发调用只有一个摘走列表。
        void cancel_all() {
            {
                std::lock_guard<std::mutex> lock(mu);
                gate_closed = true;
            }
            source.cancel();  // 协作取消先行（回调可重入/销毁 scope 对象）
            std::vector<Entry> to_destroy;
            {
                std::lock_guard<std::mutex> lock(mu);
                to_destroy.swap(entries);
            }
            auto token = source.token();
            for (auto& e : to_destroy) {
                token.unregister_callback(e.cancel_handle);
                destroy_entry(e);
            }
            cv.notify_all();
        }
    };

    struct ParentReg {
        std::shared_ptr<Impl> impl;
    };

public:
    explicit CoroutineScope(CancellationToken parent = CancellationToken{})
        : parent_(std::move(parent)), impl_(std::make_shared<Impl>()) {
        if (parent_.is_valid()) {
            if (parent_.is_cancelled()) {
                impl_->cancel_all();
            } else {
                auto* reg = new ParentReg{impl_};
                parent_reg_ = reg;
                parent_handle_ = parent_.register_callback(
                    [](void* p) {
                        auto* r = static_cast<ParentReg*>(p);
                        auto impl = r->impl;  // 守卫拷贝
                        impl->cancel_all();
                        // 此后不触碰 r（scope 可能已在回调链中销毁）
                    },
                    reg);
                if (!parent_handle_) {
                    delete reg;  // 注册竞态中 parent 已取消，回调已同步执行
                    parent_reg_ = nullptr;
                }
            }
        }
    }

    ~CoroutineScope() {
        auto impl = impl_;
        // 先摘 parent 回调（返回后保证不再访问 reg），再取消本作用域。
        parent_.unregister_callback(parent_handle_);
        delete parent_reg_;
        parent_reg_ = nullptr;
        impl->cancel_all();
    }

    CoroutineScope(const CoroutineScope&) = delete;
    CoroutineScope& operator=(const CoroutineScope&) = delete;
    CoroutineScope(CoroutineScope&&) = delete;
    CoroutineScope& operator=(CoroutineScope&&) = delete;

    // 本作用域 token：子任务 attach / 取消点用。
    CancellationToken token() const noexcept { return impl_->source.token(); }

    // 登记协程帧（转移所有权，见文件头契约）。
    // 作用域已取消时：立即 destroy 该帧并返回 false。
    bool register_coroutine(std::coroutine_handle<> handle) {
        if (!handle) return false;
        auto impl = impl_;
        {
            std::lock_guard<std::mutex> lock(impl->mu);
            if (!impl->gate_closed) {
                impl->entries.push_back(Impl::Entry{handle, nullptr, nullptr, false});
                return true;
            }
        }
        handle.destroy();  // 锁外销毁：帧析构可重入本作用域
        return false;
    }

    // 登记 TaskLike（flowcoro::Task<T>/Task<void>）：接线本作用域
    // token 取消到子任务 promise 后接管帧所有权（task 被 detach，
    // 析构不再 safe_destroy）。TaskLike 须提供 handle 成员、detach()、
    // 且 handle.promise().request_cancellation() 或
    // attach_cancellation_token(token)。已取消返回 false 且帧销毁。
    // 帧 destroy/release 前自动 unregister 接线回调。
    // 注意：帧销毁走核心 claim_destroy_frame 延迟回收（与
    // Task::safe_destroy 同协议），作用域析构后帧析构异步到账；
    // 需要协作退出+异常传播用 TaskGroup::spawn+join。
    template <typename TaskLike>
    bool register_task(TaskLike&& task) {
        auto impl = impl_;
        auto handle = task.handle;
        if (!handle) return false;
        // ctx 必须在 detach 前取 promise 地址（detach 置空 handle）
        std::unique_ptr<detail::PromiseCancelCtx> ctx;
        if constexpr (requires { task.handle.promise().request_cancellation(); }) {
            ctx = std::make_unique<detail::PromiseCancelCtx>(
                detail::make_promise_cancel_ctx(task));
        }
        task.detach();
        auto frame = std::coroutine_handle<>::from_address(handle.address());
        // 先登记（闸门串行化），再在 mu 内接线取消回调：
        // cancel 的 swap/destroy 需 mu，接线与帧销毁不竞态；
        // token 已取消时 register 同步触发 request_cancellation，
        // 此时帧尚在册未销毁，安全。
        {
            std::lock_guard<std::mutex> lock(impl->mu);
            if (impl->gate_closed) {
                // 锁外销毁见下方
            } else {
                impl->entries.push_back(
                    Impl::Entry{frame, nullptr, std::move(ctx), true});
                if (impl->entries.back().cancel_ctx) {
                    impl->entries.back().cancel_handle =
                        impl->source.token().register_callback(
                            &detail::PromiseCancelCtx::fire,
                            impl->entries.back().cancel_ctx.get());
                } else if constexpr (requires {
                                         task.attach_cancellation_token(
                                             impl->source.token());
                                     }) {
                    task.attach_cancellation_token(impl->source.token());
                }
                return true;
            }
        }
        // 闸门已关：Task 帧走核心认领协议，不硬 destroy（同 cancel_all）。
        CoroutineManager::get_instance().claim_destroy_frame(frame);
        return false;
    }

    // 交还所有权：摘除登记、不 destroy。返回是否在册。
    // 此后帧的 resume/destroy 归调用方，作用域 cancel 不再触碰它。
    bool release(std::coroutine_handle<> handle) {
        auto impl = impl_;
        std::unique_ptr<detail::PromiseCancelCtx> ctx;
        void* cancel_handle = nullptr;
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(impl->mu);
            for (auto it = impl->entries.begin(); it != impl->entries.end();
                 ++it) {
                if (it->handle == handle) {
                    cancel_handle = it->cancel_handle;
                    ctx = std::move(it->cancel_ctx);
                    impl->entries.erase(it);
                    found = true;
                    break;
                }
            }
        }
        if (found) {
            // 交还前摘除取消接线：之后 scope cancel 不再触碰该帧。
            impl->source.token().unregister_callback(cancel_handle);
            impl->cv.notify_all();
        }
        return found;
    }

    // 取消本作用域（语义见 Impl::cancel_all）。幂等、线程安全；
    // 回调/帧析构内销毁本作用域安全。
    void cancel_all() {
        auto impl = impl_;
        impl->cancel_all();
    }

    bool is_cancelled() const noexcept { return impl_->source.is_cancelled(); }

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(impl_->mu);
        return impl_->entries.size();
    }

    // 清理已完成帧：摘除登记并 destroy（作用域持有所有权，
    // 只摘不毁会泄漏帧）。返回清理数。
    // 注意：handle.done() 读取帧内部状态，调用方须保证这些协程
    // 不会被其他线程并发 resume（见文件头契约）。
    std::size_t cleanup_completed() {
        auto impl = impl_;
        std::vector<Impl::Entry> done;
        {
            std::lock_guard<std::mutex> lock(impl->mu);
            auto it = impl->entries.begin();
            while (it != impl->entries.end()) {
                if (!it->handle || it->handle.done()) {
                    done.push_back(std::move(*it));
                    it = impl->entries.erase(it);
                } else {
                    ++it;
                }
            }
        }
        auto token = impl->source.token();
        for (auto& e : done) {
            token.unregister_callback(e.cancel_handle);
            Impl::destroy_entry(e);  // 锁外销毁
        }
        if (!done.empty()) impl->cv.notify_all();
        return done.size();
    }

    // 等登记帧全部 done 并回收（不取消）。帧完成无钩子通知，
    // 短轮询 cleanup（上限 1ms）。done() caveat 同上。
    void join() {
        auto impl = impl_;
        for (;;) {
            cleanup_completed();
            std::unique_lock<std::mutex> lock(impl->mu);
            if (impl->entries.empty()) return;
            impl->cv.wait_for(lock, std::chrono::milliseconds(1));
        }
    }

    bool try_join_for(std::chrono::milliseconds timeout) {
        auto impl = impl_;
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;) {
            cleanup_completed();
            std::unique_lock<std::mutex> lock(impl->mu);
            if (impl->entries.empty()) return true;
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return false;
            auto slice = std::chrono::milliseconds(1);
            if (deadline - now < slice) slice = std::chrono::milliseconds(1);
            impl->cv.wait_for(lock, slice);
        }
    }

private:
    CancellationToken parent_;
    std::shared_ptr<Impl> impl_;
    void* parent_handle_{nullptr};
    ParentReg* parent_reg_{nullptr};
};

} // namespace flowcoro
