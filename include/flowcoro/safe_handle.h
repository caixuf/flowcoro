#pragma once

// EXPERIMENTAL / idle surface (2026-12 review): no in-repo consumer
// outside tests/test_memory_module.cpp (core.h includes this header
// but nothing uses the class).  Kept compiling and tested, but NOT
// part of the stable API; may change or be removed without a
// deprecation cycle.
#include <coroutine>
#include <atomic>
#include <stdexcept>
#include <utility>
#include "logger.h"

namespace flowcoro {

// 前向声明
class CoroutineManager;

// Owning coroutine-handle wrapper: destroys the coroutine frame on
// destruction/reset unless release()d.
//
// Ownership vs completion are separate facts (2026-12 review fix):
// valid() means "owns a frame", done() means "frame reached final
// suspend".  The old constructor set valid_ = h && !h.done(), so
// wrapping an already-completed coroutine silently abandoned the
// frame and leaked it.  A done frame is still owned and is destroyed
// by reset()/destruction like any other.
//
// Threading contract (2026-12, was implicit and misleading): the
// atomic valid_ flag does NOT make this class thread-safe — handle_
// itself is a plain member, so concurrent resume()/destroy() from
// two threads still races.  Confine each handle to one thread (or
// external synchronization), like std::unique_ptr.
class safe_coroutine_handle {
private:
    std::coroutine_handle<> handle_;
    std::atomic<bool> valid_{false};

public:
    safe_coroutine_handle() = default;

    // 从任意类型的协程句柄构造
    template<typename Promise>
    explicit safe_coroutine_handle(std::coroutine_handle<Promise> h)
        : handle_(h), valid_(static_cast<bool>(h)) {}

    // 从void句柄构造（特化版本）
    explicit safe_coroutine_handle(std::coroutine_handle<> h)
        : handle_(h), valid_(static_cast<bool>(h)) {}

    // 移动构造
    safe_coroutine_handle(safe_coroutine_handle&& other) noexcept
        : handle_(std::exchange(other.handle_, {}))
        , valid_(other.valid_.exchange(false)) {}

    safe_coroutine_handle& operator=(safe_coroutine_handle&& other) noexcept {
        if (this != &other) {
            reset();  // old code leaked the frame we already owned
            handle_ = std::exchange(other.handle_, {});
            valid_.store(other.valid_.exchange(false));
        }
        return *this;
    }

    // 禁止拷贝
    safe_coroutine_handle(const safe_coroutine_handle&) = delete;
    safe_coroutine_handle& operator=(const safe_coroutine_handle&) = delete;

    ~safe_coroutine_handle() { reset(); }

    // Destroy the owned frame now (if any) and become empty.
    void reset() noexcept {
        const bool was_valid =
            valid_.exchange(false, std::memory_order_acq_rel);
        auto h = std::exchange(handle_, {});
        if (was_valid && h) h.destroy();
    }

    // Give up ownership without destroying; caller now owns the frame.
    std::coroutine_handle<> release() noexcept {
        valid_.store(false, std::memory_order_release);
        return std::exchange(handle_, {});
    }

    // 检查句柄是否有效
    bool valid() const noexcept {
        return valid_.load(std::memory_order_acquire) && handle_;
    }

    // 检查协程是否完成 (empty handle counts as done)
    bool done() const noexcept {
        return !handle_ || handle_.done();
    }

    // Schedule resumption via CoroutineManager.  Returns false --
    // explicitly, not silently -- if there is no frame, the frame is
    // already done, or the manager rejected the schedule; the caller
    // still owns the frame either way.  实现在safe_handle_impl.h中
    bool resume();

    // 获取Promise（类型安全）
    template<typename Promise>
    Promise& promise() {
        if (!valid()) {
            // Explicit failure.  The old code returned a shared static
            // default promise — a fake-success that silently aliased
            // every invalid handle to the same object.
            LOG_ERROR("Invalid coroutine handle in promise()");
            throw std::logic_error(
                "safe_coroutine_handle::promise() on invalid handle");
        }
        return std::coroutine_handle<Promise>::from_address(handle_.address()).promise();
    }

    // Deprecated: the old invalidate() marked the handle invalid
    // WITHOUT destroying, abandoning (leaking) the frame.  It now
    // destroys the frame exactly like reset(); use reset() to
    // destroy or release() to hand ownership to the caller.
    [[deprecated("invalidate() leaked the frame; use reset() or release()")]]
    void invalidate() noexcept {
        reset();
    }

    // 获取原始地址
    void* address() const noexcept {
        return handle_ ? handle_.address() : nullptr;
    }
};

} // namespace flowcoro

// 包含实现
#include "safe_handle_impl.h"
