#pragma once
#include <coroutine>
#include <chrono>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <memory>
#include <atomic>
#include <array>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <functional>
#include <optional>
#include <stdexcept>
#include <utility>
#include "load_balancer.h"
#include "performance_monitor.h"
#include "cancelled_exception.h"
#include "logger.h"

namespace flowcoro {

// TaskCancelledException 定义在 cancelled_exception.h（集成对账后
// 单一真相源，cancellation.h 的 CancellationTokenException 继承它）。

// 调度器 API 前向声明（定义在 src/coroutine_pool.cpp）
bool schedule_coroutine_enhanced(std::coroutine_handle<> handle);
void drive_coroutine_pool();
// 有序 teardown：pool（join worker + 认领队列帧）-> manager
// （停 timer、认领全部已注册帧、drain 销毁队列）。幂等、线程安全。
// 进程退出时由 atexit 自动调用一次（首次创建 pool/manager 时注册）。
void shutdown_flowcoro();
// shutdown 后显式重启（shutdown 本身是终态：之后的 schedule 恒
// 显式失败，绝不静默复活新池）。返回是否处于运行态。
bool restart_coroutine_pool();

namespace detail {

// 首次创建 pool/manager 时注册 atexit 有序 teardown（定义在 pool cpp）。
void ensure_flowcoro_atexit();

// schedule 失败原因分类：调用方据此决定丢弃 / 内联恢复 / 传导异常，
// 不再把 bool 失败吞掉导致等待者永久挂起。
enum class ScheduleResult {
    Scheduled,   // 已入队，worker 将恢复（帧已被 pin，销毁会等它）
    FrameGone,   // 帧已完成 / 已认领销毁：丢弃本次恢复是正确的
    PoolStopped, // 池已 shutdown：等待者须内联恢复或抛取消，不得挂死
    Invalid,     // 空句柄等调用错误
    AllocFailed, // 入队分配失败
    Unregistered,// 未注册帧（非 Task/LazyTask）：无控制块跟踪寿命，
                 // 不解引用句柄（可能已销毁）；等待者唤醒走内联恢复，
                 // 直接 schedule 调用方收到显式失败自行处置
};

// 等待者被唤醒的原因。await_resume 据此决定取值还是抛取消。
enum class FrameOutcome {
    Settled,   // 子帧正常到达 final_suspend（值/异常已发布）
    Destroyed, // 子帧被认领销毁（宿主放弃 / shutdown 认领）
    Cancelled, // 等待者自身被取消（协作取消传播）
    LoserWake, // when_any 胜者已定，本 selector 是 loser
    TimedOut,  // 等待超时（when_any loser 宽限期）
};

// 一个等待者节点：认领权 CAS 保证「谁唤醒等待者」只有一个赢家
// （子帧完成 / 子帧销毁 / 等待者取消 / loser 唤醒 / 超时互斥），
// 杜绝双重 resume。outcome 在认领后、调度恢复前写入，恢复侧经
// 队列同步 / 同线程内联 / 对称转移获得 happens-before。
struct FrameWaiter {
    std::coroutine_handle<> handle{};
    std::atomic<int> claimed{0};
    std::atomic<int> outcome{static_cast<int>(FrameOutcome::Settled)};

    bool claim(FrameOutcome o) noexcept {
        int expected = 0;
        if (!claimed.compare_exchange_strong(
                expected, 1, std::memory_order_acq_rel)) {
            return false;
        }
        outcome.store(static_cast<int>(o), std::memory_order_release);
        return true;
    }
    bool is_claimed() const noexcept {
        return claimed.load(std::memory_order_acquire) != 0;
    }
    FrameOutcome get_outcome() const noexcept {
        return static_cast<FrameOutcome>(
            outcome.load(std::memory_order_acquire));
    }
};
using FrameWaiterPtr = std::shared_ptr<FrameWaiter>;

// =====================================================================
// FrameControl — 每个 Task 帧一份的共享控制块（评审修复波地基）
//
// 统一四件事，旧实现各自为政且互有竞态：
//   1. 销毁权：claim_destroy() 是唯一认领点（宿主 safe_destroy /
//      pool stop / shutdown 认领全部走这里），认领后等待者被通知
//      （Destroyed），不再有人绕过 CAS 直接 handle.destroy()。
//   2. 多等待者：waiters 列表替代单槽 continuation，第二等待者
//      不再被伪造完成。
//   3. 销毁 happens-before：pin 计数（已调度未执行的 resume、
//      awaiter/get 的值读取、final_suspend 尾部）+ executing 标志
//      归零前不真正 destroy，替代 100ms 延迟启发式。
//   4. 协作取消：cancel_requested + 回调（Clock/Bus/Yield/子 Task
//      等待等可中断挂起点注册回调，取消时唤醒并在 await_resume 抛
//      TaskCancelledException）。
//
// 契约边界：在非 pool 线程上「帧正在执行时从另一线程销毁它」仍是
// 调用方错误（与所有协程库一致）；pool 调度的恢复、内联恢复、
// await_suspend 尾部窗口都由 executing/pin 覆盖。
// =====================================================================
struct FrameControl {
    mutable std::mutex mtx;
    mutable std::condition_variable cv;  // get() 等待 settled/destroyed/cancelled

    bool settled{false};          // 已到达 final_suspend（值已发布）
    bool destroy_claimed{false};  // 销毁权已被认领
    int inflight{0};              // pin 计数
    bool executing{false};        // 正在某线程执行（pool worker / 内联 / await_suspend 尾部）
    std::vector<FrameWaiterPtr> waiters;
    std::vector<std::pair<uint64_t, std::function<void()>>> cancel_callbacks;
    std::vector<std::function<void()>> settle_callbacks;
    std::function<void()> destroy_claim_cleanup;  // 如摘除 CancellationToken 回调
    uint64_t next_callback_id{1};

    std::atomic<bool> cancel_requested{false};
    std::atomic<bool> has_error{false};  // promise 异常发布镜像
    std::coroutine_handle<> frame{};

    bool is_settled() const {
        std::lock_guard<std::mutex> lock(mtx);
        return settled;
    }
    bool is_destroy_claimed() const {
        std::lock_guard<std::mutex> lock(mtx);
        return destroy_claimed;
    }
    bool is_cancelled() const noexcept {
        return cancel_requested.load(std::memory_order_acquire);
    }

    enum class AttachResult { Attached, Settled, Destroyed };
    AttachResult attach_waiter(const FrameWaiterPtr& node) {
        std::lock_guard<std::mutex> lock(mtx);
        if (destroy_claimed) return AttachResult::Destroyed;
        if (settled) return AttachResult::Settled;
        waiters.push_back(node);
        return AttachResult::Attached;
    }
    void detach_waiter(const FrameWaiterPtr& node) {
        std::lock_guard<std::mutex> lock(mtx);
        for (auto it = waiters.begin(); it != waiters.end(); ++it) {
            if (it->get() == node.get()) {
                waiters.erase(it);
                return;
            }
        }
    }

    // 到达 final_suspend：标记 settled，认领全部等待者。
    // 返回被认领的等待者（调用方负责调度恢复）与 settle 回调
    // （调用方在锁外执行；含 when_any selector 自回收等）。
    struct SettleResult {
        std::vector<FrameWaiterPtr> claimed_waiters;
        std::vector<std::function<void()>> callbacks;
    };
    SettleResult settle() {
        SettleResult result;
        {
            std::lock_guard<std::mutex> lock(mtx);
            settled = true;
            for (auto& w : waiters) {
                if (w->claim(FrameOutcome::Settled)) {
                    result.claimed_waiters.push_back(w);
                }
            }
            waiters.clear();
            result.callbacks = std::move(settle_callbacks);
            settle_callbacks.clear();
        }
        cv.notify_all();
        return result;
    }

    // 注册 settle 回调；已 settled 则立即（锁外）执行。回调必须
    // noexcept 语义，抛异常会被 containment。
    void on_settle(std::function<void()> cb) {
        bool run_now = false;
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (settled) {
                run_now = true;
            } else {
                settle_callbacks.push_back(std::move(cb));
            }
        }
        if (run_now) {
            try { cb(); } catch (...) {}
        }
    }

    // 认领销毁权。成功返回被通知的等待者列表（调用方调度恢复它们
    // 并 schedule_destroy 本帧）；已被认领返回 nullopt（绝不二次销毁）。
    std::optional<std::vector<FrameWaiterPtr>> claim_destroy() {
        std::vector<FrameWaiterPtr> claimed;
        std::function<void()> cleanup;
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (destroy_claimed) return std::nullopt;
            destroy_claimed = true;
            for (auto& w : waiters) {
                if (w->claim(FrameOutcome::Destroyed)) {
                    claimed.push_back(w);
                }
            }
            waiters.clear();
            cleanup = std::move(destroy_claim_cleanup);
            destroy_claim_cleanup = nullptr;
        }
        cv.notify_all();
        if (cleanup) {
            try { cleanup(); } catch (...) {}
        }
        return claimed;
    }

    // 协作取消请求：置标志 + 触发全部取消回调（锁外、containment）。
    // 返回是否为首次请求。
    bool request_cancel() noexcept {
        if (cancel_requested.exchange(true, std::memory_order_acq_rel)) {
            return false;
        }
        std::vector<std::pair<uint64_t, std::function<void()>>> cbs;
        {
            std::lock_guard<std::mutex> lock(mtx);
            cbs = std::move(cancel_callbacks);
            cancel_callbacks.clear();
        }
        cv.notify_all();
        for (auto& [id, cb] : cbs) {
            (void)id;
            try { cb(); } catch (...) {}
        }
        return true;
    }

    // 注册取消回调；已取消则立即同步执行并返回 0（无需注销）。
    uint64_t on_cancel(std::function<void()> cb) {
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (!cancel_requested.load(std::memory_order_acquire)) {
                uint64_t id = next_callback_id++;
                cancel_callbacks.emplace_back(id, std::move(cb));
                return id;
            }
        }
        try { cb(); } catch (...) {}
        return 0;
    }
    void remove_cancel_callback(uint64_t id) noexcept {
        if (id == 0) return;
        std::lock_guard<std::mutex> lock(mtx);
        for (auto it = cancel_callbacks.begin();
             it != cancel_callbacks.end(); ++it) {
            if (it->first == id) {
                cancel_callbacks.erase(it);
                return;
            }
        }
    }

    // pin：销毁必须等 pin 归零。已认领销毁时 pin 失败。
    bool try_pin() {
        std::lock_guard<std::mutex> lock(mtx);
        if (destroy_claimed) return false;
        ++inflight;
        return true;
    }
    // 无条件 pin（final_suspend 尾部：帧正在完成，销毁认领可能已
    // 发生，但尾部执行完之前仍不得 destroy）。
    void pin_unconditional() {
        std::lock_guard<std::mutex> lock(mtx);
        ++inflight;
    }
    // 返回 true 表示销毁条件已满足（调用方应唤醒 reaper）。
    bool unpin() {
        std::lock_guard<std::mutex> lock(mtx);
        if (inflight > 0) --inflight;
        return destroy_claimed && inflight == 0 && !executing;
    }
    bool destroy_ready() const {
        std::lock_guard<std::mutex> lock(mtx);
        return destroy_claimed && inflight == 0 && !executing;
    }

    // pool worker / 内联恢复执行前认领 executing。已认领销毁或
    // 正在他处执行时返回 false（前者跳过恢复，后者延后重试）。
    enum class ExecuteResult { Claimed, DestroyClaimed, Busy };
    ExecuteResult begin_execute() {
        std::lock_guard<std::mutex> lock(mtx);
        if (destroy_claimed) return ExecuteResult::DestroyClaimed;
        if (executing) return ExecuteResult::Busy;
        executing = true;
        return ExecuteResult::Claimed;
    }
    bool end_execute() {
        std::lock_guard<std::mutex> lock(mtx);
        executing = false;
        return destroy_claimed && inflight == 0;
    }
    // await_suspend 尾部窗口保护：若 executing 未被占则占住，
    // 让并发调度来的 resume 在 worker 处延后而非与尾部并发执行。
    bool try_begin_tail() {
        std::lock_guard<std::mutex> lock(mtx);
        if (executing) return false;
        executing = true;
        return true;
    }
    bool end_tail() { return end_execute(); }
};
using FrameControlPtr = std::shared_ptr<FrameControl>;

// RAII pin（get()/awaiter 值读取期间阻止帧销毁）。
struct FramePin {
    FrameControlPtr control;
    bool pinned{false};
    explicit FramePin(FrameControlPtr c) : control(std::move(c)) {
        if (control) pinned = control->try_pin();
    }
    ~FramePin() { reset(); }
    FramePin(const FramePin&) = delete;
    FramePin& operator=(const FramePin&) = delete;
    FramePin(FramePin&& other) noexcept
        : control(std::move(other.control)), pinned(other.pinned) {
        other.pinned = false;
    }
    bool reset() {
        if (pinned && control) {
            pinned = false;
            return control->unpin();
        }
        pinned = false;
        return false;
    }
    explicit operator bool() const noexcept { return pinned; }
};

// await_suspend 尾部 executing 守卫。
struct FrameTailGuard {
    FrameControlPtr control;
    bool owned{false};
    explicit FrameTailGuard(FrameControlPtr c) : control(std::move(c)) {
        if (control) owned = control->try_begin_tail();
    }
    ~FrameTailGuard() {
        if (owned && control) control->end_tail();
    }
    FrameTailGuard(const FrameTailGuard&) = delete;
    FrameTailGuard& operator=(const FrameTailGuard&) = delete;
};

} // namespace detail

// 定时器条目：携带 timer_id 以支持取消；try_claim 为 awaiter 的
// 一次性恢复认领（取消/销毁先认领时定时器不得再调度恢复）。
struct TimerEntry {
    std::chrono::steady_clock::time_point when;
    uint64_t timer_id;
    std::coroutine_handle<> handle;
    // 返回 true 才调度恢复；空表示无条件（旧 add_timer 路径）。
    std::function<bool()> try_claim;

    bool operator>(const TimerEntry& other) const noexcept {
        return when > other.when;
    }
};

// 协程管理器：timer / ready / 延迟销毁队列 + 帧注册表。
// 单例为故意泄漏（leaked singleton）：静态析构顺序不可控时，
// manager 析构与 pool worker / 帧析构互踩正是退出 segfault 的
// 来源之一。teardown 由 shutdown_flowcoro() / atexit 有序执行，
// 对象本身不析构（LSan 视为 still-reachable，非泄漏）。
class CoroutineManager {
public:
    CoroutineManager() {
        detail::ensure_flowcoro_atexit();
        start_timer_thread();
    }
    CoroutineManager(const CoroutineManager&) = delete;
    CoroutineManager& operator=(const CoroutineManager&) = delete;
    CoroutineManager(CoroutineManager&&) = delete;
    CoroutineManager& operator=(CoroutineManager&&) = delete;

    static CoroutineManager& get_instance() {
        static CoroutineManager* instance = new CoroutineManager();
        return *instance;
    }

    bool is_shutdown() const noexcept {
        return shutdown_.load(std::memory_order_acquire);
    }

    // ---- 帧注册表（地址 -> 控制块，弱引用）----
    // Task::get_return_object 注册，promise 析构注销。pool stop /
    // shutdown 凭注册表对擦除句柄做统一销毁权认领。
    void register_frame(std::coroutine_handle<> handle,
                        const detail::FrameControlPtr& control) {
        if (!handle || !control) return;
        control->frame = handle;
        std::lock_guard<std::mutex> lock(registry_mtx_);
        registry_[handle.address()] = control;
    }
    void unregister_frame(void* address) noexcept {
        std::lock_guard<std::mutex> lock(registry_mtx_);
        registry_.erase(address);
    }
    detail::FrameControlPtr lookup_control(
            std::coroutine_handle<> handle) const {
        if (!handle || !handle.address()) return nullptr;
        std::lock_guard<std::mutex> lock(registry_mtx_);
        auto it = registry_.find(handle.address());
        if (it == registry_.end()) return nullptr;
        return it->second.lock();
    }
    std::size_t registered_frame_count() const {
        std::lock_guard<std::mutex> lock(registry_mtx_);
        return registry_.size();
    }

    // 认领一个帧的销毁权并通知等待者 + 入队销毁。已认领返回 false。
    // 未注册帧（非 Task 协程）没有销毁权机制：不直接 destroy
    // （宿主可能再销毁一次 = UAF），计数并丢弃，返回 false。
    bool claim_destroy_frame(std::coroutine_handle<> handle) {
        auto control = lookup_control(handle);
        if (!control) {
            unregistered_dropped_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return claim_destroy_control(control);
    }
    bool claim_destroy_control(const detail::FrameControlPtr& control) {
        if (!control) return false;
        auto claimed = control->claim_destroy();
        if (!claimed) return false;
        schedule_destroy(control->frame, control);
        for (auto& node : *claimed) {
            resume_waiter_node(node);
        }
        return true;
    }

    // 唤醒一个已被认领的等待者。schedule 失败时按原因处置：
    // FrameGone 丢弃（等待者帧已没了）；PoolStopped 内联恢复
    // （containment，绝不让等待者在 noexcept 路径挂死/terminate）。
    void resume_waiter_node(const detail::FrameWaiterPtr& node) noexcept {
        if (!node || !node->handle) return;
        auto result = schedule_resume_ex(node->handle);
        if (result == detail::ScheduleResult::PoolStopped ||
            result == detail::ScheduleResult::AllocFailed ||
            result == detail::ScheduleResult::Unregistered) {
            resume_inline(node->handle);
        }
    }

    // 内联恢复（pool 已停时的兜底）。帧已认领销毁则跳过；
    // executing 认领失败（正在他处执行）则放弃——那次执行会
    // 推进帧，本次唤醒已由 outcome 表达，不可并发双跑。
    void resume_inline(std::coroutine_handle<> handle) noexcept {
        if (!handle) return;
        auto control = lookup_control(handle);
        if (control) {
            auto exec = control->begin_execute();
            if (exec == detail::FrameControl::ExecuteResult::Busy) {
                // 帧正在他处执行（如 await_suspend 尾部）：入 ready
                // 队列延后恢复，唤醒不丢失（drive/shutdown drain）。
                enqueue_ready(handle);
                return;
            }
            if (exec != detail::FrameControl::ExecuteResult::Claimed) {
                return;
            }
            try { handle.resume(); } catch (...) {}
            if (control->end_execute()) wake_reaper();
        } else {
            // 未注册帧：不解引用 done()（句柄可能已失效）。节点认领
            // 协议保证等待者处于挂起态；直接调用方须保证帧存活。
            try { handle.resume(); } catch (...) {}
        }
    }

    void drive() {
        drive_coroutine_pool();
        process_timer_queue();
        process_ready_queue();
        process_pending_tasks();
    }

    // ---- 定时器 ----
    uint64_t add_timer(std::chrono::steady_clock::time_point when,
                       std::coroutine_handle<> handle) {
        return add_timer_claim(when, handle, nullptr);
    }
    uint64_t add_timer_enhanced(std::chrono::steady_clock::time_point when,
                                std::coroutine_handle<> handle) {
        if (!handle) return 0;
        PerformanceMonitor::get_instance().on_timer_event();
        return add_timer_claim(when, handle, nullptr);
    }
    // 带一次性认领的定时器（ClockAwaiter 用）。manager 已 shutdown
    // 返回 0，调用方据此抛取消而非永久挂起。
    uint64_t add_timer_claim(std::chrono::steady_clock::time_point when,
                             std::coroutine_handle<> handle,
                             std::function<bool()> try_claim) {
        if (!handle || is_shutdown()) return 0;
        uint64_t id;
        {
            std::lock_guard<std::mutex> lock(timer_mutex_);
            if (is_shutdown()) return 0;
            id = timer_id_generator_.fetch_add(1, std::memory_order_relaxed);
            timer_queue_.push(TimerEntry{when, id, handle, std::move(try_claim)});
        }
        timer_thread_cv_.notify_one();
        return id;
    }
    void cancel_timer(uint64_t timer_id) {
        if (timer_id == 0) return;
        std::lock_guard<std::mutex> lock(timer_mutex_);
        cancelled_timers_.insert(timer_id);
        if (cancelled_timers_.size() > timer_queue_.size() + 4096) {
            std::unordered_set<uint64_t> live;
            struct QueueAccess : decltype(timer_queue_) {
                using decltype(timer_queue_)::c;
            };
            for (const auto& e : static_cast<QueueAccess&>(timer_queue_).c) {
                if (cancelled_timers_.count(e.timer_id)) {
                    live.insert(e.timer_id);
                }
            }
            cancelled_timers_.swap(live);
        }
    }

    // ---- 调度恢复 ----
    // 返回 false = 未被调度，调用方必须显式处理（见 ScheduleResult）。
    bool schedule_resume(std::coroutine_handle<> handle) {
        return schedule_resume_ex(handle) ==
               detail::ScheduleResult::Scheduled;
    }
    detail::ScheduleResult schedule_resume_ex(
            std::coroutine_handle<> handle) {
        if (!handle || !handle.address()) {
            return detail::ScheduleResult::Invalid;
        }
        auto control = lookup_control(handle);
        if (!control) {
            // 未注册句柄不得先解引用 done()：帧可能已被销毁认领并
            // 注销（when_any caller 销毁后唤醒即此形态，ASan 实锤
            // UAF）。无控制块即无寿命跟踪，显式返回 Unregistered，
            // 等待者唤醒路径据此内联恢复，直接调用方自行处置。
            return detail::ScheduleResult::Unregistered;
        }
        if (control->is_settled() || control->is_destroy_claimed()) {
            return detail::ScheduleResult::FrameGone;
        }
        PerformanceMonitor::get_instance().on_scheduler_invocation();
        // pin 在 pool 入队点统一做（schedule_coroutine_enhanced），
        // 避免 manager/pool 两处 pin 计数不一致。
        return schedule_coroutine_enhanced_ex(handle);
    }
    // pool cpp 实现的分类版调度（scheduler_api.h 公开 bool 版）。
    static detail::ScheduleResult schedule_coroutine_enhanced_ex(
        std::coroutine_handle<> handle);

    SmartLoadBalancer& get_load_balancer() noexcept {
        return load_balancer_;
    }

    // ---- 延迟销毁 ----
    // 入队 + 立即唤醒 reaper；真正 destroy 的时机由控制块
    // pin/executing 决定（happens-before），不再靠 100ms  cadence。
    void schedule_destroy(std::coroutine_handle<> handle,
                          detail::FrameControlPtr control = nullptr) {
        if (!handle) return;
        if (!control) control = lookup_control(handle);
        {
            std::lock_guard<std::mutex> lock(destroy_mutex_);
            destroy_queue_.push_back({handle, std::move(control)});
        }
        ensure_reaper_started();
        wake_reaper();
    }
    void wake_reaper() noexcept {
        destroy_gen_.fetch_add(1, std::memory_order_acq_rel);
        {
            std::lock_guard<std::mutex> lock(reaper_mutex_);
        }
        reaper_cv_.notify_all();
    }
    bool is_manager_thread() const noexcept {
        // 线程对象读写串行化（TSan 实锤：stop_timer_thread reset
        // 与并发 shutdown 的 is_manager_thread 读竞态）。
        std::lock_guard<std::mutex> lock(thread_mtx_);
        auto self = std::this_thread::get_id();
        return (reaper_thread_.joinable() &&
                reaper_thread_.get_id() == self) ||
               (dedicated_timer_thread_ &&
                dedicated_timer_thread_->get_id() == self);
    }

    // pool stop 时队列帧先寄存在这里，manager shutdown 阶段统一
    // 认领（避免在 worker 线程内联恢复等待者）。
    void defer_frame_claim(std::coroutine_handle<> handle) {
        if (!handle) return;
        std::lock_guard<std::mutex> lock(deferred_claim_mutex_);
        deferred_claims_.push_back(handle);
    }

    // 处理销毁队列：只销毁 destroy_ready 的帧，pin 未归零的留待
    // pin 释放时唤醒 reaper 重扫。返回本次销毁数。
    std::size_t process_pending_tasks() {
        std::size_t destroyed = 0;
        for (int round = 0; round < 1024; ++round) {
            std::vector<DestroyEntry> batch;
            {
                std::lock_guard<std::mutex> lock(destroy_mutex_);
                batch.swap(destroy_queue_);
            }
            if (batch.empty()) break;
            std::vector<DestroyEntry> pending;
            for (auto& entry : batch) {
                if (entry.control && !entry.control->destroy_ready()) {
                    pending.push_back(std::move(entry));
                    continue;
                }
                if (entry.handle && entry.handle.address()) {
                    try { entry.handle.destroy(); } catch (...) {}
                    ++destroyed;
                }
            }
            if (!pending.empty()) {
                std::lock_guard<std::mutex> lock(destroy_mutex_);
                // 新入队条目排在 pending 之后，保持大致 FIFO。
                pending.insert(pending.end(),
                               std::make_move_iterator(destroy_queue_.begin()),
                               std::make_move_iterator(destroy_queue_.end()));
                destroy_queue_ = std::move(pending);
                break;  // 等 pin 释放唤醒，不自旋
            }
        }
        return destroyed;
    }
    std::size_t pending_destroy_count() const {
        std::lock_guard<std::mutex> lock(destroy_mutex_);
        return destroy_queue_.size();
    }
    uint64_t unregistered_dropped_count() const noexcept {
        return unregistered_dropped_.load(std::memory_order_relaxed);
    }

    void process_timer_queue() {
        std::vector<TimerEntry> expired;
        {
            std::lock_guard<std::mutex> lock(timer_mutex_);
            auto now = std::chrono::steady_clock::now();
            while (!timer_queue_.empty() && timer_queue_.top().when <= now) {
                expired.push_back(timer_queue_.top());
                timer_queue_.pop();
            }
            // 过滤已取消
            std::vector<TimerEntry> live;
            for (auto& e : expired) {
                if (cancelled_timers_.erase(e.timer_id) == 0) {
                    live.push_back(std::move(e));
                }
            }
            expired = std::move(live);
        }
        for (auto& e : expired) {
            if (e.try_claim && !e.try_claim()) continue;
            if (e.handle) enqueue_ready(e.handle);
        }
    }

    void process_ready_queue() {
        std::vector<std::coroutine_handle<>> batch;
        {
            std::lock_guard<std::mutex> lock(ready_mutex_);
            while (!ready_queue_.empty()) {
                batch.push_back(ready_queue_.front());
                ready_queue_.pop();
            }
        }
        for (std::size_t idx = 0; idx < batch.size(); ++idx) {
            auto handle = batch[idx];
            if (!handle) continue;
            auto control = lookup_control(handle);
            if (control) {
                auto exec = control->begin_execute();
                if (exec == detail::FrameControl::ExecuteResult::Claimed) {
                    try { handle.resume(); } catch (...) {}
                    control->end_execute();
                }
                if (exec == detail::FrameControl::ExecuteResult::Busy) {
                    // 他处正在执行：放回队尾等下次 drive，不双跑
                    // 也不丢唤醒；pin 保持（enqueue_ready 已 pin）。
                    std::lock_guard<std::mutex> lock(ready_mutex_);
                    for (std::size_t j = idx; j < batch.size(); ++j) {
                        ready_queue_.push(batch[j]);
                    }
                    return;
                }
                // DestroyClaimed 跳过。
                if (control->unpin()) wake_reaper();
            } else {
                // 未注册帧不解引用 done()（见 schedule_resume_ex）。
                try { handle.resume(); } catch (...) {}
            }
        }
    }

    // ---- 有序 shutdown / restart ----
    // 前提：pool 已停（shutdown_flowcoro 保证顺序）。单独调用时
    // timer 帧与全部已注册帧被认领销毁，等待者收到 Destroyed。
    void shutdown() {
        if (is_manager_thread()) {
            // reaper/timer 线程内 shutdown 会自 join / 与自身 drain
            // 互踩：转异步 teardown（与 shutdown_flowcoro worker
            // 守卫同口径），完成状态以 is_shutdown() 为准。
            std::thread([] {
                CoroutineManager::get_instance().shutdown();
            }).detach();
            return;
        }
        std::lock_guard<std::mutex> shutdown_lock(shutdown_mutex_);
        if (shutdown_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        stop_timer_thread();

        // 认领 timer / ready / deferred 帧
        {
            std::vector<TimerEntry> timers;
            {
                std::lock_guard<std::mutex> lock(timer_mutex_);
                while (!timer_queue_.empty()) {
                    timers.push_back(timer_queue_.top());
                    timer_queue_.pop();
                }
                cancelled_timers_.clear();
            }
            for (auto& e : timers) {
                if (e.handle) claim_destroy_frame(e.handle);
            }
        }
        {
            std::vector<std::coroutine_handle<>> ready;
            {
                std::lock_guard<std::mutex> lock(ready_mutex_);
                while (!ready_queue_.empty()) {
                    ready.push_back(ready_queue_.front());
                    ready_queue_.pop();
                }
            }
            for (auto h : ready) {
                auto control = lookup_control(h);
                claim_destroy_frame(h);
                if (control && control->unpin()) wake_reaper();
            }
        }
        {
            std::vector<std::coroutine_handle<>> deferred;
            {
                std::lock_guard<std::mutex> lock(deferred_claim_mutex_);
                deferred.swap(deferred_claims_);
            }
            for (auto h : deferred) claim_destroy_frame(h);
        }

        // 认领全部已注册帧（loser / detached / 宿主未回收的帧都在
        // 注册表里，退出时不留活帧过静态析构）。等待者内联恢复时
        // 可能新建帧，循环到注册表空或轮次上限（残差计数上报）。
        for (int round = 0; round < 100; ++round) {
            std::vector<detail::FrameControlPtr> controls;
            {
                std::lock_guard<std::mutex> lock(registry_mtx_);
                controls.reserve(registry_.size());
                for (auto& [addr, weak] : registry_) {
                    (void)addr;
                    if (auto c = weak.lock()) controls.push_back(c);
                }
            }
            bool claimed_any = false;
            for (auto& c : controls) {
                if (claim_destroy_control(c)) claimed_any = true;
            }
            process_pending_tasks();
            if (!claimed_any && registered_frame_count() == 0) break;
            if (!claimed_any) {
                // 剩余帧销毁权已被认领但 pin 未归零：等 pin 释放。
                if (!wait_destroy_drained(std::chrono::milliseconds(50))) {
                    continue;
                }
                break;
            }
        }

        // drain 销毁队列（pin 持有者如 get()/awaiter 在其他线程时
        // 等其释放；超时残差计数，不崩溃不挂死）。
        if (!wait_destroy_drained(std::chrono::seconds(5))) {
            residual_destroy_pending_.store(
                pending_destroy_count(), std::memory_order_release);
        }

        // 停 reaper（最后 drain 一次）
        {
            std::lock_guard<std::mutex> lock(reaper_mutex_);
            reaper_stop_.store(true, std::memory_order_release);
        }
        reaper_cv_.notify_all();
        {
            std::lock_guard<std::mutex> lock(thread_mtx_);
            if (reaper_thread_.joinable() &&
                reaper_thread_.get_id() != std::this_thread::get_id()) {
                reaper_thread_.join();
            }
        }
        process_pending_tasks();
    }

    bool restart() {
        std::lock_guard<std::mutex> shutdown_lock(shutdown_mutex_);
        if (!shutdown_.load(std::memory_order_acquire)) return true;
        // reaper 线程已 join，重置 once 以便重新 lazy 启动。
        {
            std::lock_guard<std::mutex> lock(thread_mtx_);
            if (reaper_thread_.joinable()) reaper_thread_.detach();
        }
        reaper_stop_.store(false, std::memory_order_release);
        reaper_once_.~once_flag();
        new (&reaper_once_) std::once_flag();
        shutdown_.store(false, std::memory_order_release);
        start_timer_thread();
        return true;
    }

    std::size_t residual_destroy_pending() const noexcept {
        return residual_destroy_pending_.load(std::memory_order_acquire);
    }

    void start_timer_thread() {
        std::lock_guard<std::mutex> lock(thread_mtx_);
        if (dedicated_timer_thread_) return;
        timer_thread_stop_.store(false, std::memory_order_release);
        dedicated_timer_thread_ = std::make_unique<std::thread>(
            [this] { dedicated_timer_thread_func(); });
    }
    void stop_timer_thread() {
        std::unique_ptr<std::thread> timer_thread;
        {
            std::lock_guard<std::mutex> lock(thread_mtx_);
            timer_thread = std::move(dedicated_timer_thread_);
        }
        if (!timer_thread) return;
        {
            std::lock_guard<std::mutex> lock(timer_mutex_);
            timer_thread_stop_.store(true, std::memory_order_release);
        }
        timer_thread_cv_.notify_all();
        if (timer_thread->joinable() &&
            timer_thread->get_id() != std::this_thread::get_id()) {
            timer_thread->join();
        }
    }

private:
    struct DestroyEntry {
        std::coroutine_handle<> handle;
        detail::FrameControlPtr control;
    };

    void enqueue_ready(std::coroutine_handle<> handle) {
        auto control = lookup_control(handle);
        if (control && !control->try_pin()) return;  // 已认领销毁
        std::lock_guard<std::mutex> lock(ready_mutex_);
        ready_queue_.push(handle);
    }

    bool wait_destroy_drained(std::chrono::milliseconds timeout) {
        auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            process_pending_tasks();
            if (pending_destroy_count() == 0) return true;
            std::unique_lock<std::mutex> lock(reaper_mutex_);
            reaper_cv_.wait_for(lock, std::chrono::milliseconds(5));
        }
        process_pending_tasks();
        return pending_destroy_count() == 0;
    }

    void ensure_reaper_started() {
        std::call_once(reaper_once_, [this] {
            std::lock_guard<std::mutex> lock(thread_mtx_);
            reaper_thread_ = std::thread([this] { reaper_loop(); });
        });
    }
    void reaper_loop() {
        while (!reaper_stop_.load(std::memory_order_acquire)) {
            auto gen = destroy_gen_.load(std::memory_order_acquire);
            process_pending_tasks();
            std::unique_lock<std::mutex> lock(reaper_mutex_);
            // 等新销毁入队 / pin 释放唤醒（generation 变化）；
            // pin 未归零的 pending 条目不触发忙旋。
            reaper_cv_.wait(lock, [this, gen] {
                return reaper_stop_.load(std::memory_order_acquire) ||
                       destroy_gen_.load(std::memory_order_acquire) != gen;
            });
        }
        process_pending_tasks();
    }

    void dedicated_timer_thread_func() {
        while (!timer_thread_stop_.load(std::memory_order_acquire)) {
            std::unique_lock<std::mutex> lock(timer_mutex_);
            if (timer_queue_.empty()) {
                timer_thread_cv_.wait(lock, [this] {
                    return timer_thread_stop_.load(
                               std::memory_order_acquire) ||
                           !timer_queue_.empty();
                });
                continue;
            }
            auto now = std::chrono::steady_clock::now();
            auto next_deadline = timer_queue_.top().when;
            if (next_deadline <= now) {
                std::vector<TimerEntry> expired;
                while (!timer_queue_.empty() &&
                       timer_queue_.top().when <= now) {
                    expired.push_back(timer_queue_.top());
                    timer_queue_.pop();
                }
                lock.unlock();
                for (auto& e : expired) {
                    bool cancelled = false;
                    {
                        std::lock_guard<std::mutex> lk(timer_mutex_);
                        cancelled =
                            cancelled_timers_.erase(e.timer_id) > 0;
                    }
                    if (cancelled || !e.handle) continue;
                    if (e.try_claim && !e.try_claim()) continue;
                    auto result = schedule_resume_ex(e.handle);
                    if (result == detail::ScheduleResult::PoolStopped ||
                        result == detail::ScheduleResult::AllocFailed) {
                        // pool 已停但 manager 未 shutdown：入 ready
                        // 队列由 drive()/shutdown drain 处置，不挂死。
                        enqueue_ready(e.handle);
                    }
                    // FrameGone：帧已完成/销毁，丢弃正确。
                }
            } else {
                timer_thread_cv_.wait_until(lock, next_deadline, [this, &next_deadline] {
                    return timer_thread_stop_.load(
                               std::memory_order_acquire) ||
                           timer_queue_.empty() ||
                           timer_queue_.top().when < next_deadline;
                });
            }
        }
    }

    SmartLoadBalancer load_balancer_;

    std::priority_queue<TimerEntry, std::vector<TimerEntry>,
                        std::greater<TimerEntry>> timer_queue_;
    std::mutex timer_mutex_;
    std::unordered_set<uint64_t> cancelled_timers_;
    std::atomic<uint64_t> timer_id_generator_{1};

    std::queue<std::coroutine_handle<>> ready_queue_;
    std::mutex ready_mutex_;

    std::vector<DestroyEntry> destroy_queue_;
    mutable std::mutex destroy_mutex_;

    std::vector<std::coroutine_handle<>> deferred_claims_;
    std::mutex deferred_claim_mutex_;

    mutable std::mutex registry_mtx_;
    std::unordered_map<void*, std::weak_ptr<detail::FrameControl>> registry_;

    mutable std::mutex thread_mtx_;  // reaper/timer 线程对象读写
    std::thread reaper_thread_;
    std::atomic<bool> reaper_stop_{false};
    std::condition_variable reaper_cv_;
    std::mutex reaper_mutex_;
    std::once_flag reaper_once_;
    std::atomic<uint64_t> destroy_gen_{0};

    std::unique_ptr<std::thread> dedicated_timer_thread_;
    std::atomic<bool> timer_thread_stop_{false};
    std::condition_variable timer_thread_cv_;

    std::atomic<bool> shutdown_{false};
    std::mutex shutdown_mutex_;
    std::atomic<uint64_t> unregistered_dropped_{0};
    std::atomic<std::size_t> residual_destroy_pending_{0};
};

namespace detail {

// =====================================================================
// ScheduleTrampoline — 对称转移跳板（每线程一个，可复用）
//
// 解决 await_suspend 内自调度竞态：yield / final_suspend 若直接
// schedule_resume(自己)，pool worker 可能在 await_suspend 尚未
// 返回时就恢复同一帧（双线程并发执行帧 = UB）。
// 改为 await_suspend 返回跳板句柄：运行时先真正挂起调用者、
// 对称转移到跳板，跳板再把调用者调度进 pool（或调度失败时
// 对称转移回调用者，await_resume 抛取消/显式失败）。
// 跳板还负责 final_suspend 尾部 pin 的释放（unpin_after）。
// =====================================================================
struct ScheduleTrampoline {
    struct promise_type {
        ScheduleTrampoline get_return_object() {
            return {std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::terminate(); }
    };
    std::coroutine_handle<promise_type> handle;
};

struct TrampolineState {
    std::coroutine_handle<> pending{};       // 待调度恢复的帧
    FrameControlPtr unpin_after;             // 调度后释放的尾部 pin
    ScheduleResult last_result{ScheduleResult::Scheduled};
    // 结果存回 awaiter 的存储（yield 用）：跳板在挂起线程执行，
    // 恢复可能在 worker 线程，读 thread_local last_result 会读到
    // 别的帧的陈旧结果。awaiter 存储随帧存活，跳板写、恢复读。
    std::atomic<ScheduleResult>* result_out{nullptr};
    ScheduleTrampoline coro{nullptr};

    ~TrampolineState() {
        if (coro.handle) coro.handle.destroy();
    }
};

inline ScheduleTrampoline trampoline_loop(TrampolineState* state) {
    struct TrampolineAwaiter {
        TrampolineState* state;
        bool await_ready() const noexcept { return false; }
        std::coroutine_handle<> await_suspend(
                std::coroutine_handle<>) noexcept {
            auto pending = state->pending;
            state->pending = nullptr;
            auto unpin = std::move(state->unpin_after);
            auto* result_out = state->result_out;
            state->result_out = nullptr;
            state->last_result = ScheduleResult::Scheduled;
            if (pending) {
                state->last_result =
                    CoroutineManager::get_instance().schedule_resume_ex(pending);
            }
            if (result_out) {
                result_out->store(state->last_result,
                                  std::memory_order_release);
            }
            if (unpin && unpin->unpin()) {
                CoroutineManager::get_instance().wake_reaper();
            }
            if (pending &&
                state->last_result != ScheduleResult::Scheduled) {
                // 调度失败：对称转移回调用者，await_resume 据
                // last_result 抛取消/失败，绝不静默挂死。
                // FrameGone 例外：调用者帧已没了，不能恢复。
                if (state->last_result == ScheduleResult::FrameGone) {
                    return std::noop_coroutine();
                }
                return pending;
            }
            return std::noop_coroutine();
        }
        void await_resume() const noexcept {}
    };
    while (true) {
        co_await TrampolineAwaiter{state};
    }
}

inline TrampolineState& trampoline_state() {
    thread_local TrampolineState state;
    if (!state.coro.handle) {
        state.coro = trampoline_loop(&state);
    }
    return state;
}

// 在 await_suspend 中调用：登记待调度帧，返回跳板句柄做对称转移。
inline std::coroutine_handle<> trampoline_schedule(
        std::coroutine_handle<> pending,
        FrameControlPtr unpin_after = nullptr,
        std::atomic<ScheduleResult>* result_out = nullptr) noexcept {
    auto& state = trampoline_state();
    state.pending = pending;
    state.unpin_after = std::move(unpin_after);
    state.result_out = result_out;
    return state.coro.handle;
}
inline ScheduleResult trampoline_last_result() noexcept {
    return trampoline_state().last_result;
}

} // namespace detail
} // namespace flowcoro
