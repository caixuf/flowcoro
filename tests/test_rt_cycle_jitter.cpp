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
    TEST_EXPECT_TRUE(t2.lateness == 10ms);           // 相对执行网格点 250ms(截断口径)
    TEST_EXPECT_TRUE(t2.stall_lateness == 160ms);   // 真 stall 幅度, 测量喂这个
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
    // 一次 stall 只计一次 miss / 一次 total(旧版 misses=3、total 三倍累加)
    TEST_EXPECT_EQ(sched.stats().misses, 1u);
    TEST_EXPECT_TRUE(sched.stats().total_lateness == 160ms);
    TEST_EXPECT_TRUE(sched.stats().max_lateness == 160ms);
    TEST_EXPECT_TRUE(a.stall_lateness == 160ms);
    TEST_EXPECT_TRUE(sched.next_deadline() == origin + 300ms);
}


// CatchUp 去重按 episode 边界: 补跑途中再发生独立 stall(新网格点在
// episode 起点之后才过期), 必须独立计 miss/total —— 旧 prev_was_catchup
// 去重把第二次 stall 吞掉, 统计骗人(复评 P2-14)。
TEST_CASE(rt_periodic_catchup_second_independent_stall_counted) {
    rt::PeriodicSchedule sched(50ms, rt::MissPolicy::CatchUp, /*max_catchup=*/10);
    const auto origin = steady::time_point{} + 1000s;
    sched.start(origin);
    (void)sched.advance(origin + 50ms);              // idx1 准时
    // stall#1: 卡到 260ms(到期网格 2..5), 补跑 idx2/idx3
    auto a = sched.advance(origin + 260ms);
    TEST_EXPECT_TRUE(a.catchup);
    TEST_EXPECT_EQ(a.index, 2u);
    TEST_EXPECT_EQ(sched.stats().misses, 1u);
    auto b = sched.advance(origin + 260ms);
    TEST_EXPECT_TRUE(b.catchup);
    TEST_EXPECT_EQ(b.index, 3u);
    TEST_EXPECT_EQ(sched.stats().misses, 1u);        // 同 episode 不重复计
    // 补跑途中任务又独立卡 300ms: 下一拍在 560ms 才 advance,
    // 网格 6..11 是 episode#1 起点(260ms)之后才过期的新 stall。
    auto c = sched.advance(origin + 560ms);
    TEST_EXPECT_TRUE(c.catchup);
    TEST_EXPECT_EQ(c.index, 4u);
    TEST_EXPECT_EQ(sched.stats().misses, 2u);        // 独立 stall 独立计数
    TEST_EXPECT_TRUE(sched.stats().total_lateness == 160ms + 360ms);
    TEST_EXPECT_TRUE(sched.stats().max_lateness == 360ms);
    // 同一时刻继续补跑仍属 episode#2, 不再重复计
    auto d = sched.advance(origin + 560ms);
    TEST_EXPECT_TRUE(d.catchup);
    TEST_EXPECT_EQ(d.index, 5u);
    TEST_EXPECT_EQ(sched.stats().misses, 2u);
    TEST_EXPECT_TRUE(sched.stats().total_lateness == 520ms);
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
    TEST_EXPECT_EQ(r.retained, 4u);                  // 百分位背后的样本数明说
    TEST_EXPECT_EQ(r.dropped, 7u);
    TEST_EXPECT_TRUE(r.max == 60ms);                 // max 含被丢样本
    TEST_EXPECT_TRUE(r.min == ns(1000));             // min 全程精确
    // mean 全程精确: (55us + 60ms)/11 ≈ 5.45ms; 旧前缀口径只有 2.5us
    TEST_EXPECT_TRUE(r.mean > 5ms && r.mean < 6ms);
    TEST_EXPECT_EQ(r.histogram[0], 10u);             // <=10us 桶
    TEST_EXPECT_EQ(r.histogram[rt::kJitterBucketCount - 1], 1u);
    TEST_EXPECT_TRUE(r.p50 <= r.p95 && r.p95 <= r.p99 && r.p99 <= r.p999);
}

TEST_CASE(rt_jitter_recorder_no_prefix_bias) {
    // 前缀健康、后面全是 stall: 旧记录器 p50/mean 冻结在前缀假健康,
    // reservoir + 全程聚合必须反映全程(评审: 长跑 p99/mean 冻结)。
    rt::JitterRecorder rec(100);
    for (int i = 0; i < 100; ++i) rec.record(ns(1ms));
    for (int i = 0; i < 9900; ++i) rec.record(ns(10ms));
    const auto r = rec.report();
    TEST_EXPECT_EQ(r.n, 10000u);
    TEST_EXPECT_EQ(r.retained, 100u);
    TEST_EXPECT_EQ(r.dropped, 9900u);
    TEST_EXPECT_TRUE(r.min == ns(1ms));
    TEST_EXPECT_TRUE(r.max == ns(10ms));
    // 全程 mean = (100*1 + 9900*10)/10000 = 9.91ms 精确
    TEST_EXPECT_TRUE(r.mean > ns(9'800'000) && r.mean < ns(10ms));
    TEST_EXPECT_TRUE(r.p50 == ns(10ms));             // 前缀口径会报 1ms
    TEST_EXPECT_TRUE(r.p99 == ns(10ms));
    bool threw = false;
    try { rt::JitterRecorder bad(0); } catch (const std::invalid_argument&) {
        threw = true;
    }
    TEST_EXPECT_TRUE(threw);                         // 零容量显式拒绝
}

TEST_CASE(rt_periodic_validation_and_early_advance) {
    auto throws_invalid = [](auto&& fn) {
        try { fn(); } catch (const std::invalid_argument&) { return true; }
        return false;
    };
    // miss_threshold 宽于 period: Skip 退化无界补跑, 构造期拒绝
    TEST_EXPECT_TRUE(throws_invalid([] {
        rt::PeriodicSchedule s(50ms, rt::MissPolicy::Skip, 3, 100ms);
    }));
    TEST_EXPECT_TRUE(throws_invalid([] {
        rt::PeriodicSchedule s(50ms, rt::MissPolicy::Skip, 3, -1ms);
    }));
    TEST_EXPECT_TRUE(throws_invalid([] {
        rt::PeriodicSchedule s(50ms, rt::MissPolicy::CatchUp, 0);
    }));
    TEST_EXPECT_TRUE(throws_invalid([] { rt::PeriodicSchedule s(0ms); }));
    // 未 start / 提前 advance: 显式抛, 不静默吃拍
    rt::PeriodicSchedule sched(50ms, rt::MissPolicy::Skip);
    const auto origin = steady::time_point{} + 1000s;
    TEST_EXPECT_TRUE(throws_invalid([&] { (void)sched.advance(origin + 50ms); }));
    sched.start(origin);
    TEST_EXPECT_TRUE(throws_invalid([&] { (void)sched.advance(origin + 25ms); }));
    auto t = sched.advance(origin + 50ms);           // 网格点没被提前调用吃掉
    TEST_EXPECT_EQ(t.index, 1u);
    TEST_EXPECT_EQ(sched.stats().ticks, 1u);
}

// 长跑闸门(纯函数, 默认 CI 验): 对真执行比例 + miss 事件数设闸。
// 旧闸门 ticks+skipped>=90% 由 Skip 构造保证恒真 —— 评审实测 flowsim
// 真执行 53% 照样绿; 新闸门对那种跑法必须红。
bool long_run_gate(uint64_t ticks, uint64_t nominal, uint64_t misses) {
    if (nominal == 0) return false;
    if (ticks * 100 < nominal * 90) return false;    // 真执行比例 >= 90%
    if (misses > nominal / 10 + 2) return false;     // miss 事件不过密
    return true;
}

TEST_CASE(rt_long_run_gate_can_fail) {
    TEST_EXPECT_FALSE(long_run_gate(53, 100, 1));    // 评审的 53% 假绿场景
    TEST_EXPECT_FALSE(long_run_gate(89, 100, 0));
    TEST_EXPECT_TRUE(long_run_gate(90, 100, 2));     // 边界
    TEST_EXPECT_TRUE(long_run_gate(99, 100, 1));
    TEST_EXPECT_FALSE(long_run_gate(100, 100, 20));  // 拍没丢但 miss 过密
    TEST_EXPECT_FALSE(long_run_gate(0, 0, 0));
}

// ── stall 注入真 executor 路径(Skip/CatchUp/Report) ─────────────────────
// worker 在第 3 拍真睡 110ms 占住 executor 线程(宿主 stall), 20ms 网格
// 约跳 5 拍。断言用宽界(机器负载只会让 stall 更大, 不会更小)。

rt::RtTask stall_worker(rt::PeriodicSchedule& sched, int total_ticks,
                        std::vector<rt::TickInfo>& infos) {
    for (int i = 1; i <= total_ticks; ++i) {
        infos.push_back(co_await rt::periodic_tick(sched));
        if (i == 3) std::this_thread::sleep_for(110ms);  // 注入 stall
    }
    co_return;
}

bool drive_stall_case(rt::PeriodicSchedule& sched,
                      std::vector<rt::TickInfo>& infos) {
    rt::RtExecutor exec;
    exec.spawn(stall_worker(sched, 12, infos), "stall");
    const auto wall = steady::now() + 8s;
    while (!exec.is_finished() && steady::now() < wall) {
        exec.run();
        const auto hint = exec.idle_wait_hint(200us);
        if (hint.count() > 0) std::this_thread::sleep_for(hint);
    }
    if (!exec.is_finished()) exec.shutdown();
    return exec.is_finished();
}

TEST_CASE(rt_stall_injection_skip_reports_true_stall) {
    rt::PeriodicSchedule sched(20ms, rt::MissPolicy::Skip);
    std::vector<rt::TickInfo> infos;
    TEST_EXPECT_TRUE(drive_stall_case(sched, infos));
    TEST_EXPECT_EQ(infos.size(), 12u);
    const auto& after = infos[3];                    // stall 后第一拍
    TEST_EXPECT_TRUE(after.missed);
    TEST_EXPECT_TRUE(after.skipped_before >= 3u);
    // 截断口径 < period, 真口径 >= 80ms: 两层掩盖拆开给人看
    TEST_EXPECT_TRUE(after.lateness < 20ms);
    TEST_EXPECT_TRUE(after.stall_lateness >= 80ms);
    TEST_EXPECT_TRUE(sched.stats().max_lateness >= 80ms);
    TEST_EXPECT_TRUE(sched.stats().skipped >= 3u);
}

TEST_CASE(rt_stall_injection_catchup_bounded_burst) {
    rt::PeriodicSchedule sched(20ms, rt::MissPolicy::CatchUp, /*max_catchup=*/2);
    std::vector<rt::TickInfo> infos;
    TEST_EXPECT_TRUE(drive_stall_case(sched, infos));
    TEST_EXPECT_EQ(infos.size(), 12u);
    uint64_t max_consecutive_catchup = 0, run = 0;
    for (const auto& in : infos) {
        run = in.catchup ? run + 1 : 0;
        max_consecutive_catchup = std::max(max_consecutive_catchup, run);
    }
    TEST_EXPECT_TRUE(sched.stats().catchups >= 2u);  // 真补跑了
    TEST_EXPECT_TRUE(max_consecutive_catchup <= 2u); // 但 burst 有界
    TEST_EXPECT_TRUE(sched.stats().skipped >= 1u);   // 预算外跳过并计数
    TEST_EXPECT_TRUE(sched.stats().max_lateness >= 80ms);
    for (std::size_t i = 1; i < infos.size(); ++i) {
        TEST_EXPECT_TRUE(infos[i].index > infos[i - 1].index);
    }
}

TEST_CASE(rt_stall_injection_report_callback) {
    rt::PeriodicSchedule sched(20ms, rt::MissPolicy::Report);
    std::vector<rt::TickInfo> reports;
    sched.set_on_miss([&](const rt::TickInfo& info) { reports.push_back(info); });
    std::vector<rt::TickInfo> infos;
    TEST_EXPECT_TRUE(drive_stall_case(sched, infos));
    TEST_EXPECT_TRUE(!reports.empty());
    // 机器负载可能先触发一次环境 miss; 注入 stall 是幅度最大的那次报告
    const auto& worst = *std::max_element(
        reports.begin(), reports.end(),
        [](const rt::TickInfo& a, const rt::TickInfo& b) {
            return a.stall_lateness < b.stall_lateness;
        });
    TEST_EXPECT_TRUE(worst.stall_lateness >= 80ms);  // 回调拿到真幅度
    TEST_EXPECT_TRUE(worst.skipped_before >= 3u);
    TEST_EXPECT_TRUE(sched.stats().misses >= 1u);
}

// ── Kun 负载长跑(默认跳过, FLOWCORO_RT_LONG_RUN=1 开启) ─────────────────
// 负载形状对齐 Kun: 20Hz 控制拍 + 60Hz flowsim 拍同 executor,
// 宿主用 idle_wait_hint(200us 上限, 对齐 Kun node_pump 轮询窗口)等待。
// 时长 FLOWCORO_RT_LONG_SECONDS(默认 10)。闸门对真执行比例
// (ticks/nominal >= 90%)与 miss 事件密度设闸, 能真失败 —— 旧闸门
// ticks+skipped>=90% 由 Skip 构造保证恒真, 已废(只留作漂移对账打印)。
// 闸门真红证明: FLOWCORO_RT_LONG_STALL_MS=500 FLOWCORO_RT_LONG_SECONDS=3
// 宿主中途真睡 500ms 不 tick, 执行比例掉到 ~83%, 本用例必须红。
// 云 VM / 共享 runner 数字不作硬实时证据, 抖动注明机器负载不美化。

rt::RtTask kun_like_worker(rt::PeriodicSchedule& sched,
                           rt::JitterRecorder& late_rec,
                           std::atomic<uint64_t>& ticks) {
    while (!co_await rt::stop_requested()) {
        const auto info = co_await rt::periodic_tick(sched);
        if (info.index == 0) break;  // stop 取消
        late_rec.record(info.stall_lateness);  // 真幅度, 非 Skip 截断值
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

    int stall_ms = 0;
    if (const char* v = std::getenv("FLOWCORO_RT_LONG_STALL_MS")) {
        stall_ms = std::max(0, std::atoi(v));
    }
    const auto start = steady::now();
    const auto until = start + std::chrono::seconds(seconds);
    bool stalled = false;
    while (steady::now() < until && !exec.is_finished()) {
        if (stall_ms > 0 && !stalled &&
            steady::now() > start + std::chrono::seconds(seconds) / 2) {
            std::this_thread::sleep_for(std::chrono::milliseconds(stall_ms));
            stalled = true;  // 宿主 stall 注入: 闸门真红证明用
            continue;
        }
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
    // 真闸门: 真执行比例 + miss 密度(Skip 跳掉的拍不算执行)
    const uint64_t ctrl_nominal = static_cast<uint64_t>(seconds * 20);
    const uint64_t sim_nominal = static_cast<uint64_t>(seconds * 60);
    std::cout << "  executed ratio control="
              << (100.0 * ctrl_ticks.load() / ctrl_nominal) << "% flowsim="
              << (100.0 * sim_ticks.load() / sim_nominal) << "%"
              << " (gate >=90%; stall_injected=" << stall_ms << "ms)\n";
    TEST_EXPECT_TRUE(long_run_gate(ctrl_ticks.load(), ctrl_nominal,
                                   ctrl.stats().misses));
    TEST_EXPECT_TRUE(long_run_gate(sim_ticks.load(), sim_nominal,
                                   sim.stats().misses));
    // 漂移对账(非闸门): 执行+跳过 应覆盖名义拍数, 少了说明网格漂移
    TEST_EXPECT_TRUE(ctrl_ticks.load() + ctrl.stats().skipped >=
                     ctrl_nominal * 9 / 10);
    TEST_EXPECT_TRUE(sim_ticks.load() + sim.stats().skipped >=
                     sim_nominal * 9 / 10);
    TEST_EXPECT_EQ(ctrl_late.dropped(), 0u);
    TEST_EXPECT_EQ(sim_late.dropped(), 0u);
}

int main() {
    TEST_SUITE("flowcoro::rt cycle jitter (CI-safe)");
    flowcoro::test::TestRunner::print_summary();
    return flowcoro::test::TestRunner::all_passed() ? 0 : 1;
}
