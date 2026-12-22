// Memory module tests (2026-12): pool correctness under stress and
// exhaustion, explicit failure paths, hazard-pointer slot recycling,
// and regressions for the double-construction / SSO-overflow bugs.
#include <atomic>
#include <cstdint>
#include <cstdlib>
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
#include "flowcoro/lockfree.h"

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
    // Detection is registry-based: the header of an unproven pointer
    // is never dereferenced, so stack/interior pointers are safe to
    // probe (the old magic check read 32 bytes before them).
    void* p = pool.allocate(64);
    CHECK(pool.try_deallocate(p));
    CHECK(!pool.try_deallocate(p));  // double free (cached)
    int stack_var = 0;
    CHECK(!pool.try_deallocate(&stack_var));  // foreign stack pointer
    void* raw = std::calloc(1, 256);
    CHECK(!pool.try_deallocate(static_cast<char*>(raw) + 64));
    std::free(raw);
    void* interior = pool.allocate(128);
    CHECK(!pool.try_deallocate(static_cast<char*>(interior) + 16));
    CHECK(pool.try_deallocate(interior));
    auto st = pool.stats();
    CHECK(st.double_free_detected >= 1);
    CHECK(st.invalid_free_detected >= 3);
    // Pool still works after detected misuse.
    void* q = pool.allocate(64);
    CHECK(q != nullptr);
    pool.deallocate(q);
}


// Blocks the pool deliberately leaks after header corruption must
// stay reachable so LSan does not flag the intentional leak.
static std::vector<void*> intentionally_leaked;

static void test_pool_header_corruption() {
    // Regression (2026-12 review): a corrupted size_class used to be
    // used as an array index -> OOB write / segfault.  Every header
    // field is now validated against the registry record.
    SimpleMemoryPool pool;
    auto corrupt_and_probe = [&](std::size_t offset, std::uint64_t value,
                                 std::size_t width) {
        void* p = pool.allocate(64);
        CHECK(p != nullptr);
        char* hdr = static_cast<char*>(p) - 32;  // header layout
        std::memcpy(hdr + offset, &value, width);
        const auto before = pool.stats().header_corruption_detected;
        CHECK(!pool.try_deallocate(p));  // rejected, nothing freed
        CHECK(pool.stats().header_corruption_detected == before + 1);
        intentionally_leaked.push_back(p);
    };
    corrupt_and_probe(24, 0x00FFFFFFu, 4);   // size_class huge (was OOB)
    corrupt_and_probe(24, 3, 4);             // size_class wrong class
    corrupt_and_probe(28, 77, 4);            // state garbage
    corrupt_and_probe(16, 0xDEADBEEF, 8);    // magic
    corrupt_and_probe(8, 999999, 8);         // size inconsistent
    corrupt_and_probe(0, 0x1234, 8);         // next non-null while in use
    // Pool is undamaged afterwards.
    void* q = pool.allocate(64);
    CHECK(q != nullptr);
    CHECK(pool.try_deallocate(q));
}

static void test_pool_large_and_cross_pool() {
    SimpleMemoryPool a;
    SimpleMemoryPool b;
    // Large-block double-free: first free returns the block to the OS;
    // the second must be a registry miss, not a UAF header read
    // (ASan caught the old code reading freed memory here).
    void* big = a.allocate(8192);
    CHECK(big != nullptr);
    CHECK(a.try_deallocate(big));
    CHECK(!a.try_deallocate(big));
    // Cross-pool free is rejected; the owning pool still frees it.
    void* p = a.allocate(64);
    CHECK(!b.try_deallocate(p));
    CHECK(b.stats().invalid_free_detected >= 1);
    CHECK(a.try_deallocate(p));
    // Singleton vs local pool, both directions.
    void* sp = pool_malloc(64);
    CHECK(!a.try_deallocate(sp));
    pool_free(sp);
    void* lp = a.allocate(64);
    CHECK(!SimpleMemoryPool::instance().try_deallocate(lp));
    CHECK(a.try_deallocate(lp));
}

static void test_pool_double_free_after_os_return() {
    // Overflow beyond the global cache cap goes back to the OS;
    // double-freeing one of those must be detected without touching
    // the freed header.
    SimpleMemoryPool pool;
    std::vector<void*> held;
    for (int i = 0; i < 300; ++i) held.push_back(pool.allocate(64));
    for (void* p : held) CHECK(pool.try_deallocate(p));
    // First 256 cached, last 44 returned to the OS (cap 256/class).
    CHECK(!pool.try_deallocate(held[0]));    // cached double-free
    CHECK(!pool.try_deallocate(held[299]));  // OS-returned double-free
    auto st = pool.stats();
    CHECK(st.double_free_detected >= 1);
    CHECK(st.invalid_free_detected >= 1);
    CHECK(st.global_cached == 256);
    CHECK(st.held_blocks == 256);
    CHECK(st.os_bytes_held == 256 * (32 + 64));
    CHECK(st.global_cached_bytes == st.os_bytes_held);
}

static void test_pool_concurrent_double_free() {
    // Two threads freeing the same in-use pointer: exactly one wins.
    for (int iter = 0; iter < 200; ++iter) {
        void* p = pool_malloc(64);
        std::atomic<int> wins{0};
        auto freer = [&] {
            if (SimpleMemoryPool::instance().try_deallocate(p)) ++wins;
        };
        std::thread t1(freer);
        std::thread t2(freer);
        t1.join();
        t2.join();
        CHECK(wins.load() == 1);
    }
}

static void test_pool_true_stats() {
    SimpleMemoryPool pool;
    auto s0 = pool.stats();
    CHECK(s0.os_bytes_held == 0 && s0.held_blocks == 0);
    void* big = pool.allocate(8192);  // large: header + usable
    auto s1 = pool.stats();
    CHECK(s1.os_bytes_held == 32 + 8192);
    CHECK(s1.held_blocks == 1);
    CHECK(pool.try_deallocate(big));
    auto s2 = pool.stats();
    CHECK(s2.os_bytes_held == 0 && s2.held_blocks == 0);
    void* small = pool.allocate(64);
    CHECK(pool.stats().os_bytes_held == 32 + 64);
    CHECK(pool.try_deallocate(small));  // cached in global list
    auto s3 = pool.stats();
    CHECK(s3.global_cached == 1);
    CHECK(s3.global_cached_bytes == 32 + 64);
    CHECK(s3.os_bytes_held == 32 + 64);  // cached still held from OS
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

    // Multiple expands: acquire past several chunks, release all,
    // reacquire -- free list must stay exact (expand OOM regression
    // surface; see expand_locked reserve-before-publish).
    {
        CacheFriendlyMemoryPool<Counted> big_pool;
        std::vector<std::unique_ptr<Counted, std::function<void(Counted*)>>>
            objs;
        for (int i = 0; i < 200; ++i) objs.push_back(big_pool.acquire(i));
        auto bs = big_pool.get_stats();
        CHECK(bs.pool_size == 256);  // 4 chunks of 64
        CHECK(bs.allocated_count == 200);
        CHECK(bs.free_count == 56);
        objs.clear();
        bs = big_pool.get_stats();
        CHECK(bs.allocated_count == 0);
        CHECK(bs.free_count == 256);
        for (int i = 0; i < 256; ++i) objs.push_back(big_pool.acquire(i));
        CHECK(big_pool.get_stats().free_count == 0);
        objs.clear();
    }

    // OOM on chunk allocation is an explicit bad_alloc, not a crash
    // or a half-published free list.
    {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
        // Sanitizer allocators abort on multi-GiB requests instead of
        // throwing bad_alloc (allocator_may_return_null=0 default),
        // so this case cannot run under sanitizers; the OOM path is
        // covered by fault injection in a non-ASan build.
#else
        struct Huge {
            char payload[1 << 30];  // 1 GiB; chunk of 64 = 64 GiB
        };
        bool oom = false;
        try {
            CacheFriendlyMemoryPool<Huge> huge_pool;
            (void)huge_pool;
        } catch (const std::bad_alloc&) {
            oom = true;
        }
        CHECK(oom);
#endif
    }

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
    // True statistics: measured bytes/ratio, not fabricated figures.
    void* probe = pool_malloc(1024);
    auto stats2 = mgr.get_stats();
    CHECK(stats2.pool_os_bytes_held >= 32 + 1024);
    CHECK(stats2.shared_cache_idle_ratio >= 0.0);
    CHECK(stats2.shared_cache_idle_ratio <= 1.0);
    pool_free(probe);
    obj.reset();
    mgr.cleanup_all_pools();
    CHECK(mgr.get_stats().pool_count == 0);
}

static std::atomic<int> hazard_freed{0};
static void counting_deleter(void* p) {
    ++hazard_freed;
    std::free(p);
}
static void reentrant_deleter(void* p) {
    ++hazard_freed;
    std::free(p);
    void* inner = std::malloc(32);
    smr::HazardManager::instance().retire(inner, &counting_deleter);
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

    // Regression (2026-12 review): scan used to call deleters while
    // holding the retired spinlock, so a deleter that retires another
    // node on the same thread self-deadlocked.  Deleters now run
    // after unlocking.
    hazard_freed = 0;
    void* outer = std::malloc(32);
    hm.retire(outer, &reentrant_deleter);
    hm.drain_all();  // must not hang; reentrant_deleter retires inner
    CHECK(hazard_freed.load() == 1);
    hm.drain_all();
    CHECK(hazard_freed.load() == 2);  // inner node reclaimed too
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

    // Regression (2026-12 review): wrapping an already-done coroutine
    // used to mark the handle invalid and leak the frame.  Ownership
    // and completion are separate: done frame is still destroyed.
    frame_destroyed = 0;
    {
        auto done_task = []() -> TrackedTask {
            co_return;
        }();
        // TrackedTask starts suspended; resume it to completion via
        // the raw handle, then hand the done frame to the wrapper.
        done_task.h.resume();
        CHECK(done_task.h.done());
        safe_coroutine_handle h(done_task.h);
        CHECK(h.valid());  // owns the frame
        CHECK(h.done());
        CHECK(!h.resume());  // explicit false, not silent no-op
    }
    CHECK(frame_destroyed.load() == 1);  // frame destroyed, not leaked

    // invalidate() destroys (deprecated leak semantics removed).
    frame_destroyed = 0;
    {
        auto t = make_tracked();
        safe_coroutine_handle h(t.h);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
        h.invalidate();
#pragma GCC diagnostic pop
        CHECK(!h.valid());
        CHECK(frame_destroyed.load() == 1);
    }

    safe_coroutine_handle empty;
    CHECK(!empty.valid());
    CHECK(empty.done());
    CHECK(!empty.resume());
    bool threw = false;
    try {
        (void)empty.promise<SimpleTask::promise_type>();
    } catch (const std::logic_error&) {
        threw = true;
    }
    CHECK(threw);
}


// ---- 2026-12 fix2 regressions -------------------------------------------

static void test_pool_large_size_corruption() {
    // Registry stores the exact large-block size: shrinking the
    // header size (still >1024) or growing it must be detected as
    // corruption, and byte accounting must never move (old code
    // accepted both and corrupted os_bytes_held, up to underflow).
    SimpleMemoryPool pool;
    for (std::size_t fake : {std::size_t{2048}, std::size_t{16384},
                             SIZE_MAX / 2}) {
        void* p = pool.allocate(8192);
        CHECK(p != nullptr);
        const auto before = pool.stats();
        std::memcpy(static_cast<char*>(p) - 32 + 8, &fake, 8);
        CHECK(!pool.try_deallocate(p));
        const auto after = pool.stats();
        CHECK(after.header_corruption_detected ==
              before.header_corruption_detected + 1);
        CHECK(after.os_bytes_held == before.os_bytes_held);
        CHECK(after.live_blocks == before.live_blocks);  // still live
        intentionally_leaked.push_back(p);
    }
    // Uncorrupted large block still frees and accounts exactly.
    void* q = pool.allocate(8192);
    CHECK(pool.try_deallocate(q));
}

static void test_pool_leak_ledger() {
    // LSan cannot see pool leaks (blocks stay reachable via the
    // registry/cache); the live-block ledger is the leak check.
    SimpleMemoryPool pool;
    CHECK(pool.live_block_count() == 0);
    void* a = pool.allocate(64);
    void* b = pool.allocate(8192);
    void* c = pool.allocate(128);
    CHECK(pool.live_block_count() == 3);
    CHECK(pool.stats().live_blocks == 3);
    CHECK(pool.try_deallocate(a));
    CHECK(pool.live_block_count() == 2);
    CHECK(!pool.try_deallocate(a));  // double-free: no decrement
    CHECK(pool.live_block_count() == 2);
    CHECK(pool.try_deallocate(b));
    CHECK(pool.try_deallocate(c));
    CHECK(pool.live_block_count() == 0);
    // Singleton ledger returns to baseline after balanced use.
    const std::size_t base =
        SimpleMemoryPool::instance().live_block_count();
    void* p = pool_malloc(64);
    CHECK(SimpleMemoryPool::instance().live_block_count() == base + 1);
    pool_free(p);
    CHECK(SimpleMemoryPool::instance().live_block_count() == base);
}

static void test_allocator_alignment_category() {
    // Equivalence carries the alignment category; cross-category
    // deallocate is routed by provenance and must not bad-free.
    PoolAllocator<int> normal;
    PoolAllocator<OverAligned> over;
    PoolAllocator<double> normal2;
    CHECK(normal == normal2);
    CHECK(normal != over);
    CHECK(!PoolAllocator<int>::is_always_equal::value);

    OverAligned* p = over.allocate(2);
    CHECK(reinterpret_cast<std::uintptr_t>(p) % 64 == 0);
    normal.deallocate(reinterpret_cast<int*>(p), 2);  // cross-free
    int* q = normal.allocate(4);
    over.deallocate(reinterpret_cast<OverAligned*>(q), 4);  // cross

    // Container move-assign across categories must not steal the
    // buffer and deallocate it through the wrong path.
    std::vector<OverAligned, PoolAllocator<OverAligned>> v1;
    v1.resize(3);
    std::vector<OverAligned, PoolAllocator<OverAligned>> v2;
    v2 = std::move(v1);
    CHECK(v2.size() == 3);

    // CacheAlignedAllocator: same category rule (64 vs 128).
    struct alignas(128) Over128 { alignas(128) double v[16]; };
    CacheAlignedAllocator<double> a64;
    CacheAlignedAllocator<Over128> a128;
    CHECK(a64 != a128);
    CHECK(!CacheAlignedAllocator<double>::is_always_equal::value);
    Over128* r = a128.allocate(1);
    CHECK(reinterpret_cast<std::uintptr_t>(r) % 128 == 0);
    a64.deallocate(reinterpret_cast<double*>(r), 1);  // cross-free
}

static void test_string_buffer_overflow() {
    // resize(SIZE_MAX) used to wrap +1 to 0 and memset ~SIZE_MAX
    // bytes (segfault).  All size entry points throw length_error
    // and leave the buffer unchanged.
    StringBuffer sb;
    sb.append("hi", 2);
    for (std::size_t bad : {SIZE_MAX, SIZE_MAX - 1}) {
        bool threw = false;
        try {
            sb.resize(bad);
        } catch (const std::length_error&) {
            threw = true;
        }
        CHECK(threw);
        CHECK(sb.size() == 2);
        CHECK(std::string(sb.c_str()) == "hi");
    }
    sb.resize(10);  // normal resize still works after the throws
    CHECK(sb.size() == 10);
}

struct ThrowMove {
    static std::atomic<bool> armed;
    ThrowMove() = default;
    ThrowMove(const ThrowMove&) {}
    ThrowMove(ThrowMove&&) {
        if (armed.load()) throw std::runtime_error("move");
    }
    ThrowMove& operator=(ThrowMove&&) { return *this; }
};
std::atomic<bool> ThrowMove::armed{false};

static void test_lockfree_enqueue_exception() {
    // A throwing T move constructor in enqueue/push must return the
    // node to the pool (live-block ledger unchanged), not leak it.
    const std::size_t base =
        SimpleMemoryPool::instance().live_block_count();
    {
        lockfree::Queue<ThrowMove> q;
        ThrowMove item;
        CHECK(q.enqueue(item));  // warm the size-class cache
        ThrowMove out;
        CHECK(q.dequeue(out));
        const std::size_t before =
            SimpleMemoryPool::instance().live_block_count();
        ThrowMove::armed = true;
        bool threw = false;
        try {
            (void)q.enqueue(item);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        ThrowMove::armed = false;
        CHECK(threw);
        CHECK(SimpleMemoryPool::instance().live_block_count() == before);
    }
    {
        lockfree::Stack<ThrowMove> st;
        ThrowMove item;
        CHECK(st.push(item));
        ThrowMove out;
        CHECK(st.pop(out));
        flowcoro::smr::HazardManager::instance().drain_all();
        const std::size_t before =
            SimpleMemoryPool::instance().live_block_count();
        ThrowMove::armed = true;
        bool threw = false;
        try {
            (void)st.push(item);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        ThrowMove::armed = false;
        CHECK(threw);
        CHECK(SimpleMemoryPool::instance().live_block_count() == before);
    }
    flowcoro::smr::HazardManager::instance().drain_all();
    CHECK(SimpleMemoryPool::instance().live_block_count() == base);
}

// Teardown: registered first in main(), so it runs after every
// function-local static would have been destroyed.  The leaked
// singleton must still allocate/free correctly here.
static void teardown_probe() {
    void* p = pool_malloc(64);
    if (!p) std::_Exit(3);
    pool_free(p);
    std::printf("teardown probe: pool usable in atexit handler\n");
}

int main() {
    std::atexit(teardown_probe);
    test_pool_basics();
    test_pool_header_corruption();
    test_pool_large_and_cross_pool();
    test_pool_double_free_after_os_return();
    test_pool_concurrent_double_free();
    test_pool_true_stats();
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
    test_pool_large_size_corruption();
    test_pool_leak_ledger();
    test_allocator_alignment_category();
    test_string_buffer_overflow();
    test_lockfree_enqueue_exception();
    if (failures == 0) {
        std::printf("test_memory_module: ALL PASS\n");
        return 0;
    }
    std::printf("test_memory_module: %d FAILURES\n", failures);
    return 1;
}
