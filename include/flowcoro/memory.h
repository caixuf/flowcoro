/**
 * @file memory.h
 * @brief FlowCoro memory management umbrella + global pool registry.
 *
 * 2026-12: GlobalMemoryManager was previously declared but never
 * defined (instance()/get_pool()/get_stats() had no definitions and
 * CacheFriendlyMemoryPool was not even included), so any use failed
 * at link time.  It is now implemented for real on top of
 * CacheFriendlyMemoryPool + SimpleMemoryPool statistics.
 *
 * Supported opt-in surface (2026-12 fix2 disposition): stable API,
 * but NOT pulled in by core.h -- include "flowcoro/memory.h"
 * explicitly.  Thread-safe: get_pool()/cleanup_all_pools()/
 * get_stats() may be called concurrently.  The singleton is
 * intentionally leaked (never destroyed) so teardown order
 * against the pool singleton and thread-local caches is always
 * defined; cleanup_all_pools() drops the registered pools.
 */
#pragma once

#include <any>
#include <functional>
#include <cstddef>
#include <memory>
#include <mutex>
#include <typeindex>
#include <unordered_map>

#include "buffer.h"
#include "memory_pool.h"
#include "object_pool.h"

namespace flowcoro {
namespace memory {

class GlobalMemoryManager {
public:
    static GlobalMemoryManager& instance() {
        static GlobalMemoryManager* manager = new GlobalMemoryManager();
        return *manager;
    }

    // One shared CacheFriendlyMemoryPool<T> per type, created lazily.
    template<typename T>
    std::shared_ptr<CacheFriendlyMemoryPool<T>> get_pool() {
        std::lock_guard<std::mutex> lock(mtx_);
        const std::type_index key(typeid(T));
        auto it = pools_.find(key);
        if (it != pools_.end()) {
            return std::any_cast<std::shared_ptr<CacheFriendlyMemoryPool<T>>>(
                it->second.pool);
        }
        auto pool = std::make_shared<CacheFriendlyMemoryPool<T>>();
        pools_.emplace(key, Entry{pool, [pool] {
                                      return pool->get_stats()
                                          .allocated_count;
                                  }});
        return pool;
    }

    // Drop the registry's references.  Pools still held by callers
    // (and objects acquired from them) stay alive via shared_ptr.
    void cleanup_all_pools() {
        std::lock_guard<std::mutex> lock(mtx_);
        pools_.clear();
    }

    // Every field is a true, directly measured quantity (2026-12
    // review: the old total_allocated_bytes was global_cached*128, a
    // fabricated byte figure, and fragmentation_ratio divided by the
    // cumulative malloc count, which is not a ratio of anything
    // current).  The two misleading names are gone.
    struct MemoryStats {
        // Bytes the singleton SimpleMemoryPool currently holds from
        // the OS (32-byte header + usable, in-use + cached, including
        // per-thread caches), not yet returned.  Excludes typed-pool
        // chunks below and all non-pool allocations.
        std::size_t pool_os_bytes_held;
        std::size_t total_objects;  // objects checked out of typed pools
        std::size_t pool_count;     // typed pools registered
        // Fraction of pool_os_bytes_held sitting idle in the shared
        // (global) cache lists, 0..1.  Per-thread caches are not
        // included, so this is a lower bound on idle pool bytes.
        double shared_cache_idle_ratio;
    };

    MemoryStats get_stats() {
        auto pool_stats = SimpleMemoryPool::instance().stats();
        MemoryStats s{};
        s.pool_count = 0;
        s.total_objects = 0;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            s.pool_count = pools_.size();
            for (auto& [key, entry] : pools_) {
                s.total_objects += entry.allocated();
            }
        }
        s.pool_os_bytes_held = pool_stats.os_bytes_held;
        s.shared_cache_idle_ratio =
            pool_stats.os_bytes_held > 0
                ? static_cast<double>(pool_stats.global_cached_bytes) /
                      static_cast<double>(pool_stats.os_bytes_held)
                : 0.0;
        return s;
    }

private:
    GlobalMemoryManager() = default;
    ~GlobalMemoryManager() = default;
    GlobalMemoryManager(const GlobalMemoryManager&) = delete;
    GlobalMemoryManager& operator=(const GlobalMemoryManager&) = delete;

    struct Entry {
        std::any pool;
        std::function<std::size_t()> allocated;
    };
    std::mutex mtx_;
    std::unordered_map<std::type_index, Entry> pools_;
};

} // namespace memory
} // namespace flowcoro
