/**
 * @file test_channel.cpp
 * @brief Channel（协程通道）语义契约回归测试，2026-12-22 通道模块优化。
 *
 * 覆盖旧实现的三个静默缺陷：
 *   1. recv 取走元素后不唤醒排队发送者 → 发送者静默挂死；
 *   2. send/recv 被唤醒后竞态落败直接虚假失败（send 返回 false /
 *      recv 返回 nullopt 冒充关闭）→ 消息静默丢失；
 *   3. 后到者插队、close 持锁 resume、满/关拒绝无计数不可观测。
 * 契约：send false ⇔ 已关闭；recv nullopt ⇔ 已关闭且取空；
 * 拒绝一律计数（stats()）。
 */

#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>
#include <vector>

#include "../include/flowcoro.hpp"
#include "test_framework.h"

using namespace flowcoro;
using namespace flowcoro::test;

namespace {

bool wait_until(const std::function<bool()>& pred, int timeout_ms = 5000) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return pred();
}

}  // namespace

TEST_CASE(channel_try_send_recv_stats_and_close_idempotent) {
    auto ch = make_channel<int>(2);
    TEST_EXPECT_TRUE(ch->try_send(1));
    TEST_EXPECT_TRUE(ch->try_send(2));
    TEST_EXPECT_FALSE(ch->try_send(3));  // 满拒绝，计数
    auto v = ch->try_recv();
    TEST_EXPECT_TRUE(v.has_value() && *v == 1);
    TEST_EXPECT_TRUE(ch->try_send(3));

    auto st = ch->stats();
    TEST_EXPECT_EQ(st.sent, std::uint64_t{3});
    TEST_EXPECT_EQ(st.received, std::uint64_t{1});
    TEST_EXPECT_EQ(st.send_rejected_full, std::uint64_t{1});
    TEST_EXPECT_EQ(st.high_watermark, size_t{2});
    TEST_EXPECT_EQ(st.size, size_t{2});
    TEST_EXPECT_FALSE(st.closed);

    TEST_EXPECT_TRUE(ch->close());    // 首次关闭
    TEST_EXPECT_FALSE(ch->close());   // 幂等
    TEST_EXPECT_FALSE(ch->try_send(4));
    // drain：关闭后缓冲仍可取完
    v = ch->try_recv();
    TEST_EXPECT_TRUE(v.has_value() && *v == 2);
    v = ch->try_recv();
    TEST_EXPECT_TRUE(v.has_value() && *v == 3);
    TEST_EXPECT_TRUE(ch->drained());
    v = ch->try_recv();
    TEST_EXPECT_FALSE(v.has_value());
    st = ch->stats();
    TEST_EXPECT_EQ(st.send_rejected_closed, std::uint64_t{1});
    TEST_EXPECT_EQ(st.recv_rejected_empty, std::uint64_t{1});
}

TEST_CASE(channel_backpressure_producer_consumer_no_loss) {
    auto ch = make_channel<int>(2);  // 小容量逼出背压挂起/唤醒链
    constexpr int N = 2000;
    std::atomic<long long> sum{0};
    std::atomic<int> got{0};
    std::thread producer([&] {
        sync_wait([&]() -> Task<void> {
            for (int i = 1; i <= N; ++i) {
                bool ok = co_await ch->send(i);
                if (!ok) break;
            }
            ch->close();
        }());
    });
    std::thread consumer([&] {
        sync_wait([&]() -> Task<void> {
            for (;;) {
                auto v = co_await ch->recv();
                if (!v) break;
                sum.fetch_add(*v);
                got.fetch_add(1);
            }
        }());
    });
    producer.join();
    consumer.join();
    TEST_EXPECT_EQ(got.load(), N);
    TEST_EXPECT_EQ(sum.load(), 1LL * N * (N + 1) / 2);
    auto st = ch->stats();
    TEST_EXPECT_EQ(st.sent, std::uint64_t{N});
    TEST_EXPECT_EQ(st.received, std::uint64_t{N});
    TEST_EXPECT_EQ(st.send_rejected_closed, std::uint64_t{0});
    TEST_EXPECT_TRUE(ch->drained());
}

TEST_CASE(channel_mpmc_coroutines_no_loss_no_spurious_failure) {
    auto ch = make_channel<int>(8);
    constexpr int PRODUCERS = 4, CONSUMERS = 4, PER = 1000;
    constexpr int TOTAL = PRODUCERS * PER;
    std::atomic<long long> sum{0};
    std::atomic<int> got{0};
    std::atomic<int> send_failures{0};
    std::vector<std::thread> threads;
    for (int p = 0; p < PRODUCERS; ++p) {
        threads.emplace_back([&, p] {
            sync_wait([&]() -> Task<void> {
                for (int i = 1; i <= PER; ++i) {
                    if (!co_await ch->send(p * PER + i))
                        send_failures.fetch_add(1);
                }
            }());
        });
    }
    for (int c = 0; c < CONSUMERS; ++c) {
        threads.emplace_back([&] {
            sync_wait([&]() -> Task<void> {
                for (;;) {
                    auto v = co_await ch->recv();
                    if (!v) break;
                    sum.fetch_add(*v);
                    got.fetch_add(1);
                }
            }());
        });
    }
    // 等生产者全部完成再关闭（消费者靠 nullopt 退出）
    for (int i = 0; i < PRODUCERS; ++i) threads[i].join();
    TEST_EXPECT_TRUE(wait_until([&] { return got.load() == TOTAL; }));
    ch->close();
    for (size_t i = PRODUCERS; i < threads.size(); ++i) threads[i].join();

    long long expected = 0;
    for (int p = 0; p < PRODUCERS; ++p)
        for (int i = 1; i <= PER; ++i) expected += p * PER + i;
    TEST_EXPECT_EQ(got.load(), TOTAL);
    TEST_EXPECT_EQ(sum.load(), expected);
    TEST_EXPECT_EQ(send_failures.load(), 0);  // 无虚假失败
    auto st = ch->stats();
    TEST_EXPECT_EQ(st.sent, std::uint64_t{TOTAL});
    TEST_EXPECT_EQ(st.received, std::uint64_t{TOTAL});
}

TEST_CASE(channel_close_wakes_blocked_senders_explicitly) {
    auto ch = make_channel<int>(1);
    TEST_EXPECT_TRUE(ch->try_send(0));  // 填满
    constexpr int SENDERS = 3;
    std::atomic<int> rejected{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < SENDERS; ++i) {
        threads.emplace_back([&, i] {
            sync_wait([&]() -> Task<void> {
                if (!co_await ch->send(i + 1)) rejected.fetch_add(1);
            }());
        });
    }
    TEST_EXPECT_TRUE(wait_until(
        [&] { return ch->stats().send_waiters == size_t{SENDERS}; }));
    TEST_EXPECT_TRUE(ch->close());
    for (auto& t : threads) t.join();
    TEST_EXPECT_EQ(rejected.load(), SENDERS);
    TEST_EXPECT_EQ(ch->stats().send_rejected_closed,
                   std::uint64_t{SENDERS});
    // 缓冲元素仍可 drain
    auto v = ch->try_recv();
    TEST_EXPECT_TRUE(v.has_value() && *v == 0);
    TEST_EXPECT_TRUE(ch->drained());
}

TEST_CASE(channel_close_wakes_blocked_receivers_with_drain) {
    auto ch = make_channel<int>(4);
    constexpr int RECEIVERS = 3;
    std::atomic<int> values{0};
    std::atomic<int> nulls{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < RECEIVERS; ++i) {
        threads.emplace_back([&] {
            sync_wait([&]() -> Task<void> {
                auto v = co_await ch->recv();
                if (v) values.fetch_add(*v);
                else nulls.fetch_add(1);
            }());
        });
    }
    TEST_EXPECT_TRUE(wait_until(
        [&] { return ch->stats().recv_waiters == size_t{RECEIVERS}; }));
    TEST_EXPECT_TRUE(ch->try_send(42));
    TEST_EXPECT_TRUE(ch->close());
    for (auto& t : threads) t.join();
    // 恰一人拿到 42，其余明确 nullopt，无人挂死
    TEST_EXPECT_EQ(values.load(), 42);
    TEST_EXPECT_EQ(nulls.load(), RECEIVERS - 1);
    TEST_EXPECT_TRUE(ch->drained());
}

TEST_CASE(channel_sender_fifo_fairness) {
    auto ch = make_channel<int>(1);
    TEST_EXPECT_TRUE(ch->try_send(0));
    std::vector<int> order;
    std::mutex order_mu;
    std::vector<std::thread> threads;
    for (int i = 1; i <= 3; ++i) {
        threads.emplace_back([&, i] {
            sync_wait([&]() -> Task<void> {
                co_await ch->send(i);
                std::lock_guard<std::mutex> lock(order_mu);
                order.push_back(i);
            }());
        });
        // 确保按 1,2,3 顺序入队后再起下一个
        TEST_EXPECT_TRUE(wait_until(
            [&] { return ch->stats().send_waiters == size_t(i); }));
    }
    // 逐个 drain，发送者应按 FIFO 顺序完成入队
    for (int i = 0; i < 4; ++i) {
        auto v = sync_wait(ch->recv());
        TEST_EXPECT_TRUE(v.has_value() && *v == i);
    }
    for (auto& t : threads) t.join();
    TEST_EXPECT_EQ(order.size(), size_t{3});
    if (order.size() == 3) {
        TEST_EXPECT_EQ(order[0], 1);
        TEST_EXPECT_EQ(order[1], 2);
        TEST_EXPECT_EQ(order[2], 3);
    }
}

int main() {
    TEST_SUITE("channel");
    TestRunner::print_summary();
    return TestRunner::all_passed() ? 0 : 1;
}
