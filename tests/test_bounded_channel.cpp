/**
 * @file test_bounded_channel.cpp
 * @brief BoundedChannel 回归测试：容量硬上界 / MPMC 无丢失无重复 / close 语义。
 *
 * 设计意图（配合 TSAN/ASAN 跑）：
 *   - BoundedChannel 是自研的 Vyukov 有界 MPMC 环，唯一的新算法风险点。
 *     这里用「N 生产 + M 消费 + sum/count 不变量」压它，并额外用一个监控线程
 *     持续采样 size()，断言**任何时刻** size() <= capacity()（有界性的硬承诺）。
 *   - 覆盖非 trivially-copyable 载荷（std::string）：slot 是裸存储 + 手工
 *     构造/析构，最容易出悬垂或重复析构的地方。
 */

#include <atomic>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "flowcoro/bounded_channel.h"
#include "test_framework.h"

using namespace flowcoro;
using namespace flowcoro::test;

// 不可拷贝、不可移动：环地址即身份，不存在 moved-from 状态
// （2026-12-22 评审修复波明示，与 Channel 句柄语义区分）。
static_assert(!std::is_copy_constructible_v<BoundedChannel<int>>);
static_assert(!std::is_copy_assignable_v<BoundedChannel<int>>);
static_assert(!std::is_move_constructible_v<BoundedChannel<int>>);
static_assert(!std::is_move_assignable_v<BoundedChannel<int>>);

namespace {

// 生产者：claim 全局游标拿到唯一下标，直到超出 total。
void push_worker(BoundedChannel<int>& ch,
                 std::atomic<size_t>& cursor,
                 size_t total) {
    for (;;) {
        const size_t idx = cursor.fetch_add(1, std::memory_order_relaxed);
        if (idx >= total) break;
        const int value = static_cast<int>(idx + 1);
        // 满时自旋重试，保证不丢数据（压的是有界队列的正确性，不是丢弃策略）
        while (!ch.try_push(value)) {
            std::this_thread::yield();
        }
    }
}

void pop_worker(BoundedChannel<int>& ch,
                std::atomic<long long>& sum,
                std::atomic<size_t>& count,
                std::atomic<size_t>& producers_done,
                size_t expected_total) {
    int v = 0;
    for (;;) {
        if (ch.try_pop(v)) {
            sum.fetch_add(v, std::memory_order_relaxed);
            const size_t c = count.fetch_add(1, std::memory_order_relaxed) + 1;
            if (c >= expected_total) return;
        } else if (producers_done.load(std::memory_order_acquire) >= 1 &&
                   count.load(std::memory_order_relaxed) >= expected_total) {
            return;
        } else {
            std::this_thread::yield();
        }
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// 基础语义
// ---------------------------------------------------------------------------

TEST_CASE(bounded_channel_capacity_is_rounded_up_to_power_of_two) {
    std::cout << "\n=== capacity 向上取 2 的幂 ===\n";
    BoundedChannel<int> c(10000);
    TEST_EXPECT_EQ(c.capacity(), static_cast<size_t>(16384));
    TEST_EXPECT_EQ(c.size(), static_cast<size_t>(0));
    TEST_EXPECT_TRUE(c.empty());
    TEST_EXPECT_FALSE(c.is_closed());

    BoundedChannel<int> exact(1024);
    TEST_EXPECT_EQ(exact.capacity(), static_cast<size_t>(1024));

    bool threw = false;
    try {
        BoundedChannel<int> bad(0);
        (void)bad;
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    TEST_EXPECT_TRUE(threw);
}

TEST_CASE(bounded_channel_fifo_and_full_empty_semantics) {
    std::cout << "\n=== FIFO 顺序 + 满/空语义 ===\n";
    BoundedChannel<int> c(4);
    TEST_EXPECT_EQ(c.capacity(), static_cast<size_t>(4));

    for (int i = 1; i <= 4; ++i) {
        TEST_EXPECT_TRUE(c.try_push(i));
    }
    TEST_EXPECT_EQ(c.size(), static_cast<size_t>(4));

    // 满：push 必须失败，且不消费传入值
    TEST_EXPECT_FALSE(c.try_push(99));
    TEST_EXPECT_EQ(c.size(), static_cast<size_t>(4));

    // FIFO 出队
    int v = -1;
    for (int i = 1; i <= 4; ++i) {
        TEST_EXPECT_TRUE(c.try_pop(v));
        TEST_EXPECT_EQ(v, i);
    }
    TEST_EXPECT_EQ(c.size(), static_cast<size_t>(0));

    // 空：pop 失败且不修改 out
    v = 12345;
    TEST_EXPECT_FALSE(c.try_pop(v));
    TEST_EXPECT_EQ(v, 12345);

    // 空位可复用（环回：确认 sequence 前进一整轮后 slot 被正确交还）
    for (int round = 0; round < 3; ++round) {
        for (int i = 0; i < 4; ++i) TEST_EXPECT_TRUE(c.try_push(round * 10 + i));
        for (int i = 0; i < 4; ++i) {
            TEST_EXPECT_TRUE(c.try_pop(v));
            TEST_EXPECT_EQ(v, round * 10 + i);
        }
    }
}

TEST_CASE(bounded_channel_close_semantics) {
    std::cout << "\n=== close 语义 ===\n";
    BoundedChannel<int> c(8);
    TEST_EXPECT_TRUE(c.try_push(1));
    TEST_EXPECT_TRUE(c.try_push(2));

    c.close();
    TEST_EXPECT_TRUE(c.is_closed());

    // close 后拒绝新元素
    TEST_EXPECT_FALSE(c.try_push(3));

    // 已有元素仍可 drain 干净
    int v = 0;
    TEST_EXPECT_TRUE(c.try_pop(v));
    TEST_EXPECT_EQ(v, 1);
    TEST_EXPECT_TRUE(c.try_pop(v));
    TEST_EXPECT_EQ(v, 2);
    TEST_EXPECT_FALSE(c.try_pop(v));

    // close 幂等
    c.close();
    TEST_EXPECT_TRUE(c.is_closed());
}

TEST_CASE(bounded_channel_string_payload_move_semantics) {
    std::cout << "\n=== std::string 载荷（非 trivially copyable）===\n";
    BoundedChannel<std::string> c(8);
    TEST_EXPECT_EQ(c.capacity(), static_cast<size_t>(8));

    const std::string long_payload(4096, 'x');
    TEST_EXPECT_TRUE(c.try_push(long_payload));
    TEST_EXPECT_TRUE(c.try_push(std::string("short")));

    std::string out;
    TEST_EXPECT_TRUE(c.try_pop(out));
    TEST_EXPECT_EQ(out.size(), long_payload.size());
    TEST_EXPECT_TRUE(out == long_payload);
    TEST_EXPECT_TRUE(c.try_pop(out));
    TEST_EXPECT_TRUE(out == std::string("short"));

    // 多轮复用，确认 slot 里的对象被析构/重建而不是被复用出脏值
    for (int round = 0; round < 200; ++round) {
        const std::string s = "round-" + std::to_string(round) + "-" + std::string(64, 'y');
        TEST_EXPECT_TRUE(c.try_push(s));
        std::string got;
        TEST_EXPECT_TRUE(c.try_pop(got));
        TEST_EXPECT_TRUE(got == s);
    }
    TEST_EXPECT_EQ(c.size(), static_cast<size_t>(0));
}

// ---------------------------------------------------------------------------
// MPMC 压测
// ---------------------------------------------------------------------------

TEST_CASE(bounded_channel_mpmc_stress_no_loss_capacity_hard_bound) {
    std::cout << "\n=== MPMC 压测：4 生产 x 4 消费，容量硬上界 ===\n";
    constexpr size_t PRODUCERS = 4;
    constexpr size_t CONSUMERS = 4;
    constexpr size_t TOTAL = 200000;
    constexpr size_t CAPACITY = 1024;

    BoundedChannel<int> ch(CAPACITY);
    std::atomic<size_t> cursor{0};
    std::atomic<size_t> producers_done{0};
    std::atomic<long long> sum{0};
    std::atomic<size_t> count{0};
    std::atomic<bool> stop_monitor{false};
    std::atomic<size_t> max_observed_size{0};

    const long long expected_sum =
        static_cast<long long>(TOTAL) * static_cast<long long>(TOTAL + 1) / 2;

    // 监控线程：持续采样 size()，验证有界性承诺
    std::thread monitor([&] {
        while (!stop_monitor.load(std::memory_order_acquire)) {
            const size_t s = ch.size();
            size_t prev = max_observed_size.load(std::memory_order_relaxed);
            while (s > prev &&
                   !max_observed_size.compare_exchange_weak(
                       prev, s, std::memory_order_relaxed)) {
            }
        }
    });

    std::vector<std::thread> threads;
    threads.reserve(PRODUCERS + CONSUMERS);
    for (size_t i = 0; i < PRODUCERS; ++i) {
        threads.emplace_back([&] {
            push_worker(ch, cursor, TOTAL);
            producers_done.fetch_add(1, std::memory_order_release);
        });
    }
    for (size_t i = 0; i < CONSUMERS; ++i) {
        threads.emplace_back(pop_worker, std::ref(ch), std::ref(sum),
                             std::ref(count), std::ref(producers_done), TOTAL);
    }
    for (auto& t : threads) {
        if (t.joinable()) t.join();
    }
    stop_monitor.store(true, std::memory_order_release);
    if (monitor.joinable()) monitor.join();

    const size_t got = count.load(std::memory_order_acquire);
    const long long got_sum = sum.load(std::memory_order_acquire);
    const size_t peak = max_observed_size.load();

    std::cout << "  produced=" << TOTAL << " consumed=" << got
              << " sum=" << got_sum << " expected_sum=" << expected_sum
              << " peak_size=" << peak << " capacity=" << ch.capacity() << "\n";

    TEST_EXPECT_EQ(got, TOTAL);
    TEST_EXPECT_EQ(got_sum, expected_sum);
    TEST_EXPECT_EQ(ch.size(), static_cast<size_t>(0));
    // 有界性硬承诺：任何时刻不得超过 capacity
    TEST_EXPECT_TRUE(peak <= ch.capacity());
}

// ---------------------------------------------------------------------------
// 2026-12-22 通道优化：可观测计数 / 载荷回收 / 析构残留 / close 竞态
// ---------------------------------------------------------------------------

TEST_CASE(bounded_channel_stats_rejections_are_counted) {
    BoundedChannel<int, true> c(2);  // TrackWatermark opt-in
    TEST_EXPECT_TRUE(c.try_push(1));
    TEST_EXPECT_TRUE(c.try_push(2));
    TEST_EXPECT_FALSE(c.try_push(3));  // 满拒绝
    TEST_EXPECT_FALSE(c.try_push(4));
    int v = 0;
    TEST_EXPECT_TRUE(c.try_pop(v));
    TEST_EXPECT_TRUE(c.close());    // 首次关闭返回 true
    TEST_EXPECT_FALSE(c.close());   // 幂等
    TEST_EXPECT_FALSE(c.try_push(5));  // 关闭拒绝
    auto st = c.stats();
    TEST_EXPECT_EQ(st.pushed, std::uint64_t{2});
    TEST_EXPECT_EQ(st.popped, std::uint64_t{1});
    TEST_EXPECT_EQ(st.rejected_full, std::uint64_t{2});
    TEST_EXPECT_EQ(st.rejected_closed, std::uint64_t{1});
    TEST_EXPECT_EQ(st.high_watermark, size_t{2});
    TEST_EXPECT_TRUE(c.try_pop(v) && v == 2);
    TEST_EXPECT_TRUE(c.drained());
}

TEST_CASE(bounded_channel_capacity_one_is_promoted_to_two) {
    // Vyukov sequence 在容量 1 时满/空不可区分，旧实现会覆盖未消费
    // 元素。契约：最小实际容量 2。
    BoundedChannel<int> c(1);
    TEST_EXPECT_EQ(c.capacity(), size_t{2});
    TEST_EXPECT_TRUE(c.try_push(10));
    TEST_EXPECT_TRUE(c.try_push(20));
    TEST_EXPECT_FALSE(c.try_push(30));
    int v = 0;
    TEST_EXPECT_TRUE(c.try_pop(v) && v == 10);
    TEST_EXPECT_TRUE(c.try_pop(v) && v == 20);
    TEST_EXPECT_FALSE(c.try_pop(v));
}

TEST_CASE(bounded_channel_recoverable_push_preserves_payload_on_reject) {
    BoundedChannel<std::string> c(2);
    std::string a = "first-payload-long-enough-to-allocate";
    TEST_EXPECT_TRUE(c.try_push_recoverable(a));
    std::string a2 = "second-slot-filler-payload-allocates";
    TEST_EXPECT_TRUE(c.try_push_recoverable(a2));
    std::string b = "second-payload-must-survive-rejection";
    TEST_EXPECT_FALSE(c.try_push_recoverable(b));  // 满：不 move 入参
    TEST_EXPECT_TRUE(b == "second-payload-must-survive-rejection");
    std::string out;
    TEST_EXPECT_TRUE(c.try_pop(out));
    TEST_EXPECT_TRUE(c.try_push_recoverable(b));  // 重试成功才 move
    TEST_EXPECT_TRUE(c.try_pop(out));  // a2
    TEST_EXPECT_TRUE(c.try_pop(out));  // b
    TEST_EXPECT_TRUE(out == "second-payload-must-survive-rejection");
    c.close();
    std::string d = "closed-reject-keeps-payload";
    TEST_EXPECT_FALSE(c.try_push_recoverable(d));
    TEST_EXPECT_TRUE(d == "closed-reject-keeps-payload");
}

namespace {
struct TrackedPayload {
    static inline std::atomic<int> alive{0};
    int id;
    explicit TrackedPayload(int i = 0) : id(i) { alive.fetch_add(1); }
    TrackedPayload(TrackedPayload&& o) noexcept : id(o.id) {
        alive.fetch_add(1);
    }
    TrackedPayload& operator=(TrackedPayload&& o) noexcept {
        id = o.id;
        return *this;
    }
    ~TrackedPayload() { alive.fetch_sub(1); }
};
}  // namespace

TEST_CASE(bounded_channel_destructor_destroys_residual_elements) {
    TrackedPayload::alive.store(0);
    {
        BoundedChannel<TrackedPayload> c(8);
        for (int i = 0; i < 5; ++i) TEST_EXPECT_TRUE(c.try_push(TrackedPayload(i)));
        TrackedPayload out;
        TEST_EXPECT_TRUE(c.try_pop(out));
        // 环中残留 4 个 + out 1 个
        TEST_EXPECT_EQ(TrackedPayload::alive.load(), 5);
    }  // 析构必须析构残留 4 个，不泄漏
    TEST_EXPECT_EQ(TrackedPayload::alive.load(), 0);
}

TEST_CASE(bounded_channel_close_race_no_silent_loss) {
    // 生产者与 close 并发：成功入队的元素必须全部可取走（in-flight
    // 落地不丢），拒绝必须计数。账目：popped == pushed（静默后）。
    BoundedChannel<int> ch(64);
    constexpr int PRODUCERS = 4;
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    for (int p = 0; p < PRODUCERS; ++p) {
        threads.emplace_back([&, p] {
            int seq = 0;
            while (!stop.load(std::memory_order_acquire)) {
                ch.try_push(p * 100000000 + (++seq));
            }
            // close 后再推几次，确保 rejected_closed 路径被覆盖
            for (int i = 0; i < 10; ++i) ch.try_push(-1);
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    TEST_EXPECT_TRUE(ch.close());
    stop.store(true, std::memory_order_release);
    for (auto& t : threads) t.join();

    auto st = ch.stats();
    std::uint64_t drained_count = 0;
    int v = 0;
    while (ch.try_pop(v)) ++drained_count;
    auto st2 = ch.stats();
    std::cout << "  close-race pushed=" << st.pushed
              << " rejected_full=" << st.rejected_full
              << " rejected_closed=" << st2.rejected_closed
              << " drained=" << drained_count << "\n";
    TEST_EXPECT_EQ(drained_count, st.pushed);       // 无静默丢失
    TEST_EXPECT_EQ(st2.popped, st.pushed);
    TEST_EXPECT_TRUE(st2.rejected_closed >=
                     std::uint64_t{PRODUCERS * 10});
    TEST_EXPECT_TRUE(ch.drained());
}

TEST_CASE(bounded_channel_mpmc_small_capacity_contention) {
    // 小容量高争用：4P4C cap=16，sum/count 不变量
    BoundedChannel<int> ch(16);
    constexpr size_t TOTAL = 200000;
    std::atomic<size_t> cursor{0};
    std::atomic<size_t> producers_done{0};
    std::atomic<long long> sum{0};
    std::atomic<size_t> count{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&] {
            push_worker(ch, cursor, TOTAL);
            producers_done.fetch_add(1, std::memory_order_release);
        });
    }
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back(pop_worker, std::ref(ch), std::ref(sum),
                             std::ref(count), std::ref(producers_done), TOTAL);
    }
    for (auto& t : threads) t.join();
    TEST_EXPECT_EQ(count.load(), TOTAL);
    TEST_EXPECT_EQ(sum.load(),
                   static_cast<long long>(TOTAL) * (TOTAL + 1) / 2);
    auto st = ch.stats();
    TEST_EXPECT_EQ(st.pushed, std::uint64_t{TOTAL});
    TEST_EXPECT_EQ(st.popped, std::uint64_t{TOTAL});
    std::cout << "  small-cap rejected_full(retries)=" << st.rejected_full
              << "\n";
}

int main() {
    TEST_SUITE("bounded_channel");
    TestRunner::print_summary();
    return TestRunner::all_passed() ? 0 : 1;
}
