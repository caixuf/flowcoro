// flowcoro::rt 周期控制回路延迟 / 抖动 SLO 灯笼。
//
// 测的是「periodic_tick 绝对网格」和「宿主 run() + yield」两条 FlowEngine 式
// 路径的 tick-to-tick 间隔与 stall tardiness。旧版用 sleep_until(origin+
// period*i) 手写网格 —— stall 后过期 deadline 无界 burst 补跑, 已按评审
// 改走 periodic_tick(Skip), 迟到喂未截断的 info.stall_lateness。
//
// CI 阈值刻意宽松: 共享 runner / MinGW 15.6ms 时钟 / sanitizer 都会把抖动拉大。
// 本机隔离核上的更严预算:
//
//   FLOWCORO_RT_SLO_STRICT=1 ctest -R test_rt_latency --output-on-failure
//
// 严格模式默认: 10ms 周期下 p99 tardiness <= 3ms, max <= 15ms,
// p50 tick 间隔落在 [7ms, 13ms]。这仍不是微秒级硬实时宣称, 只是回归闸门。

#include "flowcoro.hpp"
#include "test_framework.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <string_view>
#include <thread>
#include <vector>

using namespace flowcoro;
using namespace std::chrono_literals;

namespace {

using clock = std::chrono::steady_clock;
using ns = std::chrono::nanoseconds;

bool env_flag(const char* name) {
    const char* v = std::getenv(name);
    if (!v || !*v) return false;
    return v[0] == '1' || v[0] == 't' || v[0] == 'T' ||
           v[0] == 'y' || v[0] == 'Y';
}

void print_report(std::string_view tag, const rt::JitterReport& r) {
    std::cout << std::fixed << std::setprecision(3)
              << "  [" << tag << "] n=" << r.n
              << "  p50=" << rt::ns_to_ms(r.p50) << "ms"
              << "  p99=" << rt::ns_to_ms(r.p99) << "ms"
              << "  max=" << rt::ns_to_ms(r.max) << "ms"
              << "  mean=" << rt::ns_to_ms(r.mean) << "ms\n";
}

// 宿主: run() + 睡到 next_timer_deadline(或 1ms 兜底)。不盲睡。
bool drive_with_timers(rt::RtExecutor& exec, clock::time_point wall_deadline) {
    while (!exec.is_finished()) {
        exec.run();
        if (exec.is_finished()) break;
        if (clock::now() > wall_deadline) return false;
        if (exec.has_local_work()) continue;
        if (auto next = exec.next_timer_deadline()) {
            std::this_thread::sleep_until(*next);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    return exec.is_finished();
}

rt::RtTask deadline_slo_worker(rt::PeriodicSchedule& sched,
                               int total_ticks,
                               int warmup,
                               std::vector<ns>& intervals,
                               std::vector<ns>& late) {
    clock::time_point prev{};
    bool have_prev = false;
    for (int i = 1; i <= total_ticks; ++i) {
        const auto info = co_await rt::periodic_tick(sched);
        const auto now = clock::now();
        if (i > warmup) {
            // 真 stall 幅度, 不是 Skip 截断后的 info.lateness
            late.push_back(info.stall_lateness);
            if (have_prev) {
                intervals.push_back(std::chrono::duration_cast<ns>(now - prev));
            }
        }
        have_prev = (i > warmup);
        prev = now;
    }
    co_return;
}

rt::RtTask yield_slo_worker(int total_ticks,
                            int warmup,
                            std::vector<ns>& intervals) {
    clock::time_point prev{};
    bool have_prev = false;
    for (int i = 0; i < total_ticks; ++i) {
        const auto now = clock::now();
        if (i >= warmup && have_prev) {
            intervals.push_back(std::chrono::duration_cast<ns>(now - prev));
        }
        if (i >= warmup) {
            have_prev = true;
            prev = now;
        }
        co_await rt::yield();
    }
    co_return;
}


// 执行率 = 名义时长 / 实际间隔总和。旧默认闸门只看 p50 上限(8x period)
// 与 late p99(200ms): 执行率腰斩(间隔 20ms vs period 10ms)p50=20ms
// 照样绿(复评 P2-14)。新闸门加执行率下限, 腰斩必须红。
double execution_rate(const std::vector<ns>& intervals, ns period) {
    if (intervals.empty() || period.count() <= 0) return 0.0;
    long double sum = 0;
    for (auto v : intervals) sum += static_cast<long double>(v.count());
    if (sum <= 0) return 0.0;
    return static_cast<double>(intervals.size()) *
           static_cast<double>(period.count()) / static_cast<double>(sum);
}

// 双口径: median 执行率(period/p50)抓「典型拍率腰斩」—— 环境 stall
// 不移动 p50, 共享 CI 不 flaky; aggregate 执行率只设灾难下限, 防
// 「p50 健康但总时长翻倍」漏网。严格档(干净机器)双口径都收紧。
// 实测依据: 本机 steal stall 下 aggregate 掉到 0.47 而 p50 仍 10.0ms,
// aggregate 单下限 65% 在共享 runner 上必假红。
bool execution_rate_gate(const std::vector<ns>& intervals, ns period,
                         bool strict) {
    if (intervals.empty()) return false;
    const auto p50 = rt::jitter_report(intervals).p50;
    if (p50.count() <= 0) return false;
    const double median_rate =
        static_cast<double>(period.count()) / static_cast<double>(p50.count());
    const double agg_rate = execution_rate(intervals, period);
    return median_rate >= (strict ? 0.90 : 0.65) &&
           agg_rate >= (strict ? 0.85 : 0.40);
}

void assert_report_ordered(const rt::JitterReport& r) {
    TEST_EXPECT_TRUE(r.n > 0);
    TEST_EXPECT_TRUE(r.p50 <= r.p99);
    TEST_EXPECT_TRUE(r.p99 <= r.max);
}

} // namespace

// ---------------------------------------------------------------------------
// periodic_tick 绝对网格: 记录 tick 间隔与 stall tardiness, 打 CI/严格两套闸。
// ---------------------------------------------------------------------------
TEST_CASE(rt_slo_periodic_tick_deadline_jitter) {
    constexpr auto kPeriod = 10ms;
    constexpr int kWarmup = 5;
    constexpr int kRecorded = 80;
    const int total = kWarmup + kRecorded + 1;  // +1: 间隔比 tardiness 少 1

    std::vector<ns> intervals;
    std::vector<ns> late;
    intervals.reserve(static_cast<std::size_t>(kRecorded));
    late.reserve(static_cast<std::size_t>(kRecorded));

    rt::PeriodicSchedule sched(kPeriod, rt::MissPolicy::Skip);
    rt::RtExecutor exec;
    exec.spawn(deadline_slo_worker(sched, total, kWarmup, intervals, late),
               "slo");

    TEST_EXPECT_TRUE(drive_with_timers(exec, clock::now() + 8s));
    TEST_EXPECT_TRUE(exec.is_finished());
    TEST_EXPECT_TRUE(late.size() >= static_cast<std::size_t>(kRecorded - 2));
    TEST_EXPECT_TRUE(intervals.size() >= static_cast<std::size_t>(kRecorded - 3));

    const auto iv = rt::jitter_report(intervals);
    const auto lt = rt::jitter_report(late);
    std::cout << "rt_slo periodic_tick period=" << kPeriod.count() << "ms"
              << " misses=" << sched.stats().misses
              << " skipped=" << sched.stats().skipped << "\n";
    print_report("interval", iv);
    print_report("late    ", lt);
    assert_report_ordered(iv);
    assert_report_ordered(lt);

    const bool strict = env_flag("FLOWCORO_RT_SLO_STRICT");
    const auto p50_lo = strict ? kPeriod * 7 / 10 : kPeriod / 4;
    const auto p50_hi = strict ? kPeriod * 13 / 10 : kPeriod * 8;
    TEST_EXPECT_TRUE(iv.p50 >= p50_lo);
    TEST_EXPECT_TRUE(iv.p50 <= p50_hi);

    const auto p99_late_lim = strict ? 3ms : 200ms;
    const auto max_late_lim = strict ? 15ms : 500ms;
    TEST_EXPECT_TRUE(lt.p99 <= p99_late_lim);
    TEST_EXPECT_TRUE(lt.max <= max_late_lim);
    // 执行率下限: 只看 p50/late 上限时执行率腰斩照样绿(复评 P2-14)
    const double rate = execution_rate(intervals, kPeriod);
    std::cout << "  execution_rate=" << rate
              << " (agg floor " << (strict ? 0.85 : 0.40) << ", median floor "
              << (strict ? 0.90 : 0.65) << ")\n";
    TEST_EXPECT_TRUE(execution_rate_gate(intervals, kPeriod, strict));
}

// ---------------------------------------------------------------------------
// 宿主按 period sleep_until 调 run(); 任务每 tick yield 一次。测宿主节拍。
// ---------------------------------------------------------------------------
TEST_CASE(rt_slo_host_tick_yield_jitter) {
    constexpr auto kPeriod = 10ms;
    constexpr int kWarmup = 5;
    constexpr int kRecorded = 60;
    const int total = kWarmup + kRecorded + 2;

    std::vector<ns> intervals;
    intervals.reserve(static_cast<std::size_t>(kRecorded));

    rt::RtExecutor exec;
    exec.spawn(yield_slo_worker(total, kWarmup, intervals), "host_tick");

    auto next = clock::now();
    const auto wall = clock::now() + 8s;
    while (!exec.is_finished() && clock::now() < wall) {
        exec.run();
        if (exec.is_finished()) break;
        next += kPeriod;
        const auto now = clock::now();
        if (next > now) std::this_thread::sleep_until(next);
        else next = now;  // 过载: 不堆积
    }
    if (!exec.is_finished()) exec.shutdown();

    TEST_EXPECT_TRUE(exec.is_finished());
    TEST_EXPECT_TRUE(intervals.size() >= static_cast<std::size_t>(kRecorded - 5));

    const auto iv = rt::jitter_report(intervals);
    std::cout << "rt_slo host-tick+yield period=" << kPeriod.count() << "ms\n";
    print_report("interval", iv);
    assert_report_ordered(iv);

    const bool strict = env_flag("FLOWCORO_RT_SLO_STRICT");
    const auto p50_lo = strict ? kPeriod * 7 / 10 : kPeriod / 4;
    const auto p50_hi = strict ? kPeriod * 13 / 10 : kPeriod * 8;
    TEST_EXPECT_TRUE(iv.p50 >= p50_lo);
    TEST_EXPECT_TRUE(iv.p50 <= p50_hi);
    TEST_EXPECT_TRUE(iv.max <= (strict ? 20ms : 500ms));
    const double rate = execution_rate(intervals, kPeriod);
    std::cout << "  execution_rate=" << rate
              << " (agg floor " << (strict ? 0.85 : 0.40) << ", median floor "
              << (strict ? 0.90 : 0.65) << ")\n";
    TEST_EXPECT_TRUE(execution_rate_gate(intervals, kPeriod, strict));
}

TEST_CASE(rt_jitter_report_percentiles) {
    std::vector<ns> s;
    for (int i = 1; i <= 100; ++i) s.emplace_back(std::chrono::milliseconds(i));
    const auto r = rt::jitter_report(s);
    TEST_EXPECT_EQ(r.n, static_cast<std::size_t>(100));
    TEST_EXPECT_EQ(r.max, ns(100ms));
    TEST_EXPECT_TRUE(r.p50 >= ns(50ms) && r.p50 <= ns(51ms));
    TEST_EXPECT_TRUE(r.p99 >= ns(99ms) && r.p99 <= ns(100ms));
    TEST_EXPECT_TRUE(r.mean >= ns(50ms) && r.mean <= ns(51ms));
}


// 闸门真红可证(合成数据, 与机器负载无关): 腰斩执行率在旧 p50 闸门下
// 是绿的, 在执行率下限下必须红; 正常与轻微迟到必须绿。
TEST_CASE(rt_latency_execution_rate_floor_can_fail) {
    const std::vector<ns> halved(80, ns(20ms));   // period 10ms, 实跑 20ms/拍
    const auto iv = rt::jitter_report(halved);
    TEST_EXPECT_TRUE(iv.p50 <= 10ms * 8);         // 旧默认 p50 闸门: 绿(假绿)
    TEST_EXPECT_FALSE(execution_rate_gate(halved, 10ms, false));
    TEST_EXPECT_FALSE(execution_rate_gate(halved, 10ms, true));

    const std::vector<ns> normal(80, ns(10ms));
    TEST_EXPECT_TRUE(execution_rate_gate(normal, 10ms, false));
    TEST_EXPECT_TRUE(execution_rate_gate(normal, 10ms, true));

    const std::vector<ns> slightly_late(80, ns(13ms));  // 77% 执行率
    TEST_EXPECT_TRUE(execution_rate_gate(slightly_late, 10ms, false));
    TEST_EXPECT_FALSE(execution_rate_gate(slightly_late, 10ms, true));

    // 环境 stall 型: p50 健康、aggregate 被 stall 拉低 —— 默认档放行
    // (共享 CI), 严格档必须红(干净机器不该有这种分布)
    std::vector<ns> stall_heavy(70, ns(10ms));
    stall_heavy.insert(stall_heavy.end(), 10, ns(70ms));
    TEST_EXPECT_TRUE(execution_rate_gate(stall_heavy, 10ms, false));
    TEST_EXPECT_FALSE(execution_rate_gate(stall_heavy, 10ms, true));

    TEST_EXPECT_FALSE(execution_rate_gate({}, 10ms, false));
}

int main() {
    TEST_SUITE("flowcoro::rt latency/jitter SLO");
    flowcoro::test::TestRunner::print_summary();
    return flowcoro::test::TestRunner::all_passed() ? 0 : 1;
}
