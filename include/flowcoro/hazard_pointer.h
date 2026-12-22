#pragma once

// =====================================================================
// flowcoro/hazard_pointer.h
//
// Hazard pointer based Safe Memory Reclamation (SMR) for lock-free
// data structures. Implements the classic Maged Michael scheme:
//
//   - Each thread owns K hazard slots (K = HAZARD_SLOTS_PER_THREAD).
//   - Before dereferencing a shared pointer P, a thread publishes P
//     into one of its hazard slots with a release store.
//   - Other threads that want to reclaim a node call retire(); the
//     node is appended to a per-thread retire list and reclaimed
//     lazily once no hazard slot references it any more.
//
// This breaks the ABA / use-after-free cycle in lockfree::Queue and
// lockfree::Stack: a node can never be freed while some concurrent
// dequeue/pop is still mid-read.
// =====================================================================

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <thread>
#include <vector>
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace flowcoro::smr {

// Maximum number of hazard slots a single thread can hold simultaneously.
// Two slots are enough for Michael-Scott queue dequeue:
//   slot 0 -> head node, slot 1 -> next node.
inline constexpr std::size_t HAZARD_SLOTS_PER_THREAD = 2;

// Maximum number of threads we support. Bounded to keep the slot
// table a flat array (cache-friendly, no locking on registration).
inline constexpr std::size_t MAX_HAZARD_THREADS = 128;

// Reclaim threshold = scan when retire list grows past this. Larger
// values mean less frequent scanning but more memory held in retire
// list. The classic bound is N * K, we use 4x to amortize scanning.
inline constexpr std::size_t RETIRE_THRESHOLD_FACTOR = 4;

// Function pointer deleter. Lambdas without captures convert implicitly.
using HazardDeleter = void (*)(void*);

struct RetiredNode {
    void* ptr;
    HazardDeleter deleter;
};

class HazardManager {
public:
    // Each thread's hazard record. Aligned to a cache line to avoid
    // false sharing between slots belonging to different threads.
    struct alignas(64) ThreadSlot {
        std::array<std::atomic<void*>, HAZARD_SLOTS_PER_THREAD> hazards{};
        std::vector<RetiredNode> retired;
        // Bug#4/#5 修复：保护 retired vector 的 spinlock。
        // retire()（热路径，自己的 slot）加锁后 push_back；
        // scan()（冷路径：阈值触发或 shutdown drain）无条件自旋锁定后
        // 遍历+释放——含"自己的" slot，因为并发 shutdown 时别的线程的
        // drain_all() 也会扫到这里（见 scan() 内 Bug#5 注释）。
        mutable std::atomic_flag retired_lock = ATOMIC_FLAG_INIT;
        // Padding keeps slots on distinct cache lines (also helps the
        // retired vector land on its own line).
        char pad[64 - (sizeof(hazards) + sizeof(retired) + sizeof(retired_lock)) % 64];
    };

    // The singleton is intentionally leaked, never destroyed
    // (2026-12 fix2, same teardown rule as SimpleMemoryPool):
    // thread-local Registration destructors, ~Queue() drain_all()
    // during static destruction, and detached threads may all reach
    // instance() after a function-local static would have been
    // destroyed, and re-entering a destroyed static is UB
    // (resurrection).  Leaking makes every teardown order defined;
    // retired nodes are still reclaimed by drain_all()/scan(), and
    // the manager stays reachable from a static pointer so LSan
    // does not report it.  destroyed_flag() is retained as a
    // defensive no-op gate; nothing sets it any more.
    ~HazardManager() {
        destroyed_flag().store(true, std::memory_order_release);
    }

    static std::atomic<bool>& destroyed_flag() noexcept {
        static std::atomic<bool> flag{false};
        return flag;
    }

    static HazardManager& instance() noexcept {
        static HazardManager* m = new HazardManager();
        return *m;
    }

    // Returns a stable per-thread id in [0, MAX_HAZARD_THREADS).
    // Idempotent per thread.  The id is RELEASED when the thread exits
    // (thread_local registration guard) and reused by later threads:
    // the old monotonic counter never recycled ids, so a long-lived
    // process with thread churn eventually wrapped past 128 threads
    // and silently SHARED hazard slots between live threads — one
    // thread's set_hazard overwriting another's, defeating SMR.
    // Exhaustion (>128 concurrently registered threads) is now an
    // explicit abort instead of silent slot sharing.
    std::size_t thread_id() noexcept {
        thread_local Registration reg{register_thread_impl()};
        return reg.id;
    }

    std::size_t slot_exhaustions() const noexcept {
        return slot_exhaustions_.load(std::memory_order_relaxed);
    }
    std::size_t retired_leaked_on_oom() const noexcept {
        return retired_leaked_on_oom_.load(std::memory_order_relaxed);
    }

    // Publish `ptr` into the calling thread's slot `slot`. Other threads
    // reclaiming the same pointer will observe it and skip reclaim.
    void set_hazard(std::size_t slot, void* ptr) noexcept {
        if (slot >= HAZARD_SLOTS_PER_THREAD) {
            std::fprintf(stderr,
                         "flowcoro::smr: hazard slot %zu out of range\n",
                         slot);
            std::abort();
        }
        auto& s = slot_of(thread_id());
        s.hazards[slot].store(ptr, std::memory_order_release);
        // Compiler/arch fence: ensure the hazard is visible to other
        // cores before we dereference the pointer that follows.
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    void clear_hazard(std::size_t slot) noexcept {
        if (slot >= HAZARD_SLOTS_PER_THREAD) return;
        auto& s = slot_of(thread_id());
        s.hazards[slot].store(nullptr, std::memory_order_release);
    }

    // Read the current hazard value of some thread's slot. Used by
    // scan() to figure out which retired pointers are still in flight.
    void* read_hazard(std::size_t tid, std::size_t slot) const noexcept {
        return slots_[tid].hazards[slot].load(std::memory_order_acquire);
    }

    // Enqueue a pointer for reclamation. Reclamation may be deferred
    // until the retire list crosses the threshold. The caller MUST
    // guarantee that no further dereferences of `ptr` will happen on
    // the current thread after this call.
    void retire(void* ptr, HazardDeleter deleter) {
        auto tid = thread_id();
        auto& s = slot_of(tid);
        // Bug#4 修复：加锁保护 retired vector，防止 drain_all() 跨线程
        // scan 时与 push_back 并发导致堆损坏。
        bool need_scan = false;
        lock_retired(s);
        try {
            s.retired.push_back({ptr, deleter});
            need_scan = s.retired.size() >
                RETIRE_THRESHOLD_FACTOR * HAZARD_SLOTS_PER_THREAD *
                    MAX_HAZARD_THREADS;
        } catch (const std::bad_alloc&) {
            // retire_node() is noexcept: on OOM we leak the node
            // (counted, explicit) rather than terminate or free a
            // possibly-hazardous pointer.
            retired_leaked_on_oom_.fetch_add(1, std::memory_order_relaxed);
        }
        unlock_retired(s);
        if (need_scan) {
            scan(tid);
        }
    }

    // Reclaim all retired nodes that are no longer hazardous on the
    // current thread. Should be called when a thread is about to exit
    // or when the queue is being torn down.
    void drain_current_thread() noexcept {
        auto tid = thread_id();
        scan(tid, /*force_all=*/true);
    }

    // Best-effort: try to reclaim on all registered threads. Called
    // from Queue destructor to avoid leaking memory.
    //
    // Bug#5 修复：scan() 现在对每个 slot 无条件自旋锁定（含调用者自己的
    // slot），并发 shutdown 时多个线程的 drain_all() 对同一 slot 串行化，
    // 不再产生 double free。
    void drain_all() noexcept {
        if (destroyed_flag().load(std::memory_order_acquire)) return;
        const std::size_t n = next_thread_id_.load(std::memory_order_relaxed);
        for (std::size_t t = 0; t < n && t < MAX_HAZARD_THREADS; ++t) {
            scan(t, /*force_all=*/true);
        }
    }

    // Stats (for testing): how many retired nodes are pending reclamation
    // across all threads.
    std::size_t pending_retired_count() const noexcept {
        std::size_t total = 0;
        const std::size_t n = next_thread_id_.load(std::memory_order_relaxed);
        for (std::size_t t = 0; t < n && t < MAX_HAZARD_THREADS; ++t) {
            // retired is mutated under retired_lock by retire()/scan();
            // reading size() unlocked was a data race.
            lock_retired(slots_[t]);
            total += slots_[t].retired.size();
            unlock_retired(slots_[t]);
        }
        return total;
    }

private:
    HazardManager() = default;
    HazardManager(const HazardManager&) = delete;
    HazardManager& operator=(const HazardManager&) = delete;

    struct Registration {
        std::size_t id;
        ~Registration() {
            if (!destroyed_flag().load(std::memory_order_acquire)) {
                instance().unregister_thread(id);
            }
        }
    };

    std::size_t register_thread_impl() noexcept {
        for (;;) {
            for (std::size_t w = 0; w < kClaimWords; ++w) {
                std::uint64_t mask =
                    claimed_[w].load(std::memory_order_acquire);
                while (~mask) {
                    const unsigned bit = __builtin_ctzll(~mask);
                    const std::uint64_t want = mask | (1ULL << bit);
                    if (claimed_[w].compare_exchange_weak(
                            mask, want, std::memory_order_acq_rel,
                            std::memory_order_acquire)) {
                        const std::size_t id = w * 64 + bit;
                        // Track high-water mark for scan bounds.
                        std::size_t hw =
                            next_thread_id_.load(std::memory_order_relaxed);
                        while (hw < id + 1 &&
                               !next_thread_id_.compare_exchange_weak(
                                   hw, id + 1, std::memory_order_relaxed)) {
                        }
                        return id;
                    }
                }
            }
            slot_exhaustions_.fetch_add(1, std::memory_order_relaxed);
            std::fprintf(stderr,
                         "flowcoro::smr: more than %zu concurrently "
                         "registered threads — aborting instead of "
                         "sharing hazard slots\n",
                         MAX_HAZARD_THREADS);
            std::abort();
        }
    }

    void unregister_thread(std::size_t id) noexcept {
        auto& s = slot_of(id);
        for (auto& h : s.hazards) {
            h.store(nullptr, std::memory_order_release);
        }
        // Reclaim what we can; still-hazardous nodes stay in the slot
        // and are picked up by the next owner / drain_all().
        scan(id, /*force_all=*/true);
        claimed_[id / 64].fetch_and(~(1ULL << (id % 64)),
                                     std::memory_order_acq_rel);
    }

    ThreadSlot& slot_of(std::size_t tid) noexcept {
        return slots_[tid];
    }

    const ThreadSlot& slot_of(std::size_t tid) const noexcept {
        return slots_[tid];
    }

    // Bug#4: spinlock helpers for retired vector.
    static void lock_retired(const ThreadSlot& s) noexcept {
        unsigned spins = 0;
        while (s.retired_lock.test_and_set(std::memory_order_acquire)) {
#if defined(__x86_64__) || defined(__i386__)
            _mm_pause();
#endif
            if (++spins > 1000) {  // contended: stop burning the core
                spins = 0;
                std::this_thread::yield();
            }
        }
    }
    static void unlock_retired(const ThreadSlot& s) noexcept {
        s.retired_lock.clear(std::memory_order_release);
    }

    // Force reclaim any retired nodes for thread `tid` that are not
    // currently held by any hazard pointer. If force_all=true, also
    // re-reclaim what's left, which after another scan attempt will
    // only leave truly still-hazardous nodes (still in use).
    void scan(std::size_t tid, bool force_all = false) noexcept {
        auto& slot = slot_of(tid);

        // Bug#5 修复（并发 shutdown double-free）：scan 必须**无条件**锁定
        // 目标 slot——包括 tid == 自己的情形。
        //
        // 旧实现假设"自己的 retired 只有自己单线程访问，无需锁"。该假设在
        // 并发 shutdown 下不成立：多个节点线程同时销毁各自 RtExecutor →
        // 各自 ~Queue() → drain_all() 扫**所有**线程的 retired。线程 A 的
        // drain_all() try_lock 锁住线程 B 的 slot 正在遍历释放；线程 B 自己
        // 的 drain_all() 轮到 scan(B)（is_self）时无锁直接遍历同一 vector
        // 并释放 → 同批 RetiredNode 两边各 free 一次 = double free /
        // fastbin corruption（2026-08 FlowEngine 仿真 60Hz 升频后 CI
        // integration 稳定复现，crash 线程随机：safety_control/inference/
        // control——谁先撞窗谁崩）。
        //
        // 2026-12 评审修复（持锁调 deleter 自死锁）：旧实现在 retired_lock
        // 临界区内直接调 deleter。deleter 是用户代码——析构一个内嵌
        // lockfree 容器、或任何在同线程 retire 新节点的 deleter，都会在
        // 同一 slot 上重入 lock_retired 自旋死锁。现在临界区只做快照+
        // 分区：still_hazardous 写回、待回收节点移到本地 vector，解锁后
        // 才逐个调 deleter。安全性：节点已在快照时判定无 hazard 引用且
        // 早已摘链，后来者 publish hazard 后复查 head 必然失败、不会解
        // 引用它，解锁后回收与经典 HP 协议一致。deleter 因此可以安全地
        // retire 新节点、销毁容器、甚至重入 drain_all()（retired 已
        // swap 完毕，重入看到的是新状态）。契约：deleter 不得抛异常
        // （scan 是 noexcept，抛出即 terminate，与 free 的契约一致）；
        // deleter 在 scan 调用线程上同步执行。
        lock_retired(slot);

        auto& my_retired = slot.retired;
        if (my_retired.empty()) {
            unlock_retired(slot);
            return;
        }

        // Bug#1 修复（命门）：reclaimer 侧补 seq_cst fence。
        //
        // Maged-Michael HP 的正确性靠两侧对称的 store-load 全序：
        //   protector 侧：[存 hazard(release) → fence(seq_cst) → 读 head 校验]
        //   reclaimer 侧：[摘链 CAS → **fence(seq_cst)** → 读 hazard 快照]
        //
        // set_hazard() 已有 fence，但 scan() 这里只 load(acquire) 读 hazard，
        // 缺少对称的 fence。弱序模型下 reclaimer 可能读到过期的 null hazard
        // → 提前 pool_free → 其他线程 next->data / head_node->next 命中已释放内存。
        //
        // 必须在快照循环之前插入 seq_cst fence，保证 reclaimer 的「摘链 CAS」
        // 与 protector 的「存 hazard」之间有全序关系。
        //
        // 注意：TSAN 对 atomic_thread_fence(seq_cst) 建模很弱，加完 fence 后
        // TSAN 可能对 fence 本身报假阳性。用具名 suppression 压掉 fence 自身
        // 的假阳性即可，绝不能因此删掉 fence——删了 = Bug#1 复活。
        std::atomic_thread_fence(std::memory_order_seq_cst);

        // Snapshot all currently published hazards.  All allocations
        // happen (and may fail) BEFORE any deleter runs: the old code
        // freed nodes while push_back-ing survivors, so a bad_alloc
        // mid-scan left freed nodes in my_retired -> double-free on
        // the next scan.  On OOM we simply defer reclamation.
        std::vector<void*> current_hazards;
        std::vector<RetiredNode> still_hazardous;
        std::vector<RetiredNode> to_reclaim;
        try {
            current_hazards.reserve(MAX_HAZARD_THREADS *
                                    HAZARD_SLOTS_PER_THREAD);
            still_hazardous.reserve(my_retired.size());
            to_reclaim.reserve(my_retired.size());
        } catch (const std::bad_alloc&) {
            unlock_retired(slot);
            return;
        }
        const std::size_t n = next_thread_id_.load(std::memory_order_relaxed);
        for (std::size_t t = 0; t < n && t < MAX_HAZARD_THREADS; ++t) {
            for (std::size_t s = 0; s < HAZARD_SLOTS_PER_THREAD; ++s) {
                void* h = slots_[t].hazards[s].load(std::memory_order_acquire);
                if (h) current_hazards.push_back(h);
            }
        }
        std::sort(current_hazards.begin(), current_hazards.end());

        for (auto& rn : my_retired) {
            if (std::binary_search(current_hazards.begin(),
                                   current_hazards.end(), rn.ptr)) {
                still_hazardous.push_back(rn);
            } else {
                to_reclaim.push_back(rn);
            }
        }
        my_retired.swap(still_hazardous);
        unlock_retired(slot);

        // Deleters run outside the spinlock (see contract above).
        for (auto& rn : to_reclaim) {
            rn.deleter(rn.ptr);
        }

        // If force_all and we still have nodes left, there is nothing
        // more we can do — they are genuinely still referenced. Leave
        // them for a future scan. (force_all mainly ensures we tried.)
        (void)force_all;
    }

    static constexpr std::size_t kClaimWords = MAX_HAZARD_THREADS / 64;
    std::array<ThreadSlot, MAX_HAZARD_THREADS> slots_{};
    std::array<std::atomic<std::uint64_t>, kClaimWords> claimed_{};
    std::atomic<std::size_t> next_thread_id_{0};  // high-water mark
    std::atomic<std::size_t> slot_exhaustions_{0};
    std::atomic<std::size_t> retired_leaked_on_oom_{0};
};

// RAII helper: acquires a hazard slot for the lifetime of the guard,
// automatically clearing it on destruction. Use this in dequeue/pop
// hot paths to keep the critical sections tidy.
class HazardGuard {
public:
    HazardGuard(std::size_t slot) noexcept : slot_(slot) {}

    void protect(void* ptr) noexcept {
        HazardManager::instance().set_hazard(slot_, ptr);
        ptr_ = ptr;
    }

    void release() noexcept {
        if (ptr_) {
            HazardManager::instance().clear_hazard(slot_);
            ptr_ = nullptr;
        }
    }

    ~HazardGuard() noexcept { release(); }

    void* get() const noexcept { return ptr_; }

    // Convenience: like get() but typed.
    template<typename T>
    T* as() const noexcept {
        return static_cast<T*>(ptr_);
    }

    HazardGuard(const HazardGuard&) = delete;
    HazardGuard& operator=(const HazardGuard&) = delete;

private:
    std::size_t slot_;
    void* ptr_ = nullptr;
};

// Convenience: retire `ptr` using `deleter`. The retire happens
// asynchronously (lazily) once no hazard slot references `ptr` any
// more. `deleter` must be a non-capturing callable convertible to
// HazardDeleter (void(*)(void*)), must not throw, and runs
// synchronously on whichever thread's scan reclaims the node; it may
// itself retire further nodes (deleters run outside the retire lock).
template<typename T, typename Deleter>
inline void retire_node(T* ptr, Deleter deleter) noexcept {
    HazardManager::instance().retire(
        static_cast<void*>(ptr),
        static_cast<HazardDeleter>(deleter));
}

} // namespace flowcoro::smr
