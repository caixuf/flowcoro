/**
 * @file test_cancellation.cpp
 * @brief Tests for CancellationToken / CancellationTokenSource / cancellation_point.
 */

#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>

#include "flowcoro.hpp"
#include "flowcoro/coroutine_scope.h"
#include "test_framework.h"

using namespace flowcoro;
using namespace flowcoro::test;
using namespace std::chrono;

TEST_CASE(cancellation_token_basic) {
    std::cout << "\n=== CancellationToken basic ===\n";
    CancellationTokenSource cts;
    auto t1 = cts.token();
    auto t2 = cts.token(); // shared state

    TEST_EXPECT_FALSE(cts.is_cancelled());
    TEST_EXPECT_FALSE(t1.is_cancelled());
    TEST_EXPECT_FALSE(t2.is_cancelled());

    cts.cancel();
    TEST_EXPECT_TRUE(cts.is_cancelled());
    TEST_EXPECT_TRUE(t1.is_cancelled());
    TEST_EXPECT_TRUE(t2.is_cancelled());
    TEST_EXPECT_TRUE(t1 == t2);
}

TEST_CASE(cancellation_point_throws) {
    std::cout << "\n=== cancellation_point throws ===\n";
    CancellationTokenSource cts;
    auto token = cts.token();

    // Not cancelled: point passes through
    bool threw = false;
    try {
        auto runner = [&]() -> Task<void> {
            co_await cancellation_point(token);
            co_return;
        }();
        sync_wait(std::move(runner));
    } catch (const CancellationTokenException&) {
        threw = true;
    }
    TEST_EXPECT_FALSE(threw);

    // Cancelled: point throws
    cts.cancel();
    threw = false;
    try {
        auto runner = [&]() -> Task<void> {
            co_await cancellation_point(token);
            co_return;
        }();
        sync_wait(std::move(runner));
    } catch (const CancellationTokenException&) {
        threw = true;
    }
    TEST_EXPECT_TRUE(threw);
}

TEST_CASE(cancellation_callback_fires) {
    std::cout << "\n=== CancellationToken callback ===\n";
    CancellationTokenSource cts;
    auto token = cts.token();

    std::atomic<int> fired{0};
    token.register_callback([](void* p) {
        *static_cast<std::atomic<int>*>(p) += 1;
    }, &fired);

    TEST_EXPECT_EQ(fired.load(), 0);
    cts.cancel();
    TEST_EXPECT_EQ(fired.load(), 1);

    // Callbacks are one-shot: cancelling again doesn't refire
    CancellationTokenSource cts2;
    auto t2 = cts2.token();
    cts2.cancel();
    cts2.cancel(); // second call is no-op
    TEST_EXPECT_TRUE(t2.is_cancelled());
}

TEST_CASE(cancellation_token_already_cancelled) {
    std::cout << "\n=== token already cancelled ===\n";
    CancellationTokenSource cts;
    cts.cancel();

    std::atomic<int> fired{0};
    auto token = cts.token();
    // Registering a callback AFTER cancellation should fire immediately
    token.register_callback([](void* p) {
        *static_cast<std::atomic<int>*>(p) += 1;
    }, &fired);
    TEST_EXPECT_EQ(fired.load(), 1);
}

// 协程函数：避免 lambda 闭包在 ASAN detect_stack_use_after_scope 下误报
Task<int> make_cancellable_long_task(std::atomic<bool>& started,
                                     std::atomic<bool>& saw_cancelled,
                                     CancellationToken token) {
    started.store(true);
    for (int i = 0; i < 100; ++i) {
        co_await ClockAwaiter(std::chrono::milliseconds(5));
        // Cooperative cancellation check
        if (token.is_cancelled()) {
            saw_cancelled.store(true);
            co_return -1;
        }
    }
    co_return 42;
}

// 延迟后取消 source 的协程
Task<void> make_delayed_cancel(CancellationTokenSource& cts,
                              std::chrono::milliseconds delay) {
    co_await ClockAwaiter(delay);
    cts.cancel();
    co_await ClockAwaiter(std::chrono::milliseconds(30));
}

TEST_CASE(task_attach_cancellation_token) {
    std::cout << "\n=== Task::attach_cancellation_token ===\n";
    CancellationTokenSource cts;
    auto token = cts.token();

    std::atomic<bool> started{false};
    std::atomic<bool> saw_cancelled{false};

    auto long_task = make_cancellable_long_task(started, saw_cancelled, token);
    long_task.attach_cancellation_token(token);

    auto runner = make_delayed_cancel(cts, std::chrono::milliseconds(20));
    sync_wait(std::move(runner));

    // 协作取消语义（评审修复波）：attach token 取消后 ClockAwaiter
    // 立即唤醒并抛 TaskCancelledException，任务不再睡满一轮再靠
    // token 检查退出。两种退出方式都算取消生效，但必须明确区分
    // 记录（旧断言只认 saw_cancelled，与新语义不符，非凑绿）。
    int result = -100;
    bool cancelled_exit = false;
    try {
        result = long_task.get();
    } catch (const TaskCancelledException&) {
        cancelled_exit = true;
    } catch (...) {
    }
    (void)result;
    TEST_EXPECT_TRUE(saw_cancelled.load() || cancelled_exit);
}


// ---- 回调注销 / 异常隔离 ----

TEST_CASE(cancellation_unregister_before_cancel) {
    std::cout << "\n=== unregister before cancel ===\n";
    CancellationTokenSource cts;
    auto token = cts.token();
    std::atomic<int> fired{0};
    void* h = token.register_callback([](void* p) {
        *static_cast<std::atomic<int>*>(p) += 1;
    }, &fired);
    TEST_EXPECT_TRUE(h != nullptr);
    token.unregister_callback(h);
    cts.cancel();
    TEST_EXPECT_EQ(fired.load(), 0);
}

TEST_CASE(cancellation_throwing_callback_is_contained) {
    std::cout << "\n=== throwing callback does not lose other callbacks ===\n";
    CancellationTokenSource cts;
    auto token = cts.token();
    std::atomic<int> fired{0};
    // 先注册正常回调，再注册抛异常回调（链表头插，抛异常者先执行）
    token.register_callback([](void* p) {
        *static_cast<std::atomic<int>*>(p) += 1;
    }, &fired);
    token.register_callback([](void*) {
        throw std::runtime_error("bad callback");
    }, nullptr);
    bool cancel_threw = false;
    try {
        cts.cancel();
    } catch (...) {
        cancel_threw = true;
    }
    TEST_EXPECT_FALSE(cancel_threw);
    TEST_EXPECT_EQ(fired.load(), 1);
    TEST_EXPECT_TRUE(token.is_cancelled());
}

// 注销与取消并发竞态：unregister 返回后 ctx 立即释放（置 dead），
// 回调若在此后执行会读到 dead 并计数——旧实现有此 UAF 窗口。
TEST_CASE(cancellation_unregister_cancel_race) {
    std::cout << "\n=== unregister vs cancel race (stress) ===\n";
    std::atomic<int> violations{0};
    constexpr int kIters = 2000;
    for (int i = 0; i < kIters; ++i) {
        CancellationTokenSource cts;
        auto token = cts.token();
        struct Ctx {
            std::atomic<bool> alive{true};
            std::atomic<int>* violations;
        };
        Ctx ctx{true, &violations};
        void* h = token.register_callback([](void* p) {
            auto* c = static_cast<Ctx*>(p);
            if (!c->alive.load(std::memory_order_acquire)) {
                c->violations->fetch_add(1);
            }
        }, &ctx);
        std::thread canceller([&] { cts.cancel(); });
        token.unregister_callback(h);
        ctx.alive.store(false, std::memory_order_release);
        canceller.join();
    }
    TEST_EXPECT_EQ(violations.load(), 0);
}

// ---- TaskGroup ----

TEST_CASE(task_group_cancel_actually_cancels) {
    std::cout << "\n=== TaskGroup cancel_all triggers token ===\n";
    TaskGroup group;
    auto token = group.token();
    std::atomic<int> fired{0};
    token.register_callback([](void* p) {
        *static_cast<std::atomic<int>*>(p) += 1;
    }, &fired);
    TEST_EXPECT_FALSE(group.is_cancelled());
    group.cancel_all();
    TEST_EXPECT_TRUE(group.is_cancelled());
    TEST_EXPECT_TRUE(token.is_cancelled());
    TEST_EXPECT_EQ(fired.load(), 1);
    group.mark_joined();
}

TEST_CASE(task_group_parent_cascade_and_isolation) {
    std::cout << "\n=== TaskGroup parent cascade / child isolation ===\n";
    CancellationTokenSource parent;
    {
        TaskGroup child(parent.token());
        auto child_token = child.token();
        child.cancel_all();
        TEST_EXPECT_TRUE(child_token.is_cancelled());
        TEST_EXPECT_FALSE(parent.is_cancelled());  // 子取消不误伤父
        child.mark_joined();
    }
    {
        TaskGroup child(parent.token());
        auto child_token = child.token();
        parent.cancel();
        TEST_EXPECT_TRUE(child_token.is_cancelled());  // 父取消级联子
        TEST_EXPECT_TRUE(child.is_cancelled());
        child.mark_joined();
    }
    // parent 已取消时新建组应立即处于取消态
    TaskGroup late(parent.token());
    TEST_EXPECT_TRUE(late.is_cancelled());
    late.mark_joined();
}

TEST_CASE(task_group_dtor_cancels_unjoined) {
    std::cout << "\n=== TaskGroup dtor cancels when not joined ===\n";
    CancellationToken token;
    {
        TaskGroup group;
        token = group.token();
        TEST_EXPECT_FALSE(token.is_cancelled());
    }  // 未 mark_joined 析构 -> 自动取消，子任务不悬空
    TEST_EXPECT_TRUE(token.is_cancelled());

    CancellationToken token2;
    {
        TaskGroup group;
        token2 = group.token();
        group.mark_joined();
    }
    TEST_EXPECT_FALSE(token2.is_cancelled());
}

TEST_CASE(task_group_parent_cancel_after_group_destroyed) {
    std::cout << "\n=== parent cancel after group destroyed (no dangling) ===\n";
    CancellationTokenSource parent;
    {
        TaskGroup group(parent.token());
        group.mark_joined();
    }  // 组先析构，parent 回调已摘除
    parent.cancel();  // 不得访问已释放的 group
    TEST_EXPECT_TRUE(parent.is_cancelled());
}

TEST_CASE(task_group_nested) {
    std::cout << "\n=== nested TaskGroup ===\n";
    TaskGroup outer;
    TaskGroup inner(outer.token());
    auto inner_token = inner.token();
    outer.cancel_all();
    TEST_EXPECT_TRUE(inner_token.is_cancelled());
    inner.mark_joined();
    outer.mark_joined();
}

// ---- CoroutineScope ----

namespace {
// 最小协程类型：挂起在 initial_suspend，帧内 guard 析构计数
struct ScopeProbe {
    struct promise_type {
        ScopeProbe get_return_object() {
            return {std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_never initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_void() {}
        void unhandled_exception() {}
    };
    std::coroutine_handle<> handle;
};

struct FrameGuard {
    std::atomic<int>* destroyed;
    ~FrameGuard() { destroyed->fetch_add(1); }
};

ScopeProbe make_probe(std::atomic<int>& destroyed) {
    FrameGuard guard{&destroyed};
    co_await std::suspend_always{};
}
}  // namespace

TEST_CASE(coroutine_scope_cancel_destroys_frames) {
    std::cout << "\n=== CoroutineScope cancel destroys frames once ===\n";
    std::atomic<int> destroyed{0};
    CoroutineScope scope;
    auto probe = make_probe(destroyed);
    TEST_EXPECT_TRUE(scope.register_coroutine(probe.handle));
    TEST_EXPECT_EQ(static_cast<int>(scope.size()), 1);
    scope.cancel_all();
    TEST_EXPECT_EQ(destroyed.load(), 1);
    TEST_EXPECT_TRUE(scope.is_cancelled());
    TEST_EXPECT_TRUE(scope.token().is_cancelled());
    scope.cancel_all();  // 幂等：不 double-destroy
    TEST_EXPECT_EQ(destroyed.load(), 1);
}

TEST_CASE(coroutine_scope_register_after_cancel) {
    std::cout << "\n=== register after cancel destroys, not drops ===\n";
    std::atomic<int> destroyed{0};
    CoroutineScope scope;
    scope.cancel_all();
    auto probe = make_probe(destroyed);
    TEST_EXPECT_FALSE(scope.register_coroutine(probe.handle));
    TEST_EXPECT_EQ(destroyed.load(), 1);  // 立即销毁，不泄漏
}

TEST_CASE(coroutine_scope_parent_cascade) {
    std::cout << "\n=== CoroutineScope parent cascade ===\n";
    std::atomic<int> destroyed{0};
    CancellationTokenSource parent;
    {
        CoroutineScope scope(parent.token());
        auto probe = make_probe(destroyed);
        TEST_EXPECT_TRUE(scope.register_coroutine(probe.handle));
        parent.cancel();
        TEST_EXPECT_EQ(destroyed.load(), 1);
        TEST_EXPECT_TRUE(scope.is_cancelled());
    }
    // scope 已析构后再 cancel parent：无悬空访问
    CancellationTokenSource parent2;
    {
        CoroutineScope scope(parent2.token());
    }
    parent2.cancel();
    TEST_EXPECT_TRUE(parent2.is_cancelled());
}

namespace {
// 帧析构时重入 scope register：旧实现持锁 destroy 会死锁
struct ReentrantGuard {
    CoroutineScope* scope;
    std::atomic<int>* inner_destroyed;
    ~ReentrantGuard() {
        auto probe = make_probe(*inner_destroyed);
        scope->register_coroutine(probe.handle);
    }
};

ScopeProbe make_reentrant_probe(CoroutineScope& scope,
                                std::atomic<int>& inner_destroyed) {
    ReentrantGuard guard{&scope, &inner_destroyed};
    co_await std::suspend_always{};
}
}  // namespace

TEST_CASE(coroutine_scope_reentrant_register_no_deadlock) {
    std::cout << "\n=== frame dtor re-enters scope (no deadlock) ===\n";
    std::atomic<int> inner_destroyed{0};
    CoroutineScope scope;
    auto probe = make_reentrant_probe(scope, inner_destroyed);
    TEST_EXPECT_TRUE(scope.register_coroutine(probe.handle));
    scope.cancel_all();  // destroy -> guard 析构 -> register（已取消路径）
    TEST_EXPECT_EQ(inner_destroyed.load(), 1);
}

int main() {
    TEST_SUITE("cancellation");
    TestRunner::print_summary();
    return TestRunner::all_passed() ? 0 : 1;
}
