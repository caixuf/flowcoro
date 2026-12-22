#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>

/*
 * TSAN annotations for the memory pool:
 * When a block is returned to a cache we __tsan_release it so TSAN knows
 * all writes to that block are complete.  When the same block is handed
 * out again we __tsan_acquire it so TSAN links the new access to the
 * prior release.  Without these hints TSAN cannot see the happens-before
 * through cache handoff and reports false-positive races on recycled
 * nodes.
 */
#if defined(__SANITIZE_THREAD__) || defined(__has_feature)
#  if defined(__has_feature)
#    if __has_feature(thread_sanitizer)
#      define FLOWCORO_TSAN_ENABLED 1
#    endif
#  else
#    define FLOWCORO_TSAN_ENABLED 1
#  endif
#endif

#ifdef FLOWCORO_TSAN_ENABLED
extern "C" {
void __tsan_release(void*);
void __tsan_acquire(void*);
}
#  define POOL_TSAN_RELEASE(ptr) __tsan_release((void*)(ptr))
#  define POOL_TSAN_ACQUIRE(ptr) __tsan_acquire((void*)(ptr))
#else
#  define POOL_TSAN_RELEASE(ptr) (void)(ptr)
#  define POOL_TSAN_ACQUIRE(ptr) (void)(ptr)
#endif

namespace flowcoro {

// ---------------------------------------------------------------------
// SimpleMemoryPool — size-classed small-object pool.
//
// Design (2026-12 rework, memory module):
//   * Hot path is a per-thread cache (singleton pool only): allocate /
//     deallocate touch no atomics and no locks while the thread cache
//     has blocks.  This also removes the old Treiber-stack freelist,
//     whose pop read head->next unsynchronized while a concurrent
//     overflow-free could return the block to the OS — a textbook
//     ABA / use-after-free window.
//   * The shared lists are mutex-guarded and only touched in batches
//     (refill / drain), one cache line per size class.
//   * Non-singleton pools skip the thread cache (a thread cache keyed
//     by pool address would dangle if the pool died first) and go
//     straight to the shared lists.
//   * Failure is explicit: allocation failure returns nullptr and bumps
//     stats().alloc_failures; double-free / foreign-pointer free is
//     detected via a header magic + state word and aborts with a
//     message (same contract as glibc free), instead of silently
//     corrupting the freelist.  try_deallocate() exposes the check
//     without aborting, for tests and defensive callers.
//   * Returned pointers are alignas(std::max_align_t) (16 on x86-64).
//     Over-aligned types must not use pool_malloc directly;
//     PoolAllocator handles alignof(T) > max_align via aligned new.
// ---------------------------------------------------------------------
class SimpleMemoryPool {
private:
    struct MemoryBlock {
        MemoryBlock* next;
        std::size_t size;          // usable bytes in data[]
        std::uint64_t magic;
        std::uint32_t size_class;  // index, or kLargeClass
        std::uint32_t state;       // kInUse / kCached / kLargeInUse
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
        alignas(std::max_align_t) char data[];
#pragma GCC diagnostic pop
    };
    static_assert(offsetof(MemoryBlock, data) == 32,
                  "header must keep data max_align-aligned");

    static constexpr std::uint64_t kMagic = 0xF10C0B10C4FEED01ULL;
    static constexpr std::uint32_t kLargeClass = 0xFFFFFFFFu;
    static constexpr std::uint32_t kInUse = 0;
    static constexpr std::uint32_t kCached = 1;
    static constexpr std::uint32_t kLargeInUse = 2;

    static constexpr std::size_t SIZE_CLASSES[] = {32, 64, 128, 256, 512, 1024};
    static constexpr std::size_t NUM_SIZE_CLASSES =
        sizeof(SIZE_CLASSES) / sizeof(SIZE_CLASSES[0]);

    // Per-thread cache geometry (singleton pool only).
    static constexpr std::size_t kTlsCap = 32;    // per size class
    static constexpr std::size_t kBatch = 16;     // global <-> TLS move
    static constexpr std::size_t kGlobalCap = 256;  // per size class

    // One cache line per size class: the old layout packed all six
    // freelist heads into two lines, so unrelated size classes bounced
    // the same line between cores.
    struct alignas(64) GlobalList {
        std::mutex mtx;
        MemoryBlock* head = nullptr;
        std::size_t count = 0;
    };
    GlobalList global_[NUM_SIZE_CLASSES];

    struct TlsCache {
        MemoryBlock* head[NUM_SIZE_CLASSES]{};
        std::size_t count[NUM_SIZE_CLASSES]{};
        ~TlsCache() { flush(); }
        void flush() noexcept;  // defined after SimpleMemoryPool
    };
    static TlsCache& tls_cache() noexcept {
        thread_local TlsCache cache;
        return cache;
    }

    std::atomic<bool> alive_{true};
    bool is_singleton_ = false;

    // Statistics.  Only touched on cold paths (system malloc/free,
    // batch moves, failures) so the hot path stays atomic-free.
    std::atomic<std::size_t> malloc_count_{0};      // blocks from OS
    std::atomic<std::size_t> system_free_count_{0}; // blocks back to OS
    std::atomic<std::size_t> alloc_failures_{0};
    std::atomic<std::size_t> double_free_detected_{0};
    std::atomic<std::size_t> batch_refills_{0};
    std::atomic<std::size_t> batch_drains_{0};

    static std::size_t size_class_index(std::size_t size) noexcept {
        for (std::size_t i = 0; i < NUM_SIZE_CLASSES; ++i) {
            if (size <= SIZE_CLASSES[i]) return i;
        }
        return NUM_SIZE_CLASSES;
    }

    MemoryBlock* malloc_block(std::size_t usable, std::uint32_t cls,
                              std::uint32_t state) noexcept {
        if (usable > std::numeric_limits<std::size_t>::max() -
                         offsetof(MemoryBlock, data)) {
            alloc_failures_.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        auto* block = static_cast<MemoryBlock*>(
            std::malloc(offsetof(MemoryBlock, data) + usable));
        if (!block) {
            alloc_failures_.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        block->next = nullptr;
        block->size = usable;
        block->magic = kMagic;
        block->size_class = cls;
        block->state = state;
        malloc_count_.fetch_add(1, std::memory_order_relaxed);
        return block;
    }

    void system_free(MemoryBlock* block) noexcept {
        block->magic = 0;  // poison: stale-pointer free is detectable
        std::free(block);
        system_free_count_.fetch_add(1, std::memory_order_relaxed);
    }

    // Move up to kBatch blocks global -> TLS. Returns blocks moved.
    std::size_t refill_tls(std::size_t idx, TlsCache& tls) noexcept {
        GlobalList& g = global_[idx];
        std::lock_guard<std::mutex> lock(g.mtx);
        std::size_t moved = 0;
        while (g.head && moved < kBatch) {
            MemoryBlock* b = g.head;
            g.head = b->next;
            --g.count;
            b->next = tls.head[idx];
            tls.head[idx] = b;
            ++tls.count[idx];
            ++moved;
        }
        if (moved) batch_refills_.fetch_add(1, std::memory_order_relaxed);
        return moved;
    }

    // Move up to kBatch blocks TLS -> global; overflow goes to the OS.
    void drain_tls(std::size_t idx, TlsCache& tls) noexcept {
        GlobalList& g = global_[idx];
        MemoryBlock* overflow = nullptr;  // freed after unlocking
        std::size_t moved = 0;
        {
            std::lock_guard<std::mutex> lock(g.mtx);
            while (tls.head[idx] && moved < kBatch) {
                MemoryBlock* b = tls.head[idx];
                tls.head[idx] = b->next;
                --tls.count[idx];
                if (g.count >= kGlobalCap) {
                    b->next = overflow;
                    overflow = b;
                } else {
                    b->next = g.head;
                    g.head = b;
                    ++g.count;
                }
                ++moved;
            }
        }
        while (overflow) {
            MemoryBlock* b = overflow;
            overflow = b->next;
            system_free(b);
        }
        if (moved) batch_drains_.fetch_add(1, std::memory_order_relaxed);
    }

    MemoryBlock* pop_global(std::size_t idx) noexcept {
        GlobalList& g = global_[idx];
        std::lock_guard<std::mutex> lock(g.mtx);
        MemoryBlock* b = g.head;
        if (b) {
            g.head = b->next;
            --g.count;
        }
        return b;
    }

    void push_global(MemoryBlock* b) noexcept {
        GlobalList& g = global_[b->size_class];
        {
            std::lock_guard<std::mutex> lock(g.mtx);
            if (g.count < kGlobalCap) {
                b->next = g.head;
                g.head = b;
                ++g.count;
                return;
            }
        }
        system_free(b);  // outside the lock
    }

    friend struct TlsCache;

private:
    struct SingletonTag {};
    explicit SimpleMemoryPool(SingletonTag) : is_singleton_(true) {}

public:
    SimpleMemoryPool() = default;

    // Backward-compatible constructor; parameters no longer needed.
    SimpleMemoryPool(std::size_t block_size, std::size_t initial_count)
        : SimpleMemoryPool() {
        (void)block_size;
        (void)initial_count;
    }

    ~SimpleMemoryPool() {
        alive_.store(false, std::memory_order_release);
        for (auto& g : global_) {
            MemoryBlock* b = g.head;
            while (b) {
                MemoryBlock* next = b->next;
                std::free(b);
                b = next;
            }
            g.head = nullptr;
            g.count = 0;
        }
    }

    SimpleMemoryPool(const SimpleMemoryPool&) = delete;
    SimpleMemoryPool& operator=(const SimpleMemoryPool&) = delete;

    void* allocate() noexcept { return allocate(64); }

    // Returns nullptr on allocation failure (counted in stats()).
    void* allocate(std::size_t size) noexcept {
        const std::size_t idx = size_class_index(size);
        if (idx >= NUM_SIZE_CLASSES) {
            MemoryBlock* b = malloc_block(size, kLargeClass, kLargeInUse);
            return b ? static_cast<void*>(b->data) : nullptr;
        }
        MemoryBlock* b = nullptr;
        if (is_singleton_) {
            TlsCache& tls = tls_cache();
            if (!tls.head[idx]) refill_tls(idx, tls);
            b = tls.head[idx];
            if (b) {
                tls.head[idx] = b->next;
                --tls.count[idx];
            }
        } else {
            b = pop_global(idx);
        }
        if (!b) {
            b = malloc_block(SIZE_CLASSES[idx],
                             static_cast<std::uint32_t>(idx), kInUse);
            if (!b) return nullptr;
        } else {
            POOL_TSAN_ACQUIRE(b->data);
        }
        b->next = nullptr;
        b->state = kInUse;
        return b->data;
    }

    // Checked free: returns false (and frees nothing) on double-free or
    // a pointer that did not come from this pool.  nullptr is a no-op
    // success, matching free().
    bool try_deallocate(void* ptr) noexcept {
        if (!ptr) return true;
        auto* b = reinterpret_cast<MemoryBlock*>(
            static_cast<char*>(ptr) - offsetof(MemoryBlock, data));
        if (b->magic != kMagic || b->state == kCached) {
            double_free_detected_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (b->state == kLargeInUse) {
            system_free(b);
            return true;
        }
        POOL_TSAN_RELEASE(b->data);
        b->state = kCached;
        if (is_singleton_) {
            TlsCache& tls = tls_cache();
            const std::size_t idx = b->size_class;
            b->next = tls.head[idx];
            tls.head[idx] = b;
            if (++tls.count[idx] > kTlsCap) drain_tls(idx, tls);
        } else {
            push_global(b);
        }
        return true;
    }

    // Unchecked-contract free: double-free / foreign pointer aborts
    // loudly instead of corrupting the pool silently.
    void deallocate(void* ptr) noexcept {
        if (!try_deallocate(ptr)) {
            std::fprintf(stderr,
                         "flowcoro::SimpleMemoryPool: double-free or "
                         "foreign pointer %p — aborting\n", ptr);
            std::abort();
        }
    }

    struct Stats {
        std::size_t malloc_count;       // blocks obtained from the OS
        std::size_t system_free_count;  // blocks returned to the OS
        std::size_t alloc_failures;
        std::size_t double_free_detected;
        std::size_t batch_refills;
        std::size_t batch_drains;
        std::size_t global_cached;      // blocks in shared lists now
    };

    Stats stats() noexcept {
        Stats s{};
        s.malloc_count = malloc_count_.load(std::memory_order_relaxed);
        s.system_free_count =
            system_free_count_.load(std::memory_order_relaxed);
        s.alloc_failures = alloc_failures_.load(std::memory_order_relaxed);
        s.double_free_detected =
            double_free_detected_.load(std::memory_order_relaxed);
        s.batch_refills = batch_refills_.load(std::memory_order_relaxed);
        s.batch_drains = batch_drains_.load(std::memory_order_relaxed);
        s.global_cached = 0;
        for (auto& g : global_) {
            std::lock_guard<std::mutex> lock(g.mtx);
            s.global_cached += g.count;
        }
        return s;
    }

    // Legacy counters, semantics now documented honestly: blocks
    // obtained from / returned to the OS (not per-operation counts).
    std::size_t get_allocated_count() const noexcept {
        return malloc_count_.load(std::memory_order_relaxed);
    }
    std::size_t get_freed_count() const noexcept {
        return system_free_count_.load(std::memory_order_relaxed);
    }

    static SimpleMemoryPool& instance() noexcept {
        // is_singleton_ is set at construction, never written again:
        // writing it on every instance() call was a data race
        // (caught by TSan in test_memory_module).
        static SimpleMemoryPool pool(SingletonTag{});
        return pool;
    }
};

inline void SimpleMemoryPool::TlsCache::flush() noexcept {
    // Thread exit: hand cached blocks back to the shared lists.  If the
    // singleton is already destroyed (detached thread outliving static
    // teardown), leak the blocks rather than touch freed state.
    SimpleMemoryPool& pool = SimpleMemoryPool::instance();
    if (!pool.alive_.load(std::memory_order_acquire)) return;
    for (std::size_t idx = 0; idx < NUM_SIZE_CLASSES; ++idx) {
        while (head[idx]) {
            MemoryBlock* b = head[idx];
            head[idx] = b->next;
            --count[idx];
            pool.push_global(b);
        }
    }
}

inline void* pool_malloc(std::size_t size) noexcept {
    return SimpleMemoryPool::instance().allocate(size);
}

inline void pool_free(void* ptr) noexcept {
    SimpleMemoryPool::instance().deallocate(ptr);
}

// STL allocator over the pool.  Over-aligned T bypasses the pool via
// aligned operator new/delete (the pool only guarantees max_align).
template<typename T>
class PoolAllocator {
public:
    using value_type = T;
    using is_always_equal = std::true_type;

    PoolAllocator() = default;
    template<typename U>
    PoolAllocator(const PoolAllocator<U>&) noexcept {}

    T* allocate(std::size_t n) {
        if (n > std::numeric_limits<std::size_t>::max() / sizeof(T)) {
            throw std::bad_array_new_length();
        }
        const std::size_t bytes = n * sizeof(T);
        void* ptr = nullptr;
        if constexpr (alignof(T) > alignof(std::max_align_t)) {
            ptr = ::operator new(bytes ? bytes : alignof(T),
                                 std::align_val_t{alignof(T)});
        } else {
            ptr = pool_malloc(bytes ? bytes : 1);
            if (!ptr) throw std::bad_alloc();
        }
        return static_cast<T*>(ptr);
    }

    void deallocate(T* ptr, std::size_t) noexcept {
        if constexpr (alignof(T) > alignof(std::max_align_t)) {
            ::operator delete(ptr, std::align_val_t{alignof(T)});
        } else {
            pool_free(ptr);
        }
    }

    // Explicit construct/destroy: allocator_traits then uses
    // placement-new instead of C++20 std::construct_at, which libc++-14
    // fails to match for some types (e.g. packaged_task from bind).
    template<typename U, typename... Args>
    void construct(U* p, Args&&... args)
        noexcept(std::is_nothrow_constructible_v<U, Args...>) {
        ::new(static_cast<void*>(p)) U(std::forward<Args>(args)...);
    }

    template<typename U>
    void destroy(U* p) noexcept(std::is_nothrow_destructible_v<U>) {
        p->~U();
    }

    template<typename U>
    bool operator==(const PoolAllocator<U>&) const noexcept { return true; }
    template<typename U>
    bool operator!=(const PoolAllocator<U>&) const noexcept { return false; }
};

using MemoryPool = SimpleMemoryPool;

} // namespace flowcoro
