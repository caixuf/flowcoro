#pragma once

// =====================================================================
// flowcoro/coroutine_scope.h
//
// RAII 协程作用域：作用域退出（或显式 cancel_all）时，
//   1) 先触发本作用域的 CancellationToken，子任务在取消点协作退出；
//   2) 再 destroy 仍登记在册的协程帧，运行帧上局部对象的析构。
//
// 所有权契约（重要）：
//   - register_coroutine 转移 handle 所有权给作用域；登记后调用方
//     不得再 resume / destroy 同一 handle（否则 double-destroy）。
//   - 被登记的协程必须处于挂起状态、且不会被其他线程并发 resume；
//     作用域无法安全销毁正在运行的帧——需要协作取消的场景请让
//     子任务 attach 本作用域 token()，先 cancel、等齐、再退出作用域。
//   - 嵌套：构造时传 parent token，parent 取消级联取消本作用域；
//     本作用域取消不反向影响 parent。
//
// 旧实现缺陷（已修）：
//   - cancel_all 持锁 destroy：帧析构里再 register/cancel 同一作用域
//     直接死锁；
//   - 已取消后 register 静默丢弃 handle：帧既不运行也不销毁，泄漏；
//   - 与 CancellationToken 完全脱钩：子任务无从协作取消，只能硬销毁。
// =====================================================================

#include <algorithm>
#include <atomic>
#include <coroutine>
#include <mutex>
#include <utility>
#include <vector>

#include "cancellation.h"

namespace flowcoro {

class CoroutineScope {
public:
    explicit CoroutineScope(CancellationToken parent = CancellationToken{})
        : parent_(std::move(parent)) {
        if (parent_.is_cancelled()) {
            cancelled_.store(true, std::memory_order_release);
            source_.cancel();
        } else {
            parent_handle_ = parent_.register_callback(
                [](void* self) {
                    static_cast<CoroutineScope*>(self)->cancel_all();
                },
                this);
        }
    }

    ~CoroutineScope() {
        // 先摘 parent 回调（返回后保证不再访问 this），再取消本作用域。
        parent_.unregister_callback(parent_handle_);
        cancel_all();
    }

    CoroutineScope(const CoroutineScope&) = delete;
    CoroutineScope& operator=(const CoroutineScope&) = delete;
    CoroutineScope(CoroutineScope&&) = delete;
    CoroutineScope& operator=(CoroutineScope&&) = delete;

    // 本作用域 token：子任务 attach / 取消点用。
    CancellationToken token() const noexcept { return source_.token(); }

    // 登记协程帧（转移所有权，见文件头契约）。
    // 作用域已取消时：立即 destroy 该帧并返回 false，绝不静默丢弃。
    bool register_coroutine(std::coroutine_handle<> handle) {
        if (!handle) return false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!cancelled_.load(std::memory_order_acquire)) {
                handles_.push_back(handle);
                return true;
            }
        }
        handle.destroy();  // 锁外销毁：帧析构可重入本作用域
        return false;
    }

    // 取消本作用域：先触发 token（协作取消），再锁外 destroy 登记帧。
    // 幂等、线程安全；并发调用只有一个真正摘走帧列表。
    void cancel_all() {
        cancelled_.store(true, std::memory_order_release);
        source_.cancel();

        std::vector<std::coroutine_handle<>> to_destroy;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            to_destroy.swap(handles_);
        }
        // 锁外 destroy：帧上局部对象析构可能 register/cancel 本作用域，
        // 持锁销毁会死锁；此时 register 会走已取消路径立即销毁新帧。
        for (auto handle : to_destroy) {
            if (handle) {
                handle.destroy();
            }
        }
    }

    bool is_cancelled() const noexcept {
        return cancelled_.load(std::memory_order_acquire);
    }

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return handles_.size();
    }

    // 清理已完成帧：摘除登记并 destroy（作用域持有所有权，
    // 只摘不毁会泄漏帧）。
    // 注意：handle.done() 读取帧内部状态，调用方须保证这些协程
    // 不会被其他线程并发 resume（见文件头契约）。
    void cleanup_completed() {
        std::vector<std::coroutine_handle<>> done;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = std::remove_if(
                handles_.begin(), handles_.end(),
                [&done](std::coroutine_handle<> h) {
                    if (!h) return true;
                    if (h.done()) {
                        done.push_back(h);
                        return true;
                    }
                    return false;
                });
            handles_.erase(it, handles_.end());
        }
        for (auto h : done) h.destroy();  // 锁外销毁，理由同 cancel_all
    }

private:
    CancellationToken parent_;
    CancellationTokenSource source_;
    void* parent_handle_{nullptr};
    mutable std::mutex mutex_;
    std::vector<std::coroutine_handle<>> handles_;
    std::atomic<bool> cancelled_{false};
};

} // namespace flowcoro
