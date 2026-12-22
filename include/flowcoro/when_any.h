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
#include <chrono>
#include "task.h"
#include "awaiter.h"
#include "coroutine_manager.h"

namespace flowcoro {

// =====================================================================
// when_any loser 语义（用户 caixuf 拍板）：协作取消。
// 胜者确定后对 loser 发取消请求，等 loser 退出并回收帧后
// when_any 才返回。不响应取消的 loser 不得静默挂死：宽限期
// （默认 100ms，可调）到后 detach 并计数上报，帧在它最终
// settle 时自动回收，进程 shutdown 时统一认领销毁。
// with_timeout 的 loser 同理（复用本实现）。
// =====================================================================
struct WhenAnyOptions {
    std::chrono::milliseconds loser_grace{100};
};

namespace detail {
// when_any 内部信号：selector 被 loser 唤醒（不逃逸出 selector）。
struct LoserWakeSignal {};
// detached loser 全局计数（宽限期内未退出的 loser 数，累计）。
inline std::atomic<uint64_t>& detached_loser_counter() noexcept {
    static std::atomic<uint64_t> counter{0};
    return counter;
}
} // namespace detail

// 累计被 detach 的不响应取消 loser 数（显式策略的计数上报）。
inline uint64_t when_any_detached_loser_count() noexcept {
    return detail::detached_loser_counter().load(
        std::memory_order_relaxed);
}

// =====================================================================
// when_all：顺序 co_await 全部（多等待者协议下安全）。
// 任一抛异常时其余 Task 随本帧销毁被认领取消，不悬空。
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

struct WhenAnyState {
    // 胜者发布三态：0=未决，1=已认领（写 result/index 中），2=已发布。
    // any 在 try_claim 之前构造好（构造抛异常不进临界区），
    // publish 只做 noexcept move + release 发布，phase 永不卡 1。
    std::atomic<int> phase{0};
    std::size_t winner_index{static_cast<std::size_t>(-1)};
    std::any result;
    WhenAnyOptions options;

    std::mutex mtx;
    // caller 走 FrameWaiter 节点协议（复评 P1-1）：唤醒/取消/销毁
    // 三方 CAS 认领同一节点，谁赢谁处置。旧实现裸存 caller 句柄，
    // caller 取消无人唤醒、销毁后 try_wake 踩死帧（确定性 UAF）。
    FrameWaiterPtr caller_node;
    std::atomic<bool> caller_committed{false};
    // caller 恢复调度只发生一次（取消回调与 await_suspend 尾部
    // 仲裁：谁 CAS 成功谁调度，杜绝双恢复与漏唤醒窗口）。
    std::atomic<bool> caller_resume_scheduled{false};
    void schedule_caller_once(const FrameWaiterPtr& node) noexcept {
        bool expected = false;
        if (caller_resume_scheduled.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel)) {
            CoroutineManager::get_instance().resume_waiter_node(node);
        }
    }
    // 子任务控制块（selector 登记）：caller 取消/销毁时传播取消。
    std::vector<FrameControlPtr> child_controls;
    std::size_t selectors_remaining;
    // selector 等待节点（loser 唤醒用），下标对齐 selector 序号。
    std::vector<FrameWaiterPtr> selector_nodes;

    explicit WhenAnyState(std::size_t selector_count, WhenAnyOptions opts)
        : options(opts),
          selectors_remaining(selector_count),
          selector_nodes(selector_count) {}

    bool winner_published() const noexcept {
        return phase.load(std::memory_order_acquire) == 2;
    }
    bool try_claim() noexcept {
        int expected = 0;
        return phase.compare_exchange_strong(
            expected, 1, std::memory_order_acq_rel);
    }

    // noexcept 发布：value 已构造好，这里只 move。
    void publish(std::size_t index, std::any value) noexcept {
        winner_index = index;
        result = std::move(value);
        phase.store(2, std::memory_order_release);
        // 唤醒全部 loser selector（认领其等待节点）。
        std::vector<FrameWaiterPtr> losers;
        {
            std::lock_guard<std::mutex> lock(mtx);
            for (std::size_t i = 0; i < selector_nodes.size(); ++i) {
                if (i != index && selector_nodes[i]) {
                    losers.push_back(selector_nodes[i]);
                }
            }
        }
        auto& manager = CoroutineManager::get_instance();
        for (auto& node : losers) {
            if (node->claim(FrameOutcome::LoserWake)) {
                manager.resume_waiter_node(node);
            }
        }
        try_wake_caller();
    }

    // selector 挂起前登记等待节点。胜者已发布且本 selector 非
    // 胜者时立即认领节点，selector 不挂起直接走 loser 清理。
    void register_selector_node(std::size_t index,
                                const FrameWaiterPtr& node) {
        bool wake_now = false;
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (index < selector_nodes.size()) {
                selector_nodes[index] = node;
            }
            wake_now = winner_published() && winner_index != index;
        }
        if (wake_now) {
            node->claim(FrameOutcome::LoserWake);
        }
    }

    void register_child(const FrameControlPtr& child) {
        if (!child) return;
        std::lock_guard<std::mutex> lock(mtx);
        child_controls.push_back(child);
    }
    // caller 取消/销毁：传播协作取消给全部子任务（selector 随之
    // settle 自回收；state 由 shared_ptr 保活，不依赖 caller 帧）。
    void cancel_children() noexcept {
        std::vector<FrameControlPtr> children;
        {
            std::lock_guard<std::mutex> lock(mtx);
            children = child_controls;
        }
        for (auto& child : children) {
            child->request_cancel();
        }
    }

    void on_selector_done() {
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (selectors_remaining > 0) --selectors_remaining;
        }
        try_wake_caller();
    }

    // caller 唤醒条件：胜者已发布 且 全部 selector 已退出
    // （loser 已取消回收或宽限期 detach）。认领在锁内，调度在锁外。
    void try_wake_caller() noexcept {
        FrameWaiterPtr node;
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (!caller_node) return;
            if (!winner_published() || selectors_remaining != 0) return;
            node = caller_node;
        }
        // CAS 认领：caller 已取消/销毁时认领失败，绝不调度死帧。
        if (node->claim(FrameOutcome::Settled)) {
            schedule_caller_once(node);
        }
    }
};

// selector 等待子 Task 的等待器：节点同时登记到子帧控制块与
// WhenAnyState，子帧完成 / loser 唤醒 / 子帧销毁三方 CAS 认领。
template<typename TaskT>
struct SelectorAwaiter {
    TaskT& task;
    std::shared_ptr<WhenAnyState> state;
    std::size_t index;
    FrameWaiterPtr node = std::make_shared<FrameWaiter>();
    FramePin pin;
    std::atomic<bool> attached{false};

    SelectorAwaiter(TaskT& t, std::shared_ptr<WhenAnyState> s,
                    std::size_t i)
        : task(t), state(std::move(s)), index(i), pin(task.control()) {}

    ~SelectorAwaiter() {
        if (attached && task.control()) {
            task.control()->detach_waiter(node);
            node->claim(FrameOutcome::Destroyed);
        }
        if (pin.reset()) {
            CoroutineManager::get_instance().wake_reaper();
        }
    }

    bool await_ready() const noexcept {
        auto ctrl = task.control();
        if (!ctrl) return true;
        if (ctrl->is_settled() || ctrl->is_destroy_claimed()) return true;
        // 胜者已定且不是我：不挂起，直接 loser 清理。
        return state->winner_published() && state->winner_index != index;
    }

    bool await_suspend(std::coroutine_handle<> waiting) {
        node->handle = waiting;
        auto ctrl = task.control();
        auto parent = CoroutineManager::get_instance()
                          .lookup_control(waiting);
        FrameTailGuard tail(parent);
        state->register_selector_node(index, node);
        if (node->is_claimed()) {
            return false;  // 已被 loser 唤醒认领
        }
        auto attach = ctrl->attach_waiter(node);
        if (attach != FrameControl::AttachResult::Attached) {
            node->claim(attach == FrameControl::AttachResult::Settled
                            ? FrameOutcome::Settled
                            : FrameOutcome::Destroyed);
            return false;
        }
        attached = true;
        // 登记与 attach 之间胜者可能已发布并扫过节点列表：
        // register 时已查 phase，这里 attach 后复查兜底。
        if (state->winner_published() && state->winner_index != index &&
            node->claim(FrameOutcome::LoserWake)) {
            return false;
        }
        return true;
    }

    void check_outcome() {
        attached = false;
        auto outcome = node->get_outcome();
        if (outcome == FrameOutcome::LoserWake) {
            throw LoserWakeSignal{};
        }
        if (outcome == FrameOutcome::Destroyed) {
            throw TaskCancelledException("when_any child was destroyed");
        }
        // Settled：值由 selector 取。await_ready 短路路径 node
        // 未认领时 outcome 默认 Settled；但胜者已定场景须抛
        // LoserWake 而非把 loser 的值当胜者候选。
        if (!node->is_claimed() && state->winner_published() &&
            state->winner_index != index) {
            throw LoserWakeSignal{};
        }
    }
    void release_pin() {
        if (pin.reset()) {
            CoroutineManager::get_instance().wake_reaper();
        }
    }
};

// loser 宽限等待：等子帧 settle/destroyed，或宽限期到。
struct GraceAwaiter {
    FrameControlPtr child;
    std::chrono::milliseconds grace;
    FrameWaiterPtr node = std::make_shared<FrameWaiter>();
    uint64_t timer_id{0};
    std::atomic<bool> attached{false};

    GraceAwaiter(FrameControlPtr c, std::chrono::milliseconds g)
        : child(std::move(c)), grace(g) {}
    ~GraceAwaiter() {
        if (timer_id) {
            CoroutineManager::get_instance().cancel_timer(timer_id);
        }
        if (attached && child) {
            child->detach_waiter(node);
            node->claim(FrameOutcome::Destroyed);
        }
    }
    bool await_ready() const noexcept {
        return !child || child->is_settled() ||
               child->is_destroy_claimed();
    }
    bool await_suspend(std::coroutine_handle<> waiting) {
        node->handle = waiting;
        auto parent = CoroutineManager::get_instance()
                          .lookup_control(waiting);
        FrameTailGuard tail(parent);
        auto attach = child->attach_waiter(node);
        if (attach != FrameControl::AttachResult::Attached) {
            node->claim(FrameOutcome::Settled);
            return false;
        }
        attached = true;
        auto node_copy = node;
        timer_id = CoroutineManager::get_instance().add_timer_claim(
            std::chrono::steady_clock::now() + grace, waiting,
            [node_copy] { return node_copy->claim(FrameOutcome::TimedOut); });
        if (timer_id == 0) {
            // manager 已 shutdown：不等了，走 detach 策略。
            if (node->claim(FrameOutcome::TimedOut)) {
                return false;
            }
        }
        return true;
    }
    // true = 子帧已退出；false = 宽限期到仍未退出（detach）。
    bool await_resume() noexcept {
        attached = false;
        if (timer_id) {
            CoroutineManager::get_instance().cancel_timer(timer_id);
            timer_id = 0;
        }
        return node->get_outcome() != FrameOutcome::TimedOut;
    }
};

// selector 协程：持有子 Task，胜出发布、落败协作取消子 Task
// 并等其退出（宽限期后 detach+计数）。
template<std::size_t Index, typename TaskT>
Task<void> selector(TaskT task, std::shared_ptr<WhenAnyState> state) {
    using R = std::decay_t<decltype(std::declval<TaskT>().get())>;
    // 子帧 settle 后自回收 selector 帧由 when_any 启动处登记；
    // 这里只管胜负与 loser 清理。co_await 不许出现在 catch
    // handler 里，loser 清理用标志位移到 try 外执行。
    bool is_loser = false;
    state->register_child(task.control());
    try {
        SelectorAwaiter<TaskT> awaiter(task, state, Index);
        // awaiter 必须活过 co_await 表达式：用具名变量 + co_await
        // 其引用包装。直接 co_await awaiter 会拷贝/移动，改用
        // 指针 awaiter 转发。
        struct RefAwaiter {
            SelectorAwaiter<TaskT>* inner;
            bool await_ready() const noexcept {
                return inner->await_ready();
            }
            bool await_suspend(std::coroutine_handle<> h) {
                return inner->await_suspend(h);
            }
            void await_resume() { inner->check_outcome(); }
        };
        co_await RefAwaiter{&awaiter};
        // 子帧已 settle（值/异常在 promise 里，pin 保护读取）。
        std::any value;
        if constexpr (std::is_void_v<R>) {
            task.result_or_throw();
            value = std::any{};
        } else {
            value = std::make_any<R>(task.result_or_throw());
        }
        awaiter.release_pin();
        if (state->try_claim()) {
            state->publish(Index, std::move(value));
        }
        // try_claim 失败 = 已有胜者且子帧已 settle，无需取消。
    } catch (const LoserWakeSignal&) {
        is_loser = true;
    } catch (...) {
        // 子帧异常也视为完成：any 先构造好再认领发布。
        std::any value =
            std::make_any<std::exception_ptr>(std::current_exception());
        if (state->try_claim()) {
            state->publish(Index, std::move(value));
        }
    }
    if (is_loser) {
        // 协作取消 loser：请求取消 -> 等退出（宽限期）-> 回收。
        task.cancel();
        auto child = task.control();
        bool exited = true;
        if (child && !child->is_settled() &&
            !child->is_destroy_claimed()) {
            exited = co_await GraceAwaiter{child, state->options.loser_grace};
        }
        if (!exited) {
            // 不响应取消：detach + 计数，帧在最终 settle 时回收，
            // shutdown 时统一认领。绝不静默挂死 when_any。
            detached_loser_counter().fetch_add(
                1, std::memory_order_relaxed);
            if (child) {
                auto frame = child->frame;
                child->on_settle([frame, child] {
                    CoroutineManager::get_instance()
                        .claim_destroy_control(child);
                    (void)frame;
                });
            }
            task.detach();
        }
        // exited 时子 Task 随本 selector 帧销毁被认领回收。
    }
    state->on_selector_done();
    co_return;
}

struct WhenAnyAwaiter {
    std::shared_ptr<WhenAnyState> state;
    FrameWaiterPtr node = std::make_shared<FrameWaiter>();
    FrameControlPtr parent_control;
    uint64_t parent_cancel_cb{0};
    std::atomic<bool> resumed{false};

    explicit WhenAnyAwaiter(std::shared_ptr<WhenAnyState> s)
        : state(std::move(s)) {}
    WhenAnyAwaiter(const WhenAnyAwaiter&) = delete;
    WhenAnyAwaiter& operator=(const WhenAnyAwaiter&) = delete;

    ~WhenAnyAwaiter() {
        // caller 帧在等待中被销毁：摘除节点（认领防事后唤醒踩
        // 死帧）+ 传播取消给子任务 + 注销取消回调。
        if (parent_control && parent_cancel_cb) {
            parent_control->remove_cancel_callback(parent_cancel_cb);
        }
        if (!resumed && node->claim(FrameOutcome::Destroyed)) {
            state->cancel_children();
        }
    }

    bool await_ready() const noexcept {
        std::lock_guard<std::mutex> lock(state->mtx);
        return state->winner_published() &&
               state->selectors_remaining == 0;
    }
    bool await_suspend(std::coroutine_handle<> caller) {
        node->handle = caller;
        parent_control = CoroutineManager::get_instance()
                             .lookup_control(caller);
        FrameTailGuard tail(parent_control);
        {
            std::lock_guard<std::mutex> lock(state->mtx);
            state->caller_node = node;
            if (state->winner_published() &&
                state->selectors_remaining == 0) {
                node->claim(FrameOutcome::Settled);
                return false;
            }
        }
        if (parent_control && parent_control->is_cancelled()) {
            // 已取消：不挂起，await_resume 抛取消，子任务传播取消。
            if (node->claim(FrameOutcome::Cancelled)) {
                state->cancel_children();
            }
            return false;
        }
        if (parent_control) {
            // 父取消 -> 认领节点唤醒 caller + 传播取消给子任务。
            // 回调只捕获 shared state/node，不解引用本 awaiter。
            auto state_copy = state;
            auto node_copy = node;
            parent_cancel_cb = parent_control->on_cancel(
                [state_copy, node_copy] {
                    if (node_copy->claim(FrameOutcome::Cancelled)) {
                        state_copy->cancel_children();
                        if (state_copy->caller_committed.load(
                                std::memory_order_acquire)) {
                            state_copy->schedule_caller_once(node_copy);
                        }
                        // 未 committed：await_suspend 尾部查到认领
                        // 后返回 false，由 await_resume 抛取消。
                    }
                });
            if (node->is_claimed()) {
                // on_cancel 同步触发（登记窗口内被取消）：不挂起。
                return false;
            }
        }
        state->caller_committed.store(true, std::memory_order_release);
        if (node->is_claimed()) {
            // 取消回调在 committed 窗口内认领但未调度：尾部补调度
            // （schedule_caller_once 与回调仲裁，只调度一次）。
            state->schedule_caller_once(node);
            return true;
        }
        // 登记后条件可能刚满足（selector 在锁外 done）：复查唤醒。
        // 认领成功则已调度恢复，须挂起等那次恢复；认领失败说明
        // 取消回调已认领并（committed 后）调度，同样挂起等恢复。
        state->try_wake_caller();
        return true;
    }
    void await_resume() {
        resumed = true;
        if (parent_control && parent_cancel_cb) {
            parent_control->remove_cancel_callback(parent_cancel_cb);
            parent_cancel_cb = 0;
        }
        auto outcome = node->get_outcome();
        if (outcome == FrameOutcome::Cancelled ||
            outcome == FrameOutcome::Destroyed) {
            throw TaskCancelledException("when_any caller was cancelled");
        }
    }
};

} // namespace detail

template<typename... Tasks>
Task<std::pair<std::size_t, std::any>> when_any_with_options(
        WhenAnyOptions options, Tasks&&... tasks) {
    static_assert(sizeof...(Tasks) > 0, "when_any requires at least one task");
    auto state = std::make_shared<detail::WhenAnyState>(
        sizeof...(Tasks), options);

    auto launch = [&]<std::size_t... Is>(std::index_sequence<Is...>) {
        return std::array<Task<void>, sizeof...(Tasks)>{
            detail::selector<Is>(
                std::forward<Tasks>(tasks), state)...
        };
    };
    auto selectors = launch(std::index_sequence_for<Tasks...>{});

    // selector 帧自回收：settle 后认领销毁（pin/executing 保证
    // 不与 selector 尾部并发）。随后 detach 本地 Task。
    for (auto& s : selectors) {
        if (auto ctrl = s.control()) {
            ctrl->on_settle([ctrl] {
                CoroutineManager::get_instance()
                    .claim_destroy_control(ctrl);
            });
        }
        s.detach();
    }

    co_await detail::WhenAnyAwaiter{state};
    (void)state->winner_published();
    co_return std::make_pair(state->winner_index, std::move(state->result));
}

template<typename... Tasks>
Task<std::pair<std::size_t, std::any>> when_any(Tasks&&... tasks) {
    co_return co_await when_any_with_options(
        WhenAnyOptions{}, std::forward<Tasks>(tasks)...);
}

// when_any_timeout：超时建模为一个 task race。loser（原任务或
// 超时任务）按协作取消语义退出回收。
template<typename TaskType, typename Rep, typename Period>
auto when_any_timeout(TaskType&& task, std::chrono::duration<Rep, Period> timeout) {
    auto timeout_task = [timeout]() -> Task<bool> {
        co_await ClockAwaiter(
            std::chrono::duration_cast<std::chrono::milliseconds>(timeout));
        co_return false;
    }();
    return when_any(std::forward<TaskType>(task), std::move(timeout_task));
}

} // namespace flowcoro
