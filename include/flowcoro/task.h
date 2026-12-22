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
#include <iostream>
#include <stdexcept>
#include "performance_monitor.h"
#include "coroutine_manager.h"
#include "result.h"
#include "error_handling.h"
#include "logger.h"
#include "cancellation.h"

namespace flowcoro {

// Task::get() 超时时抛出。恒抛让调用方能区分「超时」与「结果为 0」。
class TaskTimeoutException : public std::runtime_error {
public:
    TaskTimeoutException() : std::runtime_error("Task::get timed out") {}
    explicit TaskTimeoutException(const char* msg) : std::runtime_error(msg) {}
};
// TaskCancelledException 定义在 coroutine_manager.h（核心路径共用）。

namespace detail {

// 四种 Task promise 的公共基座：控制块、异常发布、取消、final_suspend。
// 异常发布顺序：先写 exception_，再 release 置 has_error；读侧
// acquire 读 has_error 后才读 exception_，不再有「标志先于内容」竞态。
struct TaskPromiseBase {
    FrameControlPtr control = std::make_shared<FrameControl>();
    std::atomic<bool> has_error{false};
    std::exception_ptr exception_;
    CancellationToken attached_token_;
    void* cancel_handle_{nullptr};
#ifndef NDEBUG
    std::chrono::steady_clock::time_point creation_time_{
        std::chrono::steady_clock::now()};
#endif

    TaskPromiseBase() {
#ifndef NDEBUG
        PerformanceMonitor::get_instance().on_task_created();
#endif
    }
    ~TaskPromiseBase() {
        // 注销帧注册 + token 回调。销毁认领时已摘过 token 的这里
        // 是 no-op；直接 destroy（未认领）路径靠这里兜底。
        if (control && control->frame) {
            CoroutineManager::get_instance().unregister_frame(
                control->frame.address());
        }
        attached_token_.unregister_callback(cancel_handle_);
        cancel_handle_ = nullptr;
    }
    TaskPromiseBase(const TaskPromiseBase&) = delete;
    TaskPromiseBase& operator=(const TaskPromiseBase&) = delete;

    // get_return_object 时调用：注册帧 + 登记销毁认领清理
    // （认领时先摘 token 回调，token 后续 fire 不再解引用本 promise）。
    void register_frame(std::coroutine_handle<> handle) {
        CoroutineManager::get_instance().register_frame(handle, control);
        std::lock_guard<std::mutex> lock(control->mtx);
        control->destroy_claim_cleanup = [this] {
            attached_token_.unregister_callback(cancel_handle_);
            cancel_handle_ = nullptr;
        };
    }

    std::suspend_never initial_suspend() noexcept { return {}; }

    // final_suspend：发布 settled、认领全部等待者。
    // 第一个等待者经跳板调度（避免 await_suspend 尾部竞态 +
    // 释放本帧尾部 pin），其余直接调度、失败内联恢复。
    auto final_suspend() noexcept {
        struct final_awaiter {
            TaskPromiseBase* promise;
            bool await_ready() const noexcept {
                // 尾部 pin：destroy 必须等跳板 unpin 后才可进行，
                // 保证本帧 final 尾部执行完之前不被回收。
                promise->control->pin_unconditional();
                return false;
            }
            std::coroutine_handle<> await_suspend(
                    std::coroutine_handle<>) const noexcept {
                auto& manager = CoroutineManager::get_instance();
                auto settled = promise->control->settle();
                for (auto& cb : settled.callbacks) {
                    try { cb(); } catch (...) {}
                }
                std::coroutine_handle<> first{};
                for (auto& node : settled.claimed_waiters) {
                    if (!first) {
                        first = node->handle;
                    } else {
                        manager.resume_waiter_node(node);
                    }
                }
                return trampoline_schedule(first, promise->control);
            }
            void await_resume() const noexcept {}
        };
        return final_awaiter{this};
    }

    void unhandled_exception() noexcept {
        // 先写内容、后 release 发布标志（评审：发布顺序竞态）。
        exception_ = std::current_exception();
        has_error.store(true, std::memory_order_release);
        control->has_error.store(true, std::memory_order_release);
    }

    void request_cancellation() noexcept {
        control->request_cancel();
    }
    bool is_cancelled() const noexcept { return control->is_cancelled(); }
    bool is_destroyed() const { return control->is_destroy_claimed(); }
    bool is_settled() const { return control->is_settled(); }

    void attach_cancellation_token(const CancellationToken& token) noexcept {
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
            static_cast<TaskPromiseBase*>(self)->request_cancellation();
        }, this);
    }

    std::chrono::milliseconds get_lifetime() const {
#ifndef NDEBUG
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - creation_time_);
#else
        return std::chrono::milliseconds{0};
#endif
    }

    std::exception_ptr get_exception() const noexcept {
        if (has_error.load(std::memory_order_acquire)) {
            return exception_;
        }
        return nullptr;
    }
    void rethrow_if_exception() const {
        auto exc = get_exception();
        if (exc) std::rethrow_exception(exc);
    }
    bool safe_has_error() const noexcept {
        return has_error.load(std::memory_order_acquire) &&
               !control->is_destroy_claimed();
    }

    // get() 的等待：settled / destroyed / cancelled 任一唤醒。
    // 返回 false 表示超时且三者皆未发生。
    bool wait_completion(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(control->mtx);
        return control->cv.wait_for(lock, timeout, [this] {
            return control->settled || control->destroy_claimed ||
                   control->cancel_requested.load(
                       std::memory_order_acquire);
        });
    }
};

// co_await Task 的等待器（每次 co_await 一个独立实例，支持多等待者）。
// 持有子帧 pin 直到 await_resume 读完值，子帧销毁被推迟到读完之后；
// 父帧被取消时认领节点并传播取消给子帧（结构化取消）。
template<typename TaskT>
struct TaskAwaiter {
    TaskT* task;
    FrameControlPtr child_control;
    FrameControlPtr parent_control;
    FrameWaiterPtr node = std::make_shared<FrameWaiter>();
    FramePin pin;
    uint64_t parent_cancel_cb{0};
    std::atomic<bool> attached{false};
    std::atomic<bool> resumed{false};

    explicit TaskAwaiter(TaskT& t)
        : task(&t),
          child_control(t.control()),
          pin(child_control) {}

    TaskAwaiter(const TaskAwaiter&) = delete;
    TaskAwaiter& operator=(const TaskAwaiter&) = delete;
    TaskAwaiter(TaskAwaiter&& other) noexcept
        : task(other.task),
          child_control(std::move(other.child_control)),
          parent_control(std::move(other.parent_control)),
          node(std::move(other.node)),
          pin(std::move(other.pin)),
          parent_cancel_cb(other.parent_cancel_cb),
          attached(other.attached.load(std::memory_order_acquire)),
          resumed(other.resumed.load(std::memory_order_acquire)) {
        other.attached = false;
        other.parent_cancel_cb = 0;
    }

    ~TaskAwaiter() {
        // 父帧在等待中被销毁：摘节点、认领防调度、释放 pin。
        if (parent_control && parent_cancel_cb) {
            parent_control->remove_cancel_callback(parent_cancel_cb);
        }
        if (attached && child_control && node) {
            child_control->detach_waiter(node);
            node->claim(FrameOutcome::Destroyed);
        }
        if (pin.reset()) {
            CoroutineManager::get_instance().wake_reaper();
        }
    }

    bool await_ready() const noexcept {
        if (!child_control) return true;
        return child_control->is_settled() ||
               child_control->is_destroy_claimed();
    }

    bool await_suspend(std::coroutine_handle<> waiting) {
        node->handle = waiting;
        parent_control =
            CoroutineManager::get_instance().lookup_control(waiting);
        FrameTailGuard tail(parent_control);
        auto attach = child_control->attach_waiter(node);
        if (attach != FrameControl::AttachResult::Attached) {
            // 已完成/已销毁：不挂起，await_resume 据状态取值/抛错。
            node->claim(attach == FrameControl::AttachResult::Settled
                            ? FrameOutcome::Settled
                            : FrameOutcome::Destroyed);
            return false;
        }
        attached = true;
        if (parent_control) {
            // 父取消 -> 认领节点唤醒父 + 传播取消给子帧。
            // 回调捕获 node/child 的 shared_ptr，不解引用本 awaiter
            // （父帧销毁后回调可能仍在触发中）。
            auto node_copy = node;
            auto child_copy = child_control;
            parent_cancel_cb = parent_control->on_cancel(
                [node_copy, child_copy] {
                    if (node_copy->claim(FrameOutcome::Cancelled)) {
                        child_copy->request_cancel();
                        CoroutineManager::get_instance()
                            .resume_waiter_node(node_copy);
                    }
                });
            // on_cancel 已取消时同步执行回调并认领节点：此时父帧
            // 尚未挂起，回调里的 schedule 会与 await_suspend 尾部
            // 竞态——tail guard 让 worker 延后，outcome 已定。
            if (node->is_claimed()) {
                // 节点已被取消回调认领并调度；仍须挂起等那次恢复，
                // 否则 await_resume 立即执行 + 调度恢复双跑。
                return true;
            }
        }
        return true;
    }

    // outcome 检查：Destroyed/Cancelled 抛 TaskCancelledException；
    // Settled 返回（由 Task::result_or_throw 取值）。
    void check_outcome() {
        resumed = true;
        if (parent_control && parent_cancel_cb) {
            parent_control->remove_cancel_callback(parent_cancel_cb);
            parent_cancel_cb = 0;
        }
        attached = false;
        auto outcome = node->get_outcome();
        if (outcome == FrameOutcome::Destroyed ||
            outcome == FrameOutcome::Cancelled) {
            if (pin.reset()) {
                CoroutineManager::get_instance().wake_reaper();
            }
            throw TaskCancelledException(
                outcome == FrameOutcome::Destroyed
                    ? "awaited task was destroyed"
                    : "awaiting task was cancelled");
        }
    }
    void release_pin() {
        if (pin.reset()) {
            CoroutineManager::get_instance().wake_reaper();
        }
    }
};

} // namespace detail

// 支持返回值的 Task。取消语义（协作取消，用户拍板）：
// cancel()/token 取消置标志并唤醒可中断挂起点（Clock/Bus/Yield/
// 子 Task 等待），在 await_resume 抛 TaskCancelledException；
// 不响应取消的代码（忙循环/不可中断 awaiter）不会被强杀，
// when_any 等待其退出有宽限期 + detach 计数策略（见 when_any.h）。
template<typename T>
struct Task {
    struct promise_type : detail::TaskPromiseBase {
        std::optional<T> value;

        Task get_return_object() {
            auto handle =
                std::coroutine_handle<promise_type>::from_promise(*this);
            register_frame(handle);
            return Task{handle};
        }
        void return_value(T v) {
            if (!is_cancelled()) {
                value = std::move(v);
            }
        }
        // 调用方须持有 pin（awaiter/get），保证 promise 存活；
        // 销毁已认领但 pin 未归零时值仍可读。
        std::optional<T> safe_get_value() const {
            return value;
        }
    };

    std::coroutine_handle<promise_type> handle;
    // 缓存控制块：帧可能被 shutdown/pool 外部认领销毁，
    // 此后本对象只许经 control 操作，不得解引用 promise。
    detail::FrameControlPtr control_;

    Task(std::coroutine_handle<promise_type> h)
        : handle(h), control_(h ? h.promise().control : nullptr) {}
    Task(const Task&) = delete;
    Task& operator=(const Task&) = delete;
    Task(Task&& other) noexcept
        : handle(other.handle), control_(std::move(other.control_)) {
        other.handle = nullptr;
    }
    Task& operator=(Task&& other) noexcept {
        if (this != &other) {
            if (handle) {
                if (control_) control_->request_cancel();
                safe_destroy();
            }
            handle = other.handle;
            control_ = std::move(other.control_);
            other.handle = nullptr;
        }
        return *this;
    }
    ~Task() { safe_destroy(); }

    // 放弃所有权：帧由注册表/shutdown 认领或调用方登记的 settle
    // 回调回收（when_any selector / detached loser 走此路）。
    void detach() noexcept { handle = nullptr; control_.reset(); }

    detail::FrameControlPtr control() const { return control_; }

    void cancel() {
        if (control_ && !control_->is_settled()) {
            control_->request_cancel();
        }
    }
    void attach_cancellation_token(const CancellationToken& token) noexcept {
        if (!handle || !control_) return;
        detail::FramePin pin(control_);
        if (pin) {
            handle.promise().attach_cancellation_token(token);
        }
    }
    bool is_cancelled() const {
        return control_ && control_->is_cancelled();
    }
    std::chrono::milliseconds get_lifetime() const {
        if (!handle || !control_) return std::chrono::milliseconds{0};
        detail::FramePin pin(control_);
        return pin ? handle.promise().get_lifetime()
                   : std::chrono::milliseconds{0};
    }
    bool is_active() const {
        return control_ && !control_->is_settled() && !is_cancelled();
    }
    bool is_pending() const noexcept {
        return control_ && !control_->is_settled() && !is_cancelled();
    }
    bool is_settled() const noexcept {
        if (!control_) return true;
        return control_->is_settled() || is_cancelled() ||
               control_->is_destroy_claimed();
    }
    bool is_fulfilled() const noexcept {
        return control_ && control_->is_settled() && !is_cancelled() &&
               !control_->has_error.load(std::memory_order_acquire);
    }
    bool is_rejected() const noexcept {
        return control_ &&
               (is_cancelled() || control_->is_destroy_claimed() ||
                control_->has_error.load(std::memory_order_acquire));
    }

    // 统一销毁权认领：认领成功才通知等待者 + 入队销毁；
    // 已被 pool stop/shutdown 认领时这里是 no-op，绝不二次 destroy。
    void safe_destroy() {
        if (!control_) return;
        auto ctrl = std::move(control_);
        handle = nullptr;
        CoroutineManager::get_instance().claim_destroy_control(ctrl);
    }

    T get(std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
        if (!handle) {
            throw std::runtime_error("Task::get called on invalid handle");
        }
        auto& promise = handle.promise();
        detail::FramePin pin(control_);
        if (!pin) {
            throw TaskCancelledException("Task::get on destroyed task");
        }
        if (!promise.is_settled() && !promise.is_cancelled()) {
            promise.wait_completion(timeout);
            if (!promise.is_settled() && !promise.is_cancelled() &&
                !promise.is_destroyed()) {
                throw TaskTimeoutException("Task::get timed out");
            }
        }
        promise.rethrow_if_exception();
        auto safe_value = promise.safe_get_value();
        if (safe_value.has_value()) {
            return std::move(safe_value.value());
        }
        if (promise.is_cancelled() || promise.is_destroyed()) {
            throw TaskCancelledException();
        }
        throw std::runtime_error("Task completed without setting a value");
    }

    T get_result() requires(!std::is_void_v<T>) { return get(); }
    void get_result() requires(std::is_void_v<T>) { get(); }
    bool is_ready() const noexcept {
        return !control_ || control_->is_settled() ||
               control_->is_destroy_claimed();
    }

    // 已 settled 时取值（awaiter 在 pin 保护下调用）。
    T result_or_throw() {
        if (!handle || !control_) {
            throw std::runtime_error("Task await_resume: invalid handle");
        }
        detail::FramePin pin(control_);
        if (!pin) {
            throw TaskCancelledException("awaited task was destroyed");
        }
        handle.promise().rethrow_if_exception();
        auto safe_value = handle.promise().safe_get_value();
        if (safe_value.has_value()) {
            return std::move(safe_value.value());
        }
        if (handle.promise().is_cancelled() ||
            handle.promise().is_destroyed()) {
            throw TaskCancelledException();
        }
        throw std::runtime_error("Task completed without setting a value");
    }

    struct Awaiter : detail::TaskAwaiter<Task> {
        using detail::TaskAwaiter<Task>::TaskAwaiter;
        T await_resume() {
            this->check_outcome();
            // pin 持有到值拷贝完成，子帧销毁被推迟到 release_pin。
            struct PinGuard {
                Awaiter* self;
                ~PinGuard() { self->release_pin(); }
            } guard{this};
            return this->task->result_or_throw();
        }
    };
    Awaiter operator co_await() & { return Awaiter{*this}; }
    Awaiter operator co_await() && { return Awaiter{*this}; }

    // 兼容旧式直接 await 接口（单等待者语义，内部走同一节点协议
    // 需要 awaiter 实例状态，故仅保留 ready 检查；co_await 表达式
    // 优先匹配 operator co_await，不会走到这里）。
    bool await_ready() const { return is_ready(); }

    std::optional<T> try_get() noexcept {
        if (!handle || !control_ ||
            control_->has_error.load(std::memory_order_acquire)) {
            return std::nullopt;
        }
        detail::FramePin pin(control_);
        if (!pin) return std::nullopt;
        try {
            return handle.promise().safe_get_value();
        } catch (...) {
            return std::nullopt;
        }
    }
    std::optional<std::string> get_error_message() const noexcept {
        if (!handle || !control_) return std::nullopt;
        detail::FramePin pin(control_);
        if (!pin) return std::nullopt;
        auto exc = handle.promise().get_exception();
        if (!exc) return std::nullopt;
        try {
            std::rethrow_exception(exc);
        } catch (const std::exception& e) {
            return std::string(e.what());
        } catch (...) {
            return std::string("Unknown exception");
        }
    }
};

} // namespace flowcoro

#include "task_specializations.h"

namespace flowcoro {

// 运行 Task 直到完成（阻塞当前线程驱动等待）。旧实现定义在
// coroutine_pool.cpp 且无任何头文件声明，内部 wrapper 帧 eager
// 启动后又被 schedule_resume 提前恢复（确定性 segfault 5/5）。
// 现改为基于 Task::get 的真等待：任务异常记录到 stderr 后返回
// （旧语义保留），值经 task.get() 另行取得。不得在 pool worker
// 线程内调用（会阻塞该 worker）。manager 已 shutdown 且任务未
// 完成时显式抛 std::runtime_error，不挂死。
template<typename T>
void run_until_complete(Task<T>& task) {
    auto& manager = CoroutineManager::get_instance();
    while (true) {
        try {
            (void)task.get(std::chrono::milliseconds(50));
            return;
        } catch (const TaskTimeoutException&) {
            if (manager.is_shutdown()) {
                throw std::runtime_error(
                    "run_until_complete: coroutine manager shut down "
                    "before task completed");
            }
            manager.drive();
        } catch (const std::exception& e) {
            std::cerr << "协程执行异常: " << e.what() << std::endl;
            return;
        } catch (...) {
            std::cerr << "协程执行未知异常" << std::endl;
            return;
        }
    }
}

} // namespace flowcoro
