// Memory module tests (2026-12): pool correctness under stress and
// exhaustion, explicit failure paths, hazard-pointer slot recycling,
// and regressions for the double-construction / SSO-overflow bugs.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "flowcoro/buffer.h"
#include "flowcoro/hazard_pointer.h"
#include "flowcoro/memory.h"
#include "flowcoro/memory_pool.h"
#include "flowcoro/object_pool.h"
#include "flowcoro/safe_handle.h"
#include "flowcoro/task_allocator.h"

static int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

using namespace flowcoro;

static void test_pool_basics() {
    SimpleMemoryPool pool;
    for (std::size_t size : {1, 32, 33, 64, 128, 256, 512, 1024, 1025, 8192}) {
        void* p = pool.allocate(size);
        CHECK(p != nullptr);
        CHECK(reinterpret_cast<std::uintptr_t>(p) %
                  alignof(std::max_align_t) ==
              0);
        std::memset(p, 0xAB, size);
        pool.deallocate(p);
    }
    pool.deallocate(nullptr);  // no-op

    // Explicit failure: absurd size returns nullptr and is counted.
    auto before = pool.stats().alloc_failures;
    CHECK(pool.allocate(SIZE_MAX - 8) == nullptr);
    CHECK(pool.stats().alloc_failures == before + 1);

    // Double-free / foreign pointer detected, not silently corrupting.
    void* p = pool.allocate(64);
    CHECK(pool.try_deallocate(p));
    CHECK(!pool.try_deallocate(p));  // double free
    int stack_var = 0;
    // Foreign pointer: header bytes before it are not our magic
    // (best-effort check; use a heap block with zeroed header instead).
    void* raw = std::calloc(1, 256);
    CHECK(!pool.try_deallocate(static_cast<char*>(raw) + 64));
    std::free(raw);
    (void)stack_var;
    CHECK(pool.stats().double_free_detected >= 2);
    // Pool still works after detected misuse.
    void* q = pool.allocate(64);
    CHECK(q != nullptr);
    pool.deallocate(q);
}

static void test_pool_exhaustion_and_reuse() {
    // Hold far more blocks than TLS+global caps, then release all:
    // overflow must go back to the OS, nothing may corrupt.
    std::vector<void*> held;
    for (int i = 0; i < 5000; ++i) {
        void* p = pool_malloc(64);
        CHECK(p != nullptr);
        std::memset(p, i & 0xFF, 64);
        held.push_back(p);
    }
    for (int i = 0; i < 5000; ++i) {
        CHECK(static_cast<unsigned char*>(held[i])[0] == (i & 0xFF));
    }
    for (void* p : held) pool_free(p);
    auto s = SimpleMemoryPool::instance().stats();
    std::printf("pool stats: malloc=%zu sysfree=%zu global_cached=%zu "
                "refills=%zu drains=%zu failures=%zu\n",
                s.malloc_count, s.system_free_count, s.global_cached,
                s.batch_refills, s.batch_drains, s.alloc_failures);
    CHECK(s.global_cached <= 6 * 256);
}

static void test_pool_multithread_stress() {
    std::atomic<bool> ok{true};
    std::vector<std::thread> ts;
    for (int t = 0; t < 4; ++t) {
        ts.emplace_back([&, t] {
            std::vector<void*> mine;
            for (int i = 0; i < 50000; ++i) {
                std::size_t size = 32 << (i % 6);  // 32..1024
                void* p = pool_malloc(size);
                if (!p) { ok = false; return; }
                std::memset(p, t + 1, size);
                mine.push_back(p);
                if (mine.size() > 128) {
                    for (void* q : mine) pool_free(q);
                    mine.clear();
                }
            }
            for (void* q : mine) pool_free(q);
        });
    }
    for (auto& th : ts) th.join();
    CHECK(ok.load());

    // Cross-thread free: allocate here, free on other threads.
    std::vector<void*> blocks;
    for (int i = 0; i < 1000; ++i) blocks.push_back(pool_malloc(128));
    std::thread freer([&] {
        for (void* p : blocks) pool_free(p);
    });
    freer.join();
    void* p = pool_malloc(128);
    CHECK(p != nullptr);
    pool_free(p);
}

struct alignas(64) OverAligned {
    alignas(64) double v[8];
};

static void test_pool_allocator() {
    PoolAllocator<OverAligned> alloc;
    OverAligned* p = alloc.allocate(4);
    CHECK(reinterpret_cast<std::uintptr_t>(p) % 64 == 0);
    alloc.deallocate(p, 4);

    std::vector<int, PoolAllocator<int>> v;
    for (int i = 0; i < 10000; ++i) v.push_back(i);
    CHECK(v.size() == 10000 && v[9999] == 9999);

    bool threw = false;
    try {
        PoolAllocator<int> a;
        (void)a.allocate(SIZE_MAX / sizeof(int) + 1);
    } catch (const std::bad_array_new_length&) {
        threw = true;
    }
    CHECK(threw);
}

static void test_object_pool() {
    struct Obj { int v = 0; };
    ObjectPool<Obj> pool(4, 8);
    std::vector<std::unique_ptr<Obj>> held;
    for (int i = 0; i < 20; ++i) held.push_back(pool.acquire());
    for (auto& o : held) pool.release(std::move(o));
    auto s = pool.stats();
    CHECK(s.cached == 8);               // bounded, excess destroyed
    CHECK(s.releases_dropped == 12);
    pool.release(nullptr);              // ignored, not cached
    auto o = pool.acquire();
    CHECK(o != nullptr);
    pool.release(std::move(o));
    pool.clear();
    CHECK(pool.cached_count() == 0);
}

static void test_task_allocator() {
    CacheAlignedAllocator<double> alloc;
    double* p = alloc.allocate(16);
    CHECK(reinterpret_cast<std::uintptr_t>(p) % 64 == 0);
    alloc.deallocate(p, 16);
    bool threw = false;
    try {
        (void)alloc.allocate(SIZE_MAX / sizeof(double) + 1);
    } catch (const std::bad_array_new_length&) {
        threw = true;
    }
    CHECK(threw);
}

struct Counted {
    static std::atomic<int> constructed;
    static std::atomic<int> destroyed;
    int v = 0;
    Counted() { ++constructed; }
    explicit Counted(int x) : v(x) { ++constructed; }
    Counted(const Counted& o) : v(o.v) { ++constructed; }
    Counted(Counted&& o) noexcept : v(o.v) { ++constructed; }
    Counted& operator=(const Counted&) = default;
    Counted& operator=(Counted&&) = default;
    ~Counted() { ++destroyed; }
};
std::atomic<int> Counted::constructed{0};
std::atomic<int> Counted::destroyed{0};

static void test_ring_buffer() {
    Counted::constructed = 0;
    Counted::destroyed = 0;
    {
        CacheFriendlyRingBuffer<Counted, 8> rb;
        CHECK(rb.capacity() == 7);
        CHECK(rb.empty());
        for (int i = 0; i < 7; ++i) CHECK(rb.push(Counted(i)));
        CHECK(rb.full());
        CHECK(!rb.push(Counted(99)));  // full: explicit false
        Counted out;
        for (int i = 0; i < 7; ++i) {
            CHECK(rb.pop(out));
            CHECK(out.v == i);
        }
        CHECK(rb.empty());
        CHECK(!rb.pop(out));
    }
    // Exactly-once construction/destruction of the 8 slots
    // (temporaries above also count, so compare balance).
    CHECK(Counted::constructed.load() == Counted::destroyed.load());

    // SPSC threaded transfer.
    CacheFriendlyRingBuffer<int, 1024> rb;
    const int N = 200000;
    std::thread prod([&] {
        for (int i = 0; i < N;) {
            if (rb.push(i)) ++i;
        }
    });
    long long sum = 0;
    int got = 0, v;
    while (got < N) {
        if (rb.pop(v)) { sum += v; ++got; }
    }
    prod.join();
    CHECK(sum == static_cast<long long>(N - 1) * N / 2);
}

static void test_cache_friendly_pool() {
    Counted::constructed = 0;
    Counted::destroyed = 0;
    std::unique_ptr<Counted, std::function<void(Counted*)>> survivor;
    {
        CacheFriendlyMemoryPool<Counted> pool;
        auto a = pool.acquire(42);
        CHECK(a->v == 42);
        survivor = pool.acquire(7);
        auto s = pool.get_stats();
        CHECK(s.allocated_count == 2);
        CHECK(s.pool_size == 64);
    }  // pool dies; survivor must remain valid (shared state)
    CHECK(survivor->v == 7);
    survivor.reset();
    CHECK(Counted::constructed.load() == Counted::destroyed.load());
    CHECK(Counted::constructed.load() == 2);  // no double-construction

    // Throwing constructor returns the block to circulation.
    struct Thrower {
        Thrower() { throw std::runtime_error("boom"); }
    };
    CacheFriendlyMemoryPool<Thrower> pool;
    bool threw = false;
    try {
        (void)pool.acquire();
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);
    CHECK(pool.get_stats().allocated_count == 0);
}

static void test_string_buffer() {
    // Regression: SSO growth hole (initial 4, append within SSO range
    // used to overflow small_buffer_).
    StringBuffer sb(4);
    sb.append("0123456789", 10);
    CHECK(sb.size() == 10);
    CHECK(std::string(sb.c_str()) == "0123456789");
    sb.append(std::string(100, 'x'));
    CHECK(sb.size() == 110);
    CHECK(sb.c_str()[110] == '\0');

    // Long format: no silent 1024-byte truncation.
    StringBuffer fmt;
    std::string big(3000, 'y');
    fmt.append_format("[%s]", big.c_str());
    CHECK(fmt.size() == 3002);

    // Move assignment + moved-from validity.
    StringBuffer a;
    a.append(std::string(100, 'a'));
    StringBuffer b;
    b = std::move(a);
    CHECK(b.size() == 100);
    CHECK(a.empty());
    a.append("hi", 2);
    CHECK(std::string(a.c_str()) == "hi");

    StringBuffer r;
    r.resize(10);
    CHECK(r.size() == 10);
    CHECK(r.c_str()[0] == '\0' && r.c_str()[9] == '\0');
}

static void test_global_memory_manager() {
    auto& mgr = memory::GlobalMemoryManager::instance();
    auto pool = mgr.get_pool<Counted>();
    auto obj = pool->acquire(5);
    CHECK(obj->v == 5);
    auto stats = mgr.get_stats();
    CHECK(stats.pool_count >= 1);
    CHECK(stats.total_objects >= 1);
    obj.reset();
    mgr.cleanup_all_pools();
    CHECK(mgr.get_stats().pool_count == 0);
}

static std::atomic<int> hazard_freed{0};
static void counting_deleter(void* p) {
    ++hazard_freed;
    std::free(p);
}

static void test_hazard_pointer() {
    using namespace smr;
    auto& hm = HazardManager::instance();

    // Protected pointer must not be reclaimed; after clear + drain it is.
    hazard_freed = 0;
    void* p = std::malloc(64);
    hm.set_hazard(0, p);
    hm.retire(p, &counting_deleter);
    hm.drain_all();
    CHECK(hazard_freed.load() == 0);
    CHECK(hm.pending_retired_count() >= 1);
    hm.clear_hazard(0);
    hm.drain_all();
    CHECK(hazard_freed.load() == 1);

    // Thread churn: far more than MAX_HAZARD_THREADS sequential
    // threads must recycle slots instead of sharing/aborting.
    for (int i = 0; i < 400; ++i) {
        std::thread t([] {
            auto& h = HazardManager::instance();
            void* q = std::malloc(32);
            h.set_hazard(0, q);
            h.clear_hazard(0);
            h.retire(q, &counting_deleter);
            h.drain_current_thread();
        });
        t.join();
    }
    hm.drain_all();
    CHECK(hazard_freed.load() == 401);
    CHECK(hm.slot_exhaustions() == 0);
}

struct SimpleTask {
    struct promise_type {
        SimpleTask get_return_object() {
            return {std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_void() {}
        void unhandled_exception() {}
    };
    std::coroutine_handle<promise_type> h;
};
static std::atomic<int> frame_destroyed{0};
struct TrackedTask {
    struct promise_type {
        TrackedTask get_return_object() {
            return {std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_void() {}
        void unhandled_exception() {}
        ~promise_type() { ++frame_destroyed; }
    };
    std::coroutine_handle<promise_type> h;
};
static TrackedTask make_tracked() { co_return; }

static void test_safe_handle() {
    frame_destroyed = 0;
    {
        auto t1 = make_tracked();
        auto t2 = make_tracked();
        safe_coroutine_handle h1(t1.h);
        safe_coroutine_handle h2(t2.h);
        h1 = std::move(h2);  // must destroy t1's frame, not leak it
        CHECK(frame_destroyed.load() == 1);
        CHECK(h1.valid());
        CHECK(!h2.valid());
    }  // h1 destroys t2's frame
    CHECK(frame_destroyed.load() == 2);

    safe_coroutine_handle empty;
    bool threw = false;
    try {
        (void)empty.promise<SimpleTask::promise_type>();
    } catch (const std::logic_error&) {
        threw = true;
    }
    CHECK(threw);
}

int main() {
    test_pool_basics();
    test_pool_exhaustion_and_reuse();
    test_pool_multithread_stress();
    test_pool_allocator();
    test_object_pool();
    test_task_allocator();
    test_ring_buffer();
    test_cache_friendly_pool();
    test_string_buffer();
    test_global_memory_manager();
    test_hazard_pointer();
    test_safe_handle();
    if (failures == 0) {
        std::printf("test_memory_module: ALL PASS\n");
        return 0;
    }
    std::printf("test_memory_module: %d FAILURES\n", failures);
    return 1;
}
