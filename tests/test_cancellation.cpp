/**
 * @file test_cancellation.cpp
 * @brief Tests for CancellationToken / CancellationTokenSource / cancellation_point.
 */

#include <atomic>
#include <memory>
#include <type_traits>
#include <vector>
#include <chrono>
#include <iostream>
#include <thread>

#include "flowcoro.hpp"
#include "flowcoro/coroutine_scope.h"
#include "test_framework.h"

using namespace flowcoro;
using namespace flowcoro::test;
using namespace std::chrono;

// ---- OOM 定向注入（fix2 P2-11）：只失败本线程下一个指定尺寸的分配，
// 精确打 owned_frames / entries / tracked 的 vector 扩容点。
// sanitizer 构建不替换 operator new（与 ASan/TSan 分配器拦截冲突），
// 那些构建用 throwing-move 变体覆盖回滚路径。
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
#define FLOWCORO_TEST_ALLOC_INJECTION 1
#include <cstdlib>
#include <new>
#if defined(_WIN32)
#include <malloc.h>  // _aligned_malloc / _aligned_free (MinGW 无 posix_memalign)
#endif
namespace {
thread_local long tls_fail_size = -1;  // -1 不注入；否则失败该尺寸分配
bool alloc_should_fail(std::size_t n) {
    if (tls_fail_size >= 0 && static_cast<long>(n) == tls_fail_size) {
        tls_fail_size = -1;
        return true;
    }
    return false;
}
}  // namespace
void* operator new(std::size_t n) {
    if (alloc_should_fail(n)) throw std::bad_alloc();
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t n) { return operator new(n); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
    try { return operator new(n); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t n, const std::nothrow_t& t) noexcept {
    return operator new(n, t);
}
void* operator new(std::size_t n, std::align_val_t al) {
    if (alloc_should_fail(n)) throw std::bad_alloc();
#if defined(_WIN32)
    void* p = _aligned_malloc(n ? n : 1, static_cast<std::size_t>(al));
    if (!p) throw std::bad_alloc();
    return p;
#else
    void* p = nullptr;
    if (posix_memalign(&p, static_cast<std::size_t>(al), n ? n : 1) != 0)
        throw std::bad_alloc();
    return p;
#endif
}
void* operator new[](std::size_t n, std::align_val_t al) {
    return operator new(n, al);
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
namespace {
void aligned_free(void* p) noexcept {
#if defined(_WIN32)
    _aligned_free(p);
#else
    std::free(p);
#endif
}
}  // namespace
void operator delete(void* p, std::align_val_t) noexcept { aligned_free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { aligned_free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept {
    aligned_free(p);
}
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept {
    aligned_free(p);
}
#endif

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

// ---- 评审修复波回归（2026-12-22 结构化并发五条）----

// 第 1 条：回调内销毁唯一持有者 source -> 不 UAF，其余回调照常触发
TEST_CASE(callback_destroys_sole_source) {
    std::cout << "\n=== callback destroys sole source owner ===\n";
    auto cts = std::make_unique<CancellationTokenSource>();
    std::atomic<int> fired{0};
    {
        auto token = cts->token();
        // 先注册观察者，后注册销毁者（LIFO：销毁者先执行）
        token.register_callback([](void* p) {
            *static_cast<std::atomic<int>*>(p) += 1;
        }, &fired);
        token.register_callback([](void* p) {
            static_cast<std::unique_ptr<CancellationTokenSource>*>(p)->reset();
        }, &cts);
    }  // token 拷贝释放，source 成唯一持有者
    // cancel 经裸指针调用：回调中途 source 被销毁
    CancellationTokenSource* raw = cts.get();
    raw->cancel();
    TEST_EXPECT_TRUE(cts == nullptr);
    TEST_EXPECT_EQ(fired.load(), 1);  // 销毁后其余回调仍触发
}

// 第 1 条：回调内销毁 TaskGroup / CoroutineScope -> 不 UAF
TEST_CASE(callback_destroys_group_and_scope) {
    std::cout << "\n=== callback destroys group/scope ===\n";
    {
        auto group = std::make_unique<TaskGroup>();
        auto token = group->token();
        std::atomic<int> fired{0};
        token.register_callback([](void* p) {
            *static_cast<std::atomic<int>*>(p) += 1;
        }, &fired);
        token.register_callback([](void* p) {
            static_cast<std::unique_ptr<TaskGroup>*>(p)->reset();
        }, &group);
        TaskGroup* raw = group.get();
        raw->cancel_all();
        TEST_EXPECT_TRUE(group == nullptr);
        TEST_EXPECT_EQ(fired.load(), 1);
        TEST_EXPECT_TRUE(token.is_cancelled());
    }
    {
        auto scope = std::make_unique<CoroutineScope>();
        auto token = scope->token();
        std::atomic<int> destroyed{0};
        auto probe = make_probe(destroyed);
        TEST_EXPECT_TRUE(scope->register_coroutine(probe.handle));
        token.register_callback([](void* p) {
            static_cast<std::unique_ptr<CoroutineScope>*>(p)->reset();
        }, &scope);
        CoroutineScope* raw = scope.get();
        raw->cancel_all();  // 回调销毁 scope，登记帧仍须被销毁
        TEST_EXPECT_TRUE(scope == nullptr);
        TEST_EXPECT_EQ(destroyed.load(), 1);
    }
}

// 第 1 条：帧析构销毁 scope，其余登记帧仍销毁
namespace {
struct ScopeDestroyGuard {
    std::unique_ptr<CoroutineScope>* owner;
    ~ScopeDestroyGuard() { owner->reset(); }
};
ScopeProbe make_scope_destroy_probe(std::unique_ptr<CoroutineScope>& owner) {
    ScopeDestroyGuard guard{&owner};
    co_await std::suspend_always{};
}
}  // namespace

TEST_CASE(frame_dtor_destroys_scope) {
    std::cout << "\n=== frame dtor destroys scope, rest still destroyed ===\n";
    auto scope = std::make_unique<CoroutineScope>();
    std::atomic<int> destroyed{0};
    auto p1 = make_probe(destroyed);
    auto p2 = make_scope_destroy_probe(scope);
    TEST_EXPECT_TRUE(scope->register_coroutine(p1.handle));
    TEST_EXPECT_TRUE(scope->register_coroutine(p2.handle));
    CoroutineScope* raw = scope.get();
    raw->cancel_all();  // LIFO 无关：destroy 顺序为登记序，p2 析构销毁 scope
    TEST_EXPECT_TRUE(scope == nullptr);
    TEST_EXPECT_EQ(destroyed.load(), 1);
}

// 第 2 条：长寿 token register/unregister 循环 node 回收，计数回基线
TEST_CASE(callback_nodes_recycled) {
    std::cout << "\n=== callback nodes recycled on unregister ===\n";
    CancellationTokenSource cts;
    auto token = cts.token();
    constexpr int kIters = 200000;
    for (int i = 0; i < kIters; ++i) {
        void* h = token.register_callback([](void*) {}, nullptr);
        token.unregister_callback(h);
    }
    TEST_EXPECT_EQ(static_cast<int>(token.registered_callback_count()), 0);
    // fire 后 unregister 同样回收
    std::vector<void*> handles;
    for (int i = 0; i < 1000; ++i) {
        handles.push_back(token.register_callback([](void*) {}, nullptr));
    }
    TEST_EXPECT_EQ(static_cast<int>(token.registered_callback_count()), 1000);
    cts.cancel();
    for (void* h : handles) token.unregister_callback(h);
    TEST_EXPECT_EQ(static_cast<int>(token.registered_callback_count()), 0);
}

// 第 3 条：track 与 cancel_all 竞态——track true 必收到取消，
// cancel 完成后 track 必 false
TEST_CASE(task_group_track_cancel_race) {
    std::cout << "\n=== track vs cancel_all race (stress) ===\n";
    std::atomic<int> violations{0};
    for (int i = 0; i < 500; ++i) {
        TaskGroup group;
        auto token = group.token();
        std::atomic<int> fired{0};
        token.register_callback([](void* p) {
            *static_cast<std::atomic<int>*>(p) += 1;
        }, &fired);
        std::atomic<bool> track_result{false};
        std::atomic<int> destroyed{0};
        auto probe = make_probe(destroyed);
        std::thread tracker([&] {
            track_result.store(group.track(probe.handle));
        });
        std::thread canceller([&] { group.cancel_all(); });
        tracker.join();
        canceller.join();
        if (track_result.load() && fired.load() != 1) {
            violations.fetch_add(1);  // track true 却错过取消
        }
        // 闸门已关：后续 track 必 false
        if (group.track(probe.handle)) violations.fetch_add(1);
        group.untrack(probe.handle);
        probe.handle.destroy();
        group.mark_joined();
    }
    TEST_EXPECT_EQ(violations.load(), 0);
}

// 第 3 条：track/untrack/cleanup_completed/tracked_count 真记账
TEST_CASE(task_group_track_accounting) {
    std::cout << "\n=== track/untrack/cleanup accounting ===\n";
    TaskGroup group;
    std::atomic<int> destroyed{0};
    auto p1 = make_probe(destroyed);
    auto p2 = make_probe(destroyed);
    TEST_EXPECT_TRUE(group.track(p1.handle));
    TEST_EXPECT_TRUE(group.track(p2.handle));
    TEST_EXPECT_EQ(static_cast<int>(group.tracked_count()), 2);
    TEST_EXPECT_TRUE(group.untrack(p1.handle));
    TEST_EXPECT_FALSE(group.untrack(p1.handle));  // 已摘除
    TEST_EXPECT_EQ(static_cast<int>(group.tracked_count()), 1);
    p1.handle.destroy();
    // p2 resume 到完成，cleanup 摘除（非所有权：不 destroy 帧）
    p2.handle.resume();
    TEST_EXPECT_TRUE(p2.handle.done());
    TEST_EXPECT_EQ(static_cast<int>(group.cleanup_completed()), 1);
    TEST_EXPECT_EQ(static_cast<int>(group.tracked_count()), 0);
    p2.handle.destroy();
    group.join();  // 空组 join 立即返回
    TEST_EXPECT_TRUE(group.joined());
}

// 第 4 条：spawn + join 真等齐回收
namespace {
Task<void> make_sleep_child(std::atomic<int>& done_count, int ms) {
    co_await ClockAwaiter(std::chrono::milliseconds(ms));
    done_count.fetch_add(1);
}
Task<void> make_throwing_child() {
    co_await ClockAwaiter(std::chrono::milliseconds(5));
    throw std::runtime_error("child boom");
}
Task<void> make_sibling_child(CancellationToken token,
                              std::atomic<bool>& saw_cancel) {
    // 协作取消语义（评审修复波）：取消在 sleep 的 await_resume 抛
    // TaskCancelledException，不再等睡醒后查 token。捕获记录后
    // 原样重抛，断言仍验「兄弟确实观测到取消」。
    try {
        for (int i = 0; i < 200; ++i) {
            co_await ClockAwaiter(std::chrono::milliseconds(5));
            if (token.is_cancelled()) {
                saw_cancel.store(true);
                co_return;
            }
        }
    } catch (const TaskCancelledException&) {
        saw_cancel.store(true);
        throw;
    }
}
}  // namespace

TEST_CASE(task_group_spawn_join) {
    std::cout << "\n=== spawn + join waits and reaps ===\n";
    TaskGroup group;
    std::atomic<int> done_count{0};
    TEST_EXPECT_TRUE(group.spawn(make_sleep_child(done_count, 30)));
    TEST_EXPECT_TRUE(group.spawn(make_sleep_child(done_count, 10)));
    TEST_EXPECT_TRUE(group.spawn(make_sleep_child(done_count, 20)));
    TEST_EXPECT_EQ(static_cast<int>(group.owned_count()), 3);
    TEST_EXPECT_FALSE(group.try_join_for(std::chrono::milliseconds(1)));
    group.join();
    TEST_EXPECT_EQ(done_count.load(), 3);
    TEST_EXPECT_EQ(static_cast<int>(group.active_count()), 0);
    TEST_EXPECT_TRUE(group.joined());
}

TEST_CASE(task_group_spawn_after_cancel_reclaimed) {
    std::cout << "\n=== spawn after cancel rejected and reclaimed ===\n";
    TaskGroup group;
    group.cancel_all();
    std::atomic<int> destroyed{0};
    auto make_child = [&]() -> Task<void> {
        FrameGuard guard{&destroyed};
        co_await ClockAwaiter(std::chrono::milliseconds(1000));
    };
    TEST_EXPECT_FALSE(group.spawn(make_child()));
    // 子任务帧经 safe_destroy 延迟回收，轮询等 guard 析构
    for (int i = 0; i < 200 && destroyed.load() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    TEST_EXPECT_EQ(destroyed.load(), 1);
    group.join();
}

TEST_CASE(task_group_child_exception_cancels_siblings) {
    std::cout << "\n=== child exception cancels siblings, join rethrows ===\n";
    TaskGroup group;
    std::atomic<bool> saw_cancel{false};
    TEST_EXPECT_TRUE(group.spawn(make_sibling_child(group.token(), saw_cancel)));
    TEST_EXPECT_TRUE(group.spawn(make_throwing_child()));
    bool rethrew = false;
    try {
        group.join();
    } catch (const std::runtime_error& e) {
        rethrew = std::string(e.what()) == "child boom";
    }
    TEST_EXPECT_TRUE(rethrew);
    TEST_EXPECT_TRUE(saw_cancel.load());
    TEST_EXPECT_EQ(static_cast<int>(group.active_count()), 0);
}

namespace {
Task<void> make_join_async_parent(TaskGroup& group,
                                 std::atomic<int>& done_count) {
    group.spawn(make_sleep_child(done_count, 20));
    group.spawn(make_sleep_child(done_count, 40));
    co_await group.join_async();
    done_count.fetch_add(100);  // 等齐后才执行
}
struct JoinProbe {
    struct promise_type {
        JoinProbe get_return_object() {
            return {std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_never initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_void() {}
        void unhandled_exception() {}
    };
    std::coroutine_handle<> handle;
};
JoinProbe make_join_probe(TaskGroup& group, std::atomic<bool>& resumed) {
    co_await group.join_async();
    resumed.store(true);
}
}  // namespace

TEST_CASE(task_group_join_async) {
    std::cout << "\n=== join_async waits in coroutine ===\n";
    TaskGroup group;
    std::atomic<int> done_count{0};
    sync_wait(make_join_async_parent(group, done_count));
    TEST_EXPECT_EQ(done_count.load(), 102);
    group.join();
}

// 共性病②：join_async 等待帧被销毁 -> waiter 摘除，不 resume 死帧
TEST_CASE(join_async_waiter_removed_on_frame_destroy) {
    std::cout << "\n=== join_async waiter removed on frame destroy ===\n";
    TaskGroup group;
    std::atomic<int> destroyed{0};
    auto probe = make_probe(destroyed);
    TEST_EXPECT_TRUE(group.track(probe.handle));
    std::atomic<bool> resumed{false};
    auto waiter = make_join_probe(group, resumed);  // 挂起在 join_async
    waiter.handle.destroy();  // 帧销毁 -> awaiter 析构摘 waiter
    TEST_EXPECT_TRUE(group.untrack(probe.handle));  // 触发 notify
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    TEST_EXPECT_FALSE(resumed.load());  // 死帧未被 resume
    probe.handle.destroy();
    group.join();
}

// 第 4 条：CoroutineScope release / cleanup 计数 / join / register_task
TEST_CASE(coroutine_scope_release_cleanup_join) {
    std::cout << "\n=== scope release/cleanup/join ===\n";
    std::atomic<int> destroyed{0};
    CoroutineScope scope;
    auto p1 = make_probe(destroyed);
    auto p2 = make_probe(destroyed);
    TEST_EXPECT_TRUE(scope.register_coroutine(p1.handle));
    TEST_EXPECT_TRUE(scope.register_coroutine(p2.handle));
    TEST_EXPECT_TRUE(scope.release(p1.handle));
    TEST_EXPECT_FALSE(scope.release(p1.handle));
    TEST_EXPECT_EQ(static_cast<int>(scope.size()), 1);
    // try_join 超时：p2 未完成
    TEST_EXPECT_FALSE(scope.try_join_for(std::chrono::milliseconds(5)));
    p2.handle.resume();  // p2 完成
    TEST_EXPECT_EQ(static_cast<int>(scope.cleanup_completed()), 1);
    TEST_EXPECT_EQ(destroyed.load(), 1);  // cleanup destroy 已完成帧
    scope.join();  // 已空，立即返回
    scope.cancel_all();
    TEST_EXPECT_EQ(destroyed.load(), 1);  // p1 已 release，不被销毁
    p1.handle.destroy();
    TEST_EXPECT_EQ(destroyed.load(), 2);
}

namespace {
Task<void> make_scope_task_child(std::atomic<int>& destroyed) {
    FrameGuard guard{&destroyed};
    co_await ClockAwaiter(std::chrono::milliseconds(1000));
}
}  // namespace

TEST_CASE(coroutine_scope_register_task) {
    std::cout << "\n=== scope register_task ownership ===\n";
    std::atomic<int> destroyed{0};
    {
        CoroutineScope scope;
        TEST_EXPECT_TRUE(scope.register_task(make_scope_task_child(destroyed)));
        TEST_EXPECT_EQ(static_cast<int>(scope.size()), 1);
    }  // 析构 cancel + 认领销毁（核心协议异步回收，见 coroutine_scope.h）
    // 集成对账：硬 destroy 与池 worker 的取消唤醒 resume 竞态 UAF，
    // 改走 claim_destroy_frame 后帧析构异步到账，等到账再断言。
    for (int i = 0; i < 200 && destroyed.load() < 1; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    TEST_EXPECT_EQ(destroyed.load(), 1);
    // 已取消 scope register_task 返回 false 且帧销毁（同异步回收）
    CoroutineScope scope;
    scope.cancel_all();
    TEST_EXPECT_FALSE(scope.register_task(make_scope_task_child(destroyed)));
    for (int i = 0; i < 200 && destroyed.load() < 2; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    TEST_EXPECT_EQ(destroyed.load(), 2);
}

// 第 5 条：默认 token 显式语义 + noexcept 真话 + LIFO
TEST_CASE(default_token_explicit) {
    std::cout << "\n=== default token explicit semantics ===\n";
    CancellationToken token;
    TEST_EXPECT_FALSE(token.is_valid());
    TEST_EXPECT_FALSE(static_cast<bool>(token));
    TEST_EXPECT_FALSE(token.is_cancelled());
    std::atomic<int> fired{0};
    void* h = token.register_callback([](void* p) {
        *static_cast<std::atomic<int>*>(p) += 1;
    }, &fired);
    TEST_EXPECT_TRUE(h != nullptr);  // 真实登记，不静默吞
    TEST_EXPECT_EQ(static_cast<int>(token.registered_callback_count()), 1);
    TEST_EXPECT_EQ(fired.load(), 0);  // 永不触发
    token.unregister_callback(h);
    TEST_EXPECT_EQ(static_cast<int>(token.registered_callback_count()), 0);
    CancellationToken other;
    TEST_EXPECT_TRUE(token == other);
    // attach 默认 token = 无取消源，不 terminate（Task<int> 有 attach）
    auto make_int_child = []() -> Task<int> {
        co_await ClockAwaiter(std::chrono::milliseconds(5));
        co_return 7;
    };
    auto child = make_int_child();
    child.attach_cancellation_token(token);
    TEST_EXPECT_EQ(sync_wait(std::move(child)), 7);
}

TEST_CASE(callback_lifo_and_noexcept) {
    std::cout << "\n=== callback LIFO + noexcept contract ===\n";
    static_assert(noexcept(std::declval<const CancellationToken&>()
                               .register_callback(nullptr, nullptr)));
    static_assert(noexcept(std::declval<const CancellationToken&>()
                               .unregister_callback(nullptr)));
    static_assert(noexcept(std::declval<const CancellationTokenSource&>()
                               .cancel()));
    CancellationTokenSource cts;
    auto token = cts.token();
    std::vector<int> order;
    for (int i = 1; i <= 3; ++i) {
        token.register_callback([](void* p) {
            static_cast<std::vector<int>*>(p)->push_back(
                static_cast<int>(static_cast<std::vector<int>*>(p)->size()) + 1);
        }, &order);
    }
    cts.cancel();
    // LIFO 触发顺序下，push 顺序即触发顺序：3 个回调全触发
    TEST_EXPECT_EQ(static_cast<int>(order.size()), 3);
    // 精确 LIFO：用 ctx 编号验证
    CancellationTokenSource cts2;
    auto token2 = cts2.token();
    std::vector<int> seq;
    struct Ctx { std::vector<int>* seq; int id; };
    Ctx c1{&seq, 1}, c2{&seq, 2}, c3{&seq, 3};
    auto record = [](void* p) {
        auto* c = static_cast<Ctx*>(p);
        c->seq->push_back(c->id);
    };
    token2.register_callback(record, &c1);
    token2.register_callback(record, &c2);
    token2.register_callback(record, &c3);
    cts2.cancel();
    TEST_EXPECT_TRUE((seq == std::vector<int>{3, 2, 1}));
}

// spawn 与 cancel 并发：要么拒绝回收，要么接受且 join 能等齐
TEST_CASE(task_group_spawn_cancel_race) {
    std::cout << "\n=== spawn vs cancel race (stress) ===\n";
    for (int i = 0; i < 100; ++i) {
        TaskGroup group;
        std::atomic<int> done_count{0};
        static std::atomic<bool> sink{false};
        std::thread spawner([&] {
            group.spawn(make_sibling_child(group.token(), sink));
        });
        std::thread canceller([&] { group.cancel_all(); });
        spawner.join();
        canceller.join();
        group.cancel_all();
        group.join();  // 不挂死即通过（ASan/TSan 抓竞态）
        (void)done_count;
    }
    TEST_EXPECT_TRUE(true);
}


// =====================================================================
// fix2 复评回归：P1-4 join_async 串行 claim / P1-5 joined_flag /
// P2-11 register_task 契约收窄 + spawn/register OOM 回滚
// =====================================================================
namespace {
bool wait_until_eq(std::atomic<int>& v, int target, int timeout_ms = 3000) {
    for (int waited = 0; waited < timeout_ms && v.load() != target;
         waited += 5) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return v.load() == target;
}
Task<void> make_cancellable_sleep(std::atomic<int>& destroyed,
                                  std::atomic<bool>& saw_cancel) {
    FrameGuard guard{&destroyed};
    try {
        co_await ClockAwaiter(std::chrono::milliseconds(5000));
    } catch (const TaskCancelledException&) {
        saw_cancel.store(true);
    }
}
// 先醒的 waiter 在 resume 中销毁后一个 waiter 帧（raw 帧）
JoinProbe make_destroying_waiter(TaskGroup& group,
                                 std::coroutine_handle<>* victim,
                                 std::atomic<bool>& a_done) {
    co_await group.join_async();
    if (victim && *victim) {
        victim->destroy();
        *victim = nullptr;
    }
    a_done.store(true);
}
JoinProbe make_destroying_waiter_task(
    TaskGroup& group, std::unique_ptr<Task<void>>* victim,
    std::atomic<bool>& a_done) {
    co_await group.join_async();
    victim->reset();  // Task 析构 safe_destroy = claim 销毁协议
    a_done.store(true);
}
Task<void> make_task_join_waiter(TaskGroup& group,
                                 std::atomic<bool>& parked,
                                 std::atomic<bool>& resumed,
                                 std::atomic<int>& destroyed) {
    FrameGuard guard{&destroyed};
    parked.store(true);
    co_await group.join_async();
    resumed.store(true);
}
}  // namespace

// P1-4：批量裸 resume 时 A 销毁 B 后仍 resume B 死帧（ASan UAF 3/3）。
// 串行 claim 后 B 在被 claim 前已被 dtor 摘链，永不 resume。
TEST_CASE(join_async_notify_serial_destroy_other_waiter) {
    std::cout << "\n=== join_async notify serial: A destroys B ===\n";
    for (int iter = 0; iter < 20; ++iter) {
        TaskGroup group;
        std::atomic<int> destroyed{0};
        auto probe = make_probe(destroyed);
        TEST_EXPECT_TRUE(group.track(probe.handle));
        std::atomic<bool> b_resumed{false}, a_done{false};
        auto waiter_b = make_join_probe(group, b_resumed);  // 先登记
        std::coroutine_handle<> victim = waiter_b.handle;
        auto waiter_a = make_destroying_waiter(group, &victim, a_done);
        TEST_EXPECT_TRUE(group.untrack(probe.handle));  // 触发 notify
        TEST_EXPECT_TRUE(a_done.load());
        TEST_EXPECT_FALSE(b_resumed.load());  // B 死帧未被 resume
        waiter_a.handle.destroy();
        probe.handle.destroy();
        group.join();
    }
}

// P1-4（Task 帧版）：A 以 claim 协议销毁 B，notify claim B 时
// begin_execute 见 DestroyClaimed 丢弃，不 resume、不 UAF。
TEST_CASE(join_async_task_waiter_claim_destroyed_by_first) {
    std::cout << "\n=== join_async notify serial: A claim-destroys B ===\n";
    for (int iter = 0; iter < 10; ++iter) {
        TaskGroup group;
        std::atomic<int> destroyed{0};
        auto probe = make_probe(destroyed);
        TEST_EXPECT_TRUE(group.track(probe.handle));
        std::atomic<bool> parked{false}, b_resumed{false}, a_done{false};
        std::atomic<int> b_destroyed{0};
        // Task eager（initial_suspend suspend_never）：创建即运行到
        // join_async 挂起，不可再 schedule_resume（会越过等待点）。
        auto waiter_b = std::make_unique<Task<void>>(make_task_join_waiter(
            group, parked, b_resumed, b_destroyed));
        TEST_EXPECT_TRUE(parked.load());
        TEST_EXPECT_FALSE(b_resumed.load());
        auto waiter_a =
            make_destroying_waiter_task(group, &waiter_b, a_done);
        TEST_EXPECT_TRUE(group.untrack(probe.handle));
        TEST_EXPECT_TRUE(a_done.load());
        TEST_EXPECT_FALSE(b_resumed.load());
        TEST_EXPECT_TRUE(wait_until_eq(b_destroyed, 1));
        waiter_a.handle.destroy();
        probe.handle.destroy();
        group.join();
    }
}

// P1-5：join 后再 spawn/track，joined_flag 陈旧导致析构不取消。
TEST_CASE(task_group_joined_flag_reset_on_spawn_track) {
    std::cout << "\n=== joined_flag reset on spawn/track ===\n";
    {  // join 后 spawn：析构必须取消新子任务
        std::atomic<int> destroyed{0};
        std::atomic<bool> saw_cancel{false};
        {
            TaskGroup group;
            group.join();
            TEST_EXPECT_TRUE(group.joined());
            TEST_EXPECT_TRUE(
                group.spawn(make_cancellable_sleep(destroyed, saw_cancel)));
            TEST_EXPECT_FALSE(group.joined());
        }  // 未再 join 析构 -> cancel_all
        TEST_EXPECT_TRUE(wait_until_eq(destroyed, 1));
        TEST_EXPECT_TRUE(saw_cancel.load());
    }
    {  // mark_joined 后 spawn：同上
        std::atomic<int> destroyed{0};
        std::atomic<bool> saw_cancel{false};
        {
            TaskGroup group;
            group.mark_joined();
            TEST_EXPECT_TRUE(
                group.spawn(make_cancellable_sleep(destroyed, saw_cancel)));
            TEST_EXPECT_FALSE(group.joined());
        }
        TEST_EXPECT_TRUE(wait_until_eq(destroyed, 1));
        TEST_EXPECT_TRUE(saw_cancel.load());
    }
    {  // join 后 track：析构必须触发 token 取消
        std::atomic<int> destroyed{0};
        auto probe = make_probe(destroyed);
        std::atomic<int> fired{0};
        CancellationToken token;
        {
            TaskGroup group;
            group.join();
            token = group.token();
            token.register_callback(
                [](void* p) { *static_cast<std::atomic<int>*>(p) += 1; },
                &fired);
            TEST_EXPECT_TRUE(group.track(probe.handle));
            TEST_EXPECT_FALSE(group.joined());
        }
        TEST_EXPECT_EQ(fired.load(), 1);
        TEST_EXPECT_TRUE(token.is_cancelled());
        probe.handle.destroy();
    }
}

// P2-11：spawn 失败回滚（throwing-move 变体，sanitizer 构建也跑）
namespace {
struct ThrowMoveTask {
    struct Promise {
        void request_cancellation() noexcept {}
    };
    std::coroutine_handle<Promise> handle{};
    static std::atomic<bool>& armed() {
        static std::atomic<bool> a{false};
        return a;
    }
    ThrowMoveTask() = default;
    ThrowMoveTask(ThrowMoveTask&&) {
        if (armed().exchange(false))
            throw std::runtime_error("move boom");
    }
    ThrowMoveTask(const ThrowMoveTask&) = delete;
    void detach() noexcept { handle = nullptr; }
    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<>) const noexcept {}
    void await_resume() const noexcept {}
};
}  // namespace
TEST_CASE(task_group_spawn_failure_rolls_back) {
    std::cout << "\n=== spawn failure rolls back accounting ===\n";
    TaskGroup group;
    group.join();
    TEST_EXPECT_TRUE(group.joined());
    ThrowMoveTask task;
    task.handle = std::coroutine_handle<ThrowMoveTask::Promise>::from_address(
        reinterpret_cast<void*>(static_cast<uintptr_t>(0x1000)));
    ThrowMoveTask::armed().store(true);
    bool threw = false;
    try {
        group.spawn(std::move(task));
    } catch (const std::runtime_error&) {
        threw = true;
    }
    TEST_EXPECT_TRUE(threw);
    TEST_EXPECT_EQ(static_cast<int>(group.owned_count()), 0);
    TEST_EXPECT_TRUE(group.joined());  // joined_flag 回滚
    TEST_EXPECT_TRUE(group.try_join_for(std::chrono::milliseconds(100)));
}

#ifdef FLOWCORO_TEST_ALLOC_INJECTION
// P2-11：spawn owned_frames 扩容 OOM 回滚——不留 owned_active 半注册、
// wrapper 帧不泄漏、joined_flag 恢复。OwnedFrame = handle+bool = 16B。
TEST_CASE(task_group_spawn_oom_rolls_back) {
    std::cout << "\n=== spawn OOM (owned_frames push) rolls back ===\n";
    std::atomic<int> destroyed{0};
    std::atomic<bool> saw_cancel{false};
    auto child = make_cancellable_sleep(destroyed, saw_cancel);
    bool threw = false;
    {
        TaskGroup group;
        group.join();
        tls_fail_size = 16;
        try {
            group.spawn(std::move(child));
        } catch (const std::bad_alloc&) {
            threw = true;
        }
        tls_fail_size = -1;
        TEST_EXPECT_TRUE(threw);
        TEST_EXPECT_EQ(static_cast<int>(group.owned_count()), 0);
        TEST_EXPECT_TRUE(group.joined());
        TEST_EXPECT_TRUE(
            group.try_join_for(std::chrono::milliseconds(100)));
    }
    // wrapper 回滚销毁 -> 子帧 safe_destroy 异步回收，不泄漏
    TEST_EXPECT_TRUE(wait_until_eq(destroyed, 1));
}

// P2-11：register_task entries 扩容 OOM——detach 前失败，
// 所有权仍在调用方（handle 非空），scope 无半注册。Entry = 32B。
TEST_CASE(coroutine_scope_register_task_oom_rolls_back) {
    std::cout << "\n=== register_task OOM rolls back, caller keeps task ===\n";
    std::atomic<int> destroyed{0};
    CoroutineScope scope;
    {
        auto child = make_scope_task_child(destroyed);
        bool threw = false;
        tls_fail_size = 32;
        try {
            scope.register_task(child);
        } catch (const std::bad_alloc&) {
            threw = true;
        }
        tls_fail_size = -1;
        TEST_EXPECT_TRUE(threw);
        TEST_EXPECT_TRUE(child.handle != nullptr);  // 未 detach
        TEST_EXPECT_EQ(static_cast<int>(scope.size()), 0);
    }  // child 析构 safe_destroy 回收
    TEST_EXPECT_TRUE(wait_until_eq(destroyed, 1));
}

// P2-11：register_coroutine / track 扩容 OOM——抛错即未登记，
// 调用方所有权不变、joined_flag 不被污染。
TEST_CASE(scope_group_register_track_oom_no_half_state) {
    std::cout << "\n=== register_coroutine/track OOM no half state ===\n";
    std::atomic<int> destroyed{0};
    {
        CoroutineScope scope;
        auto probe = make_probe(destroyed);
        bool threw = false;
        tls_fail_size = 32;  // entries Entry
        try {
            scope.register_coroutine(probe.handle);
        } catch (const std::bad_alloc&) {
            threw = true;
        }
        tls_fail_size = -1;
        TEST_EXPECT_TRUE(threw);
        TEST_EXPECT_EQ(static_cast<int>(scope.size()), 0);
        probe.handle.destroy();  // 所有权仍在调用方
        TEST_EXPECT_EQ(destroyed.load(), 1);
    }
    {
        TaskGroup group;
        group.join();
        auto probe = make_probe(destroyed);
        bool threw = false;
        tls_fail_size = 8;  // tracked vector<handle>
        try {
            group.track(probe.handle);
        } catch (const std::bad_alloc&) {
            threw = true;
        }
        tls_fail_size = -1;
        TEST_EXPECT_TRUE(threw);
        TEST_EXPECT_EQ(static_cast<int>(group.tracked_count()), 0);
        TEST_EXPECT_TRUE(group.joined());
        probe.handle.destroy();
    }
}
#endif  // FLOWCORO_TEST_ALLOC_INJECTION

// P2-11 契约收窄：attach-only / 无接线面 TaskLike 编译期拒绝，
// 真 Task 与 attach-only spawn（wrapper 持有，接线真实）放行。
namespace {
struct AttachOnlyTask {
    struct Promise {};
    std::coroutine_handle<Promise> handle{};
    void detach() noexcept { handle = nullptr; }
    void attach_cancellation_token(const CancellationToken&) noexcept {}
    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<>) const noexcept {}
    void await_resume() const noexcept {}
};
struct NoWiringTask {
    struct Promise {};
    std::coroutine_handle<Promise> handle{};
    void detach() noexcept { handle = nullptr; }
    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<>) const noexcept {}
    void await_resume() const noexcept {}
};
template <typename T>
concept ScopeRegisterable = requires(CoroutineScope& s, T& t) {
    s.register_task(t);
};
template <typename T>
concept GroupSpawnable = requires(TaskGroup& g, T& t) { g.spawn(t); };
static_assert(!ScopeRegisterable<AttachOnlyTask>);
static_assert(!ScopeRegisterable<NoWiringTask>);
static_assert(ScopeRegisterable<Task<void>>);
static_assert(!GroupSpawnable<NoWiringTask>);
static_assert(GroupSpawnable<AttachOnlyTask>);
static_assert(GroupSpawnable<Task<void>>);
}  // namespace
TEST_CASE(register_task_spawn_contract_narrowed) {
    std::cout << "\n=== register_task/spawn contract narrowed ===\n";
    TEST_EXPECT_TRUE(true);  // 断言在编译期（上方 static_assert）
}

int main() {
    TEST_SUITE("cancellation");
    TestRunner::print_summary();
    return TestRunner::all_passed() ? 0 : 1;
}
