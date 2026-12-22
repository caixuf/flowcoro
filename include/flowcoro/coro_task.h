#pragma once
#include <atomic>
#include <coroutine>
#include <exception>
#include <memory>
#include <string>
#include <utility>
#include "coroutine_manager.h"
#include "thread_pool_wrapper.h"
#include "network_request.h"
#include "logger.h"

// 前向声明HttpRequest类
class HttpRequest;

namespace flowcoro {

// =====================================================================
// LazyTask — 统一 FrameWaiter 节点协议（复评 P1-2 收口）。
// 旧实现单槽 continuation：第二等待者覆盖续体伪造/丢失完成；
// 析构直接 handle.destroy() 与等待者悬垂；schedule 失败裸吞。
// 现与 Task 同协议：帧注册控制块、多等待者节点、销毁认领、
// 父取消传播、schedule 失败显式传导。lazy 语义保留：帧在首次
// co_await / resume() 时才启动，且只启动一次。
// =====================================================================
struct LazyTask {
    struct promise_type {
        detail::FrameControlPtr control =
            std::make_shared<detail::FrameControl>();
        std::exception_ptr exception_;
        std::atomic<bool> started{false};

        LazyTask get_return_object() {
            auto handle =
                std::coroutine_handle<promise_type>::from_promise(*this);
            CoroutineManager::get_instance().register_frame(handle,
                                                           control);
            return LazyTask{handle};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        auto final_suspend() noexcept {
            struct final_awaiter {
                promise_type* promise;
                bool await_ready() const noexcept {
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
                    return detail::trampoline_schedule(first,
                                                       promise->control);
                }
                void await_resume() const noexcept {}
            };
            return final_awaiter{this};
        }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {
            exception_ = std::current_exception();
            control->has_error.store(true, std::memory_order_release);
            LOG_ERROR("Unhandled exception in LazyTask");
        }
        ~promise_type() {
            if (control && control->frame) {
                CoroutineManager::get_instance().unregister_frame(
                    control->frame.address());
            }
        }
    };

    std::coroutine_handle<promise_type> handle;
    detail::FrameControlPtr control_;

    LazyTask(std::coroutine_handle<promise_type> h)
        : handle(h), control_(h ? h.promise().control : nullptr) {}
    LazyTask(const LazyTask&) = delete;
    LazyTask& operator=(const LazyTask&) = delete;
    LazyTask(LazyTask&& other) noexcept
        : handle(other.handle), control_(std::move(other.control_)) {
        other.handle = nullptr;
    }
    LazyTask& operator=(LazyTask&& other) noexcept {
        if (this != &other) {
            safe_destroy();
            handle = other.handle;
            control_ = std::move(other.control_);
            other.handle = nullptr;
        }
        return *this;
    }
    ~LazyTask() { safe_destroy(); }

    detail::FrameControlPtr control() const { return control_; }
    void detach() noexcept { handle = nullptr; control_.reset(); }
    void cancel() {
        if (control_ && !control_->is_settled()) {
            control_->request_cancel();
        }
    }
    // 统一销毁权认领：等待者收到 Destroyed 通知，不直接 destroy。
    void safe_destroy() {
        if (!control_) return;
        auto ctrl = std::move(control_);
        handle = nullptr;
        CoroutineManager::get_instance().claim_destroy_control(ctrl);
    }
    bool done() const {
        return !control_ || control_->is_settled() ||
               control_->is_destroy_claimed();
    }

    // 启动帧（只启动一次）。返回 false = 未启动且 schedule 失败
    // （pool 已停/帧已没了），调用方显式处置，不裸吞。
    bool resume() {
        if (!handle || !control_) return false;
        detail::FramePin pin(control_);
        if (!pin) return false;
        if (control_->is_settled()) return false;
        bool expected = false;
        if (!handle.promise().started.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel)) {
            return true;  // 已启动
        }
        auto result = CoroutineManager::get_instance()
                          .schedule_resume_ex(handle);
        if (result != detail::ScheduleResult::Scheduled) {
            handle.promise().started.store(
                false, std::memory_order_release);
            return false;
        }
        return true;
    }

    struct Awaiter {
        LazyTask* task;
        detail::FrameControlPtr child_control;
        detail::FrameControlPtr parent_control;
        detail::FrameWaiterPtr node =
            std::make_shared<detail::FrameWaiter>();
        detail::FramePin pin;
        uint64_t parent_cancel_cb{0};
        std::atomic<bool> attached{false};
        std::atomic<bool> resumed{false};
        bool start_failed{false};

        explicit Awaiter(LazyTask& t)
            : task(&t), child_control(t.control()), pin(child_control) {}
        Awaiter(const Awaiter&) = delete;
        Awaiter& operator=(const Awaiter&) = delete;
        Awaiter(Awaiter&& other) noexcept
            : task(other.task),
              child_control(std::move(other.child_control)),
              parent_control(std::move(other.parent_control)),
              node(std::move(other.node)),
              pin(std::move(other.pin)),
              parent_cancel_cb(other.parent_cancel_cb),
              attached(other.attached.load(std::memory_order_acquire)),
              resumed(other.resumed.load(std::memory_order_acquire)),
              start_failed(other.start_failed) {
            other.attached = false;
            other.parent_cancel_cb = 0;
            other.resumed = true;
        }
        ~Awaiter() {
            if (parent_control && parent_cancel_cb) {
                parent_control->remove_cancel_callback(parent_cancel_cb);
            }
            if (attached && child_control && node) {
                child_control->detach_waiter(node);
                node->claim(detail::FrameOutcome::Destroyed);
            }
            if (pin.reset()) {
                CoroutineManager::get_instance().wake_reaper();
            }
        }
        bool await_ready() const noexcept {
            return !child_control || child_control->is_settled() ||
                   child_control->is_destroy_claimed();
        }
        bool await_suspend(std::coroutine_handle<> waiting) {
            node->handle = waiting;
            parent_control = CoroutineManager::get_instance()
                                 .lookup_control(waiting);
            detail::FrameTailGuard tail(parent_control);
            auto attach = child_control->attach_waiter(node);
            if (attach != detail::FrameControl::AttachResult::Attached) {
                node->claim(
                    attach == detail::FrameControl::AttachResult::Settled
                        ? detail::FrameOutcome::Settled
                        : detail::FrameOutcome::Destroyed);
                return false;
            }
            attached = true;
            if (parent_control) {
                auto node_copy = node;
                auto child_copy = child_control;
                parent_cancel_cb = parent_control->on_cancel(
                    [node_copy, child_copy] {
                        if (node_copy->claim(
                                detail::FrameOutcome::Cancelled)) {
                            child_copy->request_cancel();
                            CoroutineManager::get_instance()
                                .resume_waiter_node(node_copy);
                        }
                    });
                if (node->is_claimed()) return true;  // 已调度恢复
            }
            // 首次等待者启动帧；启动失败显式传导给本等待者
            // （await_resume 抛取消），不静默挂死。
            if (!task->resume() && !child_control->is_settled() &&
                !child_control->is_destroy_claimed()) {
                if (node->claim(detail::FrameOutcome::Cancelled)) {
                    start_failed = true;
                    return false;
                }
                return true;  // 已被取消/完成认领并调度
            }
            return true;
        }
        void await_resume() {
            resumed = true;
            attached = false;
            if (parent_control && parent_cancel_cb) {
                parent_control->remove_cancel_callback(parent_cancel_cb);
                parent_cancel_cb = 0;
            }
            auto outcome = node->get_outcome();
            if (start_failed ||
                outcome == detail::FrameOutcome::Cancelled ||
                outcome == detail::FrameOutcome::Destroyed) {
                if (pin.reset()) {
                    CoroutineManager::get_instance().wake_reaper();
                }
                throw TaskCancelledException(
                    start_failed
                        ? "LazyTask: cannot schedule (pool stopped?)"
                        : "LazyTask wait was cancelled/destroyed");
            }
            // Settled：异常在 promise 里，pin 保护读取。
            std::exception_ptr ex;
            if (task->handle && pin) {
                ex = task->handle.promise().exception_;
            }
            if (pin.reset()) {
                CoroutineManager::get_instance().wake_reaper();
            }
            if (ex) std::rethrow_exception(ex);
        }
    };
    Awaiter operator co_await() & { return Awaiter{*this}; }
    Awaiter operator co_await() && { return Awaiter{*this}; }

    // 执行网络请求（返回可等待对象）。状态共享保活：等待者帧
    // 销毁后回调不写悬垂 awaiter；恢复经 schedule 显式处置。
    template<typename NetworkRequestT = HttpRequest,
             typename T = std::string>
    static auto execute_network_request(const std::string& url) {
        struct State {
            std::unique_ptr<NetworkRequestT> request;
            T response;
            std::atomic<bool> claimed{false};
        };
        class RequestTask {
        public:
            RequestTask(std::string url)
                : url_(std::move(url)),
                  state_(std::make_shared<State>()) {}
            bool await_ready() const noexcept { return false; }
            void await_suspend(std::coroutine_handle<> h) {
                LOG_INFO("Starting network request to: %s", url_.c_str());
                auto state = state_;
                state->request = std::make_unique<NetworkRequestT>();
                state->request->request(
                    url_, [h, state](const T& response) {
                        state->response = response;
                        if (state->claimed.exchange(
                                true, std::memory_order_acq_rel)) {
                            return;
                        }
                        auto& manager =
                            CoroutineManager::get_instance();
                        auto result = manager.schedule_resume_ex(h);
                        if (result ==
                                detail::ScheduleResult::PoolStopped ||
                            result ==
                                detail::ScheduleResult::AllocFailed ||
                            result ==
                                detail::ScheduleResult::Unregistered) {
                            manager.resume_inline(h);
                        }
                        // FrameGone：等待者帧已销毁，丢弃正确。
                    });
            }
            const T& await_resume() const { return state_->response; }

        private:
            std::string url_;
            std::shared_ptr<State> state_;
        };
        return RequestTask(url);
    }
};

// FC-6: CoroTask 重命名为 LazyTask。保留别名向后兼容。
using CoroTask = LazyTask;

} // namespace flowcoro
