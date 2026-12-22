#pragma once
#include <array>
#include <tuple>
#include <any>
#include <memory>
#include <atomic>
#include <mutex>
#include <utility>
#include <vector>
#include <type_traits>
#include <exception>
#include "task.h"
#include "awaiter.h"
#include "coroutine_manager.h"

namespace flowcoro {

// =====================================================================
// when_all 实现 - 等待所有 task 完成（保留原实现）
// =====================================================================
template<typename... Tasks>
Task<std::tuple<decltype(std::declval<Tasks>().get())...>> when_all(Tasks&&... tasks) {
    auto execute_all = []<typename... Ts>(Ts&&... ts) -> Task<std::tuple<decltype(ts.get())...>> {
        std::tuple<decltype(ts.get())...> results;
        auto await_task = [&]<std::size_t... Is>(std::index_sequence<Is...>) -> Task<void> {
            ((std::get<Is>(results) = co_await std::forward<Ts>(ts)), ...);
            co_return;
        };
        co_await await_task(std::index_sequence_for<Ts...>{});
        co_return std::move(results);
    };
    co_return co_await execute_all(std::forward<Tasks>(tasks)...);
}

namespace detail {

// =====================================================================
// when_any 共享状态
// 由 when_any 调用者和 N 个 selector 协程共享。
// 通过 CAS 决出唯一胜者，避免数据竞争。
// =====================================================================
struct WhenAnyState {
    // 胜者发布三态：0=未决，1=已认领（正在写 result/index），2=已发布。
    // 旧实现先置 winner_set 再写 winner_index/result，等待者可能读到
    // index=-1 或空 any；现在 result/index 写完后才 release 发布，
    // 等待者 acquire 读到 2 时两者必然可见。
    std::atomic<int> phase{0};
    std::size_t winner_index{static_cast<std::size_t>(-1)};
    std::any result;
    // 等待者协程地址，由 selector 在胜出后通过 exchange 取走并调度恢复
    std::atomic<void*> waiter{nullptr};

    // selector 帧自回收：全部 selector 到达尾部后，统一 schedule_destroy。
    // 旧实现 detach 后帧永不回收（LSan 实测每次 when_any 泄漏全部
    // selector 帧 + 其持有的子 Task 帧 + 本状态）。
    std::mutex reclaim_mtx;
    // 小缓冲内联存储，避免每次 when_any 堆分配 handle 列表
    std::array<std::coroutine_handle<>, 8> selector_handles{};
    std::vector<std::coroutine_handle<>> selector_handles_overflow;
    std::size_t selector_handle_count{0};
    std::size_t selectors_remaining;
    bool handles_registered{false};

    explicit WhenAnyState(std::size_t selector_count)
        : selectors_remaining(selector_count) {}

    bool winner_published() const noexcept {
        return phase.load(std::memory_order_acquire) == 2;
    }

    // 认领胜者资格；成功者负责写 result 后调用 publish()
    bool try_claim() noexcept {
        int expected = 0;
        return phase.compare_exchange_strong(
            expected, 1, std::memory_order_acq_rel);
    }

    void publish(std::size_t index, std::any value) {
        winner_index = index;
        result = std::move(value);
        phase.store(2, std::memory_order_release);
        resume_waiter();
    }

    // 唤醒等待者（若已注册）
    void resume_waiter() noexcept {
        void* w = waiter.exchange(nullptr, std::memory_order_acq_rel);
        if (w) {
            auto h = std::coroutine_handle<>::from_address(w);
            // 通过管理器调度恢复，避免直接 resume 触发栈溢出
            flowcoro::CoroutineManager::get_instance().schedule_resume(h);
        }
    }

    // when_any 启动全部 selector 后登记其 handle（可能已有 selector 先完成）
    template<std::size_t N>
    void register_handles(
            const std::array<Task<void>, N>& selectors) {
        bool destroy_now = false;
        {
            std::lock_guard<std::mutex> lock(reclaim_mtx);
            selector_handle_count = N;
            for (std::size_t i = 0; i < N; ++i) {
                if (i < selector_handles.size()) {
                    selector_handles[i] = selectors[i].handle;
                } else {
                    selector_handles_overflow.push_back(selectors[i].handle);
                }
            }
            handles_registered = true;
            destroy_now = (selectors_remaining == 0);
        }
        if (destroy_now) destroy_registered();
    }

    // 每个 selector 到达尾部时调用一次
    void on_selector_done() {
        bool destroy_now = false;
        {
            std::lock_guard<std::mutex> lock(reclaim_mtx);
            if (selectors_remaining > 0) --selectors_remaining;
            destroy_now = (selectors_remaining == 0 && handles_registered);
        }
        if (destroy_now) destroy_registered();
    }

private:
    void destroy_registered() {
        // schedule_destroy 入队后由 reaper 延迟销毁（与 Task::safe_destroy
        // 同一 RAII 契约）；此刻各 selector 已到达尾部/挂起在 final_suspend。
        // 仅由 remaining 归零或登记时已归零的一方调用一次（mutex 保证）。
        // 先拷贝 handle 列表再入队销毁：销毁 selector 帧会释放其
        // 持有的 shared_ptr<WhenAnyState>，本状态可能随之析构，
        // 入队后不得再读 this 成员。
        std::array<std::coroutine_handle<>, 8> inline_copy = selector_handles;
        std::vector<std::coroutine_handle<>> overflow_copy =
            selector_handles_overflow;
        const std::size_t inline_count =
            selector_handle_count < inline_copy.size()
                ? selector_handle_count : inline_copy.size();
        auto& manager = flowcoro::CoroutineManager::get_instance();
        for (std::size_t i = 0; i < inline_count; ++i) {
            if (inline_copy[i]) {
                manager.schedule_destroy(inline_copy[i]);
            }
        }
        for (auto h : overflow_copy) {
            if (h) manager.schedule_destroy(h);
        }
    }
};

// =====================================================================
// selector 协程
// 持有并 await 一个原始 task，完成后尝试 CAS 成为胜者
// =====================================================================
template<std::size_t Index, typename TaskT>
Task<void> selector(TaskT task, std::shared_ptr<WhenAnyState> state) {
    using R = std::decay_t<decltype(std::declval<TaskT>().get())>;
    try {
        if constexpr (std::is_void_v<R>) {
            co_await std::move(task);
            if (state->try_claim()) {
                state->publish(Index, std::any{});
            }
        } else {
            auto val = co_await std::move(task);
            if (state->try_claim()) {
                state->publish(Index, std::make_any<R>(std::move(val)));
            }
        }
    } catch (...) {
        // 异常也视为完成：把异常存入 any
        if (state->try_claim()) {
            state->publish(
                Index,
                std::make_any<std::exception_ptr>(std::current_exception()));
        }
    }
    // 通知状态回收 selector 帧（全部 selector 到达尾部后统一销毁）
    state->on_selector_done();
    co_return;
}

// =====================================================================
// when_any 的等待器
// 在 await_suspend 中注册 caller，然后原子地处理 "selector 先赢" 的竞态
// =====================================================================
struct WhenAnyAwaiter {
    std::shared_ptr<WhenAnyState> state;

    bool await_ready() const noexcept {
        // 若胜者已发布（result/index 可见），直接走 await_resume 不挂起
        return state->winner_published();
    }

    void await_suspend(std::coroutine_handle<> caller) noexcept {
        // 注册 caller 为等待者
        state->waiter.store(caller.address(), std::memory_order_release);

        // 防止 selector 在 await_ready 与 await_suspend 之间发布：
        // 再次检查，若已发布则尝试自行唤醒
        if (state->winner_published()) {
            void* expected = caller.address();
            if (state->waiter.compare_exchange_strong(
                    expected, nullptr, std::memory_order_acq_rel)) {
                // selector 没机会唤醒我们，自行调度
                flowcoro::CoroutineManager::get_instance().schedule_resume(caller);
            }
            // 否则 selector 正在唤醒我们，无需操作
        }
        // 否则等待 selector 唤醒
    }

    void await_resume() const noexcept {}
};

} // namespace detail

// =====================================================================
// when_any 实现 - 事件驱动版本（替代轮询）
//
// 原实现使用 1ms 轮询 (co_await ClockAwaiter(1ms))，存在两个问题：
//   1) 延迟下限 1ms — 实时性差
//   2) CPU 空转 — 任务密集时浪费 cycles
//
// 修复：为每个 task 创建一个 selector 协程。selector 持有 task
// 并 co_await 它；任何 task 完成即立刻唤醒其 selector，selector 通过
// CAS 决出胜者，胜者立刻 schedule_resume(when_any caller)。延迟接近 0，
// 无轮询，无 CPU 空转。
//
// selector 帧由 WhenAnyState 自回收：全部 selector 到达尾部后统一
// schedule_destroy（旧实现 detach 后永不回收，每次调用泄漏全部帧）。
// =====================================================================
template<typename... Tasks>
Task<std::pair<std::size_t, std::any>> when_any(Tasks&&... tasks) {
    static_assert(sizeof...(Tasks) > 0, "when_any requires at least one task");
    auto state = std::make_shared<detail::WhenAnyState>(sizeof...(Tasks));

    // array 括号初始化保证 selector 按下标左到右启动；旧实现用
    // make_tuple 函数参数求值顺序未定，即时完成的任务胜者任意。
    auto launch = [&]<std::size_t... Is>(std::index_sequence<Is...>) {
        return std::array<Task<void>, sizeof...(Tasks)>{
            detail::selector<Is>(
                std::forward<Tasks>(tasks), state)...
        };
    };
    auto selectors = launch(std::index_sequence_for<Tasks...>{});

    // 登记 selector handle 供自回收；随后 detach 本地 Task，
    // 所有权移交 WhenAnyState（避免本地析构 safe_destroy 跨线程访问）。
    state->register_handles(selectors);
    for (auto& s : selectors) {
        s.detach();
    }

    // 事件等待：若胜者在 await_ready 之前已发布，则不挂起
    co_await detail::WhenAnyAwaiter{state};

    // phase==2 的 acquire 读保证 winner_index/result 已可见
    (void)state->winner_published();
    co_return std::make_pair(state->winner_index, std::move(state->result));
}

// =====================================================================
// 便捷重载：when_any_timeout
// 将超时也建模为一个 task，与原任务做 when_any race。
// 胜者索引 0 -> 原任务完成；胜者索引 1 -> 超时。
// =====================================================================
template<typename TaskType, typename Rep, typename Period>
auto when_any_timeout(TaskType&& task, std::chrono::duration<Rep, Period> timeout) {
    auto timeout_task = [timeout]() -> Task<bool> {
        co_await ClockAwaiter(
            std::chrono::duration_cast<std::chrono::milliseconds>(timeout));
        co_return false; // 超时返回 false
    }();

    return when_any(std::forward<TaskType>(task), std::move(timeout_task));
}

} // namespace flowcoro
