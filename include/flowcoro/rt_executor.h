/**
 * @file rt_executor.h
 * @brief flowcoro::rt — 确定性实时执行模型
 *
 * 设计目标: 单线程亲和、周期执行、销毁只在静止点。内部重投递走 vector 快照
 * (capacity 预留后稳态不再堆分配)。跨线程 post_ready 走 lockfree::Queue
 * (每次入队分配池节点; hazard retire 可能自旋)。纯新增, 不碰 Task<T>/CoroTask。
 *
 * =====================================================================
 * 核心正确性契约(一切皆压在此句之上):
 *
 *   所有 resume 和 destroy 都发生在 run() 的调用线程(executor 线程)上。
 *   事件在别的线程发生时, 只能 post_ready(h) 把 handle 递回来,
 *   绝不 inline h.resume()。
 *
 *   这是 FlowEngine 现在做错(在别的线程 inline resume)、导致 M1 的那一点。
 * =====================================================================
 *
 * 使用约定:
 *   - spawn() 与 run() 必须在同一(宿主)线程调用, 且不并发。
 *   - spawn 空/moved-from RtTask 抛 invalid_argument; request_stop() 后
 *     spawn 抛 logic_error 并计 rejected_spawns() —— 单生命周期, 重启
 *     请新建 executor。被拒任务一帧都不跑。
 *   - post_ready() / request_stop() 可从任意线程调用(无锁队列 / 原子);
 *     两者都会唤醒 run_blocking() 的空闲等待, 关停延迟不等于 idle_sleep_us。
 *   - 控制回路请用宿主周期调 run()(可配合 next_timer_deadline() 决定何时再 tick);
 *     run_blocking() 是便捷模式, 空闲时可能 sleep, 不是硬实时路径。
 *
 * 事件流(双队列 + tick 快照):
 *   - 内部重投递(spawn/yield/final/timer)走 local_ready_(executor 线程私有 vector,
 *     预留后稳态零堆分配)。
 *   - 跨线程事件走 ready_ext_(MPSC 无锁, post_ready)。
 *   run() = 非阻塞 tick。每次调用:
 *     1) process_timers: 到期 timer 的 handle -> local_ready_(绝不在 timer 路径 resume);
 *        若 stop 已请求, 取消全部剩余 timer -> local_ready_。
 *     2) tick 边界快照: tick_batch_.clear() + swap 自 local_ready_ + 抽干 ready_ext_。
 *        处理中新产生的 yield/final 落进"新的" local_ready_(下 tick 才处理) ——
 *        这从根上杜绝 yield 在单 tick 内无限重入(R1 正解)。
 *     3) 遍历 tick_batch_: done 帧 -> destroy(executor 线程), 其余 -> resume。
 *   run() 本身不阻塞、不 notify。本地路径在 vector capacity 预热后无堆分配、
 *   无 syscall; 抽干 ready_ext_ 会走 hazard pointer(retire 阈值上有自旋锁)。
 *
 * 两段式拆除:
 *   request_stop() -> 置标志
 *     -> 下一次 run() 取消 timer(推 local_ready_)
 *     -> task 在周期边界查 stop 后 co_return 到 final_suspend(park, 标 done, 推 local_ready_)
 *     -> 下一次 run() 的 drain 把 done 帧在 executor 线程 destroy
 *     -> active 空 => is_finished()
 *   优雅关停请用 shutdown(); 析构仅为兜底(见 ~RtExecutor 注释)。
 */

#pragma once

#include <coroutine>
#include <atomic>
#include <chrono>
#include <vector>
#include <string>
#include <string_view>
#include <algorithm>
#include <functional>
#include <exception>
#include <stdexcept>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <optional>

#include "flowcoro/cpu_affinity.h"
#include "flowcoro/lockfree.h"
#include "flowcoro/logger.h"
#include "flowcoro/rt_jitter.h"

namespace flowcoro::rt {

class RtExecutor;

// ---------------------------------------------------------------------------
// StopToken: 协作式停止令牌, 在周期边界查, 不抢占。
// 持有指向 executor 内 stop_flag_ 的指针; executor 保证比所有 token 长命。
// ---------------------------------------------------------------------------
class StopToken {
    const std::atomic<bool>* flag_ = nullptr;
public:
    StopToken() = default;
    explicit StopToken(const std::atomic<bool>& f) noexcept : flag_(&f) {}
    bool requested() const noexcept {
        return flag_ && flag_->load(std::memory_order_acquire);
    }
};

// ---------------------------------------------------------------------------
// RtTask: 确定性任务。
//   - 惰性启动 (initial_suspend = suspend_always)
//   - 长生命周期, owner 唯一 (executor)
//   - 协程 co_return void
//   - 析构不直接销毁帧 —— 帧的生命周期归 executor(两段式拆除)
// ---------------------------------------------------------------------------
class [[nodiscard]] RtTask {
public:
    struct promise_type;

    using handle_type = std::coroutine_handle<promise_type>;

    RtTask() = default;
    explicit RtTask(handle_type h) noexcept : handle_(h) {}
    RtTask(RtTask&& o) noexcept : handle_(o.handle_) { o.handle_ = nullptr; }
    RtTask& operator=(RtTask&& o) noexcept {
        if (this != &o) {
            if (handle_) handle_.destroy();
            handle_ = o.handle_;
            o.handle_ = nullptr;
        }
        return *this;
    }
    RtTask(const RtTask&) = delete;
    RtTask& operator=(const RtTask&) = delete;

    // 若未被 spawn 接管, 销毁帧避免泄漏; spawn 接管后 handle_ 已被 release() 置空。
    ~RtTask() {
        if (handle_) {
            handle_.destroy();
            handle_ = nullptr;
        }
    }

    // 转移所有权: 取出 handle 并置空, 使析构成为 no-op。供 executor::spawn 使用。
    [[nodiscard]] handle_type release() noexcept {
        auto h = handle_;
        handle_ = nullptr;
        return h;
    }

    handle_type handle() const noexcept { return handle_; }

private:
    handle_type handle_ = nullptr;
};

// ---------------------------------------------------------------------------
// RtTask::promise_type
//   - initial_suspend = suspend_always (惰性)
//   - final_suspend    = park (标 done, 推 ready; 绝不被 resume, 由 run() destroy)
//   - unhandled_exception = 记日志 + 标 dead, executor 继续(确定性优先)
//
// done_ / dead_ / prev_ / next_ 仅在 executor 线程访问:
//   final_awaiter::await_suspend 在 executor 线程(resume 栈)中执行, 设置 done_ 并
//   通过 post_local 把 handle 递回 local_ready_。run() 的 drain 读 done_ 决定 resume
//   还是 destroy。同一线程, 故这里用普通 bool 而非 atomic。
// ---------------------------------------------------------------------------
struct RtTask::promise_type {
    RtExecutor* executor_ = nullptr;
    std::string name_;
    bool done_ = false;          // 已到达 final_suspend(park)
    bool dead_ = false;         // 抛过未捕获异常
    promise_type* prev_ = nullptr;  // 侵入式任务链表(仅 executor 线程)
    promise_type* next_ = nullptr;

    RtTask get_return_object() {
        return RtTask{std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }

    struct final_awaiter {
        bool await_ready() noexcept { return false; }  // 永远 park
        // out-of-line 定义: 需要 RtExecutor 完整(调用 post_ready)
        void await_suspend(std::coroutine_handle<promise_type> h) noexcept;
        void await_resume() noexcept {}
    };
    final_awaiter final_suspend() noexcept { return {}; }

    void return_void() noexcept {}

    void unhandled_exception() noexcept {
        dead_ = true;
        try {
            if (auto ep = std::current_exception()) std::rethrow_exception(ep);
        } catch (const std::exception& e) {
            LOG_ERROR("RtTask '%s' unhandled exception: %s",
                      name_.c_str(), e.what());
        } catch (...) {
            LOG_ERROR("RtTask '%s' unhandled exception (unknown)",
                      name_.c_str());
        }
    }

    // awaitable 入口: 取出所属 executor(供 sleep_for / yield / stop_requested)。
    RtExecutor* rt_executor() const noexcept { return executor_; }

    friend class RtExecutor;
};

namespace detail {
// Windows 默认定时器分辨率 15.6ms: 宿主 sleep_until / CV wait_until
// 全部被钉在 15.6ms 格上, 10ms 周期 p50 直接 15.6ms+ (MinGW CI 实锤
// execution_rate median 闸假红, 真实用户同病)。executor 存活期把
// 分辨率提到 1ms (timeBeginPeriod), 析构还原。动态加载 winmm 避免
// 给所有使用者加链接依赖; 加载失败静默降级为系统默认分辨率。
struct WinTimerResolution {
#if defined(_WIN32)
    using Fn = unsigned int (__stdcall*)(unsigned int);
    Fn begin_ = nullptr;
    Fn end_ = nullptr;
    bool active_ = false;
    WinTimerResolution() noexcept {
        // 避免在头文件里拖入 windows.h: 手工声明所需两个 API。
        extern "C" __declspec(dllimport) void* __stdcall LoadLibraryA(const char*);
        extern "C" __declspec(dllimport) void* __stdcall GetProcAddress(void*, const char*);
        if (void* lib = LoadLibraryA("winmm.dll")) {
            begin_ = reinterpret_cast<Fn>(GetProcAddress(lib, "timeBeginPeriod"));
            end_ = reinterpret_cast<Fn>(GetProcAddress(lib, "timeEndPeriod"));
            if (begin_ && end_ && begin_(1) == 0) active_ = true;
        }
    }
    ~WinTimerResolution() {
        if (active_) end_(1);
    }
#else
    WinTimerResolution() = default;
#endif
    WinTimerResolution(const WinTimerResolution&) = delete;
    WinTimerResolution& operator=(const WinTimerResolution&) = delete;
};
}  // namespace detail

// ---------------------------------------------------------------------------
// RtExecutor: 单线程确定性执行器。
// ---------------------------------------------------------------------------
class RtExecutor {
public:
    struct Config {
        // CPU 亲和性: 第一次 run() / run_blocking() 时绑到该逻辑 CPU(Linux)。
        // -1 不绑定。只作用于调用 run 的那条线程; 不会给外部 post_ready 线程绑核。
        int pin_cpu = -1;
        // run_blocking 在「无 local_ready / 无到期 timer / ready_ext 近似为空」时
        // 最多睡这么久; 若更早的 timer 存在则睡到该 deadline。
        // 0 = 忙等(不 sleep, 贴近「run() 稳态无 syscall」, 占满一核)。
        // 默认 1000us: 便捷/CI 友好, 不是硬实时。
        uint64_t idle_sleep_us = 1000;
        // timer_stats().late 的计数门槛: 触发迟到 >= 此值才算 late。
        // 默认 1000us。旧口径 late = (lateness > 0), 而 process_timers
        // 永远在 deadline 之后跑, late 恒等于 fired, 零信息量(评审抓)。
        // 精确迟到量看 TimerStats::max/total_lateness, 不受此门槛影响。
        uint64_t timer_late_threshold_us = 1000;
    };

    using Handle = std::coroutine_handle<>;

private:
    struct TimerEntry {
        std::chrono::steady_clock::time_point deadline;
        Handle handle;
    };

    // 跨线程 ready 队列: MPSC 无锁。仅接收跨线程 post_ready。
    // 内部重投递(spawn/yield/final/timer)走 local_ready_(见下),避免热路径分配
    // 且让 yield 等推迟到下一个 tick(见 run())。
    lockfree::Queue<Handle> ready_ext_;

    // executor 线程私有: 内部重投递(spawn/yield/final/timer)。非线程安全。
    std::vector<Handle> local_ready_;

    // 每 tick 复用的处理快照: run() 入口 swap 自 local_ready_ + 抽干 ready_ext_。
    // swap 保留 capacity,稳态零重分配。
    std::vector<Handle> tick_batch_;

    // 定时器最小堆: 仅 executor 线程访问(sleep_for 的 await_suspend 在 run() 的
    // resume 栈上跑)。无需锁。
    std::vector<TimerEntry> timers_;

    // 侵入式活跃任务链表(仅 executor 线程): 析构时回收仍在 parked 的帧。
    RtTask::promise_type* task_list_head_ = nullptr;

    std::atomic<bool> stop_flag_{false};
    std::atomic<size_t> active_count_{0};
    // run_blocking 空闲等待的唤醒通道: request_stop/post_ready 通知,
    // 使关停与外部投递延迟不再被 idle_sleep_us 钉住(复评实测 3010ms)。
    // 只在空闲等待路径用, run() 热路径不碰。
    std::mutex wake_mu_;
    std::condition_variable wake_cv_;
    uint64_t rejected_spawns_ = 0;  // 仅 spawn 线程写/读

    // timer 触发迟到统计(仅 executor 线程写, 同线程读): process_timers
    // 把到期 timer 推 ready 时, now - deadline 就是宿主 tick 节奏造成的
    // 迟到下限。deadline miss 不许静默 —— 这里显式计数, 宿主可定期读。
    uint64_t timer_fired_ = 0;
    uint64_t timer_late_ = 0;        // lateness >= Config::timer_late_threshold_us 的触发数
    uint64_t timer_cancelled_ = 0;   // stop 时被取消(未触发)的 timer 数
    std::chrono::nanoseconds timer_max_lateness_{0};
    std::chrono::nanoseconds timer_total_lateness_{0};
    Config config_;
    detail::WinTimerResolution win_timer_resolution_;
    bool affinity_applied_ = false;
    bool affinity_ok_ = false;

    void reserve_hot_paths() {
        local_ready_.reserve(64);
        tick_batch_.reserve(64);
        timers_.reserve(32);
    }

    // 定时器堆比较: 最小堆(parent <= children), std::greater<TimerEntry> 用 operator>。
    static bool timer_less(const TimerEntry& a, const TimerEntry& b) noexcept {
        return a.deadline > b.deadline;
    }

public:
    explicit RtExecutor() : config_() { reserve_hot_paths(); }
    explicit RtExecutor(Config cfg) : config_(cfg) { reserve_hot_paths(); }
    ~RtExecutor();

    RtExecutor(const RtExecutor&) = delete;
    RtExecutor& operator=(const RtExecutor&) = delete;

    // 注册任务。帧 park 着, executor 接管所有权。必须与 run() 同线程、不并发。
    // 空/moved-from task 抛 std::invalid_argument; request_stop() 后抛
    // std::logic_error(单生命周期)。两种拒绝都计 rejected_spawns(),
    // 被拒帧由入参 RtTask 析构回收, 一帧都不跑。
    void spawn(RtTask task, std::string_view name);

    // 被拒绝的 spawn 总数(空 handle + stop 后)。仅 spawn 线程读。
    uint64_t rejected_spawns() const noexcept { return rejected_spawns_; }

    // 非阻塞 tick: 处理到期/取消 timer + 抽干 ready(resume 或 destroy)。
    // 控制回路宿主应周期调用; 第一次调用会按 Config.pin_cpu 绑核(若 >= 0)。
    void run();

    // 阻塞便捷模式: loop run() 直到 is_finished()。
    // 仅在确认无本地待处理、无到期 timer、ready_ext 近似为空时才 sleep
    // (睡到 next timer 与 idle_sleep_us 的较早者)。有 pending yield/final 时不睡。
    // 不是硬实时路径; 需要确定节拍请自己调 run() + next_timer_deadline()。
    void run_blocking();

    // 把当前线程绑到 Config.pin_cpu。run()/run_blocking() 首次进入时会调一次。
    // pin_cpu < 0 或非 Linux / 失败时返回 false。可在进入周期循环前显式调用。
    bool apply_affinity();

    // 最近的 timer deadline。无 timer 返回 nullopt。仅 executor 线程。
    // FlowEngine 宿主可用它决定 sleep_until / timerfd, 而不是盲睡。
    std::optional<std::chrono::steady_clock::time_point>
    next_timer_deadline() const noexcept {
        if (timers_.empty()) return std::nullopt;
        return timers_.front().deadline;
    }

    // local_ready_ 非空(本线程已排队的 yield/final/timer/spawn)。仅 executor 线程。
    bool has_local_work() const noexcept { return !local_ready_.empty(); }

    // 宿主 tick 循环的等待提示: 距下一个 timer deadline 还能睡多久,
    // 上限 max_sleep(给跨线程 post_ready 留响应窗口, 如 Kun node_pump 的
    // 200us)。有本地活 / 外部队列非空 / timer 已到期 / stop 已请求 /
    // 全部任务已结束时返回 0(立刻再 tick 收尾, 关停不被 max_sleep 拖住)。
    // max_sleep <= 0 返回 0。
    //
    // 契约说清(评审抓的话术问题): 本 API 没有唤醒机制(与 run_blocking
    // 不同, 后者的空闲等待可被 request_stop/post_ready 立刻唤醒)。
    // post_ready / request_stop 都不会唤醒一个正按 hint 睡眠的宿主线程 —— 本质仍是
    // 轮询, max_sleep 就是外部事件与关停的最坏响应延迟上限。它的收益
    // 只有一条: timer 驱动的周期任务不再被固定轮询间隔钉住分辨率
    // (睡到 deadline 而非睡满一格再发现已迟到)。Kun 迁移时别把它
    // 当事件驱动; 要真唤醒得宿主自己上 eventfd/condition_variable,
    // 那不在本库的确定性模型内。
    // 仅 executor 线程。
    std::chrono::microseconds idle_wait_hint(
            std::chrono::microseconds max_sleep) const noexcept {
        if (max_sleep.count() <= 0) return std::chrono::microseconds{0};
        if (stop_flag_.load(std::memory_order_acquire) || is_finished()) {
            return std::chrono::microseconds{0};
        }
        if (!local_ready_.empty() || !ready_ext_.empty()) {
            return std::chrono::microseconds{0};
        }
        if (timers_.empty()) return max_sleep;
        const auto now = std::chrono::steady_clock::now();
        if (timers_.front().deadline <= now) return std::chrono::microseconds{0};
        const auto until = std::chrono::duration_cast<std::chrono::microseconds>(
            timers_.front().deadline - now);
        return until < max_sleep ? until : max_sleep;
    }

    // timer 触发迟到统计快照。仅 executor 线程读(与 process_timers 同线程)。
    struct TimerStats {
        uint64_t fired = 0;       // deadline 到期且 stop 未请求时触发的总数
        uint64_t late = 0;        // 其中 lateness >= Config::timer_late_threshold_us
        uint64_t cancelled = 0;   // stop 时被唤醒的数量(含已到期但 stop 先到:
                                  // 那一拍会被任务的 stop 检查吞掉, 不计 fired)
        std::chrono::nanoseconds max_lateness{0};
        std::chrono::nanoseconds total_lateness{0};
    };
    TimerStats timer_stats() const noexcept {
        return TimerStats{timer_fired_, timer_late_, timer_cancelled_,
                          timer_max_lateness_, timer_total_lateness_};
    }

    // 任意线程可调; 置停止标志。下一次 run() 会排空 timer(推 local_ready_),
    // task 在周期边界查 stop 后 co_return, run() 在 executor 线程 destroy done 帧。
    void request_stop() noexcept {
        stop_flag_.store(true, std::memory_order_release);
        // 唤醒 run_blocking 空闲等待: 关停延迟不再等于 idle_sleep_us。
        // 先短暂持锁再 notify, 与 idle_wait 的谓词检查配对防丢唤醒。
        { std::lock_guard<std::mutex> lk(wake_mu_); }
        wake_cv_.notify_all();
    }

    // 优雅关停(R3 正解)。必须在 executor 线程调, 且所有会 post_ready 的外部生产者
    // 已 join。request_stop -> 反复 run() 直到所有帧 co_return 并在 executor 线程被
    // 销毁(quiesce)。若存在仍等外部 post_ready 的 parked 帧且生产者未 join,会无限
    // 循环 —— 这是调用方违反前置条件的责任。
    void shutdown() {
        request_stop();
        while (!is_finished()) run();
    }

    StopToken stop_token() const noexcept {
        return StopToken{stop_flag_};
    }

    bool stop_requested() const noexcept {
        return stop_flag_.load(std::memory_order_acquire);
    }

    // 跨线程事件唯一合法出口: 把 handle 压入 ready_ext_。
    // 不 notify、不 inline resume。会 pool_malloc 一个队列节点, 不是零分配路径。
    // 契约: 每个 parked 帧只能有唯一恢复源;禁止对同一 handle 重复/陈旧 post_ready,
    // 否则该帧被 destroy 后二次出队 = UAF。resume 仍只在后续 run() 的 executor 线程。
    void post_ready(Handle h) noexcept {
        ready_ext_.enqueue(h);
        // 与 request_stop 同口径唤醒 run_blocking 空闲等待(stop/post
        // 投递一致); 入队在前、持锁通知在后, 防丢唤醒(见 idle_wait)。
        { std::lock_guard<std::mutex> lk(wake_mu_); }
        wake_cv_.notify_all();
    }

    // executor 线程内部重投递(yield/final_suspend/timer/spawn)。非线程安全,
    // 只能在 run() 调用线程用。走 vector,稳态零分配。落入的 handle 在下一个 tick
    // 才被处理(见 run() 的 tick 快照),从根上杜绝 yield 在单 tick 内无限重入。
    void post_local(Handle h) { local_ready_.push_back(h); }

    // 所有已 spawn 的帧都已 destroy(quiesced)。宿主据此停止 tick。
    // 周期任务在 request_stop 后才会 co_return 到 active==0; 一次性任务自然到达。
    bool is_finished() const noexcept {
        return active_count_.load(std::memory_order_acquire) == 0;
    }

private:
    // 仅 executor 线程: 注册定时器(sleep_for / sleep_until 的 await_suspend 调用)。
    void register_timer(std::chrono::steady_clock::time_point deadline, Handle h) {
        timers_.push_back(TimerEntry{deadline, h});
        std::push_heap(timers_.begin(), timers_.end(), timer_less);
    }

    // 仅 executor 线程: 处理到期 timer + stop 时取消全部 timer。
    void process_timers() {
        // stop 先判: stop 已请求时全部 timer(含已到期的)按 cancelled 唤醒。
        // 旧顺序先 fired 后 cancel, 到期 timer 计了 fired 但那一拍被任务的
        // stop 检查吞掉 —— 统计说跑了, 实际没跑(评审抓)。
        if (stop_flag_.load(std::memory_order_acquire)) {
            timer_cancelled_ += timers_.size();
            for (auto& e : timers_) post_local(e.handle);
            timers_.clear();
            return;
        }
        auto now = std::chrono::steady_clock::now();
        const auto late_threshold = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::microseconds(config_.timer_late_threshold_us));
        while (!timers_.empty() && timers_.front().deadline <= now) {
            std::pop_heap(timers_.begin(), timers_.end(), timer_less);
            Handle h = timers_.back().handle;
            const auto lateness = std::chrono::duration_cast<std::chrono::nanoseconds>(
                now - timers_.back().deadline);
            timers_.pop_back();
            ++timer_fired_;
            if (lateness >= late_threshold) ++timer_late_;
            timer_total_lateness_ += lateness;
            if (lateness > timer_max_lateness_) timer_max_lateness_ = lateness;
            post_local(h);  // 绝不在 timer 路径 resume; 走 local_ready_, 本 tick 处理
        }
    }

    // 任务链表(仅 executor 线程)
    void task_list_push(RtTask::promise_type& p) noexcept {
        p.prev_ = nullptr;
        p.next_ = task_list_head_;
        if (task_list_head_) task_list_head_->prev_ = &p;
        task_list_head_ = &p;
    }
    void task_list_unlink(RtTask::promise_type& p) noexcept {
        if (p.prev_) p.prev_->next_ = p.next_;
        else task_list_head_ = p.next_;
        if (p.next_) p.next_->prev_ = p.prev_;
        p.prev_ = p.next_ = nullptr;
    }
    void destroy_all_tasks() noexcept {
        auto* p = task_list_head_;
        task_list_head_ = nullptr;
        while (p) {
            auto* next = p->next_;  // 必须在 destroy 之前读 next
            std::coroutine_handle<RtTask::promise_type>::from_promise(*p).destroy();
            p = next;
        }
    }

    friend struct RtTask::promise_type::final_awaiter;
    friend struct sleep_awaiter;  // sleep_for / sleep_until 的 await_suspend 调 register_timer
    friend struct periodic_awaiter;  // periodic_tick 的 await_suspend 调 register_timer
    void idle_wait();
};

// ---------------------------------------------------------------------------
// out-of-line: final_awaiter::await_suspend (需 RtExecutor 完整)
//   标 done -> 通过 post_local 把自身递回 local_ready_(下 tick)。
//   run() 的 drain 在 executor 线程读到 done_ 后 destroy(绝不 resume)。
// ---------------------------------------------------------------------------
inline void RtTask::promise_type::final_awaiter::await_suspend(
        std::coroutine_handle<promise_type> h) noexcept {
    h.promise().done_ = true;
    // final_suspend 在 run() 的 resume 栈 = executor 线程,走 local_ready_(下 tick destroy)。
    h.promise().executor_->post_local(h);
}

// ---------------------------------------------------------------------------
// 析构: 前置条件 —— 所有会 post_ready 的外部生产者必须已 join。
// 正常关停请先调 shutdown(); 本析构的 destroy_all_tasks() 仅为未 shutdown 时的
// 兜底回收(强制销毁仍在链表中的 parked 帧, 非正常路径)。
// ---------------------------------------------------------------------------
inline RtExecutor::~RtExecutor() {
    stop_flag_.store(true, std::memory_order_release);
    destroy_all_tasks();  // 兜底: 销毁所有仍在链表中的 parked 帧(executor 线程语义)
}

// ---------------------------------------------------------------------------
// spawn
// ---------------------------------------------------------------------------
inline void RtExecutor::spawn(RtTask task, std::string_view name) {
    if (!task.handle()) {
        ++rejected_spawns_;
        throw std::invalid_argument(
            "RtExecutor::spawn: empty/moved-from RtTask "
            "(refusing to dereference a null coroutine handle)");
    }
    if (stop_flag_.load(std::memory_order_acquire)) {
        ++rejected_spawns_;
        throw std::logic_error(
            "RtExecutor::spawn after request_stop()/shutdown(): executor "
            "is single-lifecycle, create a new RtExecutor to restart");
    }
    auto h = task.release();  // 接管所有权
    auto& p = h.promise();
    p.executor_ = this;
    p.name_ = std::string(name);
    active_count_.fetch_add(1, std::memory_order_release);
    task_list_push(p);
    post_local(h);  // spawn 与 run 同线程(已文档化), 走 local_ready_
}

// ---------------------------------------------------------------------------
// run: 非阻塞 tick。tick 边界快照 = R1 的正解(杜绝 yield 在单 tick 内无限重入)。
//   1) process_timers: 到期 timer -> local_ready_(本 tick 处理)。
//   2) tick_batch_.clear() + swap 自 local_ready_: 处理中新产生的 yield/final
//      落进"新的" local_ready_(下 tick 才处理),从根上让 yield 推迟到下一 tick。
//   3) 抽干 ready_ext_ 进 tick_batch_: 外部快照, 此刻已排队的才本 tick 处理。
//   4) 遍历 tick_batch_: done -> destroy(executor 线程), 否则 resume。
//      resume 期间的 yield/final -> local_ready_(下 tick);
//      外部 post -> ready_ext_(下 tick)。
// ---------------------------------------------------------------------------
inline void RtExecutor::run() {
    (void)apply_affinity();
    process_timers();
    tick_batch_.clear();
    local_ready_.swap(tick_batch_);  // swap 后 local_ready_ 为空, tick_batch_ 持本 tick 内部重投递
    Handle h;
    while (ready_ext_.dequeue(h)) tick_batch_.push_back(h);  // 外部快照
    for (Handle x : tick_batch_) {
        auto hp = std::coroutine_handle<RtTask::promise_type>::from_address(x.address());
        if (hp.promise().done_) {
            task_list_unlink(hp.promise());
            hp.destroy();
            active_count_.fetch_sub(1, std::memory_order_release);
        } else {
            hp.resume();
        }
    }
}

// ---------------------------------------------------------------------------
// apply_affinity / idle_wait / run_blocking
// ---------------------------------------------------------------------------
inline bool RtExecutor::apply_affinity() {
    if (affinity_applied_) return affinity_ok_;
    affinity_applied_ = true;
    if (config_.pin_cpu < 0) {
        affinity_ok_ = false;
        return false;
    }
    affinity_ok_ = pin_current_thread_to_cpu(config_.pin_cpu);
    return affinity_ok_;
}

inline void RtExecutor::idle_wait() {
    // stop 已请求: 立刻再 tick 收尾, 不被 idle_sleep_us 拖住关停。
    if (stop_flag_.load(std::memory_order_acquire)) return;
    // 还有本线程排队的 yield/final/timer/spawn: 立刻再 tick, 不 sleep。
    if (!local_ready_.empty()) return;
    // 跨线程队列近似非空: 立刻再 tick。empty() 不解引用节点, executor 线程可读。
    if (!ready_ext_.empty()) return;
    if (config_.idle_sleep_us == 0) return;  // 忙等

    const auto now = std::chrono::steady_clock::now();
    auto wake = now + std::chrono::microseconds(config_.idle_sleep_us);
    if (!timers_.empty()) {
        const auto dl = timers_.front().deadline;
        if (dl <= now) return;  // 已到期, 下一圈 process_timers
        if (dl < wake) wake = dl;
    }
    // 条件变量等待而非 sleep_until: request_stop/post_ready 立刻唤醒,
    // idle_sleep_us 只是上限。谓词在锁内检查、通知方入队/置标志后
    // 短暂持锁再 notify, 两边配对防丢唤醒。
    std::unique_lock<std::mutex> lk(wake_mu_);
    wake_cv_.wait_until(lk, wake, [this] {
        return stop_flag_.load(std::memory_order_acquire) ||
               !local_ready_.empty() || !ready_ext_.empty();
    });
}

inline void RtExecutor::run_blocking() {
    (void)apply_affinity();
    while (!is_finished()) {
        run();
        if (!is_finished()) idle_wait();
    }
}

// ===========================================================================
// awaitable: 仅可在 RtTask 协程内 co_await(依赖 promise_type::rt_executor)
// ===========================================================================

// co_await rt::sleep_for(d): 注册定时器并挂起; 到期由 run() 推 ready 后在
// executor 线程 resume。绝不在 timer 路径 resume。
// co_await rt::sleep_until(tp): 绝对 deadline 一次性等待。
// 警告: 不要手写 sleep_until(origin + period*i) 循环当周期网格用 ——
// stall 后所有过期 deadline 的 await_ready 立刻为真, 任务会无界 burst
// 补跑每一拍过期网格(无计数、无上限, 饿死同 executor 其他任务)。
// 周期回路请用 periodic_tick(PeriodicSchedule): miss 策略有界且显式计数。
struct sleep_awaiter {
    std::chrono::steady_clock::time_point deadline;
    bool await_ready() noexcept {
        return deadline <= std::chrono::steady_clock::now();
    }
    template<typename Promise>
    void await_suspend(std::coroutine_handle<Promise> h) noexcept {
        h.promise().rt_executor()->register_timer(deadline, h);
    }
    void await_resume() noexcept {}
};

template<typename Rep, typename Period>
sleep_awaiter sleep_for(std::chrono::duration<Rep, Period> d) {
    return sleep_awaiter{std::chrono::steady_clock::now() +
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(d)};
}

inline sleep_awaiter sleep_until(std::chrono::steady_clock::time_point deadline) noexcept {
    return sleep_awaiter{deadline};
}

// co_await rt::yield(): 把自身推回 local_ready_, 让出到下一个 tick 再恢复。
// 走 post_local(非 ready_ext_), 故 yield 在单 tick 内不会重入 —— 周期执行体该有的行为。
struct yield_awaiter {
    bool await_ready() noexcept { return false; }
    template<typename Promise>
    void await_suspend(std::coroutine_handle<Promise> h) noexcept {
        h.promise().rt_executor()->post_local(h);
    }
    void await_resume() noexcept {}
};
inline yield_awaiter yield() noexcept { return {}; }

// co_await rt::stop_requested(): 同步查询停止标志(不挂起)。
// task 在周期边界查此返回值后 co_return, 实现协作式取消。
struct stop_check_awaiter {
    bool result_ = false;
    bool await_ready() noexcept { return false; }
    template<typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> h) noexcept {
        result_ = h.promise().rt_executor()->stop_requested();
        return false;  // 不挂起, 立即同步恢复
    }
    bool await_resume() noexcept { return result_; }
};
inline stop_check_awaiter stop_requested() noexcept { return {}; }

// ===========================================================================
// PeriodicSchedule: 绝对网格周期 + deadline miss 显式策略
//
// 漂移校正的根: deadline 永远是 origin + period * index(绝对网格),
// 不像 sleep_for(period) 那样把每拍工作时间与迟到累积进下一拍。
// Kun 节点现在手写「自适应 sleep = period - 本帧工作时间」防漂移,
// 且错过 deadline 时无计数、无策略 —— 本类把这两件事收进库里。
//
// miss 定义: advance(now) 时 lateness = now - deadline >= miss_threshold
// (默认 = period, 即至少整整错过一拍)。策略:
//   Skip    跳过: 只执行一拍(代表最新到期网格点), 中间网格点计入 skipped。
//           控制环默认 —— 旧帧补跑只会拿过期数据算过期指令。
//   CatchUp 补跑: 逐拍补执行错过的网格点, 最多连续 max_catchup 拍,
//           超出部分跳过计入 skipped。适合不能丢拍的积分/计数类任务。
//   Report  报错: 行为同 Skip, 但每次 miss 同步回调 on_miss(TickInfo),
//           宿主可打日志/降级/告警。回调在 executor 线程执行, 须短小。
// 无论哪种策略, misses/skipped/catchups/max_lateness 都显式计数在 stats()。
// ===========================================================================
enum class MissPolicy { Skip, CatchUp, Report };

struct PeriodicStats {
    uint64_t ticks = 0;      // advance 返回的执行拍总数(含补跑拍)
    uint64_t misses = 0;     // miss 事件数, 按 episode 边界去重: 同一次
                             // stall 的 CatchUp 补跑不重复计; 补跑途中
                             // 新网格点过期 = 独立 stall, 独立计数
    uint64_t skipped = 0;    // 被跳过的网格点总数
    uint64_t catchups = 0;   // 补跑拍总数
    // max/total 按「now - 最旧到期网格点」计, 即宿主 stall 幅度;
    // total: 准时拍加本拍 lateness; miss 事件只加一次 stall 幅度
    // (不随 CatchUp 补跑拍重复累加)。
    // 与 TickInfo::lateness(相对实际执行网格点)口径不同, 勿混用;
    // TickInfo::stall_lateness 与本口径一致, 测量请喂那个。
    std::chrono::nanoseconds max_lateness{0};
    std::chrono::nanoseconds total_lateness{0};
};

struct TickInfo {
    uint64_t index = 0;  // 本拍网格序号(从 1 起; 0 = 无效/stop 取消)
    std::chrono::steady_clock::time_point deadline{};
    // now - 本拍(实际执行网格点)deadline, 下限 0。注意 Skip 策略下本拍
    // 是最新到期网格点, lateness 被截断到 < period —— 它回答「这一拍
    // 晚了多久」, 不回答「宿主卡了多久」。拿它喂抖动记录器会把 45.5ms
    // 的 stall 报成 5.5ms(评审实测), 测量请用 stall_lateness。
    std::chrono::nanoseconds lateness{0};
    // now - 最旧到期网格点 deadline = 本次 stall 的真实幅度, 不截断。
    // 准时拍上与 lateness 相等。抖动/长跑测量喂这个。
    std::chrono::nanoseconds stall_lateness{0};
    bool missed = false;                   // stall_lateness >= miss_threshold
    bool catchup = false;                  // 本拍是补跑拍
    uint64_t skipped_before = 0;           // 本拍之前被跳过的网格点数
};

class PeriodicSchedule {
public:
    using clock = std::chrono::steady_clock;
    using duration = clock::duration;

    // miss_threshold 为 0 时取 period; 须在 (0, period] 内: 宽于 period 的
    // 阈值会让 Skip 退化成无界逐拍补跑(迟到数拍仍不算 miss, 每拍过期
    // 网格都真执行, 饿死同 executor), 直接拒绝而非静默接受(评审抓)。
    // CatchUp 须 max_catchup >= 1, 否则与 Skip 无区别, 同样拒绝。
    explicit PeriodicSchedule(duration period,
                              MissPolicy policy = MissPolicy::Skip,
                              uint64_t max_catchup = 3,
                              duration miss_threshold = duration::zero())
        : period_(period),
          policy_(policy),
          max_catchup_(max_catchup),
          miss_threshold_(miss_threshold == duration::zero() ? period
                                                             : miss_threshold) {
        if (period_ <= duration::zero()) {
            throw std::invalid_argument("PeriodicSchedule: period must be > 0");
        }
        if (miss_threshold_ <= duration::zero() || miss_threshold_ > period_) {
            throw std::invalid_argument(
                "PeriodicSchedule: miss_threshold must be in (0, period] "
                "(0 selects period); wider thresholds turn Skip into "
                "unbounded catch-up");
        }
        if (policy_ == MissPolicy::CatchUp && max_catchup_ == 0) {
            throw std::invalid_argument(
                "PeriodicSchedule: CatchUp requires max_catchup >= 1");
        }
    }

    // 设定网格原点(第一拍 deadline = origin + period)。重复 start 重置序号,
    // stats 不清零(长跑计数跨重启保留; 需要清零就新建对象)。
    // 重置网格与单任务 claim(顺序复用给别的任务前调); stats 不清零。
    void start(clock::time_point origin) noexcept {
        origin_ = origin;
        next_index_ = 1;
        consecutive_catchups_ = 0;
        episode_due_index_ = 0;
        owner_ = nullptr;
        started_ = true;
    }
    bool started() const noexcept { return started_; }
    duration period() const noexcept { return period_; }
    MissPolicy policy() const noexcept { return policy_; }
    const PeriodicStats& stats() const noexcept { return stats_; }

    void set_on_miss(std::function<void(const TickInfo&)> cb) {
        on_miss_ = std::move(cb);
    }

    // 单 schedule 单任务 claim(periodic_awaiter 在挂起时调用):
    // 首个任务 claim, 同任务重复调用放行, 第二个任务显式抛 logic_error
    // —— 共享 schedule 旧行为是偷拍/串话直至 advance 抛错杀任务。
    // 顺序复用给别的任务前调 start() 重置 claim。仅 executor 线程。
    void claim_owner(void* frame) {
        if (owner_ == nullptr) {
            owner_ = frame;
        } else if (owner_ != frame) {
            throw std::logic_error(
                "PeriodicSchedule shared by two RtTasks: one schedule, "
                "one task (give each task its own schedule, or start() "
                "to reset before sequential reuse)");
        }
    }

    clock::time_point next_deadline() const noexcept {
        return origin_ + period_ * static_cast<duration::rep>(next_index_);
    }

    // 推进到 now 对应的一拍并返回 TickInfo。调用方应在 next_deadline()
    // 到期后调用(periodic_tick awaiter 已封装)。提前调用(now < deadline)
    // 或未 start 就调用是编程错误, 显式抛 invalid_argument —— 旧行为是
    // 静默吃掉一拍网格(index 照发、lateness=0), 测量与对账全被污染。
    TickInfo advance(clock::time_point now) {
        if (!started_) {
            throw std::invalid_argument(
                "PeriodicSchedule::advance before start() "
                "(periodic_tick starts the schedule for you)");
        }
        const auto deadline = next_deadline();
        if (now < deadline) {
            throw std::invalid_argument(
                "PeriodicSchedule::advance called before next_deadline(); "
                "refusing to silently consume a grid point early");
        }
        const auto stall = std::chrono::duration_cast<std::chrono::nanoseconds>(
            now - deadline);  // >= 0 by the check above
        const bool missed =
            stall >= std::chrono::duration_cast<std::chrono::nanoseconds>(
                         miss_threshold_);
        // 最新已到期网格序号: floor((now - origin) / period)
        const uint64_t due_index = static_cast<uint64_t>(
            std::chrono::duration_cast<duration>(now - origin_).count() /
            period_.count());
        // episode 边界去重: 本 episode 首拍记录当时已到期的最远网格点;
        // 后续 advance 的 due_index 不超过它 = 同一次 stall 的补跑,
        // misses/total 不重复计。due_index 超过它 = 新网格点在 episode
        // 起点之后才过期, 是独立 stall, 必须独立计数(旧 prev_was_catchup
        // 去重把补跑途中的第二次 stall 整个吞掉, 统计骗人)。
        const bool continuing_episode =
            episode_due_index_ != 0 && due_index <= episode_due_index_;

        TickInfo info;
        info.stall_lateness = stall;
        info.lateness = stall;  // Skip 跳拍时下面改写为相对执行网格点
        info.missed = missed;
        ++stats_.ticks;
        if (stall > stats_.max_lateness) stats_.max_lateness = stall;

        if (!missed) {
            info.index = next_index_++;
            info.deadline = deadline;
            consecutive_catchups_ = 0;
            if (!continuing_episode) stats_.total_lateness += stall;
            if (next_deadline() > now) episode_due_index_ = 0;  // 已追平
            return info;
        }

        if (!continuing_episode) {
            ++stats_.misses;
            stats_.total_lateness += stall;
            episode_due_index_ = due_index;  // 新 episode 边界
        }

        if (policy_ == MissPolicy::CatchUp &&
            consecutive_catchups_ < max_catchup_ && due_index > next_index_) {
            // 补跑最旧的错过拍; 后续 advance 继续补, 直到追平或预算耗尽。
            info.index = next_index_++;
            info.deadline = deadline;
            info.catchup = true;
            ++stats_.catchups;
            ++consecutive_catchups_;
            return info;  // episode 保持打开, 等追平或新 stall 越界
        }

        // Skip / Report / CatchUp 预算耗尽: 执行最新到期拍, 中间网格点跳过。
        if (due_index > next_index_) {
            info.skipped_before = due_index - next_index_;
            stats_.skipped += info.skipped_before;
        }
        info.index = due_index >= next_index_ ? due_index : next_index_;
        info.deadline = origin_ + period_ * static_cast<duration::rep>(info.index);
        // lateness 相对实际执行网格点(截断口径, 见 TickInfo 注释);
        // stall_lateness 保留真实 stall 幅度, 测量喂后者。
        info.lateness = std::chrono::duration_cast<std::chrono::nanoseconds>(
            now - info.deadline);
        next_index_ = info.index + 1;
        consecutive_catchups_ = 0;
        if (next_deadline() > now) episode_due_index_ = 0;  // 已追平
        if (policy_ == MissPolicy::Report && on_miss_) on_miss_(info);
        return info;
    }

private:
    duration period_;
    MissPolicy policy_;
    uint64_t max_catchup_;
    duration miss_threshold_;
    clock::time_point origin_{};
    uint64_t next_index_ = 1;
    uint64_t consecutive_catchups_ = 0;
    uint64_t episode_due_index_ = 0;  // 当前 miss episode 的边界网格点(0=无)
    void* owner_ = nullptr;           // 单任务 claim: 首个 periodic_tick 的帧
    bool started_ = false;
    PeriodicStats stats_;
    std::function<void(const TickInfo&)> on_miss_;
};

// co_await rt::periodic_tick(schedule): 睡到下一网格 deadline, 醒来返回
// TickInfo(含 miss/跳过计数)。首次调用自动以当前时刻为网格原点。
// stop 取消 timer 时提前醒来: 返回 index==0 的 TickInfo 且不推进网格,
// 调用方查 stop_requested() 后退出即可, 不会误计一拍。
// 恒挂起(网格点已到期也一样): CatchUp 一 executor tick 补一拍, 不在
// 单 tick 内 burst; 且单任务 claim 校验在 await_suspend 拿到帧身份后
// 才能做 —— 旧 await_ready 快路径无帧身份, 第二个任务能偷拍(复评抓)。
// 第二个任务 co_await 同一 schedule 在此抛 logic_error, 该任务终止
// 并记日志, owner 不受影响。
struct periodic_awaiter {
    PeriodicSchedule& schedule;
    RtExecutor* exec_ = nullptr;

    bool await_ready() noexcept { return false; }
    template<typename Promise>
    void await_suspend(std::coroutine_handle<Promise> h) {
        schedule.claim_owner(h.address());  // 单 schedule 单任务
        if (!schedule.started()) {
            schedule.start(PeriodicSchedule::clock::now());
            schedule.claim_owner(h.address());  // start 重置了 claim, 重新 claim
        }
        exec_ = h.promise().rt_executor();
        exec_->register_timer(schedule.next_deadline(), h);
    }
    TickInfo await_resume() {
        if (exec_ && exec_->stop_requested()) return TickInfo{};  // index==0
        return schedule.advance(PeriodicSchedule::clock::now());
    }
};

inline periodic_awaiter periodic_tick(PeriodicSchedule& schedule) noexcept {
    return periodic_awaiter{schedule};
}

} // namespace flowcoro::rt
