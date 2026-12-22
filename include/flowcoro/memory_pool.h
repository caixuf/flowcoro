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
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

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
//     stats().alloc_failures.  Free-path validation does NOT trust the
//     block header: every block obtained from the OS is entered in a
//     sharded registry (data pointer -> owner pool id + size class)
//     and removed when the block goes back to the OS.  try_deallocate()
//     looks the pointer up first and dereferences the header only after
//     the registry proves the block is pool-owned and still allocated,
//     so the detection path itself can never read freed or foreign
//     memory.  Consequences, all detected and rejected (return false,
//     free nothing): double-free (small or large, cached or already
//     returned to the OS), foreign / interior / stack pointers,
//     cross-pool free, and a corrupted header (magic / size_class /
//     size / state / next inconsistent with the registry record; the
//     block is then leaked deliberately rather than cached or freed).
//     Concurrent double-free of the same in-use pointer from two
//     threads is also detected: the state flip happens under the
//     registry shard lock.  deallocate() aborts on any of the above
//     (same spirit as glibc free), try_deallocate() just reports it.
//   * Contract limits (narrowed 2026-12 review): freeing a pointer
//     after its block was reallocated to a new owner is indistinguishable
//     from the new owner's free and remains UB, exactly like malloc.
//     Writing into a block after freeing it (use-after-free write) can
//     corrupt the cached header and is UB.  A non-singleton pool must
//     outlive the frees of its blocks; freeing into a different live
//     pool is detected via the owner id, freeing through a destroyed
//     pool object is UB.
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
    static constexpr std::uint32_t kLargeCached = 3;  // freeing, in flight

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
        std::size_t cached_bytes = 0;  // sum of header+usable, under mtx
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
    // Unique per pool instance, never reused: the registry records it
    // as block owner so cross-pool free is detected even if a destroyed
    // pool's address is recycled by a new pool object.
    const std::uint64_t pool_id_ = next_pool_id();

    static std::uint64_t next_pool_id() noexcept {
        static std::atomic<std::uint64_t> counter{1};
        return counter.fetch_add(1, std::memory_order_relaxed);
    }

    // Statistics.  Only touched on cold paths (system malloc/free,
    // batch moves, failures) so the hot path stays atomic-free.
    std::atomic<std::size_t> malloc_count_{0};      // blocks from OS
    std::atomic<std::size_t> system_free_count_{0}; // blocks back to OS
    std::atomic<std::size_t> alloc_failures_{0};
    std::atomic<std::size_t> double_free_detected_{0};
    std::atomic<std::size_t> invalid_free_detected_{0};
    std::atomic<std::size_t> header_corruption_detected_{0};
    std::atomic<std::size_t> os_bytes_held_{0};  // header+usable, live
    std::atomic<std::size_t> batch_refills_{0};
    std::atomic<std::size_t> batch_drains_{0};

    static std::size_t size_class_index(std::size_t size) noexcept {
        for (std::size_t i = 0; i < NUM_SIZE_CLASSES; ++i) {
            if (size <= SIZE_CLASSES[i]) return i;
        }
        return NUM_SIZE_CLASSES;
    }


    // -----------------------------------------------------------------
    // Live-block registry: data pointer -> {owner pool id, size class}
    // for every block obtained from the OS and not yet returned.
    //
    // This is what makes free-path validation safe: try_deallocate()
    // never dereferences memory in front of an unproven pointer (the
    // old header-magic check read 32 bytes before foreign pointers and
    // read freed memory on large-block double-free).  The registry is
    // sharded by pointer hash so concurrent frees of unrelated blocks
    // do not serialize; allocate() only touches it on the cold
    // OS-malloc path, deallocate() pays one shard lock + hash probe.
    //
    // The shard array is intentionally leaked (never destroyed): pool
    // destructors run during static teardown and must still be able to
    // erase entries, whatever the construction order was.  It stays
    // reachable from a static pointer, so LSan does not report it.
    // -----------------------------------------------------------------
    struct RegistryEntry {
        void* key = nullptr;  // data pointer; nullptr=empty, ~0=tombstone
        std::uint64_t owner = 0;
        std::uint32_t size_class = 0;
        std::uint32_t reserved = 0;
    };
    struct RegistryShard {
        // Spinlock, not mutex: critical sections are a hash probe and
        // a state flip (insert growth is the cold exception), and
        // try_deallocate is on the pool hot path -- a futex-capable
        // mutex per free made the pool several times slower than
        // malloc in bench.  Same pattern as hazard_pointer.h.
        mutable std::atomic_flag lock_flag = ATOMIC_FLAG_INIT;
        std::vector<RegistryEntry> table;  // power-of-two, open addressing
        std::size_t used = 0;
        std::size_t tombstones = 0;
    };
    struct RegistryLock {
        const RegistryShard& shard;
        explicit RegistryLock(const RegistryShard& s) noexcept : shard(s) {
            unsigned spins = 0;
            while (shard.lock_flag.test_and_set(std::memory_order_acquire)) {
#if defined(__x86_64__) || defined(__i386__)
                __builtin_ia32_pause();
#endif
                if (++spins > 1000) {
                    spins = 0;
                    std::this_thread::yield();
                }
            }
        }
        ~RegistryLock() { shard.lock_flag.clear(std::memory_order_release); }
        RegistryLock(const RegistryLock&) = delete;
        RegistryLock& operator=(const RegistryLock&) = delete;
    };
    static constexpr std::size_t kRegistryShards = 32;

    static RegistryShard* registry_shards() noexcept {
        static RegistryShard* shards = new RegistryShard[kRegistryShards];
        return shards;
    }
    static std::size_t registry_hash(const void* ptr) noexcept {
        auto x = static_cast<std::uint64_t>(
            reinterpret_cast<std::uintptr_t>(ptr) >> 4);
        x *= 0x9E3779B97F4A7C15ULL;
        x ^= x >> 29;
        return static_cast<std::size_t>(x);
    }
    static RegistryShard& registry_shard_for(const void* ptr) noexcept {
        return registry_shards()[registry_hash(ptr) % kRegistryShards];
    }
    static void* registry_tombstone() noexcept {
        return reinterpret_cast<void*>(~std::uintptr_t{0});
    }
    // Caller must hold the shard lock.  Returns nullptr if absent.
    static RegistryEntry* registry_find(RegistryShard& shard,
                                        void* ptr) noexcept {
        if (shard.table.empty()) return nullptr;
        const std::size_t mask = shard.table.size() - 1;
        std::size_t i = registry_hash(ptr) & mask;
        for (;;) {
            RegistryEntry& e = shard.table[i];
            if (e.key == ptr) return &e;
            if (e.key == nullptr) return nullptr;
            i = (i + 1) & mask;
        }
    }
    // Insert a fresh block.  False on OOM (table growth) or on an
    // impossible duplicate; the caller then fails the allocation
    // explicitly instead of handing out an unregistered block whose
    // free could not be validated.
    bool registry_insert(void* ptr, std::uint32_t cls) noexcept {
        RegistryShard& shard = registry_shard_for(ptr);
        RegistryLock lock(shard);
        try {
            if (shard.table.empty()) shard.table.assign(64, RegistryEntry{});
            if ((shard.used + shard.tombstones + 1) * 10 >
                shard.table.size() * 7) {
                std::size_t new_cap = shard.table.size();
                while ((shard.used + 1) * 10 > new_cap * 7) new_cap *= 2;
                std::vector<RegistryEntry> fresh(new_cap);
                const std::size_t mask = new_cap - 1;
                for (const RegistryEntry& e : shard.table) {
                    if (e.key == nullptr || e.key == registry_tombstone()) {
                        continue;
                    }
                    std::size_t i = registry_hash(e.key) & mask;
                    while (fresh[i].key != nullptr) i = (i + 1) & mask;
                    fresh[i] = e;
                }
                shard.table.swap(fresh);
                shard.tombstones = 0;
            }
        } catch (const std::bad_alloc&) {
            return false;
        }
        const std::size_t mask = shard.table.size() - 1;
        std::size_t i = registry_hash(ptr) & mask;
        std::size_t first_tombstone = shard.table.size();
        for (;;) {
            RegistryEntry& e = shard.table[i];
            if (e.key == ptr) return false;  // duplicate: invariant broken
            if (e.key == registry_tombstone() &&
                first_tombstone == shard.table.size()) {
                first_tombstone = i;
            }
            if (e.key == nullptr) {
                const std::size_t slot =
                    first_tombstone != shard.table.size() ? first_tombstone : i;
                if (slot == first_tombstone) --shard.tombstones;
                shard.table[slot] = RegistryEntry{ptr, pool_id_, cls, 0};
                ++shard.used;
                return true;
            }
            i = (i + 1) & mask;
        }
    }
    // Erase before the block returns to the OS.  Returns the recorded
    // size class, or kLargeClass+1 if the entry was already gone
    // (internal paths only; must not happen for a live block).
    static std::uint32_t registry_erase(void* ptr) noexcept {
        RegistryShard& shard = registry_shard_for(ptr);
        RegistryLock lock(shard);
        RegistryEntry* e = registry_find(shard, ptr);
        if (!e) return kLargeClass + 1;
        const std::uint32_t cls = e->size_class;
        e->key = registry_tombstone();
        e->owner = 0;
        --shard.used;
        ++shard.tombstones;
        return cls;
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
        if (!registry_insert(block->data, cls)) {
            std::free(block);
            alloc_failures_.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        malloc_count_.fetch_add(1, std::memory_order_relaxed);
        os_bytes_held_.fetch_add(offsetof(MemoryBlock, data) + usable,
                                 std::memory_order_relaxed);
        return block;
    }

    // Return a block to the OS.  The registry entry is erased first,
    // so a later double-free is a registry miss and never touches the
    // freed header.  Byte accounting comes from the registry record
    // (small classes) or the validated header size (large blocks).
    void system_free(MemoryBlock* block) noexcept {
        const std::uint32_t cls = registry_erase(block->data);
        std::size_t bytes = offsetof(MemoryBlock, data);
        if (cls < NUM_SIZE_CLASSES) {
            bytes += SIZE_CLASSES[cls];
        } else {
            bytes += block->size;
        }
        block->magic = 0;  // poison, defense in depth
        std::free(block);
        system_free_count_.fetch_add(1, std::memory_order_relaxed);
        os_bytes_held_.fetch_sub(bytes, std::memory_order_relaxed);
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
            g.cached_bytes -= offsetof(MemoryBlock, data) + SIZE_CLASSES[idx];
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
                    g.cached_bytes +=
                        offsetof(MemoryBlock, data) + SIZE_CLASSES[idx];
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
            g.cached_bytes -= offsetof(MemoryBlock, data) + SIZE_CLASSES[idx];
        }
        return b;
    }

    // idx comes from the registry record / TLS slot, never from the
    // (possibly user-corrupted) header.
    void push_global(MemoryBlock* b, std::size_t idx) noexcept {
        GlobalList& g = global_[idx];
        {
            std::lock_guard<std::mutex> lock(g.mtx);
            if (g.count < kGlobalCap) {
                b->next = g.head;
                g.head = b;
                ++g.count;
                g.cached_bytes +=
                    offsetof(MemoryBlock, data) + SIZE_CLASSES[idx];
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
                system_free(b);  // also erases the registry entry
                b = next;
            }
            g.head = nullptr;
            g.count = 0;
            g.cached_bytes = 0;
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

    // Checked free: returns false (and frees nothing) on double-free,
    // foreign/interior pointer, cross-pool free, or a corrupted
    // header.  Safe for any pointer value: the header is dereferenced
    // only after the registry proves the block is ours and still
    // allocated, so detection never reads freed/foreign memory.
    // nullptr is a no-op success, matching free().
    bool try_deallocate(void* ptr) noexcept {
        if (!ptr) return true;
        // Address arithmetic only; no dereference until proven ours.
        auto* b = reinterpret_cast<MemoryBlock*>(
            static_cast<char*>(ptr) - offsetof(MemoryBlock, data));
        std::uint32_t cls = 0;
        bool large = false;
        {
            RegistryShard& shard = registry_shard_for(ptr);
            RegistryLock lock(shard);
            RegistryEntry* entry = registry_find(shard, ptr);
            if (!entry || entry->owner != pool_id_) {
                // Foreign, interior, already returned to the OS, or
                // owned by another pool.  Indistinguishable by design;
                // all are rejected without touching the memory.
                invalid_free_detected_.fetch_add(1,
                                                 std::memory_order_relaxed);
                return false;
            }
            cls = entry->size_class;
            large = (cls == kLargeClass);
            // Registry hit: block is pool-owned and not OS-freed, so
            // reading the header is safe even if its contents are
            // corrupted.  Validate every field against the record
            // before any of it is used as an index or a size.
            const bool header_ok =
                b->magic == kMagic && b->size_class == cls &&
                (large ? b->size > SIZE_CLASSES[NUM_SIZE_CLASSES - 1]
                       : b->size == SIZE_CLASSES[cls]);
            if (!header_ok) {
                header_corruption_detected_.fetch_add(
                    1, std::memory_order_relaxed);
                return false;  // leaked deliberately, never cached
            }
            if (b->state == kCached || b->state == kLargeCached) {
                double_free_detected_.fetch_add(1,
                                                std::memory_order_relaxed);
                return false;
            }
            const std::uint32_t expect_state = large ? kLargeInUse : kInUse;
            if (b->state != expect_state || b->next != nullptr) {
                header_corruption_detected_.fetch_add(
                    1, std::memory_order_relaxed);
                return false;
            }
            // Flip state under the shard lock: a concurrent double-free
            // of the same pointer serializes here and then observes
            // kCached/kLargeCached (or a registry miss) and is rejected.
            b->state = large ? kLargeCached : kCached;
        }
        if (large) {
            system_free(b);
            return true;
        }
        POOL_TSAN_RELEASE(b->data);
        if (is_singleton_) {
            TlsCache& tls = tls_cache();
            b->next = tls.head[cls];
            tls.head[cls] = b;
            if (++tls.count[cls] > kTlsCap) drain_tls(cls, tls);
        } else {
            push_global(b, cls);
        }
        return true;
    }

    // Unchecked-contract free: double-free / foreign pointer aborts
    // loudly instead of corrupting the pool silently.
    void deallocate(void* ptr) noexcept {
        if (!try_deallocate(ptr)) {
            std::fprintf(stderr,
                         "flowcoro::SimpleMemoryPool: invalid free "
                         "(double/foreign/cross-pool/corrupt) %p — "
                         "aborting\n", ptr);
            std::abort();
        }
    }

    // Snapshot: counters are read sequentially, so under concurrent
    // allocate/free the fields are individually true but not mutually
    // atomic.  Quiesce the pool for exact accounting.
    struct Stats {
        std::size_t malloc_count;       // blocks obtained from the OS
        std::size_t system_free_count;  // blocks returned to the OS
        std::size_t alloc_failures;
        std::size_t double_free_detected;
        std::size_t invalid_free_detected;    // foreign/cross-pool/gone
        std::size_t header_corruption_detected;
        std::size_t batch_refills;
        std::size_t batch_drains;
        std::size_t global_cached;      // blocks in shared lists now
        std::size_t global_cached_bytes;  // header+usable of the above
        std::size_t held_blocks;  // obtained from OS, not yet returned
        std::size_t os_bytes_held;  // header+usable of held_blocks
    };

    Stats stats() noexcept {
        Stats s{};
        s.malloc_count = malloc_count_.load(std::memory_order_relaxed);
        s.system_free_count =
            system_free_count_.load(std::memory_order_relaxed);
        s.alloc_failures = alloc_failures_.load(std::memory_order_relaxed);
        s.double_free_detected =
            double_free_detected_.load(std::memory_order_relaxed);
        s.invalid_free_detected =
            invalid_free_detected_.load(std::memory_order_relaxed);
        s.header_corruption_detected =
            header_corruption_detected_.load(std::memory_order_relaxed);
        s.os_bytes_held = os_bytes_held_.load(std::memory_order_relaxed);
        s.held_blocks = s.malloc_count >= s.system_free_count
                            ? s.malloc_count - s.system_free_count
                            : 0;
        s.batch_refills = batch_refills_.load(std::memory_order_relaxed);
        s.batch_drains = batch_drains_.load(std::memory_order_relaxed);
        s.global_cached = 0;
        s.global_cached_bytes = 0;
        for (auto& g : global_) {
            std::lock_guard<std::mutex> lock(g.mtx);
            s.global_cached += g.count;
            s.global_cached_bytes += g.cached_bytes;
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
            pool.push_global(b, idx);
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
