#pragma once

// Supported opt-in surface (2026-12 fix2 disposition): the types in
// this header (CacheFriendlyRingBuffer, CacheFriendlyMemoryPool,
// StringBuffer, AlignedAllocator) are stable API with the contracts
// documented per class and regression coverage in
// tests/test_memory_module.cpp, but they are NOT pulled in by
// core.h -- include "flowcoro/buffer.h" explicitly.  For general
// allocation prefer SimpleMemoryPool / PoolAllocator
// (memory_pool.h).  StringBuffer is not thread-safe; confine each
// instance to one thread or synchronize externally.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <malloc.h>
#endif
#include "memory_pool.h"

namespace flowcoro {

static constexpr std::size_t CACHE_LINE_SIZE = 64;

// Aligned allocation with symmetric alloc/free pairing:
// Windows _aligned_malloc/_aligned_free, POSIX posix_memalign/free.
// Never mix with pool_free.
template<std::size_t Alignment = CACHE_LINE_SIZE>
class AlignedAllocator {
    static_assert(Alignment >= sizeof(void*) &&
                      (Alignment & (Alignment - 1)) == 0,
                  "Alignment must be a power of two >= sizeof(void*) "
                  "(posix_memalign requirement)");

public:
    static void* allocate(std::size_t size) {
        if (size == 0) size = Alignment;
        void* ptr = nullptr;
#ifdef _WIN32
        ptr = _aligned_malloc(size, Alignment);
        if (!ptr) throw std::bad_alloc();
#else
        if (posix_memalign(&ptr, Alignment, size) != 0) {
            throw std::bad_alloc();
        }
#endif
        return ptr;
    }

    static void deallocate(void* ptr) noexcept {
        if (!ptr) return;
#ifdef _WIN32
        _aligned_free(ptr);
#else
        std::free(ptr);
#endif
    }
};

// SPSC ring buffer: exactly ONE producer thread and ONE consumer
// thread.  (The old header never said so; multi-producer use races on
// write_pos_.)  Usable capacity is Capacity-1 (one slot distinguishes
// full from empty).
//
// 2026-12 fix: storage is raw aligned bytes.  The old `T data_[Capacity]`
// default-constructed every element and the constructor then
// placement-new'd over them — double construction, leaked resources
// for non-trivial T, and a destructor that destroyed only once.
template<typename T, std::size_t Capacity>
class alignas(CACHE_LINE_SIZE) CacheFriendlyRingBuffer {
private:
    static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0,
                  "Capacity must be a power of two >= 2");
    static constexpr std::size_t MASK = Capacity - 1;

    alignas(CACHE_LINE_SIZE) std::atomic<std::size_t> write_pos_{0};
    alignas(CACHE_LINE_SIZE) std::atomic<std::size_t> read_pos_{0};
    alignas(CACHE_LINE_SIZE)
        alignas(T) unsigned char storage_[Capacity * sizeof(T)];

    T* slot(std::size_t i) noexcept {
        return reinterpret_cast<T*>(storage_ + i * sizeof(T));
    }
    const T* slot(std::size_t i) const noexcept {
        return reinterpret_cast<const T*>(storage_ + i * sizeof(T));
    }

public:
    CacheFriendlyRingBuffer() {
        std::size_t i = 0;
        try {
            for (; i < Capacity; ++i) new (slot(i)) T();
        } catch (...) {
            for (std::size_t j = 0; j < i; ++j) slot(j)->~T();
            throw;
        }
    }

    ~CacheFriendlyRingBuffer() {
        for (std::size_t i = 0; i < Capacity; ++i) slot(i)->~T();
    }

    CacheFriendlyRingBuffer(const CacheFriendlyRingBuffer&) = delete;
    CacheFriendlyRingBuffer& operator=(const CacheFriendlyRingBuffer&) =
        delete;

    bool push(const T& item) {
        const std::size_t w = write_pos_.load(std::memory_order_relaxed);
        const std::size_t next = (w + 1) & MASK;
        if (next == read_pos_.load(std::memory_order_acquire)) return false;
        *slot(w) = item;
        write_pos_.store(next, std::memory_order_release);
        return true;
    }

    bool push(T&& item) {
        const std::size_t w = write_pos_.load(std::memory_order_relaxed);
        const std::size_t next = (w + 1) & MASK;
        if (next == read_pos_.load(std::memory_order_acquire)) return false;
        *slot(w) = std::move(item);
        write_pos_.store(next, std::memory_order_release);
        return true;
    }

    bool pop(T& item) {
        const std::size_t r = read_pos_.load(std::memory_order_relaxed);
        if (r == write_pos_.load(std::memory_order_acquire)) return false;
        item = std::move(*slot(r));
        read_pos_.store((r + 1) & MASK, std::memory_order_release);
        return true;
    }

    std::size_t push_batch(const T* items, std::size_t count) {
        const std::size_t w = write_pos_.load(std::memory_order_relaxed);
        const std::size_t r = read_pos_.load(std::memory_order_acquire);
        const std::size_t available = (r - w - 1) & MASK;
        const std::size_t n = std::min(count, available);
        for (std::size_t i = 0; i < n; ++i) {
            *slot((w + i) & MASK) = items[i];
        }
        if (n) write_pos_.store((w + n) & MASK, std::memory_order_release);
        return n;
    }

    std::size_t pop_batch(T* items, std::size_t count) {
        const std::size_t r = read_pos_.load(std::memory_order_relaxed);
        const std::size_t w = write_pos_.load(std::memory_order_acquire);
        const std::size_t available = (w - r) & MASK;
        const std::size_t n = std::min(count, available);
        for (std::size_t i = 0; i < n; ++i) {
            items[i] = std::move(*slot((r + i) & MASK));
        }
        if (n) read_pos_.store((r + n) & MASK, std::memory_order_release);
        return n;
    }

    bool empty() const {
        return read_pos_.load(std::memory_order_acquire) ==
               write_pos_.load(std::memory_order_acquire);
    }

    bool full() const {
        const std::size_t w = write_pos_.load(std::memory_order_acquire);
        const std::size_t r = read_pos_.load(std::memory_order_acquire);
        return ((w + 1) & MASK) == r;
    }

    std::size_t size() const {
        const std::size_t w = write_pos_.load(std::memory_order_acquire);
        const std::size_t r = read_pos_.load(std::memory_order_acquire);
        return (w - r) & MASK;
    }

    static constexpr std::size_t capacity() { return Capacity - 1; }
};

// Chunked object pool with cache-line-separated blocks.
//
// 2026-12 rework:
//   * Blocks are raw storage; the old Block embedded `T data`, so
//     chunk allocation default-constructed 64 T's and acquire() then
//     placement-new'd over a live object without destroying it.
//   * The free list is mutex-guarded instead of a Treiber stack whose
//     pop read block->next unsynchronized (ABA window, same class of
//     bug as the old memory pool).
//   * State lives in a shared_ptr captured by the deleter, so an
//     acquired object may safely outlive the pool object itself
//     (the old deleter captured `this` -> use-after-free).
//   * If T's constructor throws in acquire(), the block goes back to
//     the free list instead of leaking out of circulation.
template<typename T>
class CacheFriendlyMemoryPool {
private:
    struct alignas(CACHE_LINE_SIZE) Block {
        alignas(T) unsigned char storage[sizeof(T)];
        T* ptr() noexcept { return reinterpret_cast<T*>(storage); }
    };
    static constexpr std::size_t CHUNK_SIZE = 64;

    struct State {
        std::mutex mtx;
        std::vector<Block*> free_blocks;
        std::vector<std::unique_ptr<Block[]>> chunks;
        std::size_t pool_size = 0;
        std::size_t allocated = 0;

        // Exception safety (2026-12 review): every operation that can
        // throw (chunk allocation, both vector reserves) happens
        // BEFORE any block pointer is published into free_blocks.
        // The old order published &chunk[i] first and pushed the
        // owning chunk last, so a bad_alloc from chunks.push_back
        // destroyed the chunk and left free_blocks full of dangling
        // pointers with pool_size already inflated.
        // Invariant maintained here: free_blocks.capacity() >=
        // pool_size, so the push_back in acquire()'s catch path and
        // in the deleter can never reallocate (and never throw inside
        // a noexcept deleter).
        void expand_locked() {
            auto chunk = std::make_unique<Block[]>(CHUNK_SIZE);
            chunks.reserve(chunks.size() + 1);
            free_blocks.reserve(pool_size + CHUNK_SIZE);
            // Everything below is noexcept: capacities are reserved.
            chunks.push_back(std::move(chunk));
            Block* base = chunks.back().get();
            for (std::size_t i = 0; i < CHUNK_SIZE; ++i) {
                free_blocks.push_back(&base[i]);
            }
            pool_size += CHUNK_SIZE;
        }
    };
    std::shared_ptr<State> state_ = std::make_shared<State>();

public:
    CacheFriendlyMemoryPool() {
        std::lock_guard<std::mutex> lock(state_->mtx);
        state_->expand_locked();
    }

    template<typename... Args>
    std::unique_ptr<T, std::function<void(T*)>> acquire(Args&&... args) {
        Block* block = nullptr;
        {
            std::lock_guard<std::mutex> lock(state_->mtx);
            if (state_->free_blocks.empty()) state_->expand_locked();
            block = state_->free_blocks.back();
            state_->free_blocks.pop_back();
            ++state_->allocated;
        }
        try {
            new (block->ptr()) T(std::forward<Args>(args)...);
        } catch (...) {
            std::lock_guard<std::mutex> lock(state_->mtx);
            --state_->allocated;
            state_->free_blocks.push_back(block);
            throw;
        }
        auto state = state_;  // deleter keeps State alive
        try {
            return std::unique_ptr<T, std::function<void(T*)>>(
                block->ptr(), [state, block](T* ptr) {
                    ptr->~T();
                    std::lock_guard<std::mutex> lock(state->mtx);
                    --state->allocated;
                    state->free_blocks.push_back(block);
                });
        } catch (...) {
            // std::function deleter construction can throw bad_alloc
            // after the block was popped and T constructed (found by
            // fault injection): destroy T and return the block to
            // circulation instead of leaking both.
            block->ptr()->~T();
            std::lock_guard<std::mutex> lock(state_->mtx);
            --state_->allocated;
            state_->free_blocks.push_back(block);
            throw;
        }
    }

    struct PoolStats {
        std::size_t pool_size;
        std::size_t allocated_count;
        std::size_t free_count;
        double utilization;  // percent
    };

    PoolStats get_stats() const {
        std::lock_guard<std::mutex> lock(state_->mtx);
        const std::size_t pool = state_->pool_size;
        const std::size_t allocated = state_->allocated;
        const std::size_t free_count =
            pool >= allocated ? pool - allocated : 0;
        const double util =
            pool > 0 ? static_cast<double>(allocated) / pool * 100.0 : 0.0;
        return {pool, allocated, free_count, util};
    }
};

// Small-string-optimized string buffer.
//
// 2026-12 fixes:
//   * ensure_capacity() had a hole: growing within the SSO range
//     (required > capacity_ but new_capacity <= 23) took neither
//     branch and append() then memcpy'd past small_buffer_.
//   * append_format() silently truncated at 1024 bytes; now sizes
//     with a vsnprintf probe and formats exactly.
//   * Move assignment was implicitly deleted; moved-from objects now
//     stay valid empty strings.  resize() zero-fills the new region.
class StringBuffer {
private:
    static constexpr std::size_t DEFAULT_CAPACITY = 4096;
    static constexpr std::size_t MAX_SMALL_STRING = 23;

    char* data_ = nullptr;
    std::size_t capacity_ = 0;  // usable bytes incl. NUL terminator
    std::size_t size_ = 0;
    alignas(CACHE_LINE_SIZE) char small_buffer_[MAX_SMALL_STRING + 1]{};
    bool use_small_buffer_ = true;

public:
    explicit StringBuffer(std::size_t initial_capacity = DEFAULT_CAPACITY)
        : use_small_buffer_(initial_capacity <= MAX_SMALL_STRING) {
        if (use_small_buffer_) {
            data_ = small_buffer_;
            capacity_ = MAX_SMALL_STRING + 1;
        } else {
            data_ = static_cast<char*>(
                AlignedAllocator<>::allocate(initial_capacity));
            capacity_ = initial_capacity;
        }
        data_[0] = '\0';
    }

    ~StringBuffer() {
        if (!use_small_buffer_) AlignedAllocator<>::deallocate(data_);
    }

    StringBuffer(const StringBuffer&) = delete;
    StringBuffer& operator=(const StringBuffer&) = delete;

    StringBuffer(StringBuffer&& other) noexcept
        : capacity_(other.capacity_),
          size_(other.size_),
          use_small_buffer_(other.use_small_buffer_) {
        if (use_small_buffer_) {
            std::memcpy(small_buffer_, other.small_buffer_, size_ + 1);
            data_ = small_buffer_;
        } else {
            data_ = other.data_;
        }
        other.reset_to_empty();
    }

    StringBuffer& operator=(StringBuffer&& other) noexcept {
        if (this != &other) {
            if (!use_small_buffer_) AlignedAllocator<>::deallocate(data_);
            capacity_ = other.capacity_;
            size_ = other.size_;
            use_small_buffer_ = other.use_small_buffer_;
            if (use_small_buffer_) {
                std::memcpy(small_buffer_, other.small_buffer_, size_ + 1);
                data_ = small_buffer_;
            } else {
                data_ = other.data_;
            }
            other.reset_to_empty();
        }
        return *this;
    }

    void append(const char* str, std::size_t len) {
        if (len > std::numeric_limits<std::size_t>::max() - size_ - 1) {
            throw std::length_error("StringBuffer append overflow");
        }
        ensure_capacity(size_ + len + 1);
        std::memcpy(data_ + size_, str, len);
        size_ += len;
        data_[size_] = '\0';
    }

    void append(const std::string& str) { append(str.c_str(), str.length()); }

    void append(char c) {
        if (size_ > std::numeric_limits<std::size_t>::max() - 2) {
            throw std::length_error("StringBuffer append overflow");
        }
        ensure_capacity(size_ + 2);
        data_[size_++] = c;
        data_[size_] = '\0';
    }

    template<typename... Args>
    void append_format(const char* format, Args&&... args) {
        const int needed =
            std::snprintf(nullptr, 0, format, std::forward<Args>(args)...);
        if (needed < 0) return;
        if (static_cast<std::size_t>(needed) >
            std::numeric_limits<std::size_t>::max() - size_ - 1) {
            throw std::length_error("StringBuffer append_format overflow");
        }
        ensure_capacity(size_ + static_cast<std::size_t>(needed) + 1);
        std::snprintf(data_ + size_,
                      capacity_ - size_, format,
                      std::forward<Args>(args)...);
        size_ += static_cast<std::size_t>(needed);
    }

    void clear() noexcept {
        size_ = 0;
        data_[0] = '\0';
    }

    void resize(std::size_t new_size) {
        // Overflow guard (2026-12 fix2): resize(SIZE_MAX) used to
        // wrap new_size+1 to 0, skip growth, and memset ~SIZE_MAX
        // bytes -- a segfault, not an exception.  All three size
        // entry points (resize / append(char) / append_format)
        // now throw length_error and leave the buffer unchanged.
        if (new_size == std::numeric_limits<std::size_t>::max()) {
            throw std::length_error("StringBuffer resize overflow");
        }
        ensure_capacity(new_size + 1);
        if (new_size > size_) {
            std::memset(data_ + size_, 0, new_size - size_);
        }
        size_ = new_size;
        data_[size_] = '\0';
    }

    const char* c_str() const noexcept { return data_; }
    const char* data() const noexcept { return data_; }
    std::size_t size() const noexcept { return size_; }
    std::size_t capacity() const noexcept { return capacity_; }
    bool empty() const noexcept { return size_ == 0; }
    std::string to_string() const { return std::string(data_, size_); }

private:
    void reset_to_empty() noexcept {
        use_small_buffer_ = true;
        data_ = small_buffer_;
        capacity_ = MAX_SMALL_STRING + 1;
        size_ = 0;
        small_buffer_[0] = '\0';
    }

    void ensure_capacity(std::size_t required) {
        if (required <= capacity_) return;
        std::size_t new_capacity = capacity_ ? capacity_ : 1;
        while (new_capacity < required) {
            if (new_capacity >
                std::numeric_limits<std::size_t>::max() / 2) {
                throw std::length_error("StringBuffer capacity overflow");
            }
            new_capacity *= 2;
        }
        char* new_data = static_cast<char*>(
            AlignedAllocator<>::allocate(new_capacity));
        std::memcpy(new_data, data_, size_ + 1);
        if (!use_small_buffer_) AlignedAllocator<>::deallocate(data_);
        data_ = new_data;
        use_small_buffer_ = false;
        capacity_ = new_capacity;
    }
};

} // namespace flowcoro
