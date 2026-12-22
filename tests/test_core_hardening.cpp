// 核心调度硬化回归测试（2026-12-22 分模块优化）
// 覆盖：when_any 胜者发布/启动顺序、Task move-assign 回收、
// lockfree::Stack 双重析构、ThreadPool shutdown future 就绪、
// add_timer 唤醒、schedule 显式失败、BatchYield interval=0。
#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include <vector>

#include "flowcoro/core.h"
#include "flowcoro/when_any.h"
#include "flowcoro/yield.h"
#include "test_framework.h"

using namespace flowcoro;
using namespace flowcoro::test;
using namespace std::chrono_literals;

namespace {

Task<int> immediate(int v) { co_return v; }
Task<int> delayed(int v, std::chrono::milliseconds d) {
    co_await ClockAwaiter(d);
    co_return v;
}

// when_any：即时任务胜者必须是下标最小者（启动顺序确定），结果可见
TEST_CASE(when_any_immediate_winner_order) {
    for (int i = 0; i < 50; ++i) {
        auto run = []() -> Task<std::pair<std::size_t, std::any>> {
            co_return co_await when_any(immediate(10), immediate(20),
                                        immediate(30));
        }();
        auto r = run.get(5s);
        TEST_EXPECT_EQ(r.first, std::size_t(0));
        TEST_EXPECT_TRUE(r.second.has_value());
        TEST_EXPECT_EQ(std::any_cast<int>(r.second), 10);
    }
}

// when_any：并发完成时发布的结果/index 必须一致且非空
TEST_CASE(when_any_publication_stress) {
    int bad = 0;
    for (int i = 0; i < 100; ++i) {
        auto run = []() -> Task<std::pair<std::size_t, std::any>> {
            co_return co_await when_any(delayed(1, 1ms), delayed(2, 1ms),
                                        delayed(3, 30ms));
        }();
        auto r = run.get(5s);
        const int* v = std::any_cast<int>(&r.second);
        if (!v || *v != static_cast<int>(r.first) + 1) ++bad;
    }
    TEST_EXPECT_EQ(bad, 0);
}

// Task move-assign 覆盖已完成任务：旧帧必须回收（以帧内对象析构计数验证
// 延迟销毁路径可达；帧本身泄漏由 ASAN/LSan 构建验证）
std::atomic<int> g_tracked_alive{0};
struct Tracked {
    Tracked() { ++g_tracked_alive; }
    ~Tracked() { --g_tracked_alive; }
};
Task<int> tracked_task() {
    Tracked t;
    co_await ClockAwaiter(1ms);
    co_return 1;
}

TEST_CASE(task_move_assign_reclaims) {
    {
        Task<int> a = tracked_task();
        a = immediate(2);  // 覆盖未完成帧
        TEST_EXPECT_EQ(a.get(5s), 2);
    }
    for (int i = 0; i < 100 && g_tracked_alive.load() != 0; ++i) {
        std::this_thread::sleep_for(10ms);
    }
    TEST_EXPECT_EQ(g_tracked_alive.load(), 0);
}

// lockfree::Stack pop 不得双重析构元素
std::atomic<int> g_elem_dtors{0};
struct Elem {
    int v = 0;
    Elem() = default;
    explicit Elem(int x) : v(x) {}
    Elem(Elem&& o) noexcept : v(o.v) { o.v = -1; }
    Elem& operator=(Elem&& o) noexcept { v = o.v; o.v = -1; return *this; }
    Elem(const Elem&) = delete;
    Elem& operator=(const Elem&) = delete;
    ~Elem() { if (v != -1) ++g_elem_dtors; }
};

TEST_CASE(stack_pop_no_double_destroy) {
    g_elem_dtors = 0;
    {
        lockfree::Stack<Elem> st;
        st.push(Elem(42));
        Elem out;
        TEST_EXPECT_TRUE(st.pop(out));
        TEST_EXPECT_EQ(out.v, 42);
        TEST_EXPECT_EQ(g_elem_dtors.load(), 0);
    }
    flowcoro::smr::HazardManager::instance().drain_all();
    // out 在作用域结束析构一次；不得有第二次
    TEST_EXPECT_EQ(g_elem_dtors.load(), 1);
}

// ThreadPool：enqueue 与 shutdown 竞态下 future 必须就绪（值或异常）
TEST_CASE(threadpool_shutdown_futures_resolve) {
    int hung = 0;
    for (int iter = 0; iter < 20; ++iter) {
        std::vector<std::future<int>> futs;
        {
            lockfree::ThreadPool pool(2);
            std::thread prod([&] {
                for (int i = 0; i < 200; ++i) {
                    try {
                        futs.push_back(pool.enqueue([i] { return i; }));
                    } catch (...) {
                        break;
                    }
                }
            });
            std::this_thread::sleep_for(1ms);
            pool.shutdown();
            prod.join();
        }
        for (auto& f : futs) {
            if (f.wait_for(2s) != std::future_status::ready) ++hung;
        }
    }
    TEST_EXPECT_EQ(hung, 0);
}

// add_timer 必须唤醒定时器线程（更早的 timer 不被静默延迟）
std::atomic<bool> g_timer_fired{false};
Task<void> timer_waiter() {
    co_await ClockAwaiter(20ms);
    g_timer_fired.store(true);
    co_return;
}

TEST_CASE(add_timer_wakes_timer_thread) {
    g_timer_fired = false;
    auto t = timer_waiter();
    // 经 schedule 推进；ClockAwaiter 内部走 add_timer_enhanced，
    // 这里直接验证 manager.add_timer 路径同样触发
    std::atomic<bool> direct_fired{false};
    auto direct = [&]() -> Task<void> {
        struct Awaiter {
            std::atomic<bool>* flag;
            bool await_ready() const noexcept { return false; }
            void await_suspend(std::coroutine_handle<> h) {
                CoroutineManager::get_instance().add_timer(
                    std::chrono::steady_clock::now() + 20ms, h);
            }
            void await_resume() const noexcept { flag->store(true); }
        };
        co_await Awaiter{&direct_fired};
        co_return;
    }();
    CoroutineManager::get_instance().schedule_resume(direct.handle);
    t.get(5s);
    for (int i = 0; i < 200 && !direct_fired.load(); ++i) {
        std::this_thread::sleep_for(10ms);
    }
    TEST_EXPECT_TRUE(g_timer_fired.load());
    TEST_EXPECT_TRUE(direct_fired.load());
}

// schedule 显式失败：空句柄返回 false，不静默
TEST_CASE(schedule_explicit_failure) {
    TEST_EXPECT_FALSE(
        CoroutineManager::get_instance().schedule_resume(nullptr));
    TEST_EXPECT_FALSE(schedule_coroutine_enhanced(nullptr));
}

// BatchYield interval=0 不得除零
TEST_CASE(batch_yield_zero_interval) {
    std::size_t counter = 0;
    BatchYieldAwaiter a(counter, 0);
    TEST_EXPECT_FALSE(a.await_ready());
}

}  // namespace

int main() {
    TEST_SUITE("core_hardening");
    TestRunner::print_summary();
    return TestRunner::all_passed() ? 0 : 1;
}
