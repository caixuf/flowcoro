// flowcoro::rt 确定性实时执行模型测试
//
// 核心不变量(被本测试覆盖): 所有 resume 和 destroy 都发生在 run() 调用线程;
// 跨线程事件只能 post_ready(h), 绝不 inline h.resume()。
//
// 注: 任务协程一律写成自由函数(参数 by-value 拷入帧, 共享状态 by-reference 指向
// 调用者拥有的局部变量), 而非带捕获的 lambda —— 因为 lambda 闭包对象若是临时量
// 会在 spawn 表达式结束时销毁, 而协程帧持有指向闭包的 this, resume 时即成悬垂。

#include "flowcoro.hpp"
#include "test_framework.h"

#include <atomic>
#include <thread>
#include <chrono>
#include <stdexcept>
#include <iostream>

using namespace flowcoro;
using namespace std::chrono_literals;

namespace {

// 辅助: 作为宿主驱动 executor 直到 is_finished() 或超时。
// 注意: 退出条件只能依赖墙钟 deadline, 不能用迭代计数兜底 —— MinGW posix 线程
// 模型下 sleep_for(微秒级) 是 no-op(实测 1000 次 sleep_for(200us) 仅 5us),
// 迭代 guard 会在定时器到期前抢先触发, 造成假性超时(CI MinGW job 曾因此红)。
bool drive_until_finished(rt::RtExecutor& exec,
                         std::chrono::milliseconds timeout = 2s) {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!exec.is_finished()) {
        exec.run();
        if (exec.is_finished()) break;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
        if (std::chrono::steady_clock::now() > deadline) return false;
    }
    return exec.is_finished();
}

// 测试用 park awaiter: 挂起协程, 把自身 handle 地址写到共享变量,
// 由"外部线程"读取后调 post_ready(h)。模拟 FlowEngine CompletionNotifier 场景。
struct park_awaiter {
    std::atomic<void*>* out;
    bool await_ready() noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) noexcept {
        out->store(h.address(), std::memory_order_release);
    }
    void await_resume() noexcept {}
};

// --- 任务协程: 自由函数, 帧 hold 值副本 + 指向调用者局部的引用 ---
rt::RtTask basic_worker(std::atomic<bool>& ran) {
    ran.store(true, std::memory_order_release);
    co_return;
}

rt::RtTask sleep_worker(std::atomic<int>& phase) {
    phase.store(1, std::memory_order_release);
    co_await rt::sleep_for(30ms);
    phase.store(2, std::memory_order_release);
    co_return;
}

rt::RtTask stop_loop_worker(std::atomic<int>& iters) {
    while (!co_await rt::stop_requested()) {
        iters.fetch_add(1, std::memory_order_relaxed);
        co_await rt::sleep_for(2ms);
    }
    co_return;
}

rt::RtTask park_worker(std::atomic<void*>& parked, std::atomic<bool>& resumed) {
    co_await park_awaiter{&parked};  // 挂起, 等外部唤醒
    resumed.store(true, std::memory_order_release);
    co_return;
}

rt::RtTask throwing_worker() {
    throw std::runtime_error("boom");
    co_return;  // unreachable; 仅为维持协程形状
}

rt::RtTask other_worker(std::atomic<bool>& other_ran) {
    other_ran.store(true, std::memory_order_release);
    co_return;
}

rt::RtTask multi_worker(int dur_ms, std::atomic<int>& done_count) {
    co_await rt::sleep_for(std::chrono::milliseconds(dur_ms));
    done_count.fetch_add(1, std::memory_order_relaxed);
    co_return;
}

rt::RtTask periodic_worker(std::atomic<int>& count) {
    while (!co_await rt::stop_requested()) {
        count.fetch_add(1, std::memory_order_relaxed);
        co_await rt::sleep_for(1ms);
    }
    co_return;
}

rt::RtTask noop_worker() {
    co_return;
}

// R1 验证: 每次恢复 ++ticks 然后 yield(推 local_ready_, 下 tick 才恢复)。
rt::RtTask yield_counter_worker(std::atomic<int>& ticks, int n) {
    for (int i = 0; i < n; ++i) {
        ticks.fetch_add(1, std::memory_order_relaxed);
        co_await rt::yield();
    }
    co_return;
}

rt::RtTask sleep_until_past_worker(std::atomic<bool>& ran) {
    co_await rt::sleep_until(std::chrono::steady_clock::now() -
                             std::chrono::seconds(1));
    ran.store(true, std::memory_order_release);
    co_return;
}

rt::RtTask sleep_until_future_worker() {
    co_await rt::sleep_until(std::chrono::steady_clock::now() + 40ms);
    co_return;
}

// R2 验证: park 等外部 post_ready, 恢复后 ++resumed。
rt::RtTask park_resume_worker(std::atomic<void*>& parked, std::atomic<int>& resumed) {
    co_await park_awaiter{&parked};
    resumed.fetch_add(1, std::memory_order_relaxed);
    co_return;
}


rt::RtTask long_sleep_worker(std::atomic<bool>& woke) {
    co_await rt::sleep_for(std::chrono::seconds(10));
    woke.store(true, std::memory_order_release);
    co_return;
}

// 共享 schedule 场景: owner 首拍后睡 90ms(不在 schedule 上等),
// thief 在此窗口 co_await 同一 schedule —— 单 schedule 单任务契约。
rt::RtTask schedule_owner_worker(rt::PeriodicSchedule& sched,
                                 std::atomic<int>& ticks) {
    for (int i = 0; i < 6; ++i) {
        const auto info = co_await rt::periodic_tick(sched);
        if (info.index == 0) break;
        ticks.fetch_add(1, std::memory_order_relaxed);
        if (i == 0) co_await rt::sleep_for(90ms);
    }
    co_return;
}

rt::RtTask schedule_thief_worker(rt::PeriodicSchedule& sched,
                                 std::atomic<int>& ticks) {
    co_await rt::sleep_for(50ms);
    for (int i = 0; i < 4; ++i) {
        const auto info = co_await rt::periodic_tick(sched);
        if (info.index == 0) break;
        ticks.fetch_add(1, std::memory_order_relaxed);
    }
    co_return;
}

} // namespace

// ---------------------------------------------------------------------------
// 1) 基本: spawn 一个一次性任务, run() 驱动它跑到 co_return, 帧在 executor 线程销毁。
// ---------------------------------------------------------------------------
TEST_CASE(rt_basic_spawn_run) {
    std::atomic<bool> ran{false};
    rt::RtExecutor exec;
    exec.spawn(basic_worker(ran), "basic");

    TEST_EXPECT_TRUE(drive_until_finished(exec));
    TEST_EXPECT_TRUE(ran.load());
    TEST_EXPECT_TRUE(exec.is_finished());
}

// ---------------------------------------------------------------------------
// 2) sleep_for: 任务挂起到 timer 堆, run() 每 tick 处理到期 timer -> 推 ready -> resume。
//    绝不在 timer 路径 resume。
// ---------------------------------------------------------------------------
TEST_CASE(rt_sleep_for) {
    std::atomic<int> phase{0};
    rt::RtExecutor exec;
    exec.spawn(sleep_worker(phase), "sleep");

    TEST_EXPECT_TRUE(drive_until_finished(exec));
    TEST_EXPECT_EQ(phase.load(), 2);
    TEST_EXPECT_TRUE(exec.is_finished());
}

// ---------------------------------------------------------------------------
// 3) stop_requested: 周期任务在周期边界查 stop, 协作式退出(两段式拆除)。
// ---------------------------------------------------------------------------
TEST_CASE(rt_stop_requested) {
    std::atomic<int> iters{0};
    rt::RtExecutor exec;
    exec.spawn(stop_loop_worker(iters), "stoploop");

    // 驱动若干 tick 让它跑几轮
    for (int i = 0; i < 20; ++i) {
        exec.run();
        std::this_thread::sleep_for(2ms);
    }
    const int before = iters.load();
    exec.request_stop();
    TEST_EXPECT_TRUE(drive_until_finished(exec));
    TEST_EXPECT_TRUE(exec.is_finished());
    TEST_EXPECT_TRUE(before > 0);
}

// ---------------------------------------------------------------------------
// 4) 核心不变量: 跨线程事件必须经 post_ready(h), 绝不 inline resume。
//    外部线程 post_ready, resume 只发生在 run() 的 executor 线程。
// ---------------------------------------------------------------------------
TEST_CASE(rt_post_ready_cross_thread) {
    std::atomic<void*> parked{nullptr};
    std::atomic<bool> resumed{false};
    rt::RtExecutor exec;
    exec.spawn(park_worker(parked, resumed), "parked");

    // 驱动直到任务 park。同上: 用墙钟 deadline 而非迭代计数
    // (MinGW posix 模型微秒 sleep 是 no-op, 迭代 guard 会假性触发)。
    auto park_deadline = std::chrono::steady_clock::now() + 2s;
    while (!parked.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < park_deadline) {
        exec.run();
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    TEST_EXPECT_TRUE(parked.load() != nullptr);

    // 另一线程: 取出 handle 调 post_ready(不 inline resume)
    std::thread poster([&]() {
        auto h = std::coroutine_handle<>::from_address(parked.load());
        exec.post_ready(h);
    });
    poster.join();

    TEST_EXPECT_TRUE(drive_until_finished(exec));
    TEST_EXPECT_TRUE(resumed.load());
    TEST_EXPECT_TRUE(exec.is_finished());
}

// ---------------------------------------------------------------------------
// 5) 未捕获异常: 记日志 + 标 dead, executor 继续跑其它任务。
// ---------------------------------------------------------------------------
TEST_CASE(rt_unhandled_exception) {
    std::atomic<bool> other_ran{false};
    rt::RtExecutor exec;
    exec.spawn(throwing_worker(), "throws");
    exec.spawn(other_worker(other_ran), "other");

    TEST_EXPECT_TRUE(drive_until_finished(exec));
    TEST_EXPECT_TRUE(other_ran.load());
    TEST_EXPECT_TRUE(exec.is_finished());
}

// ---------------------------------------------------------------------------
// 6) 多任务交错: 若干 sleep 任务并发, run() 公平抽干 ready。
// ---------------------------------------------------------------------------
TEST_CASE(rt_multiple_tasks) {
    constexpr int N = 5;
    std::atomic<int> done_count{0};
    rt::RtExecutor exec;
    for (int i = 0; i < N; ++i) {
        // dur_ms 按值拷入帧, 每个任务独立持有
        exec.spawn(multi_worker(10 + i * 5, done_count), "t");
    }
    TEST_EXPECT_TRUE(drive_until_finished(exec, 5s));
    TEST_EXPECT_EQ(done_count.load(), N);
    TEST_EXPECT_TRUE(exec.is_finished());
}

// ---------------------------------------------------------------------------
// 7) run_blocking 阻塞模式 + 跨线程 request_stop: 周期任务直到 stop 才结束。
// ---------------------------------------------------------------------------
TEST_CASE(rt_run_blocking_periodic) {
    std::atomic<int> count{0};
    rt::RtExecutor exec;
    exec.spawn(periodic_worker(count), "periodic");

    std::thread stopper([&]() {
        std::this_thread::sleep_for(50ms);
        exec.request_stop();
    });
    exec.run_blocking();  // 阻塞直到 is_finished
    stopper.join();

    TEST_EXPECT_TRUE(exec.is_finished());
    TEST_EXPECT_TRUE(count.load() > 0);
}

// ---------------------------------------------------------------------------
// 8) stop_token(): 外部(宿主)可持有令牌查询停止状态。
// ---------------------------------------------------------------------------
TEST_CASE(rt_stop_token_external) {
    rt::RtExecutor exec;
    auto tok = exec.stop_token();
    TEST_EXPECT_FALSE(tok.requested());
    exec.request_stop();
    TEST_EXPECT_TRUE(tok.requested());
    // stop 后 spawn 显式拒绝(单生命周期契约, 复评 P2-14), 不再照跑
    bool rejected = false;
    try {
        exec.spawn(noop_worker(), "noop");
    } catch (const std::logic_error&) {
        rejected = true;
    }
    TEST_EXPECT_TRUE(rejected);
    TEST_EXPECT_TRUE(exec.is_finished());
}

// ---------------------------------------------------------------------------
// 9) R1: yield 推迟到下一 tick —— 单次 run() 不会让 yield 循环无限重入。
//    断言: 第 1/2 次 run() 后 ticks 恰为 1/2(而非 N), 证明 tick 有界、无 livelock。
// ---------------------------------------------------------------------------
TEST_CASE(rt_yield_defers_to_next_tick) {
    constexpr int N = 5;
    std::atomic<int> ticks{0};
    rt::RtExecutor exec;
    exec.spawn(yield_counter_worker(ticks, N), "yieldloop");

    exec.run();
    TEST_EXPECT_EQ(ticks.load(), 1);  // 每 tick 只跑一次 yield
    exec.run();
    TEST_EXPECT_EQ(ticks.load(), 2);

    TEST_EXPECT_TRUE(drive_until_finished(exec));
    TEST_EXPECT_EQ(ticks.load(), N);
    TEST_EXPECT_TRUE(exec.is_finished());
}

// ---------------------------------------------------------------------------
// 10) 跨线程 post_ready 并发: M 个生产者线程并发对不同 parked handle post_ready,
//     全部 resume 只发生在 executor 线程。不崩、无 UAF、无重复唤醒。
// ---------------------------------------------------------------------------
TEST_CASE(rt_many_producers_post_ready) {
    constexpr int M = 8;
    std::vector<std::atomic<void*>> parked(M);
    std::atomic<int> resumed{0};
    rt::RtExecutor exec;
    for (int i = 0; i < M; ++i) {
        parked[i].store(nullptr, std::memory_order_relaxed);
        exec.spawn(park_resume_worker(parked[i], resumed), "p");
    }

    // 驱动直到全部 M 个任务 park(墙钟 deadline, 不用迭代 guard, 原因同上)
    auto park_deadline = std::chrono::steady_clock::now() + 2s;
    int parked_count = 0;
    while (parked_count < M && std::chrono::steady_clock::now() < park_deadline) {
        exec.run();
        std::this_thread::sleep_for(std::chrono::microseconds(100));
        parked_count = 0;
        for (int i = 0; i < M; ++i) {
            if (parked[i].load(std::memory_order_acquire)) ++parked_count;
        }
    }
    TEST_EXPECT_EQ(parked_count, M);

    // M 个线程并发 post_ready(每个一个 distinct handle)
    std::vector<std::thread> producers;
    producers.reserve(M);
    for (int i = 0; i < M; ++i) {
        producers.emplace_back([&parked = parked[i], &exec]() {
            auto h = std::coroutine_handle<>::from_address(parked.load());
            exec.post_ready(h);
        });
    }
    for (auto& t : producers) t.join();

    TEST_EXPECT_TRUE(drive_until_finished(exec));
    TEST_EXPECT_EQ(resumed.load(), M);
    TEST_EXPECT_TRUE(exec.is_finished());
}

// ---------------------------------------------------------------------------
// 11) R3: shutdown() 优雅关停 —— 周期任务在 shutdown 后 co_return 并 quiesce,
//     is_finished() 为真。
// ---------------------------------------------------------------------------
TEST_CASE(rt_shutdown_drains) {
    std::atomic<int> count{0};
    rt::RtExecutor exec;
    exec.spawn(periodic_worker(count), "periodic");

    // 跑几轮让 count > 0
    for (int i = 0; i < 10; ++i) {
        exec.run();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    TEST_EXPECT_TRUE(count.load() > 0);

    exec.shutdown();  // 阻塞直到所有帧 co_return 并在 executor 线程被销毁

    TEST_EXPECT_TRUE(exec.is_finished());
    TEST_EXPECT_TRUE(count.load() > 0);
}

// ---------------------------------------------------------------------------
// 12) run_blocking 在 local_ready_ 仍有 yield 时不得 idle sleep。
//     把 idle_sleep_us 设很大: 若每 tick 仍盲睡, 40 次 yield 会超过 1s; 修复后应远小于该值。
// ---------------------------------------------------------------------------
TEST_CASE(rt_run_blocking_yield_skips_idle_sleep) {
    constexpr int N = 40;
    std::atomic<int> ticks{0};
    rt::RtExecutor exec(rt::RtExecutor::Config{
        .pin_cpu = -1,
        .idle_sleep_us = 50000,  // 50ms; 盲睡则 ~2s
    });
    exec.spawn(yield_counter_worker(ticks, N), "yieldloop");

    const auto t0 = std::chrono::steady_clock::now();
    exec.run_blocking();
    const auto elapsed = std::chrono::steady_clock::now() - t0;

    TEST_EXPECT_TRUE(exec.is_finished());
    TEST_EXPECT_EQ(ticks.load(), N);
    TEST_EXPECT_TRUE(elapsed < std::chrono::milliseconds(500));
}

// ---------------------------------------------------------------------------
// 13) sleep_until 已过 deadline 时 await_ready, 不挂 timer。
// ---------------------------------------------------------------------------
TEST_CASE(rt_sleep_until_past_is_ready) {
    std::atomic<bool> ran{false};
    rt::RtExecutor exec;
    exec.spawn(sleep_until_past_worker(ran), "past");
    TEST_EXPECT_TRUE(drive_until_finished(exec));
    TEST_EXPECT_TRUE(ran.load());
    TEST_EXPECT_TRUE(exec.is_finished());
}

// ---------------------------------------------------------------------------
// 14) spawn + 一次 run 进入 sleep_until 后, next_timer_deadline 落在未来窗口内。
// ---------------------------------------------------------------------------
TEST_CASE(rt_next_timer_deadline_after_sleep) {
    rt::RtExecutor exec;
    exec.spawn(sleep_until_future_worker(), "future");
    exec.run();  // spawn 恢复并注册 timer
    auto dl = exec.next_timer_deadline();
    TEST_EXPECT_TRUE(dl.has_value());
    const auto now = std::chrono::steady_clock::now();
    TEST_EXPECT_TRUE(*dl > now);
    TEST_EXPECT_TRUE(*dl < now + std::chrono::milliseconds(200));
    TEST_EXPECT_TRUE(drive_until_finished(exec));
}

// ---------------------------------------------------------------------------
// 15) pin_cpu < 0 时 apply_affinity 为 false, 且不阻止 run。
// ---------------------------------------------------------------------------
TEST_CASE(rt_apply_affinity_disabled) {
    rt::RtExecutor exec(rt::RtExecutor::Config{.pin_cpu = -1});
    TEST_EXPECT_FALSE(exec.apply_affinity());
    exec.spawn(noop_worker(), "noop");
    TEST_EXPECT_TRUE(drive_until_finished(exec));
}


// ---------------------------------------------------------------------------
// 16) idle_wait_hint: 上限封顶 / 本地活与 stop 立刻返回 0(默认 CI 断言,
//     评审: 新 API 此前零覆盖; stop 不看会把关停拖满 max_sleep)。
// ---------------------------------------------------------------------------
TEST_CASE(rt_idle_wait_hint_contract) {
    rt::RtExecutor exec;
    exec.spawn(sleep_until_future_worker(), "future");  // 40ms timer
    // spawn 已排 local_ready: 立刻再 tick
    TEST_EXPECT_TRUE(exec.idle_wait_hint(200us) == 0us);
    exec.run();  // 注册 timer, 无本地活
    TEST_EXPECT_TRUE(exec.idle_wait_hint(200us) == 200us);   // max_sleep 封顶
    const auto hint = exec.idle_wait_hint(100ms);
    TEST_EXPECT_TRUE(hint > 0us && hint <= 40ms);            // 睡到 deadline
    TEST_EXPECT_TRUE(exec.idle_wait_hint(0us) == 0us);
    TEST_EXPECT_TRUE(exec.idle_wait_hint(-5us) == 0us);      // 负上限钳 0
    exec.request_stop();
    TEST_EXPECT_TRUE(exec.idle_wait_hint(100ms) == 0us);     // stop 不被拖住
    exec.shutdown();
    TEST_EXPECT_TRUE(exec.is_finished());
    TEST_EXPECT_TRUE(exec.idle_wait_hint(100ms) == 0us);     // 已结束
}

// ---------------------------------------------------------------------------
// 17) timer_stats: late 按 Config 门槛计(旧口径 late 恒等 fired 无信息量);
//     stall 注入(到期后宿主不 tick)必须计 late 且 max_lateness 如实。
// ---------------------------------------------------------------------------
TEST_CASE(rt_timer_stats_late_threshold) {
    std::atomic<int> done{0};
    rt::RtExecutor exec(rt::RtExecutor::Config{
        .pin_cpu = -1, .idle_sleep_us = 0, .timer_late_threshold_us = 5000});
    exec.spawn(multi_worker(10, done), "sleeper");
    exec.run();  // 注册 10ms timer
    std::this_thread::sleep_for(40ms);  // 宿主 stall: 到期 30ms 没人 tick
    exec.run();
    const auto ts = exec.timer_stats();
    TEST_EXPECT_EQ(ts.fired, 1u);
    TEST_EXPECT_EQ(ts.late, 1u);                    // 迟到 ~30ms >= 5ms 门槛
    TEST_EXPECT_EQ(ts.cancelled, 0u);
    TEST_EXPECT_TRUE(ts.max_lateness >= 15ms);
    TEST_EXPECT_TRUE(drive_until_finished(exec));
    TEST_EXPECT_EQ(done.load(), 1);

    // 门槛拉满: 准时触发 fired=1 但 late=0, 两计数不再恒等
    std::atomic<int> done2{0};
    rt::RtExecutor exec2(rt::RtExecutor::Config{
        .pin_cpu = -1,
        .idle_sleep_us = 0,
        .timer_late_threshold_us = 10'000'000});
    exec2.spawn(multi_worker(5, done2), "sleeper2");
    TEST_EXPECT_TRUE(drive_until_finished(exec2));
    const auto ts2 = exec2.timer_stats();
    TEST_EXPECT_EQ(ts2.fired, 1u);
    TEST_EXPECT_EQ(ts2.late, 0u);
}

// ---------------------------------------------------------------------------
// 18) stop 时已到期 timer 不计 fired(那一拍会被 stop 检查吞掉),
//     全部按 cancelled 唤醒 —— 统计不许说跑了实际没跑。
// ---------------------------------------------------------------------------
TEST_CASE(rt_timer_stats_stop_counts_cancelled_not_fired) {
    std::atomic<int> done{0};
    rt::RtExecutor exec;
    exec.spawn(multi_worker(10, done), "due");      // 将到期
    exec.spawn(multi_worker(500, done), "future");  // 未到期
    exec.run();                                     // 注册两个 timer
    std::this_thread::sleep_for(30ms);              // 第一个已到期 20ms
    exec.request_stop();                            // stop 先到
    exec.run();
    const auto ts = exec.timer_stats();
    TEST_EXPECT_EQ(ts.fired, 0u);
    TEST_EXPECT_EQ(ts.cancelled, 2u);
    TEST_EXPECT_TRUE(drive_until_finished(exec));   // 两任务都被唤醒收尾
    TEST_EXPECT_EQ(done.load(), 2);
}


// ---------------------------------------------------------------------------
// 19) 单 schedule 单任务: 第二个任务 co_await 同一 PeriodicSchedule 必须
//     显式失败(日志 + 该任务终止), 不许偷拍/串话, owner 不受影响。
// ---------------------------------------------------------------------------
TEST_CASE(rt_shared_schedule_second_task_rejected) {
    rt::PeriodicSchedule sched(20ms, rt::MissPolicy::Skip);
    std::atomic<int> owner_ticks{0};
    std::atomic<int> thief_ticks{0};
    rt::RtExecutor exec;
    exec.spawn(schedule_owner_worker(sched, owner_ticks), "owner");
    exec.spawn(schedule_thief_worker(sched, thief_ticks), "thief");
    TEST_EXPECT_TRUE(drive_until_finished(exec, 5s));
    TEST_EXPECT_EQ(thief_ticks.load(), 0);   // 一拍都不许偷到
    TEST_EXPECT_EQ(owner_ticks.load(), 6);  // owner 全程不受影响
    TEST_EXPECT_TRUE(exec.is_finished());
}

// ---------------------------------------------------------------------------
// 20) run_blocking 关停延迟不得等于 idle_sleep_us(复评实测 3010ms):
//     idle 上限 3s、任务 timer 10s, request_stop 必须及时唤醒。
// ---------------------------------------------------------------------------
TEST_CASE(rt_run_blocking_stop_wakes_promptly) {
    std::atomic<bool> woke{false};
    std::atomic<int64_t> stop_at_ns{0};
    rt::RtExecutor exec(rt::RtExecutor::Config{
        .pin_cpu = -1, .idle_sleep_us = 3'000'000});  // 3s
    exec.spawn(long_sleep_worker(woke), "longsleep");
    std::thread stopper([&]() {
        std::this_thread::sleep_for(100ms);
        stop_at_ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now().time_since_epoch())
                             .count(),
                         std::memory_order_release);
        exec.request_stop();
    });
    exec.run_blocking();
    const auto returned_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
    stopper.join();
    const auto latency_ms = (returned_ns - stop_at_ns.load()) / 1'000'000;
    std::cout << "  run_blocking stop latency=" << latency_ms << "ms"
              << " (idle_sleep_us=3000000)\n";
    TEST_EXPECT_TRUE(exec.is_finished());
    TEST_EXPECT_TRUE(latency_ms < 500);
}

// ---------------------------------------------------------------------------
// 21) post_ready 同样必须唤醒 run_blocking 的 idle 等待(stop/post 投递一致)。
// ---------------------------------------------------------------------------
TEST_CASE(rt_run_blocking_post_ready_wakes_promptly) {
    std::atomic<void*> parked{nullptr};
    std::atomic<bool> resumed{false};
    std::atomic<int64_t> post_at_ns{0};
    rt::RtExecutor exec(rt::RtExecutor::Config{
        .pin_cpu = -1, .idle_sleep_us = 3'000'000});  // 3s
    exec.spawn(park_worker(parked, resumed), "parked");
    std::thread poster([&]() {
        while (!parked.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::this_thread::sleep_for(100ms);  // 确保 executor 已进 idle 等待
        post_at_ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now().time_since_epoch())
                             .count(),
                         std::memory_order_release);
        exec.post_ready(
            std::coroutine_handle<>::from_address(parked.load()));
    });
    exec.run_blocking();
    const auto returned_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
    poster.join();
    const auto latency_ms = (returned_ns - post_at_ns.load()) / 1'000'000;
    std::cout << "  run_blocking post_ready latency=" << latency_ms << "ms"
              << " (idle_sleep_us=3000000)\n";
    TEST_EXPECT_TRUE(resumed.load());
    TEST_EXPECT_TRUE(exec.is_finished());
    TEST_EXPECT_TRUE(latency_ms < 500);
}

// ---------------------------------------------------------------------------
// 22) shutdown 后 spawn 显式拒绝且任务不跑; executor 单生命周期,
//     重启请新建实例。拒绝计数可读, 不静默。
// ---------------------------------------------------------------------------
TEST_CASE(rt_spawn_after_shutdown_rejected) {
    std::atomic<int> count{0};
    std::atomic<bool> ran{false};
    rt::RtExecutor exec;
    exec.spawn(periodic_worker(count), "periodic");
    for (int i = 0; i < 10; ++i) {
        exec.run();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    exec.shutdown();
    TEST_EXPECT_TRUE(exec.is_finished());
    bool rejected = false;
    try {
        exec.spawn(basic_worker(ran), "late");
    } catch (const std::logic_error&) {
        rejected = true;
    }
    TEST_EXPECT_TRUE(rejected);
    TEST_EXPECT_EQ(exec.rejected_spawns(), 1u);
    TEST_EXPECT_FALSE(ran.load());  // 被拒任务一帧都不许跑
    TEST_EXPECT_TRUE(exec.is_finished());
}

// ---------------------------------------------------------------------------
// 23) 空 spawn(默认构造 / moved-from RtTask)显式失败, 不许段错误;
//     拒绝后 executor 仍可用。
// ---------------------------------------------------------------------------
TEST_CASE(rt_spawn_empty_handle_rejected) {
    rt::RtExecutor exec;
    bool rejected_empty = false;
    try {
        exec.spawn(rt::RtTask{}, "empty");
    } catch (const std::invalid_argument&) {
        rejected_empty = true;
    }
    TEST_EXPECT_TRUE(rejected_empty);

    std::atomic<bool> ran{false};
    rt::RtTask moved = basic_worker(ran);
    rt::RtTask holder = std::move(moved);  // moved 已空
    bool rejected_moved = false;
    try {
        exec.spawn(std::move(moved), "moved-from");
    } catch (const std::invalid_argument&) {
        rejected_moved = true;
    }
    TEST_EXPECT_TRUE(rejected_moved);
    TEST_EXPECT_EQ(exec.rejected_spawns(), 2u);
    exec.spawn(std::move(holder), "real");
    TEST_EXPECT_TRUE(drive_until_finished(exec));
    TEST_EXPECT_TRUE(ran.load());
    TEST_EXPECT_TRUE(exec.is_finished());
}

int main() {
    TEST_SUITE("flowcoro::rt deterministic executor");
    flowcoro::test::TestRunner::print_summary();
    return flowcoro::test::TestRunner::all_passed() ? 0 : 1;
}
