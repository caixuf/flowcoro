#pragma once
// Task 特化：Result / void / unique_ptr。与主模板共用
// detail::TaskPromiseBase（控制块/多等待者/取消/销毁权协议一致）。
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <stdexcept>
#include "coroutine_manager.h"
#include "logger.h"
#include "result.h"
#include "error_handling.h"
#include "task.h"

namespace flowcoro {

// Task<Result<T,E>>：异常转换为 err，不向外抛（get/await_resume
// 返回 Result）。co_await 走 continuation 节点真等待——旧实现
// 双 schedule_resume 伪造恢复 + await_resume 同步阻塞 get() 最长
// 5s（评审核心 #2），已删除。
template<typename T, typename E>
struct Task<Result<T, E>> {
    struct promise_type : detail::TaskPromiseBase {
        std::optional<Result<T, E>> result;

        Task get_return_object() {
            auto handle =
                std::coroutine_handle<promise_type>::from_promise(*this);
            register_frame(handle);
            return Task{handle};
        }
        void return_value(Result<T, E> r) {
            if (!is_cancelled()) {
                result = std::move(r);
            }
        }
        void unhandled_exception() noexcept {
            // 先写 exception_/result，再 release 发布 has_error。
            exception_ = std::current_exception();
            try {
                if constexpr (std::is_same_v<E, ErrorInfo>) {
                    result = err(ErrorInfo(FlowCoroError::UnknownError,
                                           "Unhandled exception"));
                } else if constexpr (std::is_same_v<E, std::exception_ptr>) {
                    result = err(exception_);
                } else {
                    result = err(E{});
                }
            } catch (...) {
                // err 构造失败（分配）：result 留空，get 返回
                // CoroutineDestroyed 类错误，不挂死。
            }
            has_error.store(true, std::memory_order_release);
        control->has_error.store(true, std::memory_order_release);
        }
        bool is_completed() const { return is_settled(); }
        std::optional<Result<T, E>> safe_get_result() const {
            return result;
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
    bool is_pending() const noexcept {
        return control_ && !control_->is_settled() && !is_cancelled();
    }
    bool is_settled() const noexcept {
        if (!control_) return true;
        return control_->is_settled() || is_cancelled() ||
               control_->is_destroy_claimed();
    }
    bool is_fulfilled() const noexcept {
        if (!control_ || !control_->is_settled() || is_cancelled()) {
            return false;
        }
        detail::FramePin pin(control_);
        if (!pin) return false;
        try {
            auto r = handle.promise().safe_get_result();
            return r.has_value() && r->is_ok();
        } catch (...) {
            return false;
        }
    }
    bool is_rejected() const noexcept {
        if (!control_) return false;
        if (is_cancelled() || control_->is_destroy_claimed()) return true;
        if (!control_->is_settled()) return false;
        detail::FramePin pin(control_);
        if (!pin) return true;
        try {
            auto r = handle.promise().safe_get_result();
            return !r.has_value() || r->is_err();
        } catch (...) {
            return true;
        }
    }
    void safe_destroy() {
        if (!control_) return;
        auto ctrl = std::move(control_);
        handle = nullptr;
        CoroutineManager::get_instance().claim_destroy_control(ctrl);
    }

    Result<T, E> get(std::chrono::milliseconds timeout =
                         std::chrono::seconds(5)) {
        auto make_err = [](FlowCoroError code, const char* msg) {
            if constexpr (std::is_same_v<E, ErrorInfo>) {
                return err(ErrorInfo(code, msg));
            } else {
                (void)code; (void)msg;
                return err(E{});
            }
        };
        if (!handle) {
            return make_err(FlowCoroError::InvalidOperation,
                            "Invalid task handle");
        }
        auto& promise = handle.promise();
        detail::FramePin pin(control_);
        if (!pin) {
            return make_err(FlowCoroError::CoroutineDestroyed,
                            "Task was destroyed");
        }
        if (!promise.is_settled() && !promise.is_cancelled()) {
            promise.wait_completion(timeout);
            if (!promise.is_settled() && !promise.is_cancelled() &&
                !promise.is_destroyed()) {
                return make_err(FlowCoroError::OperationTimedOut,
                                "Task::get timed out");
            }
        }
        if (promise.is_cancelled() && !promise.is_settled()) {
            return make_err(FlowCoroError::TaskCancelled,
                            "Task was cancelled");
        }
        auto result = promise.safe_get_result();
        if (!result.has_value()) {
            return make_err(FlowCoroError::CoroutineDestroyed,
                            "Task was destroyed");
        }
        return std::move(*result);
    }

    Result<T, E> result_or_throw() {
        detail::FramePin pin(control_);
        if (!handle || !pin) {
            if constexpr (std::is_same_v<E, ErrorInfo>) {
                return err(ErrorInfo(FlowCoroError::InvalidOperation,
                                     "Invalid task handle"));
            } else {
                return err(E{});
            }
        }
        auto result = handle.promise().safe_get_result();
        if (result.has_value()) return std::move(*result);
        if constexpr (std::is_same_v<E, ErrorInfo>) {
            return err(ErrorInfo(FlowCoroError::CoroutineDestroyed,
                                 "Task was destroyed"));
        } else {
            return err(E{});
        }
    }

    struct Awaiter : detail::TaskAwaiter<Task> {
        using detail::TaskAwaiter<Task>::TaskAwaiter;
        Result<T, E> await_resume() {
            this->check_outcome();
            struct PinGuard {
                Awaiter* self;
                ~PinGuard() { self->release_pin(); }
            } guard{this};
            return this->task->result_or_throw();
        }
    };
    Awaiter operator co_await() & { return Awaiter{*this}; }
    Awaiter operator co_await() && { return Awaiter{*this}; }
    bool await_ready() const {
        return !control_ || control_->is_settled() ||
               control_->is_destroy_claimed();
    }
    bool is_ready() const noexcept { return await_ready(); }

    std::optional<Result<T, E>> try_get() noexcept {
        if (!handle) return std::nullopt;
        detail::FramePin pin(control_);
        if (!pin) return std::nullopt;
        try {
            return handle.promise().safe_get_result();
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

// Task<void>
template<>
struct Task<void> {
    struct promise_type : detail::TaskPromiseBase {
        Task get_return_object() {
            auto handle =
                std::coroutine_handle<promise_type>::from_promise(*this);
            register_frame(handle);
            return Task{handle};
        }
        void return_void() noexcept {}
        bool is_completed() const { return is_settled(); }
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
    void detach() noexcept { handle = nullptr; control_.reset(); }
    detail::FrameControlPtr control() const { return control_; }
    void safe_destroy() {
        if (!control_) return;
        auto ctrl = std::move(control_);
        handle = nullptr;
        CoroutineManager::get_instance().claim_destroy_control(ctrl);
    }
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

    void get(std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
        if (!handle) {
            throw std::runtime_error(
                "Task<void>::get called on invalid handle");
        }
        auto& promise = handle.promise();
        detail::FramePin pin(control_);
        if (!pin) {
            throw TaskCancelledException(
                "Task<void>::get on destroyed task");
        }
        if (!promise.is_settled() && !promise.is_cancelled()) {
            promise.wait_completion(timeout);
            if (!promise.is_settled() && !promise.is_cancelled() &&
                !promise.is_destroyed()) {
                throw TaskTimeoutException("Task<void>::get timed out");
            }
        }
        promise.rethrow_if_exception();
        if (!promise.is_settled() &&
            (promise.is_cancelled() || promise.is_destroyed())) {
            throw TaskCancelledException();
        }
    }
    void get_result() { get(); }
    bool is_ready() const noexcept {
        return !control_ || control_->is_settled() ||
               control_->is_destroy_claimed();
    }
    void result_or_throw() {
        if (!handle || !control_) {
            throw std::runtime_error("Task<void> await_resume: invalid handle");
        }
        detail::FramePin pin(control_);
        if (!pin) {
            throw TaskCancelledException("awaited task was destroyed");
        }
        handle.promise().rethrow_if_exception();
        if (!handle.promise().is_settled() &&
            (handle.promise().is_cancelled() ||
             handle.promise().is_destroyed())) {
            throw TaskCancelledException();
        }
    }
    struct Awaiter : detail::TaskAwaiter<Task> {
        using detail::TaskAwaiter<Task>::TaskAwaiter;
        void await_resume() {
            this->check_outcome();
            struct PinGuard {
                Awaiter* self;
                ~PinGuard() { self->release_pin(); }
            } guard{this};
            this->task->result_or_throw();
        }
    };
    Awaiter operator co_await() & { return Awaiter{*this}; }
    Awaiter operator co_await() && { return Awaiter{*this}; }
    bool await_ready() const { return is_ready(); }

    bool try_get() noexcept {
        return control_ && !control_->is_destroy_claimed() &&
               !control_->has_error.load(std::memory_order_acquire);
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

// Task<unique_ptr<T>>：值只能被一个等待者取走，第二等待者显式抛错
// （不再伪造完成/返回空指针冒充结果）。
template<typename T>
struct Task<std::unique_ptr<T>> {
    struct promise_type : detail::TaskPromiseBase {
        std::unique_ptr<T> value;
        std::atomic<bool> value_taken{false};

        Task get_return_object() {
            auto handle =
                std::coroutine_handle<promise_type>::from_promise(*this);
            register_frame(handle);
            return Task{handle};
        }
        void return_value(std::unique_ptr<T> v) {
            if (!is_cancelled()) {
                value = std::move(v);
            }
        }
        bool is_completed() const { return is_settled(); }
        std::unique_ptr<T> safe_get_value() noexcept {
            if (value_taken.exchange(true, std::memory_order_acq_rel)) {
                return nullptr;
            }
            return std::move(value);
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
    void safe_destroy() {
        if (!control_) return;
        auto ctrl = std::move(control_);
        handle = nullptr;
        CoroutineManager::get_instance().claim_destroy_control(ctrl);
    }

    std::unique_ptr<T> get(
            std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
        if (!handle) {
            throw std::runtime_error(
                "Task<unique_ptr>::get called on invalid handle");
        }
        auto& promise = handle.promise();
        detail::FramePin pin(control_);
        if (!pin) {
            throw TaskCancelledException(
                "Task<unique_ptr>::get on destroyed task");
        }
        if (!promise.is_settled() && !promise.is_cancelled()) {
            promise.wait_completion(timeout);
            if (!promise.is_settled() && !promise.is_cancelled() &&
                !promise.is_destroyed()) {
                throw TaskTimeoutException(
                    "Task<unique_ptr>::get timed out");
            }
        }
        promise.rethrow_if_exception();
        if (!promise.is_settled() &&
            (promise.is_cancelled() || promise.is_destroyed())) {
            throw TaskCancelledException();
        }
        if (promise.value_taken.load(std::memory_order_acquire)) {
            throw std::runtime_error(
                "Task<unique_ptr> value already taken by another waiter");
        }
        return promise.safe_get_value();
    }

    std::unique_ptr<T> result_or_throw() {
        if (!handle || !control_) {
            throw std::runtime_error(
                "Task<unique_ptr> await_resume: invalid handle");
        }
        detail::FramePin pin(control_);
        if (!pin) {
            throw TaskCancelledException("awaited task was destroyed");
        }
        handle.promise().rethrow_if_exception();
        if (handle.promise().value_taken.load(std::memory_order_acquire)) {
            throw std::runtime_error(
                "Task<unique_ptr> value already taken by another waiter");
        }
        return handle.promise().safe_get_value();
    }
    struct Awaiter : detail::TaskAwaiter<Task> {
        using detail::TaskAwaiter<Task>::TaskAwaiter;
        std::unique_ptr<T> await_resume() {
            this->check_outcome();
            struct PinGuard {
                Awaiter* self;
                ~PinGuard() { self->release_pin(); }
            } guard{this};
            return this->task->result_or_throw();
        }
    };
    Awaiter operator co_await() & { return Awaiter{*this}; }
    Awaiter operator co_await() && { return Awaiter{*this}; }
    bool await_ready() const {
        return !control_ || control_->is_settled() ||
               control_->is_destroy_claimed();
    }
    bool is_ready() const noexcept { return await_ready(); }

    std::unique_ptr<T> try_get() noexcept {
        if (!handle || !control_ || control_->is_destroy_claimed() ||
            control_->has_error.load(std::memory_order_acquire)) {
            return nullptr;
        }
        detail::FramePin pin(control_);
        if (!pin) return nullptr;
        return handle.promise().safe_get_value();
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
