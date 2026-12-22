#pragma once

// EXPERIMENTAL / idle surface (2026-12 review): no in-repo consumer
// outside tests/test_memory_module.cpp.  Kept compiling and tested,
// but NOT part of the stable API; may change or be removed without
// a deprecation cycle.

#include <cstddef>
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
    using is_always_equal = std::true_type;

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
        void* ptr = ::operator new(bytes ? bytes : alignment,
                                   std::align_val_t{alignment});
        return static_cast<T*>(ptr);
    }

    void deallocate(T* ptr, std::size_t) noexcept {
        ::operator delete(ptr, std::align_val_t{alignment});
    }

    template<typename U>
    bool operator==(const CacheAlignedAllocator<U>&) const noexcept {
        return true;
    }
    template<typename U>
    bool operator!=(const CacheAlignedAllocator<U>&) const noexcept {
        return false;
    }
};

} // namespace flowcoro
