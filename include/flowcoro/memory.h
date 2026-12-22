/**
 * @file memory.h
 * @brief FlowCoro memory management umbrella + global pool registry.
 *
 * 2026-12: GlobalMemoryManager was previously declared but never
 * defined (instance()/get_pool()/get_stats() had no definitions and
 * CacheFriendlyMemoryPool was not even included), so any use failed
 * at link time.  It is now implemented for real on top of
 * CacheFriendlyMemoryPool + SimpleMemoryPool statistics.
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
        static GlobalMemoryManager manager;
        return manager;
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

    struct MemoryStats {
        std::size_t total_allocated_bytes;  // approx: OS blocks held
        std::size_t total_objects;          // objects out of typed pools
        std::size_t pool_count;
        double fragmentation_ratio;  // cached / obtained, 0..1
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
        // Byte figure is an approximation: cached + in-flight small
        // blocks are not tracked per byte; report OS-obtained blocks
        // at the largest size class as an upper bound is misleading,
        // so report the cached-block count scaled by the median class
        // and document it as approximate.
        s.total_allocated_bytes = pool_stats.global_cached * 128;
        s.fragmentation_ratio =
            pool_stats.malloc_count > 0
                ? static_cast<double>(pool_stats.global_cached) /
                      static_cast<double>(pool_stats.malloc_count)
                : 0.0;
        if (s.fragmentation_ratio > 1.0) s.fragmentation_ratio = 1.0;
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
