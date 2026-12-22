/**
 * @file test_core_review.cpp
 * @brief 核心调度评审修复波回归（review-wave-20261222 核心 1-9）。
 *
 * 覆盖：Result 真等待、多等待者、异常发布、when_any loser 协作
 * 取消（用户拍板）+ 宽限期 detach 计数、销毁通知等待者、父取消
 * 传播、Clock/Yield/Bus 可中断、ThreadPool/WorkStealing shutdown、
 * pool shutdown 终态 + restart。
 */
#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "flowcoro.hpp"
#include "test_framework.h"

using namespace flowcoro;
using namespace flowcoro::test;
using namespace std::chrono;

namespace {

Task<int> delayed_int(int v, milliseconds d) {
    co_await ClockAwaiter(d);
    co_return v;
}

struct Guard {
    std::atomic<bool>* flag;
    explicit Guard(std::atomic<bool>* f) : flag(f) {}
    ~Guard() { flag->store(true); }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
};

bool wait_until(std::atomic<bool>& flag, milliseconds timeout) {
    auto deadline = steady_clock::now() + timeout;
    while (steady_clock::now() < deadline) {
        if (flag.load()) return true;
        std::this_thread::sleep_for(milliseconds(2));
    }
    return flag.load();
}


// 具名协程函数：参数按值/引用拷入帧，避免 lambda 协程捕获
// 闭包临时对象悬垂（ASan 实锤 clock_cancel_prompt）。
Task<int> loser_task(std::atomic<bool>& side_effect,
                     std::atomic<bool>& cleaned, milliseconds d) {
    Guard guard(&cleaned);
    co_await ClockAwaiter(d);
    side_effect.store(true);
    co_return 2;
}
Task<std::size_t> when_any_runner(Task<int> a, Task<int> b) {
    auto r = co_await when_any(std::move(a), std::move(b));
    co_return r.first;
}
Task<int> slow_side_effect(std::atomic<bool>& side_effect, milliseconds d) {
    co_await ClockAwaiter(d);
    side_effect.store(true);
    co_return 99;
}
Task<void> parent_await_child(Task<int>& child,
                              std::atomic<bool>& waiter_cancelled) {
    try {
        co_await child;
    } catch (const TaskCancelledException&) {
        waiter_cancelled.store(true);
    }
}
Task<int> parent_await_int(Task<int>& child) {
    int v = co_await child;
    co_return v;
}
Task<void> clock_cancel_task(std::atomic<bool>& exited) {
    try {
        co_await ClockAwaiter(milliseconds(5000));
    } catch (const TaskCancelledException&) {
        exited.store(true);
        throw;
    }
}
Task<void> yield_loop_task(std::atomic<bool>& exited) {
    try {
        while (true) {
            co_await yield();
        }
    } catch (const TaskCancelledException&) {
        exited.store(true);
        throw;
    }
}
struct ThrowCopy {
    ThrowCopy() = default;
    ThrowCopy(const ThrowCopy&) { throw std::runtime_error("copy"); }
    ThrowCopy(ThrowCopy&&) noexcept {}
    ThrowCopy& operator=(const ThrowCopy&) {
        throw std::runtime_error("copy");
    }
    ThrowCopy& operator=(ThrowCopy&&) noexcept { return *this; }
};
Task<ThrowCopy> throw_copy_task() {
    co_await ClockAwaiter(milliseconds(10));
    co_return ThrowCopy{};
}
Task<bool> publish_exception_runner(Task<ThrowCopy> thrower) {
    auto r = co_await when_any(std::move(thrower),
                               delayed_int(2, milliseconds(500)));
    co_return r.first == 0 &&
              std::any_cast<std::exception_ptr>(&r.second) != nullptr;
}
Task<Result<int, ErrorInfo>> result_child() {
    co_await ClockAwaiter(milliseconds(120));
    co_return ok(42);
}
Task<int> result_runner(Task<Result<int, ErrorInfo>>& child) {
    auto r = co_await child;
    co_return r.is_ok() ? r.unwrap() : -1;
}
Task<std::unique_ptr<int>> unique_child() {
    co_await ClockAwaiter(milliseconds(30));
    co_return std::make_unique<int>(9);
}
Task<void> unique_parent(Task<std::unique_ptr<int>>& child,
                         std::atomic<int>& got, std::atomic<int>& threw) {
    try {
        auto v = co_await child;
        if (v && *v == 9) got.fetch_add(1);
    } catch (const std::runtime_error&) {
        threw.fetch_add(1);
    }
}
struct NeverAwaiter {
    std::atomic<std::coroutine_handle<>>* slot;
    bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) { slot->store(h); }
    void await_resume() const noexcept {}
};
Task<int> never_loser(std::atomic<std::coroutine_handle<>>& slot,
                      std::atomic<bool>& reclaimed,
                      std::atomic<bool>& finished) {
    Guard guard(&reclaimed);
    co_await NeverAwaiter{&slot};
    finished.store(true);
    co_return 2;
}
Task<int> stress_task(std::atomic<int>& completed) {
    co_await ClockAwaiter(milliseconds(1));
    completed.fetch_add(1);
    co_return 1;
}
Task<void> shutdown_parent(Task<int>& child,
                           std::atomic<bool>& waiter_done,
                           std::atomic<bool>& waiter_cancelled) {
    try {
        co_await child;
    } catch (const TaskCancelledException&) {
        waiter_cancelled.store(true);
    }
    waiter_done.store(true);
}
Task<void> timeout_runner(Task<int> slow, std::atomic<bool>& threw) {
    try {
        co_await with_timeout(std::move(slow), milliseconds(20));
    } catch (const TimeoutException&) {
        threw.store(true);
    }
}
} // namespace

// 核心 #2：Task<Result> co_await 真等待，不伪造恢复、不阻塞调度线程
TEST_CASE(result_task_await_waits) {
    auto child = result_child();
    auto start = steady_clock::now();
    auto runner = result_runner(child);
    int v = runner.get(seconds(5));
    auto elapsed = duration_cast<milliseconds>(steady_clock::now() - start);
    TEST_EXPECT_EQ(v, 42);
    TEST_EXPECT_TRUE(elapsed >= milliseconds(100));
}

// 核心 #9：多等待者同一 Task 都拿到值
TEST_CASE(multi_awaiter_same_task) {
    auto child = delayed_int(7, milliseconds(50));
    auto p1 = parent_await_int(child);
    auto p2 = parent_await_int(child);
    TEST_EXPECT_EQ(p1.get(seconds(5)), 7);
    TEST_EXPECT_EQ(p2.get(seconds(5)), 7);
}

// 核心 #9：unique_ptr 值只给一个等待者，第二等待者显式抛错
TEST_CASE(unique_ptr_second_awaiter_throws) {
    auto child = unique_child();
    std::atomic<int> got{0};
    std::atomic<int> threw{0};
    auto p1 = unique_parent(child, got, threw);
    auto p2 = unique_parent(child, got, threw);
    p1.get(seconds(5));
    p2.get(seconds(5));
    TEST_EXPECT_EQ(got.load(), 1);
    TEST_EXPECT_EQ(threw.load(), 1);
}

// 核心 #5：when_any loser 协作取消——副作用不跑、清理在返回前完成
TEST_CASE(when_any_loser_cooperative_cancel) {
    std::atomic<bool> loser_side_effect{false};
    std::atomic<bool> loser_cleaned{false};
    auto loser = loser_task(loser_side_effect, loser_cleaned,
                            milliseconds(500));
    auto start = steady_clock::now();
    auto runner = when_any_runner(delayed_int(1, milliseconds(20)),
                                  std::move(loser));
    std::size_t winner = runner.get(seconds(5));
    auto elapsed = duration_cast<milliseconds>(steady_clock::now() - start);
    TEST_EXPECT_EQ(winner, std::size_t(0));
    TEST_EXPECT_FALSE(loser_side_effect.load());
    // 等 loser 退出回收后才返回：清理标志返回时已置位
    TEST_EXPECT_TRUE(loser_cleaned.load());
    TEST_EXPECT_TRUE(elapsed < milliseconds(300));
}

// 核心 #5：不响应取消的 loser 宽限期后 detach+计数，不挂死
TEST_CASE(when_any_unresponsive_loser_detach) {
    std::atomic<std::coroutine_handle<>> loser_handle{nullptr};
    std::atomic<bool> loser_reclaimed{false};
    std::atomic<bool> loser_finished{false};
    auto loser = never_loser(loser_handle, loser_reclaimed,
                             loser_finished);
    uint64_t detached_before = when_any_detached_loser_count();
    auto start = steady_clock::now();
    auto runner = when_any_runner(delayed_int(1, milliseconds(10)),
                                  std::move(loser));
    std::size_t winner = runner.get(seconds(5));
    auto elapsed = duration_cast<milliseconds>(steady_clock::now() - start);
    TEST_EXPECT_EQ(winner, std::size_t(0));
    // 宽限期 100ms 后 detach 返回，不等 loser 自然完成
    TEST_EXPECT_TRUE(elapsed >= milliseconds(80));
    TEST_EXPECT_TRUE(elapsed < milliseconds(1000));
    TEST_EXPECT_EQ(when_any_detached_loser_count(), detached_before + 1);
    TEST_EXPECT_FALSE(loser_finished.load());
    // 释放 loser：它最终 settle 后帧被自动回收
    auto h = loser_handle.load();
    TEST_EXPECT_TRUE(h != nullptr);
    CoroutineManager::get_instance().schedule_resume(h);
    TEST_EXPECT_TRUE(wait_until(loser_finished, seconds(10)));
    TEST_EXPECT_TRUE(wait_until(loser_reclaimed, seconds(10)));
}

// 核心 #5：publish 构造异常不卡 phase，等待者拿到异常
TEST_CASE(when_any_publish_exception_no_hang) {
    auto runner = publish_exception_runner(throw_copy_task());
    TEST_EXPECT_TRUE(runner.get(seconds(5)));
}

// with_timeout loser 同理协作取消
TEST_CASE(with_timeout_loser_cancelled) {
    std::atomic<bool> side_effect{false};
    auto slow = slow_side_effect(side_effect, milliseconds(500));
    std::atomic<bool> threw{false};
    auto runner = timeout_runner(std::move(slow), threw);
    runner.get(seconds(5));
    TEST_EXPECT_TRUE(threw.load());
    TEST_EXPECT_FALSE(side_effect.load());
}

// 核心 #4：子帧被销毁，等待者收到取消通知而非挂死
TEST_CASE(destroyed_child_notifies_waiter) {
    auto child = delayed_int(5, milliseconds(500));
    std::atomic<bool> waiter_cancelled{false};
    auto parent = parent_await_child(child, waiter_cancelled);
    // Task eager 启动已挂起在 co_await child，不再手动 schedule
    std::this_thread::sleep_for(milliseconds(50));
    child.safe_destroy();
    parent.get(seconds(5));
    TEST_EXPECT_TRUE(waiter_cancelled.load());
}

// 父取消传播给子帧，子帧副作用不跑
TEST_CASE(parent_cancel_propagates) {
    std::atomic<bool> side_effect{false};
    auto child = slow_side_effect(side_effect, milliseconds(500));
    auto parent = parent_await_int(child);
    // Task eager 启动已挂起在 co_await child，不再手动 schedule
    std::this_thread::sleep_for(milliseconds(50));
    auto start = steady_clock::now();
    parent.cancel();
    bool threw = false;
    try {
        parent.get(seconds(5));
    } catch (const TaskCancelledException&) {
        threw = true;
    }
    auto elapsed = duration_cast<milliseconds>(steady_clock::now() - start);
    TEST_EXPECT_TRUE(threw);
    TEST_EXPECT_TRUE(elapsed < milliseconds(400));
    // 子帧应已退出（被传播取消），副作用不跑
    std::this_thread::sleep_for(milliseconds(100));
    TEST_EXPECT_FALSE(side_effect.load());
}

// Clock 取消立即唤醒并抛取消
TEST_CASE(clock_cancel_prompt) {
    std::atomic<bool> exited{false};
    auto task = clock_cancel_task(exited);
    std::this_thread::sleep_for(milliseconds(30));
    auto start = steady_clock::now();
    task.cancel();
    TEST_EXPECT_TRUE(wait_until(exited, seconds(10)));
    auto elapsed = duration_cast<milliseconds>(steady_clock::now() - start);
    TEST_EXPECT_TRUE(elapsed < milliseconds(1000));
}

// yield 循环可取消
TEST_CASE(yield_loop_cancellable) {
    std::atomic<bool> exited{false};
    auto task = yield_loop_task(exited);
    // yield 已自调度回 pool
    std::this_thread::sleep_for(milliseconds(30));
    task.cancel();
    TEST_EXPECT_TRUE(wait_until(exited, seconds(10)));
}

// Bus：subscribe 同步投递不调度未挂起帧；取消唤醒并退订
namespace {
struct TestMsg { int value; };
struct SyncBus {
    using Callback = void (*)(const TestMsg*, void*);
    int subscribe(Callback cb, void* user_data) {
        TestMsg msg{42};
        cb(&msg, user_data);  // 同步投递（订阅窗口内）
        return 1;
    }
    void unsubscribe(int) { unsubscribed.fetch_add(1); }
    std::atomic<int> unsubscribed{0};
};
struct NeverBus {
    using Callback = void (*)(const TestMsg*, void*);
    int subscribe(Callback, void*) {
        subscribers.fetch_add(1);
        return 1;
    }
    void unsubscribe(int) { subscribers.fetch_sub(1); }
    std::atomic<int> subscribers{0};
};
Task<int> bus_sync_task(SyncBus& bus) {
    BusAwaitable<TestMsg, SyncBus> aw(bus);
    const TestMsg& msg = co_await aw;
    co_return msg.value;
}
Task<void> bus_wait_task(NeverBus& bus, std::atomic<bool>& exited) {
    try {
        BusAwaitable<TestMsg, NeverBus> aw(bus);
        co_await aw;
    } catch (const TaskCancelledException&) {
        exited.store(true);
        throw;
    }
}
} // namespace

TEST_CASE(bus_sync_delivery_and_cancel) {
    SyncBus bus;
    auto task = bus_sync_task(bus);
    TEST_EXPECT_EQ(task.get(seconds(5)), 42);

    NeverBus never;
    std::atomic<bool> exited{false};
    auto waiter = bus_wait_task(never, exited);
    std::this_thread::sleep_for(milliseconds(30));
    TEST_EXPECT_EQ(never.subscribers.load(), 1);
    waiter.cancel();
    TEST_EXPECT_TRUE(wait_until(exited, seconds(10)));
    // 退订在 await_resume/析构完成
    auto deadline = steady_clock::now() + seconds(2);
    while (never.subscribers.load() != 0 &&
           steady_clock::now() < deadline) {
        std::this_thread::sleep_for(milliseconds(2));
    }
    TEST_EXPECT_EQ(never.subscribers.load(), 0);
}

// 核心 #9：ThreadPool estimated_queue_size 并发可读 + 双 shutdown
TEST_CASE(threadpool_estimate_and_double_shutdown) {
    lockfree::ThreadPool pool(1);
    std::atomic<bool> release{false};
    std::atomic<bool> started{false};
    auto blocker = pool.enqueue([&] {
        started.store(true);
        while (!release.load()) {
            std::this_thread::sleep_for(milliseconds(1));
        }
        return 0;
    });
    TEST_EXPECT_TRUE(wait_until(started, seconds(10)));
    std::vector<std::future<int>> futures;
    for (int i = 0; i < 5; ++i) {
        futures.push_back(pool.enqueue([i] { return i; }));
    }
    TEST_EXPECT_TRUE(pool.estimated_queue_size() >= 5);
    release.store(true);
    std::thread t1([&] { pool.shutdown(); });
    std::thread t2([&] { pool.shutdown(); });
    t1.join();
    t2.join();
    TEST_EXPECT_EQ(blocker.get(), 0);
    for (int i = 0; i < 5; ++i) {
        TEST_EXPECT_EQ(futures[i].get(), i);
    }
    TEST_EXPECT_EQ(pool.estimated_queue_size(), std::size_t(0));
}

// 核心 #9：WorkStealing shutdown drain 不丢任务 + 双 shutdown
TEST_CASE(workstealing_drain_and_double_shutdown) {
    lockfree::WorkStealingThreadPool pool(4);
    std::vector<std::future<int>> futures;
    for (int i = 0; i < 100; ++i) {
        futures.push_back(pool.enqueue([i] { return i * 2; }));
    }
    std::thread t1([&] { pool.shutdown(); });
    std::thread t2([&] { pool.shutdown(); });
    t1.join();
    t2.join();
    int sum = 0;
    for (auto& f : futures) sum += f.get();
    TEST_EXPECT_EQ(sum, 9900);
}

// 调度/销毁竞态压力：不崩溃、不双销毁
TEST_CASE(schedule_destroy_stress) {
    std::atomic<int> completed{0};
    for (int i = 0; i < 200; ++i) {
        auto task = stress_task(completed);
        if (i % 2 == 0) {
            task.safe_destroy();
        } else {
            try {
                task.get(seconds(5));
            } catch (...) {
            }
        }
    }
    TEST_EXPECT_TRUE(completed.load() > 0);
}

// 核心 #1/#3：shutdown 终态（不复活）+ 等待者通知 + restart
// 必须最后跑：shutdown 后靠 restart 恢复，进程退出 atexit 再 teardown。
TEST_CASE(shutdown_terminal_and_restart) {
    auto child = delayed_int(5, milliseconds(5000));
    std::atomic<bool> waiter_done{false};
    std::atomic<bool> waiter_cancelled{false};
    auto parent = shutdown_parent(child, waiter_done, waiter_cancelled);
    // Task eager 启动已挂起在 co_await child，不再手动 schedule
    std::this_thread::sleep_for(milliseconds(50));

    shutdown_flowcoro();
    // 等待者被通知（内联恢复），不挂死
    TEST_EXPECT_TRUE(wait_until(waiter_done, seconds(10)));
    TEST_EXPECT_TRUE(waiter_cancelled.load());
    // shutdown 后 schedule 显式失败，不复活新池
    auto orphan = delayed_int(1, milliseconds(10));
    TEST_EXPECT_FALSE(
        CoroutineManager::get_instance().schedule_resume(orphan.handle));
    TEST_EXPECT_EQ(coroutine_pool_num_schedulers(), std::size_t(0));
    // 新任务 sleep 显式抛取消而非挂死
    bool threw = false;
    try {
        orphan.get(seconds(2));
    } catch (const TaskCancelledException&) {
        threw = true;
    }
    TEST_EXPECT_TRUE(threw);

    TEST_EXPECT_TRUE(restart_coroutine_pool());
    auto task = delayed_int(3, milliseconds(10));
    TEST_EXPECT_EQ(task.get(seconds(5)), 3);
}

int main() {
    TEST_SUITE("core_review");
    TestRunner::print_summary();
    return TestRunner::all_passed() ? 0 : 1;
}
