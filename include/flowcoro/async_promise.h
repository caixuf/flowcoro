#pragma once
#include <atomic>
#include <coroutine>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>
#include "coroutine_manager.h"
#include "logger.h"

namespace flowcoro {

// =====================================================================
// AsyncPromise — 统一 FrameWaiter 节点协议（复评 P1-2 收口）。
// 旧实现单槽 suspended_handle_：第二等待者被直接调度恢复、
// await_resume 返回默认值 = 伪造完成；schedule 失败裸吞（12 处）
// 等待者永久挂死。现与 Task/when_any 同协议：
//   - 多等待者各持独立节点，set 逐个认领唤醒；
//   - 等待者取消认领节点抛 TaskCancelledException；
//   - 等待者帧销毁时 awaiter 析构摘节点，事后 set 不踩死帧；
//   - schedule 失败经 resume_waiter_node 显式处置，无裸吞；
//   - 二次 set 显式抛 std::logic_error，不静默覆盖。
// 可拷贝 T 每位等待者各得拷贝；不可拷贝 T（unique_ptr）首位
// 等待者移走值，其余显式抛 logic_error。Promise 可拷贝（共享 state）。
// =====================================================================
template<typename T>
class AsyncPromise {
    using Storage =
        std::conditional_t<std::is_void_v<T>, std::monostate, T>;
    struct State {
        std::mutex mtx;
        bool ready{false};
        std::optional<Storage> value;
        std::exception_ptr exception;
        std::vector<detail::FrameWaiterPtr> waiters;
    };
    std::shared_ptr<State> state_ = std::make_shared<State>();

    void publish(std::optional<Storage> value, std::exception_ptr ex) {
        std::vector<detail::FrameWaiterPtr> waiters;
        {
            std::lock_guard<std::mutex> lock(state_->mtx);
            if (state_->ready) {
                throw std::logic_error(
                    "AsyncPromise: value already set");
            }
            state_->value = std::move(value);
            state_->exception = ex;
            state_->ready = true;
            waiters = std::move(state_->waiters);
            state_->waiters.clear();
        }
        auto& manager = CoroutineManager::get_instance();
        for (auto& node : waiters) {
            if (node->claim(detail::FrameOutcome::Settled)) {
                manager.resume_waiter_node(node);
            }
        }
    }

public:
    AsyncPromise() = default;

    void set_value(const Storage& value) requires(!std::is_void_v<T>) {
        publish(std::optional<Storage>(value), nullptr);
    }
    void set_value(Storage&& value) requires(!std::is_void_v<T>) {
        publish(std::optional<Storage>(std::move(value)), nullptr);
    }
    void set_value() requires(std::is_void_v<T>) {
        publish(std::optional<Storage>(std::monostate{}), nullptr);
    }
    void set_exception(std::exception_ptr ex) {
        publish(std::nullopt,
                ex ? ex : std::make_exception_ptr(std::runtime_error(
                              "AsyncPromise: null exception")));
    }
    bool is_ready() const {
        std::lock_guard<std::mutex> lock(state_->mtx);
        return state_->ready;
    }

    struct Awaiter {
        std::shared_ptr<State> state;
        detail::FrameWaiterPtr node =
            std::make_shared<detail::FrameWaiter>();
        detail::FrameControlPtr parent_control;
        uint64_t parent_cancel_cb{0};
        std::atomic<bool> resumed{false};

        explicit Awaiter(std::shared_ptr<State> s)
            : state(std::move(s)) {}
        Awaiter(const Awaiter&) = delete;
        Awaiter& operator=(const Awaiter&) = delete;
        Awaiter(Awaiter&& other) noexcept
            : state(std::move(other.state)),
              node(std::move(other.node)),
              parent_control(std::move(other.parent_control)),
              parent_cancel_cb(other.parent_cancel_cb),
              resumed(other.resumed.load(std::memory_order_acquire)) {
            other.parent_cancel_cb = 0;
            other.resumed = true;
        }
        ~Awaiter() {
            if (parent_control && parent_cancel_cb) {
                parent_control->remove_cancel_callback(parent_cancel_cb);
            }
            if (!resumed && state && node) {
                {
                    std::lock_guard<std::mutex> lock(state->mtx);
                    auto& ws = state->waiters;
                    for (auto it = ws.begin(); it != ws.end(); ++it) {
                        if (it->get() == node.get()) {
                            ws.erase(it);
                            break;
                        }
                    }
                }
                node->claim(detail::FrameOutcome::Destroyed);
            }
        }
        bool await_ready() {
            std::lock_guard<std::mutex> lock(state->mtx);
            return state->ready;
        }
        bool await_suspend(std::coroutine_handle<> waiting) {
            node->handle = waiting;
            parent_control = CoroutineManager::get_instance()
                                 .lookup_control(waiting);
            detail::FrameTailGuard tail(parent_control);
            {
                std::lock_guard<std::mutex> lock(state->mtx);
                if (state->ready) {
                    node->claim(detail::FrameOutcome::Settled);
                    return false;
                }
                if (parent_control && parent_control->is_cancelled()) {
                    node->claim(detail::FrameOutcome::Cancelled);
                    return false;
                }
                state->waiters.push_back(node);
            }
            if (parent_control) {
                auto node_copy = node;
                parent_cancel_cb = parent_control->on_cancel(
                    [node_copy] {
                        if (node_copy->claim(
                                detail::FrameOutcome::Cancelled)) {
                            CoroutineManager::get_instance()
                                .resume_waiter_node(node_copy);
                        }
                    });
            }
            return true;
        }
        T await_resume() {
            resumed = true;
            if (parent_control && parent_cancel_cb) {
                parent_control->remove_cancel_callback(parent_cancel_cb);
                parent_cancel_cb = 0;
            }
            auto outcome = node->get_outcome();
            if (outcome == detail::FrameOutcome::Cancelled ||
                outcome == detail::FrameOutcome::Destroyed) {
                throw TaskCancelledException(
                    "AsyncPromise wait was cancelled");
            }
            std::lock_guard<std::mutex> lock(state->mtx);
            if (state->exception) {
                std::rethrow_exception(state->exception);
            }
            if constexpr (!std::is_void_v<T>) {
                if (!state->value.has_value()) {
                    throw std::logic_error(
                        "AsyncPromise: value already taken by another "
                        "waiter (non-copyable T)");
                }
                if constexpr (std::is_copy_constructible_v<T>) {
                    return *state->value;
                } else {
                    T result = std::move(*state->value);
                    state->value.reset();
                    return result;
                }
            }
        }
    };

    Awaiter operator co_await() & { return Awaiter{state_}; }
    Awaiter operator co_await() && { return Awaiter{state_}; }
};

} // namespace flowcoro
