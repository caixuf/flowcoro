// CI-safe RtExecutor cycle jitter lamp.
//
// 宽松墙钟闸门，给共享 runner / sanitizer / MinGW ~15.6ms 时钟留余量。
// 更严的报告在 benchmarks/rt_cycle_jitter_benchmark（FLOWCORO_RT_SLO_STRICT=1）。
//
// 本测试覆盖 host-tick+yield 与跨线程 post_ready，不依赖 PR #20 的 sleep_until。

#include "flowcoro.hpp"
#include "test_framework.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <thread>
#include <vector>

using namespace flowcoro;
using steady = std::chrono::steady_clock;
using ns = std::chrono::nanoseconds;
using namespace std::chrono_literals;

namespace {

bool env_flag(const char* name) {
    const char* v = std::getenv(name);
    if (!v || !*v) return false;
    return v[0] == '1' || v[0] == 't' || v[0] == 'T' ||
           v[0] == 'y' || v[0] == 'Y';
}

struct Pct {
    std::size_t n = 0;
    ns p50{0};
    ns p99{0};
    ns max{0};
};

Pct pct(std::vector<ns> v) {
    Pct r;
    r.n = v.size();
    if (v.empty()) return r;
    std::sort(v.begin(), v.end());
    r.max = v.back();
    r.p50 = v[v.size() / 2];
    r.p99 = v[(v.size() * 99) / 100];
    if (r.p99 < r.p50) r.p99 = r.p50;
    return r;
}

void print_pct(const char* tag, const Pct& r) {
    auto ms = [](ns x) {
        return std::chrono::duration<double, std::milli>(x).count();
    };
    std::cout << std::fixed << "  [" << tag << "] n=" << r.n
              << "  p50=" << ms(r.p50) << "ms"
              << "  p99=" << ms(r.p99) << "ms"
              << "  max=" << ms(r.max) << "ms\n";
}

struct park_awaiter {
    std::atomic<void*>* out;
    bool await_ready() noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) noexcept {
        out->store(h.address(), std::memory_order_release);
    }
    void await_resume() noexcept {}
};

rt::RtTask host_tick_worker(int total, int warmup, ns period,
                            steady::time_point origin,
                            std::vector<ns>& intervals, std::vector<ns>& late) {
    steady::time_point prev{};
    bool have_prev = false;
    int i = 0;
    while (i < total) {
        co_await rt::yield();
        ++i;
        const auto now = steady::now();
        if (i <= warmup) continue;
        const auto deadline = origin + period * i;
        auto tardiness = now - deadline;
        if (tardiness < steady::duration::zero()) tardiness = steady::duration::zero();
        late.push_back(std::chrono::duration_cast<ns>(tardiness));
        if (have_prev) {
            intervals.push_back(std::chrono::duration_cast<ns>(now - prev));
        }
        have_prev = true;
        prev = now;
    }
    co_return;
}

rt::RtTask sensor_worker(int total, int warmup,
                         std::atomic<void*>& parked,
                         std::atomic<int64_t>& fire_ns,
                         std::vector<ns>& late) {
    int i = 0;
    while (i < total) {
        co_await park_awaiter{&parked};
        ++i;
        const auto now = steady::now();
        if (i <= warmup) continue;
        const auto fire = steady::time_point(std::chrono::duration_cast<steady::duration>(
            ns(fire_ns.load(std::memory_order_acquire))));
        auto tardiness = now - fire;
        if (tardiness < steady::duration::zero()) tardiness = steady::duration::zero();
        late.push_back(std::chrono::duration_cast<ns>(tardiness));
    }
    co_return;
}

void assert_gates(const Pct& interval, const Pct& late, ns period) {
    const bool strict = env_flag("FLOWCORO_RT_SLO_STRICT");
    const auto p50_lo = strict ? period * 7 / 10 : period / 4;
    const auto p50_hi = strict ? period * 13 / 10 : period * 8;
    TEST_EXPECT_TRUE(interval.n > 0);
    TEST_EXPECT_TRUE(late.n > 0);
    TEST_EXPECT_TRUE(interval.p50 >= p50_lo);
    TEST_EXPECT_TRUE(interval.p50 <= p50_hi);
    TEST_EXPECT_TRUE(late.p99 <= (strict ? 3ms : 200ms));
    TEST_EXPECT_TRUE(late.max <= (strict ? 15ms : 500ms));
}

} // namespace

TEST_CASE(rt_cycle_host_tick_yield_jitter) {
    constexpr auto kPeriod = 10ms;
    constexpr int kWarmup = 3;
    constexpr int kRecorded = 20;
    const int total = kWarmup + kRecorded + 2;

    std::vector<ns> intervals;
    std::vector<ns> late;
    rt::RtExecutor exec;
    const auto origin = steady::now();
    exec.spawn(host_tick_worker(total, kWarmup, kPeriod, origin, intervals, late),
               "host_tick");

    auto next = origin;
    const auto wall = steady::now() + 8s;
    while (!exec.is_finished() && steady::now() < wall) {
        exec.run();
        if (exec.is_finished()) break;
        next += kPeriod;
        const auto now = steady::now();
        if (next > now) std::this_thread::sleep_until(next);
        else next = now;
    }
    if (!exec.is_finished()) exec.shutdown();

    TEST_EXPECT_TRUE(exec.is_finished());
    TEST_EXPECT_TRUE(late.size() >= static_cast<std::size_t>(kRecorded - 5));
    const auto iv = pct(intervals);
    const auto lt = pct(late);
    std::cout << "host-tick+yield period=10ms\n";
    print_pct("interval", iv);
    print_pct("late    ", lt);
    assert_gates(iv, lt, kPeriod);
}

TEST_CASE(rt_cycle_sensor_post_ready_jitter) {
    constexpr auto kPeriod = 10ms;
    constexpr int kWarmup = 2;
    constexpr int kRecorded = 15;
    const int total = kWarmup + kRecorded;

    std::vector<ns> late;
    std::atomic<void*> parked{nullptr};
    std::atomic<int64_t> fire_ns{0};

    rt::RtExecutor exec;
    exec.spawn(sensor_worker(total, kWarmup, parked, fire_ns, late), "sensor");
    for (int i = 0; i < 2000 && parked.load() == nullptr; ++i) {
        exec.run();
        std::this_thread::sleep_for(100us);
    }
    TEST_EXPECT_TRUE(parked.load() != nullptr);

    const auto origin = steady::now();
    std::thread producer([&] {
        for (int i = 1; i <= total; ++i) {
            const auto fire = origin + kPeriod * i;
            std::this_thread::sleep_until(fire);
            fire_ns.store(std::chrono::duration_cast<ns>(fire.time_since_epoch()).count(),
                          std::memory_order_release);
            const auto wait_dl = steady::now() + 500ms;
            void* addr = nullptr;
            while ((addr = parked.load(std::memory_order_acquire)) == nullptr) {
                if (steady::now() > wait_dl) return;
                std::this_thread::sleep_for(50us);
            }
            parked.store(nullptr, std::memory_order_release);
            exec.post_ready(std::coroutine_handle<>::from_address(addr));
        }
    });

    const auto wall = steady::now() + 8s;
    while (!exec.is_finished() && steady::now() < wall) {
        exec.run();
    }
    producer.join();
    if (!exec.is_finished()) exec.shutdown();

    TEST_EXPECT_TRUE(exec.is_finished());
    TEST_EXPECT_TRUE(late.size() >= static_cast<std::size_t>(kRecorded - 5));
    const auto lt = pct(late);
    std::cout << "sensor post_ready period=10ms\n";
    print_pct("late    ", lt);
    const bool strict = env_flag("FLOWCORO_RT_SLO_STRICT");
    TEST_EXPECT_TRUE(lt.n > 0);
    TEST_EXPECT_TRUE(lt.p99 <= (strict ? 5ms : 200ms));
    TEST_EXPECT_TRUE(lt.max <= (strict ? 20ms : 500ms));
}

// ── PeriodicSchedule 确定性单测(假时钟, 不依赖墙钟) ──────────────────────
// Kun 真实参数: 控制/行为 20Hz(50ms)、flowsim 60Hz、感知 10Hz。
// 这里用 50ms 网格验 miss 策略语义, 与机器负载无关。

TEST_CASE(rt_periodic_skip_counts_missed_grid_points) {
    rt::PeriodicSchedule sched(50ms, rt::MissPolicy::Skip);
    const auto origin = steady::time_point{} + 1000s;
    sched.start(origin);
    auto t1 = sched.advance(origin + 50ms);          // 准时
    TEST_EXPECT_EQ(t1.index, 1u);
    TEST_EXPECT_FALSE(t1.missed);
    // 宿主卡了 3 拍: now = origin+260ms, 最新到期网格 = 5(250ms)
    auto t2 = sched.advance(origin + 260ms);
    TEST_EXPECT_TRUE(t2.missed);
    TEST_EXPECT_EQ(t2.index, 5u);                    // 只跑最新拍
    TEST_EXPECT_EQ(t2.skipped_before, 3u);           // 2,3,4 跳过
    TEST_EXPECT_EQ(sched.stats().skipped, 3u);
    TEST_EXPECT_EQ(sched.stats().misses, 1u);
    TEST_EXPECT_TRUE(t2.lateness == 10ms);           // 相对执行网格点 250ms
    TEST_EXPECT_TRUE(sched.stats().max_lateness == 160ms);  // stall: 260-100
    // 漂移校正: 下一 deadline 仍在绝对网格上, 不是 now+period
    TEST_EXPECT_TRUE(sched.next_deadline() == origin + 300ms);
    auto t3 = sched.advance(origin + 300ms);
    TEST_EXPECT_EQ(t3.index, 6u);
    TEST_EXPECT_FALSE(t3.missed);
}

TEST_CASE(rt_periodic_catchup_bounded_then_skips) {
    rt::PeriodicSchedule sched(50ms, rt::MissPolicy::CatchUp, /*max_catchup=*/2);
    const auto origin = steady::time_point{} + 1000s;
    sched.start(origin);
    (void)sched.advance(origin + 50ms);
    // 卡到 origin+260ms(到期网格 2..5): 先补跑 2 拍, 然后跳过剩余
    auto a = sched.advance(origin + 260ms);
    TEST_EXPECT_TRUE(a.catchup);
    TEST_EXPECT_EQ(a.index, 2u);
    auto b = sched.advance(origin + 260ms);
    TEST_EXPECT_TRUE(b.catchup);
    TEST_EXPECT_EQ(b.index, 3u);
    auto c = sched.advance(origin + 260ms);          // 预算耗尽 -> 跳到最新拍
    TEST_EXPECT_FALSE(c.catchup);
    TEST_EXPECT_EQ(c.index, 5u);
    TEST_EXPECT_EQ(c.skipped_before, 1u);            // 网格 4 跳过
    TEST_EXPECT_EQ(sched.stats().catchups, 2u);
    TEST_EXPECT_EQ(sched.stats().skipped, 1u);
    TEST_EXPECT_TRUE(sched.next_deadline() == origin + 300ms);
}

TEST_CASE(rt_periodic_report_invokes_callback) {
    rt::PeriodicSchedule sched(50ms, rt::MissPolicy::Report);
    int reports = 0;
    uint64_t last_skipped = 0;
    sched.set_on_miss([&](const rt::TickInfo& info) {
        ++reports;
        last_skipped = info.skipped_before;
    });
    const auto origin = steady::time_point{} + 1000s;
    sched.start(origin);
    (void)sched.advance(origin + 50ms);
    TEST_EXPECT_EQ(reports, 0);                      // 准时不报
    (void)sched.advance(origin + 210ms);             // 错过网格 2,3
    TEST_EXPECT_EQ(reports, 1);
    TEST_EXPECT_EQ(last_skipped, 2u);
}

TEST_CASE(rt_periodic_custom_miss_threshold) {
    // 阈值 10ms: 迟到 15ms(< period 50ms)也算 miss, 但不跳网格点
    rt::PeriodicSchedule sched(50ms, rt::MissPolicy::Skip, 3, 10ms);
    const auto origin = steady::time_point{} + 1000s;
    sched.start(origin);
    auto t = sched.advance(origin + 65ms);
    TEST_EXPECT_TRUE(t.missed);
    TEST_EXPECT_EQ(t.index, 1u);
    TEST_EXPECT_EQ(t.skipped_before, 0u);
    TEST_EXPECT_TRUE(sched.next_deadline() == origin + 100ms);
}

TEST_CASE(rt_jitter_recorder_bounded_and_histogram) {
    rt::JitterRecorder rec(4);
    for (int i = 1; i <= 10; ++i) rec.record(ns(i) * 1000);  // 1..10us
    rec.record(60ms);                                          // overflow 桶
    TEST_EXPECT_EQ(rec.total(), 11u);
    TEST_EXPECT_EQ(rec.dropped(), 7u);               // 容量 4, 超出显式计数
    const auto r = rec.report();
    TEST_EXPECT_EQ(r.n, 11u);                        // n 是全程样本数
    TEST_EXPECT_TRUE(r.max == 60ms);                 // max 含被丢样本
    TEST_EXPECT_EQ(r.histogram[0], 10u);             // <=10us 桶
    TEST_EXPECT_EQ(r.histogram[rt::kJitterBucketCount - 1], 1u);
    TEST_EXPECT_TRUE(r.p50 <= r.p95 && r.p95 <= r.p99 && r.p99 <= r.p999);
}

// ── Kun 负载长跑(默认跳过, FLOWCORO_RT_LONG_RUN=1 开启) ─────────────────
// 负载形状对齐 Kun: 20Hz 控制拍 + 60Hz flowsim 拍同 executor,
// 宿主用 idle_wait_hint(200us 上限, 对齐 Kun node_pump 轮询窗口)等待。
// 时长 FLOWCORO_RT_LONG_SECONDS(默认 10)。只报分布, 闸门宽松:
// 云 VM / 共享 runner 数字不作硬实时证据, 只看 miss 是否显式计数、
// 网格是否漂移(ticks 与名义拍数对账)。

rt::RtTask kun_like_worker(rt::PeriodicSchedule& sched,
                           rt::JitterRecorder& late_rec,
                           std::atomic<uint64_t>& ticks) {
    while (!co_await rt::stop_requested()) {
        const auto info = co_await rt::periodic_tick(sched);
        if (info.index == 0) break;  // stop 取消
        late_rec.record(info.lateness);
        ticks.fetch_add(1, std::memory_order_relaxed);
    }
}

TEST_CASE(rt_long_run_kun_load) {
    if (!env_flag("FLOWCORO_RT_LONG_RUN")) {
        std::cout << "  [skip] rt_long_run_kun_load "
                     "(FLOWCORO_RT_LONG_RUN=1 to enable)\n";
        return;
    }
    int seconds = 10;
    if (const char* v = std::getenv("FLOWCORO_RT_LONG_SECONDS")) {
        seconds = std::max(2, std::atoi(v));
    }
    rt::PeriodicSchedule ctrl(50ms, rt::MissPolicy::Skip);        // 20Hz 控制
    rt::PeriodicSchedule sim(std::chrono::microseconds(16667),
                             rt::MissPolicy::Skip);               // 60Hz flowsim
    rt::JitterRecorder ctrl_late(100000), sim_late(100000);
    std::atomic<uint64_t> ctrl_ticks{0}, sim_ticks{0};

    rt::RtExecutor exec(rt::RtExecutor::Config{.pin_cpu = -1,
                                               .idle_sleep_us = 0});
    exec.spawn(kun_like_worker(ctrl, ctrl_late, ctrl_ticks), "control20");
    exec.spawn(kun_like_worker(sim, sim_late, sim_ticks), "flowsim60");

    const auto until = steady::now() + std::chrono::seconds(seconds);
    while (steady::now() < until && !exec.is_finished()) {
        exec.run();
        const auto hint = exec.idle_wait_hint(200us);  // Kun node_pump 窗口
        if (hint.count() > 0) std::this_thread::sleep_for(hint);
    }
    exec.request_stop();
    const auto drain_by = steady::now() + 2s;
    while (!exec.is_finished() && steady::now() < drain_by) {
        exec.run();
        if (!exec.has_local_work()) std::this_thread::sleep_for(200us);
    }
    if (!exec.is_finished()) exec.shutdown();

    const auto cr = ctrl_late.report();
    const auto sr = sim_late.report();
    const auto ts = exec.timer_stats();
    auto ms = [](ns x) { return std::chrono::duration<double, std::milli>(x).count(); };
    std::cout << std::fixed << std::setprecision(3)
              << "long-run " << seconds << "s Kun load (20Hz+60Hz, hint<=200us)\n"
              << "  control20 ticks=" << ctrl_ticks.load()
              << " nominal=" << seconds * 20
              << " misses=" << ctrl.stats().misses
              << " skipped=" << ctrl.stats().skipped
              << " late p50=" << ms(cr.p50) << "ms p99=" << ms(cr.p99)
              << "ms p999=" << ms(cr.p999) << "ms max=" << ms(cr.max) << "ms\n"
              << "  flowsim60 ticks=" << sim_ticks.load()
              << " nominal=" << seconds * 60
              << " misses=" << sim.stats().misses
              << " skipped=" << sim.stats().skipped
              << " late p50=" << ms(sr.p50) << "ms p99=" << ms(sr.p99)
              << "ms p999=" << ms(sr.p999) << "ms max=" << ms(sr.max) << "ms\n"
              << "  timer fired=" << ts.fired << " late=" << ts.late
              << " max_lateness=" << ms(ts.max_lateness) << "ms\n";
    TEST_EXPECT_TRUE(exec.is_finished());
    // 网格对账: 执行拍 + 跳过拍 应覆盖名义拍数的绝大部分(漂移会少拍)
    TEST_EXPECT_TRUE(ctrl_ticks.load() + ctrl.stats().skipped >=
                     static_cast<uint64_t>(seconds * 20 * 9 / 10));
    TEST_EXPECT_TRUE(sim_ticks.load() + sim.stats().skipped >=
                     static_cast<uint64_t>(seconds * 60 * 9 / 10));
    TEST_EXPECT_EQ(ctrl_late.dropped(), 0u);
    TEST_EXPECT_EQ(sim_late.dropped(), 0u);
}

int main() {
    TEST_SUITE("flowcoro::rt cycle jitter (CI-safe)");
    flowcoro::test::TestRunner::print_summary();
    return flowcoro::test::TestRunner::all_passed() ? 0 : 1;
}
