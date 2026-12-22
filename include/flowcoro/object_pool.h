#pragma once

// EXPERIMENTAL / idle surface (2026-12 review): no in-repo consumer
// outside tests (test_memory_module.cpp, test_core.cpp).  Kept
// compiling and tested, but NOT part of the stable API; may change
// or be removed without a deprecation cycle.

#include <cstddef>
#include <new>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace flowcoro {

// Thread-safe object pool with a bounded cache.
//
// 2026-12 rework: the old pool cached without bound (release() always
// pushed, so a burst permanently pinned memory), accepted nullptr
// into the cache (a later acquire() then handed back a null object),
// and had no visibility into hits/misses.  Now: cache is capped
// (excess releases destroy the object), nullptr releases are ignored,
// and stats() exposes the counters.
template<typename T>
class ObjectPool {
public:
    explicit ObjectPool(std::size_t initial = 16,
                        std::size_t max_cached = 256)
        : max_cached_(max_cached) {
        cache_.reserve(initial < max_cached ? initial : max_cached);
        for (std::size_t i = 0; i < initial && i < max_cached; ++i) {
            cache_.push_back(std::make_unique<T>());
        }
    }

    ObjectPool(const ObjectPool&) = delete;
    ObjectPool& operator=(const ObjectPool&) = delete;

    std::unique_ptr<T> acquire() {
        {
            std::lock_guard<std::mutex> lock(mtx_);
            if (!cache_.empty()) {
                auto obj = std::move(cache_.back());
                cache_.pop_back();
                ++hits_;
                return obj;
            }
            ++misses_;
        }
        return std::make_unique<T>();  // construct outside the lock
    }

    // Never throws: if growing the cache vector runs out of memory,
    // the object is destroyed instead of cached (counted as dropped),
    // same as a full cache.  Releasing into a pool must be safe to
    // call from destructors and noexcept contexts.
    void release(std::unique_ptr<T> obj) noexcept {
        if (!obj) return;  // never cache a null object
        std::unique_ptr<T> excess;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            bool cached = false;
            if (cache_.size() < max_cached_) {
                try {
                    cache_.push_back(std::move(obj));
                    cached = true;
                } catch (const std::bad_alloc&) {
                    // push_back strong guarantee: obj is intact and
                    // falls through to destruction below.
                }
            }
            if (cached) {
                ++releases_cached_;
                return;
            }
            excess = std::move(obj);
            ++releases_dropped_;
        }
        // excess destroyed outside the lock
    }

    struct Stats {
        std::size_t cached;
        std::size_t max_cached;
        std::size_t hits;
        std::size_t misses;
        std::size_t releases_cached;
        std::size_t releases_dropped;  // destroyed: cache was full
    };

    Stats stats() const {
        std::lock_guard<std::mutex> lock(mtx_);
        return {cache_.size(), max_cached_, hits_, misses_,
                releases_cached_, releases_dropped_};
    }

    std::size_t cached_count() const {
        std::lock_guard<std::mutex> lock(mtx_);
        return cache_.size();
    }

    // Drop all cached objects (e.g. memory-pressure callback).
    void clear() {
        std::vector<std::unique_ptr<T>> dropped;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            dropped.swap(cache_);
        }
    }

private:
    std::vector<std::unique_ptr<T>> cache_;
    std::size_t max_cached_;
    std::size_t hits_ = 0;
    std::size_t misses_ = 0;
    std::size_t releases_cached_ = 0;
    std::size_t releases_dropped_ = 0;
    mutable std::mutex mtx_;
};

} // namespace flowcoro
