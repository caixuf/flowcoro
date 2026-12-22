/**
 * @file test_core_fix2.cpp
 * @brief 核心调度第二轮修复回归（fix2/core-20261222）。
 *
 * 覆盖复评 P1-1 when_any caller 取消/销毁、P1-2 run_until_complete
 * + AsyncPromise/LazyTask 统一协议、P1-3 Bus 消息拷贝异常、
 * P2-10 restart/shutdown 串行化 + yield 结果存回。
 * 退出类用例（caller cancel/destroy）由外部连跑 30 次验证。
 */
#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "flowcoro.hpp"
#include "flowcoro/coroutine_task.h"
#include "test_framework.h"

using namespace flowcoro;
using namespace flowcoro::test;
using namespace std::chrono;

namespace {

bool wait_until(std::atomic<bool>& flag, milliseconds timeout) {
    auto deadline = steady_clock::now() + timeout;
    while (steady_clock::now() < deadline) {
        if (flag.load()) return true;
        std::this_thread::sleep_for(milliseconds(2));
    }
    return flag.load();
}

struct Guard {
    std::atomic<bool>* flag;
    explicit Guard(std::atomic<bool>* f) : flag(f) {}
    ~Guard() { flag->store(true); }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
};

Task<int> slow_child(std::atomic<bool>& side_effect,
                     std::atomic<bool>& cleaned, milliseconds d) {
    Guard guard(&cleaned);
    co_await ClockAwaiter(d);
    side_effect.store(true);
    co_return 1;
}

Task<std::size_t> when_any_outer(Task<int> a, Task<int> b) {
    auto r = co_await when_any(std::move(a), std::move(b));
    co_return r.first;
}

Task<int> delayed_value(std::atomic<bool>& done, milliseconds d, int v) {
    co_await ClockAwaiter(d);
    done.store(true);
    co_return v;
}

Task<int> throwing_task(std::atomic<bool>& done) {
    co_await ClockAwaiter(milliseconds(20));
    done.store(true);
    throw std::runtime_error("boom-run-until");
}

Task<int> promise_waiter(AsyncPromise<int>& p) {
    int v = co_await p;
    co_return v;
}

std::atomic<int> lazy_run_count{0};
LazyTask lazy_work(std::atomic<bool>& done) {
    lazy_run_count.fetch_add(1);
    co_await ClockAwaiter(milliseconds(30));
    done.store(true);
    co_return;
}

LazyTask lazy_slow(std::atomic<bool>& cleaned) {
    Guard guard(&cleaned);
    co_await ClockAwaiter(milliseconds(5000));
    co_return;
}

Task<void> lazy_waiter(LazyTask& lt, std::atomic<bool>& ok) {
    co_await lt;
    ok.store(true);
    co_return;
}

Task<void> lazy_waiter_expect_cancel(LazyTask& lt,
                                     std::atomic<bool>& cancelled) {
    try {
        co_await lt;
    } catch (const TaskCancelledException&) {
        cancelled.store(true);
    }
    co_return;
}

// ---- Bus mock（消息拷贝可武装抛异常）----
struct ThrowMsg {
    int value{0};
    static inline std::atomic<bool> arm_copy_throw{false};
    ThrowMsg() = default;
    explicit ThrowMsg(int v) : value(v) {}
    ThrowMsg(const ThrowMsg& other) : value(other.value) {
        if (arm_copy_throw.load()) {
            throw std::runtime_error("copy boom");
        }
    }
    ThrowMsg& operator=(const ThrowMsg& other) {
        if (arm_copy_throw.load()) {
            throw std::runtime_error("copy boom");
        }
        value = other.value;
        return *this;
    }
};

class ThrowBus {
public:
    using Callback = void (*)(const ThrowMsg*, void*);
    using SubscriptionHandle = int;
    SubscriptionHandle subscribe(Callback cb, void* user_data) {
        std::lock_guard<std::mutex> lk(mu_);
        int id = next_id_++;
        subs_.push_back({id, cb, user_data, false});
        return id;
    }
    void unsubscribe(SubscriptionHandle id) {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& s : subs_) {
            if (s.id == id) s.removed = true;
        }
    }
    void publish(const ThrowMsg& msg) {
        std::vector<Sub> active;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto& s : subs_) {
                if (!s.removed) active.push_back(s);
            }
        }
        for (auto& s : active) s.cb(&msg, s.user_data);
    }

private:
    struct Sub {
        int id;
        Callback cb;
        void* user_data;
        bool removed;
    };
    std::mutex mu_;
    std::vector<Sub> subs_;
    int next_id_{1};
};

Task<int> bus_waiter(ThrowBus& bus) {
    BusAwaitable<ThrowMsg, ThrowBus> awaitable(bus);
    const ThrowMsg& msg = co_await awaitable;
    co_return msg.value;
}

Task<int> yield_counter(int n) {
    int sum = 0;
    for (int i = 0; i < n; ++i) {
        co_await yield();
        sum += i;
    }
    co_return sum;
}

} // namespace

// P1-1a：when_any caller 取消 -> 及时抛取消 + 子任务被传播取消回收
TEST_CASE(when_any_caller_cancel_propagates) {
    std::atomic<bool> se1{false}, se2{false}, cl1{false}, cl2{false};
    auto outer = when_any_outer(
        slow_child(se1, cl1, milliseconds(400)),
        slow_child(se2, cl2, milliseconds(400)));
    std::this_thread::sleep_for(milliseconds(50));
    auto start = steady_clock::now();
    outer.cancel();
    bool threw_cancelled = false;
    try {
        outer.get(seconds(2));
    } catch (const TaskCancelledException&) {
        threw_cancelled = true;
    }
    auto elapsed = duration_cast<milliseconds>(steady_clock::now() - start);
    TEST_EXPECT_TRUE(threw_cancelled);
    TEST_EXPECT_TRUE(elapsed < milliseconds(2000));
    TEST_EXPECT_TRUE(wait_until(cl1, seconds(2)));
    TEST_EXPECT_TRUE(wait_until(cl2, seconds(2)));
    TEST_EXPECT_FALSE(se1.load());
    TEST_EXPECT_FALSE(se2.load());
}

// P1-1b：when_any caller 销毁 -> 子任务取消回收，事后唤醒不踩死帧
TEST_CASE(when_any_caller_destroy_no_uaf) {
    std::atomic<bool> se1{false}, se2{false}, cl1{false}, cl2{false};
    auto outer = when_any_outer(
        slow_child(se1, cl1, milliseconds(200)),
        slow_child(se2, cl2, milliseconds(200)));
    std::this_thread::sleep_for(milliseconds(50));
    outer.safe_destroy();
    // 等过子任务原定完成时刻：旧实现在此 try_wake_caller 踩死帧
    std::this_thread::sleep_for(milliseconds(400));
    TEST_EXPECT_TRUE(wait_until(cl1, seconds(2)));
    TEST_EXPECT_TRUE(wait_until(cl2, seconds(2)));
    // 运行时仍健康
    std::atomic<bool> done{false};
    auto probe = delayed_value(done, milliseconds(10), 42);
    TEST_EXPECT_EQ(probe.get(seconds(5)), 42);
}

// P1-2a：run_until_complete 真等完成（旧实现提前恢复 wrapper 帧）
TEST_CASE(run_until_complete_waits_real_completion) {
    std::atomic<bool> done{false};
    auto task = delayed_value(done, milliseconds(80), 7);
    run_until_complete(task);
    TEST_EXPECT_TRUE(done.load());
    TEST_EXPECT_EQ(task.get(seconds(5)), 7);
}

TEST_CASE(run_until_complete_exception_contained) {
    std::atomic<bool> done{false};
    auto task = throwing_task(done);
    run_until_complete(task);  // 异常被记录不外抛（旧语义保留）
    TEST_EXPECT_TRUE(done.load());
}

// P1-2b：AsyncPromise 第二等待者拿到真值，不伪造完成
TEST_CASE(async_promise_second_waiter_gets_value) {
    AsyncPromise<int> p;
    auto w1 = promise_waiter(p);
    auto w2 = promise_waiter(p);
    std::this_thread::sleep_for(milliseconds(50));
    p.set_value(7);
    TEST_EXPECT_EQ(w1.get(seconds(5)), 7);
    TEST_EXPECT_EQ(w2.get(seconds(5)), 7);
    // 二次 set 显式失败，不静默覆盖
    bool threw = false;
    try {
        p.set_value(8);
    } catch (const std::logic_error&) {
        threw = true;
    }
    TEST_EXPECT_TRUE(threw);
}

TEST_CASE(async_promise_waiter_cancel) {
    AsyncPromise<int> p;
    auto w = promise_waiter(p);
    std::this_thread::sleep_for(milliseconds(50));
    w.cancel();
    bool threw = false;
    try {
        w.get(seconds(2));
    } catch (const TaskCancelledException&) {
        threw = true;
    }
    TEST_EXPECT_TRUE(threw);
    p.set_value(3);  // 事后 set 不踩死帧
    std::this_thread::sleep_for(milliseconds(50));
}

TEST_CASE(async_promise_exception_to_all_waiters) {
    AsyncPromise<int> p;
    auto w1 = promise_waiter(p);
    auto w2 = promise_waiter(p);
    std::this_thread::sleep_for(milliseconds(50));
    p.set_exception(std::make_exception_ptr(
        std::runtime_error("promise boom")));
    int caught = 0;
    for (auto* w : {&w1, &w2}) {
        try {
            w->get(seconds(5));
        } catch (const std::runtime_error& e) {
            if (std::string(e.what()) == "promise boom") ++caught;
        }
    }
    TEST_EXPECT_EQ(caught, 2);
}

// P1-2c：LazyTask 多等待者 + 只启动一次
TEST_CASE(lazy_task_second_waiter) {
    std::atomic<bool> done{false}, ok1{false}, ok2{false};
    lazy_run_count.store(0);
    auto lt = lazy_work(done);
    auto w1 = lazy_waiter(lt, ok1);
    auto w2 = lazy_waiter(lt, ok2);
    w1.get(seconds(5));
    w2.get(seconds(5));
    TEST_EXPECT_TRUE(ok1.load());
    TEST_EXPECT_TRUE(ok2.load());
    TEST_EXPECT_TRUE(done.load());
    TEST_EXPECT_EQ(lazy_run_count.load(), 1);
}

// P1-2d：LazyTask 等待中被销毁 -> 等待者收到取消，不悬空
TEST_CASE(lazy_task_destroy_while_waiting) {
    std::atomic<bool> cleaned{false}, cancelled{false};
    auto lt = std::make_unique<LazyTask>(lazy_slow(cleaned));
    auto w = lazy_waiter_expect_cancel(*lt, cancelled);
    std::this_thread::sleep_for(milliseconds(50));
    lt.reset();  // 销毁 LazyTask 宿主对象
    w.get(seconds(2));
    TEST_EXPECT_TRUE(cancelled.load());
    TEST_EXPECT_TRUE(wait_until(cleaned, seconds(2)));
}

// P1-3：Bus on_message 拷贝抛异常 -> containment + 显式传导，不挂死
TEST_CASE(bus_message_copy_throw_contained) {
    ThrowBus bus;
    ThrowMsg::arm_copy_throw.store(false);
    auto waiter = bus_waiter(bus);
    std::this_thread::sleep_for(milliseconds(50));
    uint64_t errors_before = bus_message_error_count();
    ThrowMsg::arm_copy_throw.store(true);
    ThrowMsg msg(5);
    // publish 本身不得抛（C 回调边界 containment）
    bool publish_threw = false;
    try {
        bus.publish(msg);
    } catch (...) {
        publish_threw = true;
    }
    ThrowMsg::arm_copy_throw.store(false);
    TEST_EXPECT_FALSE(publish_threw);
    bool waiter_threw = false;
    try {
        waiter.get(seconds(2));
    } catch (const std::runtime_error& e) {
        waiter_threw = std::string(e.what()) == "copy boom";
    }
    TEST_EXPECT_TRUE(waiter_threw);
    TEST_EXPECT_EQ(bus_message_error_count(), errors_before + 1);
}

// P2-10：yield 结果存回 awaiter（多 yield 任务正确完成 + 取消可中断）
TEST_CASE(yield_result_stored_in_awaiter) {
    auto task = yield_counter(50);
    TEST_EXPECT_EQ(task.get(seconds(5)), 1225);
}

// P2-10：restart/shutdown 并发串行化，最终 restart 后运行时健康。
// 必须最后跑。
TEST_CASE(restart_shutdown_concurrent_serialized) {
    std::atomic<int> errors{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&errors, i] {
            try {
                for (int round = 0; round < 3; ++round) {
                    if ((i + round) % 2 == 0) {
                        shutdown_flowcoro();
                    } else {
                        restart_coroutine_pool();
                    }
                }
            } catch (...) {
                errors.fetch_add(1);
            }
        });
    }
    for (auto& t : threads) t.join();
    TEST_EXPECT_EQ(errors.load(), 0);
    TEST_EXPECT_TRUE(restart_coroutine_pool());
    std::atomic<bool> done{false};
    auto probe = delayed_value(done, milliseconds(10), 9);
    TEST_EXPECT_EQ(probe.get(seconds(5)), 9);
}

int main() {
    TEST_SUITE("core_fix2");
    TestRunner::print_summary();
    return TestRunner::all_passed() ? 0 : 1;
}
