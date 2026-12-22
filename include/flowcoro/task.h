#pragma once
#include <coroutine>
#include <optional>
#include <atomic>
#include <chrono>
#include <type_traits>
#include <thread>
#include <utility>
#include <mutex>
#include <condition_variable>
#include <cstdint>
#include "performance_monitor.h"
#include "coroutine_manager.h"
#include "result.h"
#include "error_handling.h"
#include "logger.h"
#include "cancellation.h"

namespace flowcoro {

// 前向声明
class CoroutineManager;

// FC-4: Task::get() 超时时抛出。不再按 is_default_constructible 分裂
// （默认可构造静默返回 T{}、否则抛）。恒抛让调用方能区分「超时」与「结果为 0」。
class TaskTimeoutException : public std::runtime_error {
public:
    TaskTimeoutException() : std::runtime_error("Task::get timed out") {}
    explicit TaskTimeoutException(const char* msg) : std::runtime_error(msg) {}
};

// Task 被取消且未产出结果时 get() 抛出，与超时/无结果可区分。
class TaskCancelledException : public std::runtime_error {
public:
    TaskCancelledException() : std::runtime_error("Task::get on cancelled task") {}
    explicit TaskCancelledException(const char* msg) : std::runtime_error(msg) {}
};

// co_await Task 的续体握手。
//
// 子 Task 可能在 EventLoop / CoroutinePool 线程上完成，与父协程的
// await_ready / await_suspend 并发。若 final_suspend 读到空 continuation
// 后再 set_continuation，父协程会永久挂起（localhost 持久 echo 即此症状）。
//
// 协议：continuation 槽位 nullptr → waiter 地址 或 completed_sentinel。
// final_suspend 把槽位置为 sentinel 并取走 waiter；await_suspend 的 CAS
// 失败则子 Task 已完成，父协程不得挂起。
struct TaskContinuation {
    // 合法 coroutine 帧地址按指针对齐，1 不会与真实 handle 冲突。
    static void* completed_sentinel() noexcept {
        return reinterpret_cast<void*>(static_cast<std::uintptr_t>(1));
    }

    std::atomic<void*> addr_{nullptr};

    std::coroutine_handle<> take_or_mark_complete() noexcept {
        void* prev = addr_.exchange(completed_sentinel(), std::memory_order_acq_rel);
        if (prev && prev != completed_sentinel()) {
            return std::coroutine_handle<>::from_address(prev);
        }
        return {};
    }

    // true：父协程将由 final_suspend 对称转移唤醒；false：子 Task 已完成。
    bool try_attach(std::coroutine_handle<> waiter) noexcept {
        void* expected = nullptr;
        return addr_.compare_exchange_strong(
            expected, waiter.address(),
            std::memory_order_acq_rel, std::memory_order_acquire);
    }
};

// 支持返回值的Task - 整合SafeTask的RAII和异常安全特性
template<typename T>
struct Task {
    struct promise_type {
        std::optional<T> value;
        std::atomic<bool> has_error{false}; // 使用原子布尔确保线程安全
        std::exception_ptr exception_; // 保存异常（exception_ptr本身是线程安全的）
        TaskContinuation continuation; // 懒加载Task的continuation支持

        // 增强版生命周期管理 - 融合SafeCoroutineHandle概念
        std::atomic<bool> is_cancelled_{false};
        std::atomic<bool> is_destroyed_{false};
        // FC-1: settled 标志——协程到达 final_suspend 时置位。
        // process_pending_tasks 只销毁 settled 的帧，避免销毁仍在运行的协程。
        // 比 done() 安全：不读协程帧内部的 __resume_index。
        std::atomic<bool> settled_{false};
        // FC-5: 完成通知。final_suspend / request_cancellation 时 notify，
        // 让 get() 用 cv 等待自身完成，不再 drive() 全局 manager。
        // mutable: 在 const final_suspend::await_ready 中加锁。
        mutable std::mutex completion_mtx_;
        std::condition_variable completion_cv_;
#ifndef NDEBUG
        // [Perf优化] creation_time_ 仅用于诊断（get_lifetime），Release 下关掉
        // callgrind: steady_clock::now() 每个 Task 构造都触发，2000 任务就是 2000 次 vDSO 调用
        std::chrono::steady_clock::time_point creation_time_;
#endif

        promise_type()
#ifndef NDEBUG
            : creation_time_(std::chrono::steady_clock::now())
#endif
        {
#ifndef NDEBUG
            // [Perf优化] PerformanceMonitor::get_instance() 是 static local singleton，
            // 每次构造/析构都访问，在热路径上产生不必要的原子读。Release 下禁用。
            PerformanceMonitor::get_instance().on_task_created();
#endif
        }

        // 析构时标记销毁
        ~promise_type() {
            is_destroyed_.store(true, std::memory_order_release);
#ifndef NDEBUG
            // 记录任务状态（仅 Debug/RelWithDebInfo 构建时启用）
            if (has_error.load(std::memory_order_acquire)) {
                PerformanceMonitor::get_instance().on_task_failed();
            } else if (is_cancelled()) {
                PerformanceMonitor::get_instance().on_task_cancelled();
            } else if (value.has_value()) {
                PerformanceMonitor::get_instance().on_task_completed();
            }
#endif
        }

        Task get_return_object() {
            return Task{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_never initial_suspend() noexcept { return {}; }  // 同步执行直到首个挂起点
        
        // 支持continuation的final_suspend
        auto final_suspend() noexcept {
            struct final_awaiter {
                promise_type* promise;

                bool await_ready() const noexcept {
                    // FC-1: 协程已到达 final_suspend = 已完成。
                    // release 存储，让 process_pending_tasks 能安全 destroy。
                    promise->settled_.store(true, std::memory_order_release);
                    // FC-5: notify 让 get() 的 cv 等待立即唤醒。
                    {
                        std::lock_guard<std::mutex> lock(promise->completion_mtx_);
                    }
                    promise->completion_cv_.notify_all();
                    return false;
                }
                
                std::coroutine_handle<> await_suspend(std::coroutine_handle<>) const noexcept {
                    if (auto cont = promise->continuation.take_or_mark_complete()) {
                        return cont;
                    }
                    return std::noop_coroutine();
                }
                
                void await_resume() const noexcept {}
            };
            return final_awaiter{this};
        }

        void return_value(T v) noexcept {
            // 使用更快的路径，减少分支预测失误
            if (__builtin_expect(!is_cancelled_.load(std::memory_order_relaxed), true)) [[likely]] {
                value = std::move(v);
            }
        }

        void unhandled_exception() {
            // 快速路径：使用原子操作设置错误标志，确保线程安全
            has_error.store(true, std::memory_order_release);
            exception_ = std::current_exception(); // 捕获异常（exception_ptr是线程安全的）
            LOG_ERROR("Task unhandled exception occurred");
        }

        // Continuation支持（原子握手；失败表示本 Task 已完成）
        bool try_set_continuation(std::coroutine_handle<> cont) noexcept {
            return continuation.try_attach(cont);
        }

        // 快速的取消支持 - 去除锁
        void request_cancellation() noexcept {
            is_cancelled_.store(true, std::memory_order_release);
            // FC-5: notify 让 get() 的 cv 等待（条件含 is_cancelled）立即唤醒，
            // 不必等超时。
            {
                std::lock_guard<std::mutex> lock(completion_mtx_);
            }
            completion_cv_.notify_all();
        }

        bool is_cancelled() const {
            return is_cancelled_.load(std::memory_order_acquire);
        }

        // 将外部 CancellationToken 绑定到本 Task：token 取消时自动调用 request_cancellation
        // 若 token 已取消，则立即同步取消
        //
        // FC-3 修复：存 token 拷贝 + cancel_handle_，safe_destroy 时调
        // unregister_callback 摘除回调（在 handle.destroy() 之前）。
        // 这样 token 后续 fire 会跳过本 promise，避免解引用已释放内存。
        CancellationToken attached_token_;
        void* cancel_handle_{nullptr};

        void attach_cancellation_token(const CancellationToken& token) noexcept {
            // 重复绑定先摘除旧回调，否则旧 token 后续 fire 会解引用
            // 已被新绑定覆盖的注册（且旧注册泄漏）。
            if (cancel_handle_) {
                attached_token_.unregister_callback(cancel_handle_);
                cancel_handle_ = nullptr;
            }
            attached_token_ = token;
            if (token.is_cancelled()) {
                request_cancellation();
                return;
            }
            cancel_handle_ = token.register_callback([](void* self) {
                auto* promise = static_cast<promise_type*>(self);
                promise->request_cancellation();
            }, this);
        }

        bool is_destroyed() const {
            return is_destroyed_.load(std::memory_order_acquire);
        }

        std::chrono::milliseconds get_lifetime() const {
#ifndef NDEBUG
            auto now = std::chrono::steady_clock::now();
            return std::chrono::duration_cast<std::chrono::milliseconds>(now - creation_time_);
#else
            return std::chrono::milliseconds{0};
#endif
        }

        // 快速获取值 - 去除锁，使用原子读取
        std::optional<T> safe_get_value() const noexcept {
            // 快速路径：通常情况下协程没有被销毁
            if (!is_destroyed_.load(std::memory_order_acquire)) [[likely]] {
                if (value.has_value()) {
                    // 返回值的拷贝，保持const语义正确
                    // 移除const_cast误用，因为这是const函数不应修改状态
                    return value;
                }
            }
            return std::nullopt;
        }

        // 快速获取错误状态 - 使用原子操作
        bool safe_has_error() const noexcept {
            return has_error.load(std::memory_order_acquire) && !is_destroyed_.load(std::memory_order_acquire);
        }

        // 获取异常 - 线程安全版本，确保内存可见性
        std::exception_ptr get_exception() const noexcept {
            // 原子检查has_error，然后在本地拷贝exception_ptr
            // exception_ptr本身的拷贝是线程安全的
            if (has_error.load(std::memory_order_acquire)) {
                // 拷贝exception_ptr到本地变量，避免TOCTOU
                std::exception_ptr local_exception = exception_;
                return local_exception;
            }
            return nullptr;
        }

        // 重新抛出异常 - 线程安全版本
        void rethrow_if_exception() const {
            // 获取异常的本地拷贝以避免竞态条件
            auto exc = get_exception();
            if (exc) {
                std::rethrow_exception(exc);
            }
        }
    };
    
    std::coroutine_handle<promise_type> handle;
    
    Task(std::coroutine_handle<promise_type> h) : handle(h) {}
    Task(const Task&) = delete;
    Task& operator=(const Task&) = delete;
    Task(Task&& other) noexcept : handle(other.handle) { other.handle = nullptr; }
    Task& operator=(Task&& other) noexcept {
        if (this != &other) {
            // 旧帧无论是否已完成都必须回收：旧实现对已完成 handle
            // 只打日志不销毁，帧泄漏（LSan 实测）。
            if (handle) {
                handle.promise().request_cancellation();
                safe_destroy();
            }
            handle = other.handle;
            other.handle = nullptr;
        }
        return *this;
    }
    ~Task() {
        // 增强版析构：使用安全销毁
        safe_destroy();
    }

    // 放弃对协程帧的所有权：置空 handle，析构时不调用 safe_destroy。
    // 协程帧仍由 CoroutineManager 管理，会在进程退出或定期清理时回收。
    // 用于 when_any 等场景：selector Task 可能在不同于协程执行线程的
    // 地方被析构，调用 safe_destroy → done() 会触发跨线程读取。
    void detach() noexcept {
        handle = nullptr;
    }

    // 增强版：安全取消支持
    void cancel() {
        if (handle && !handle.promise().settled_.load(std::memory_order_acquire) && !handle.promise().is_destroyed()) {
            handle.promise().request_cancellation();
            LOG_INFO("Task::cancel: Task cancelled (lifetime: %lld ms)",
                     handle.promise().get_lifetime().count());
        }
    }

    // 将外部 CancellationToken 绑定到本 Task：token 取消时本 Task 自动取消
    void attach_cancellation_token(const CancellationToken& token) noexcept {
        if (handle && !handle.promise().is_destroyed()) {
            handle.promise().attach_cancellation_token(token);
        }
    }

    bool is_cancelled() const {
        if (!handle || handle.promise().is_destroyed()) return false;
        return handle.promise().is_cancelled();
    }

    // 简化版：基本状态查询
    std::chrono::milliseconds get_lifetime() const {
        if (!handle) return std::chrono::milliseconds{0};
        return handle.promise().get_lifetime();
    }

    bool is_active() const {
        return handle && !handle.promise().settled_.load(std::memory_order_acquire) && !is_cancelled();
    }

    // JavaScript Promise 风格状态查询API
    bool is_pending() const noexcept {
        if (!handle) return false;
        return !handle.promise().settled_.load(std::memory_order_acquire) && !is_cancelled();
    }

    bool is_settled() const noexcept {
        if (!handle) return true; // 无效句柄视为已结束
        // FC-1: 用 settled_（final_suspend 时 release 置位）替代 handle.done()，
        // 避免跨线程读取协程帧内部的 __resume_index（data race）。
        return handle.promise().settled_.load(std::memory_order_acquire) || is_cancelled();
    }

    bool is_fulfilled() const noexcept {
        if (!handle) return false;
        return handle.promise().settled_.load(std::memory_order_acquire) && !is_cancelled() && !handle.promise().has_error;
    }

    bool is_rejected() const noexcept {
        if (!handle) return false;
        return is_cancelled() || handle.promise().has_error;
    }

    // 安全销毁方法
    void safe_destroy() {
        if (handle && handle.address()) {
            auto& manager = CoroutineManager::get_instance();

            try {
                // 使用原子操作检查和设置销毁状态，避免重复销毁
                bool expected = false;
                if (!handle.promise().is_destroyed_.compare_exchange_strong(expected, true, std::memory_order_release)) {
                    // 已经在销毁中，直接返回
                    handle = nullptr;
                    return;
                }

                // FC-3: 在销毁前摘除 cancel 回调（在 handle.destroy() 之前）。
                // 这样 token 后续 fire 会跳过本 promise，避免 UAF。
                handle.promise().attached_token_.unregister_callback(
                    handle.promise().cancel_handle_);
                handle.promise().cancel_handle_ = nullptr;

                // 统一用延迟销毁：不在此处调用 handle.done()。
                // 原因：GCC 的 coroutine_handle::done() 会读取协程帧内部的
                // __resume_index 字段，跨线程访问是 data race（TSAN 报警）。
                //
                // FC-1 复盘：入队帧由 process_pending_tasks 无条件销毁（不再 gate
                // 在 settled 上）——这会运行帧上局部对象的析构，由各 awaitable
                // 析构负责摘除外部恢复源（RAII 契约）。settled_ 仍保留在 promise
                // 中作为线程安全的完成指示，由 is_settled() 等读取。
                manager.schedule_destroy(handle);
            } catch (...) {
                // 忽略销毁过程中的异常
                LOG_ERROR("Exception during safe_destroy");
            }
            handle = nullptr;
        }
    }

    T get(std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
        // 增强版：安全状态检查
        if (!handle) {
            LOG_ERROR("Task::get: Invalid handle");
            throw std::runtime_error("Task::get called on invalid handle");
        }

        // 检查是否已销毁
        if (handle.promise().is_destroyed()) {
            LOG_ERROR("Task::get: Task already destroyed");
            throw std::runtime_error("Task::get called on destroyed task");
        }

        // 已完成则直接取值（suspend_never 情况下协程可能已同步执行至 final_suspend）
        if (!handle.promise().settled_.load(std::memory_order_acquire)
            && !handle.promise().is_cancelled()) {
            // FC-5: 用 cv 等待自身完成，不再 drive() 全局 manager。
            // timer 由 dedicated_timer_thread 后台驱动，CoroutinePool worker
            // 推进协程，final_suspend notify 此 cv。多线程各自 get() 不再
            // 并发驱动同一全局单例。
            std::unique_lock<std::mutex> lock(handle.promise().completion_mtx_);
            handle.promise().completion_cv_.wait_for(lock, timeout, [&] {
                return handle.promise().settled_.load(std::memory_order_acquire)
                    || handle.promise().is_cancelled();
            });

            // FC-4: 超时恒抛 TaskTimeoutException（不再按
            // is_default_constructible 分裂返回默认值）。调用方可凭异常类型
            // 区分「超时」与「结果为 0」。
            if (!handle.promise().settled_.load(std::memory_order_acquire)
                && !handle.promise().is_cancelled()) {
                LOG_ERROR("Task::get: Timeout after %lld ms",
                          static_cast<long long>(timeout.count()));
                throw TaskTimeoutException("Task::get timed out");
            }
        }

        // 重新抛出异常（如果有）
        handle.promise().rethrow_if_exception();

        auto safe_value = handle.promise().safe_get_value();
        if (safe_value.has_value()) {
            return std::move(safe_value.value());
        }
        if (handle.promise().is_cancelled()) {
            throw TaskCancelledException();
        }
        throw std::runtime_error("Task completed without setting a value");
    }

    // SafeTask兼容方法：获取结果（同步）
    T get_result() requires(!std::is_void_v<T>) {
        return get(); // 复用现有的get()方法
    }

    void get_result() requires(std::is_void_v<T>) {
        get(); // 复用现有的get()方法
    }

    // SafeTask兼容方法：检查是否就绪
    bool is_ready() const noexcept {
        return await_ready();
    }

    // 使Task可等待 - 增强版安全检查
    bool await_ready() const {
        if (!handle) return true; // 无效句柄视为ready

        // 安全检查：验证句柄地址有效性
        if (!handle.address()) return true; // 无效地址视为ready

        // 用 settled_ 代替 handle.done()：后者跨线程读协程帧是 data race，
        // 且与 await_suspend 之间存在「已完成但 continuation 未登记」窗口。
        return handle.promise().settled_.load(std::memory_order_acquire)
            || handle.promise().is_destroyed();
    }

    bool await_suspend(std::coroutine_handle<> waiting_handle) {
        if (!handle || handle.promise().is_destroyed()) {
            return false;
        }

        // CAS 失败 = 子 Task 已在 final_suspend 中标完成。不得挂起，
        // 否则父协程永远等不到对称转移（persistent echo 超时的根因之一）。
        if (!handle.promise().try_set_continuation(waiting_handle)) {
            return false;
        }
        return true;
    }

    T await_resume() {
        // 增强版：使用安全getter
        if (!handle) {
            throw std::runtime_error("Task await_resume: Invalid handle");
        }

        if (handle.promise().is_destroyed()) {
            throw std::runtime_error("Task await_resume: Task destroyed");
        }

        // 重新抛出异常
        handle.promise().rethrow_if_exception();

        auto safe_value = handle.promise().safe_get_value();
        if (safe_value.has_value()) {
            return std::move(safe_value.value());
        } else {
            // 简化错误日志，避免不必要的字符串分配
            LOG_ERROR("Task await_resume: No value available");
            throw std::runtime_error("Task completed without setting a value");
        }
    }

    // 不抛异常版本（向后兼容）
    std::optional<T> try_get() noexcept {
        if (!handle || handle.promise().is_destroyed()) {
            return std::nullopt;
        }
        if (handle.promise().has_error) {
            return std::nullopt;
        }
        return handle.promise().safe_get_value();
    }

    // 获取错误信息
    std::optional<std::string> get_error_message() const noexcept {
        if (!handle || !handle.promise().exception_) {
            return std::nullopt;
        }
        try {
            std::rethrow_exception(handle.promise().exception_);
        } catch (const std::exception& e) {
            return std::string(e.what());
        } catch (...) {
            return std::string("Unknown exception");
        }
    }
};

} // namespace flowcoro

// 包含特化版本
#include "task_specializations.h"
