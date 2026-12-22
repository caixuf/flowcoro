#pragma once

// Supported opt-in surface (2026-12 fix2 disposition): stable API,
// but NOT pulled in by core.h -- include
// "flowcoro/task_allocator.h" explicitly.

#include <cstddef>
#include <cstring>
#include <limits>
#include <new>
#include <type_traits>

namespace flowcoro {

// Cache-line-aligned allocator (coroutine promise frames etc.).
//
// 2026-12 rework: the old version multiplied n * sizeof(T) unchecked
// (overflow -> undersized allocation -> heap smash) and always used
// 64-byte alignment even for over-aligned T.  Now overflow throws
// bad_array_new_length and alignment is max(64, alignof(T)).
template<typename T>
class CacheAlignedAllocator {
public:
    using value_type = T;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    // Not always equal: equality carries the alignment category
    // (2026-12 fix2, same rule as PoolAllocator).  A 64-aligned
    // allocator and a 128-aligned allocator must not claim to be
    // interchangeable, or a container may deallocate through the
    // wrong alignment.
    using is_always_equal = std::false_type;

    // Fixed 64 instead of hardware_destructive_interference_size to
    // avoid ABI differences across translation units.
    static constexpr std::size_t alignment =
        alignof(T) > 64 ? alignof(T) : 64;

    CacheAlignedAllocator() noexcept = default;

    template<typename U>
    CacheAlignedAllocator(const CacheAlignedAllocator<U>&) noexcept {}

    T* allocate(std::size_t n) {
        if (n > std::numeric_limits<std::size_t>::max() / sizeof(T)) {
            throw std::bad_array_new_length();
        }
        const std::size_t bytes = n * sizeof(T);
        if (bytes > std::numeric_limits<std::size_t>::max() - alignment) {
            throw std::bad_array_new_length();
        }
        // Header layout: [raw base | alignment | ... | user bytes],
        // user pointer at raw + alignment (alignment >= 64, so the
        // two header slots fit and the pointer stays aligned).
        void* raw = ::operator new(bytes + alignment,
                                   std::align_val_t{alignment});
        char* ptr = static_cast<char*>(raw) + alignment;
        std::memcpy(ptr - 2 * sizeof(void*), &raw, sizeof(raw));
        std::memcpy(ptr - sizeof(void*), &alignment, sizeof(alignment));
        return static_cast<T*>(static_cast<void*>(ptr));
    }

    void deallocate(T* ptr, std::size_t) noexcept {
        // Alignment is recovered from the allocation header (see
        // allocate), so even a cross-category deallocate frees with
        // the matching alignment instead of bad-freeing.
        if (!ptr) return;
        void* raw = nullptr;
        std::size_t stored_alignment = 0;
        std::memcpy(&raw, static_cast<char*>(static_cast<void*>(ptr)) -
                              2 * sizeof(void*),
                    sizeof(raw));
        std::memcpy(&stored_alignment,
                    static_cast<char*>(static_cast<void*>(ptr)) -
                        sizeof(void*),
                    sizeof(stored_alignment));
        ::operator delete(raw, std::align_val_t{stored_alignment});
    }

    template<typename U>
    bool operator==(const CacheAlignedAllocator<U>&) const noexcept {
        return alignment == CacheAlignedAllocator<U>::alignment;
    }
    template<typename U>
    bool operator!=(const CacheAlignedAllocator<U>& other) const noexcept {
        return !(*this == other);
    }
};

} // namespace flowcoro
