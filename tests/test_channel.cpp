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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iostream>
#include <optional>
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

// ---- 2026-12-22 两席评审修复波回归（通道 8.2/8.0 必须改 1-5）----

TEST_CASE(channel_moved_from_is_closed_empty_not_crash) {
    Channel<int> src(4);
    TEST_EXPECT_TRUE(src.try_send(1));
    Channel<int> dst(std::move(src));
    // moved-from：已关闭空通道，全部接口有定义（旧实现 capacity()
    // 空指针解引用实测 segfault 139）
    TEST_EXPECT_EQ(src.capacity(), size_t{0});
    TEST_EXPECT_EQ(src.size(), size_t{0});
    TEST_EXPECT_TRUE(src.is_closed());
    TEST_EXPECT_TRUE(src.drained());
    TEST_EXPECT_FALSE(src.try_send(2));
    TEST_EXPECT_FALSE(src.try_recv().has_value());
    TEST_EXPECT_FALSE(src.close());
    auto st = src.stats();
    TEST_EXPECT_TRUE(st.closed);
    TEST_EXPECT_EQ(st.sent, std::uint64_t{0});
    TEST_EXPECT_FALSE(sync_wait(src.send(3)));
    TEST_EXPECT_FALSE(sync_wait(src.recv()).has_value());
    // 移动目标完整接管原通道
    TEST_EXPECT_EQ(dst.capacity(), size_t{4});
    auto v = dst.try_recv();
    TEST_EXPECT_TRUE(v.has_value() && *v == 1);
    // 移动赋值同样成立，源随之变空
    Channel<int> dst2(1);
    dst2 = std::move(dst);
    TEST_EXPECT_TRUE(dst.is_closed());
    TEST_EXPECT_EQ(dst2.capacity(), size_t{4});
}

TEST_CASE(channel_copy_shares_state_last_handle_destructor_closes) {
    // 拷贝共享同一底层通道，不是复制新通道
    Channel<int> a(2);
    Channel<int> b = a;
    TEST_EXPECT_TRUE(b.try_send(7));
    auto v = a.try_recv();
    TEST_EXPECT_TRUE(v.has_value() && *v == 7);
    TEST_EXPECT_TRUE(b.close());
    TEST_EXPECT_TRUE(a.is_closed());

    // 还有其它句柄存活时，单个句柄析构不关闭
    std::optional<Channel<int>> x;
    x.emplace(1);
    Channel<int> y = *x;
    x.reset();
    TEST_EXPECT_FALSE(y.is_closed());
    TEST_EXPECT_TRUE(y.try_send(1));

    // 最后一个句柄析构自动 close 并唤醒阻塞发送者。
    // 发送协程只在启动时经 holder 调用 send()，之后帧内持有共享
    // 状态保活，holder 析构后不再解引用它。
    std::optional<Channel<int>> holder;
    holder.emplace(1);
    TEST_EXPECT_TRUE(holder->try_send(0));  // 填满
    std::atomic<int> send_rejected{0};
    std::thread sender([&] {
        sync_wait([&]() -> Task<void> {
            if (!co_await holder->send(1)) send_rejected.fetch_add(1);
        }());
    });
    TEST_EXPECT_TRUE(wait_until(
        [&] { return holder->stats().send_waiters == size_t{1}; }));
    holder.reset();  // 最后句柄析构 → close → 发送者明确返回 false
    sender.join();
    TEST_EXPECT_EQ(send_rejected.load(), 1);

    // 同理唤醒阻塞接收者（nullopt 明确退出，不挂死）
    holder.emplace(4);
    std::atomic<int> recv_nulls{0};
    std::thread receiver([&] {
        sync_wait([&]() -> Task<void> {
            auto got = co_await holder->recv();
            if (!got) recv_nulls.fetch_add(1);
        }());
    });
    TEST_EXPECT_TRUE(wait_until(
        [&] { return holder->stats().recv_waiters == size_t{1}; }));
    holder.reset();
    receiver.join();
    TEST_EXPECT_EQ(recv_nulls.load(), 1);
}

TEST_CASE(channel_waiter_destructor_detaches_on_frame_destroy) {
    // 阻塞发送者帧被销毁（Task 丢弃 → 延迟销毁）后节点自摘队，
    // 队列不留悬垂 Waiter*，后续操作不受影响
    auto ch = make_channel<int>(1);
    TEST_EXPECT_TRUE(ch->try_send(0));  // 填满
    {
        auto dropped = ch->send(1);  // 同步跑到挂起点并排队
        TEST_EXPECT_EQ(ch->stats().send_waiters, size_t{1});
    }  // Task 析构 → 帧延迟销毁 → ~Waiter 摘队
    TEST_EXPECT_TRUE(wait_until(
        [&] { return ch->stats().send_waiters == size_t{0}; }));
    TEST_EXPECT_TRUE(ch->stats().waiters_detached >= std::uint64_t{1});
    auto v = ch->try_recv();
    TEST_EXPECT_TRUE(v.has_value() && *v == 0);
    TEST_EXPECT_TRUE(ch->try_send(2));  // 无悬垂队首挡路
    v = ch->try_recv();
    TEST_EXPECT_TRUE(v.has_value() && *v == 2);
    ch->close();

    // 阻塞接收者同理
    auto ch2 = make_channel<int>(4);
    {
        auto dropped = ch2->recv();
        TEST_EXPECT_EQ(ch2->stats().recv_waiters, size_t{1});
    }
    TEST_EXPECT_TRUE(wait_until(
        [&] { return ch2->stats().recv_waiters == size_t{0}; }));
    TEST_EXPECT_TRUE(ch2->stats().waiters_detached >= std::uint64_t{1});
    TEST_EXPECT_TRUE(ch2->try_send(42));
    auto got = sync_wait(ch2->recv());
    TEST_EXPECT_TRUE(got.has_value() && *got == 42);
    ch2->close();

    // 队首发送者被摘队后，队尾发送者成为队首并正常推进
    auto ch3 = make_channel<int>(1);
    TEST_EXPECT_TRUE(ch3->try_send(0));
    std::optional<Task<bool>> front;
    front.emplace(ch3->send(1));  // 队首，挂起
    TEST_EXPECT_EQ(ch3->stats().send_waiters, size_t{1});
    std::atomic<int> behind_ok{0};
    std::thread behind([&] {
        sync_wait([&]() -> Task<void> {
            if (co_await ch3->send(2)) behind_ok.fetch_add(1);
        }());
    });
    TEST_EXPECT_TRUE(wait_until(
        [&] { return ch3->stats().send_waiters == size_t{2}; }));
    front.reset();  // 队首帧销毁摘队
    TEST_EXPECT_TRUE(wait_until(
        [&] { return ch3->stats().send_waiters == size_t{1}; }));
    auto first = sync_wait(ch3->recv());  // 释放空间唤醒新队首
    TEST_EXPECT_TRUE(first.has_value() && *first == 0);
    behind.join();
    TEST_EXPECT_EQ(behind_ok.load(), 1);
    auto second = sync_wait(ch3->recv());
    TEST_EXPECT_TRUE(second.has_value() && *second == 2);
    ch3->close();
}

TEST_CASE(channel_schedule_failure_counts_and_inline_resume_fallback) {
    // 注入 schedule_resume 失败：唤醒不许被吞，计数 + inline
    // resume 兜底，等待者照常推进（共性病①）
    struct FlagGuard {
        FlagGuard() {
            detail::channel_force_schedule_failure().store(
                true, std::memory_order_relaxed);
        }
        ~FlagGuard() {
            detail::channel_force_schedule_failure().store(
                false, std::memory_order_relaxed);
        }
    };

    auto ch = make_channel<int>(4);
    std::atomic<int> received{0};
    std::thread receiver([&] {
        sync_wait([&]() -> Task<void> {
            auto v = co_await ch->recv();
            if (v) received.store(*v);
        }());
    });
    TEST_EXPECT_TRUE(wait_until(
        [&] { return ch->stats().recv_waiters == size_t{1}; }));
    {
        FlagGuard guard;
        TEST_EXPECT_TRUE(ch->try_send(42));  // 唤醒投递被注入失败
    }
    receiver.join();  // inline 兜底已把接收者跑完，不挂死
    TEST_EXPECT_EQ(received.load(), 42);
    TEST_EXPECT_TRUE(ch->stats().wake_schedule_failures >=
                     std::uint64_t{1});
    ch->close();

    // close 唤醒阻塞发送者同样兜底
    auto ch2 = make_channel<int>(1);
    TEST_EXPECT_TRUE(ch2->try_send(0));
    std::atomic<int> rejected{0};
    std::thread sender([&] {
        sync_wait([&]() -> Task<void> {
            if (!co_await ch2->send(1)) rejected.fetch_add(1);
        }());
    });
    TEST_EXPECT_TRUE(wait_until(
        [&] { return ch2->stats().send_waiters == size_t{1}; }));
    {
        FlagGuard guard;
        TEST_EXPECT_TRUE(ch2->close());
    }
    sender.join();
    TEST_EXPECT_EQ(rejected.load(), 1);
    TEST_EXPECT_TRUE(ch2->stats().wake_schedule_failures >=
                     std::uint64_t{1});
}

TEST_CASE(channel_close_race_receivers_all_exit_repeated) {
    // close 竞态：多接收者排队、缓冲仅 1 个元素、随即 close。
    // 恰一人拿到元素、其余明确 nullopt、无人挂死；重复多轮
    // 逼出「队首取空后队尾无人唤醒」的旧窗口。
    constexpr int ROUNDS = 100, RECEIVERS = 4;
    for (int round = 0; round < ROUNDS; ++round) {
        auto ch = make_channel<int>(4);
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
        TEST_EXPECT_EQ(values.load(), 42);
        TEST_EXPECT_EQ(nulls.load(), RECEIVERS - 1);
        TEST_EXPECT_TRUE(ch->drained());
    }
}

TEST_CASE(channel_close_race_accounting_no_loss_repeated) {
    // 生产/消费并发中途 close：成功入队集合 == 收到集合 + 关闭后
    // drain 集合，账目零丢失、零重复；重复多轮。
    constexpr int ROUNDS = 40, PRODUCERS = 3, CONSUMERS = 3, PER = 50;
    for (int round = 0; round < ROUNDS; ++round) {
        auto ch = make_channel<int>(2);
        std::mutex record_mu;
        std::vector<int> sent_ok, received_all;
        std::atomic<int> rejected{0};
        std::vector<std::thread> threads;
        for (int p = 0; p < PRODUCERS; ++p) {
            threads.emplace_back([&, p] {
                sync_wait([&]() -> Task<void> {
                    for (int i = 1; i <= PER; ++i) {
                        const int value = p * PER + i;
                        if (co_await ch->send(value)) {
                            std::lock_guard<std::mutex> lock(record_mu);
                            sent_ok.push_back(value);
                        } else {
                            rejected.fetch_add(1);
                            break;
                        }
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
                        std::lock_guard<std::mutex> lock(record_mu);
                        received_all.push_back(*v);
                    }
                }());
            });
        }
        std::this_thread::sleep_for(
            std::chrono::milliseconds(round % 5));
        ch->close();
        for (auto& t : threads) t.join();
        // 关闭后 drain 残留，一并入账
        while (auto v = ch->try_recv()) received_all.push_back(*v);

        std::sort(sent_ok.begin(), sent_ok.end());
        std::sort(received_all.begin(), received_all.end());
        TEST_EXPECT_TRUE(sent_ok == received_all);
        auto st = ch->stats();
        TEST_EXPECT_EQ(st.sent, std::uint64_t(sent_ok.size()));
        TEST_EXPECT_EQ(st.received, std::uint64_t(received_all.size()));
        TEST_EXPECT_EQ(st.send_rejected_closed,
                       std::uint64_t(rejected.load()));
        TEST_EXPECT_TRUE(ch->drained());
    }
}

TEST_CASE(channel_capacity_one_mpmc_repeated_no_double_resume) {
    // 容量 1 逼出多轮等待/唤醒交错（stale handle 双 resume 的
    // 高发区）：多轮 MPMC 精确账目，ASan/TSan 下同跑。
    constexpr int ROUNDS = 20, PRODUCERS = 4, CONSUMERS = 4, PER = 250;
    constexpr int TOTAL = PRODUCERS * PER;
    long long expected = 0;
    for (int p = 0; p < PRODUCERS; ++p)
        for (int i = 1; i <= PER; ++i) expected += p * PER + i;
    for (int round = 0; round < ROUNDS; ++round) {
        auto ch = make_channel<int>(1);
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
        for (int i = 0; i < PRODUCERS; ++i) threads[i].join();
        TEST_EXPECT_TRUE(wait_until([&] { return got.load() == TOTAL; }));
        ch->close();
        for (size_t i = PRODUCERS; i < threads.size(); ++i)
            threads[i].join();
        TEST_EXPECT_EQ(got.load(), TOTAL);
        TEST_EXPECT_EQ(sum.load(), expected);
        TEST_EXPECT_EQ(send_failures.load(), 0);
    }
}

int main() {
    TEST_SUITE("channel");
    TestRunner::print_summary();
    return TestRunner::all_passed() ? 0 : 1;
}
