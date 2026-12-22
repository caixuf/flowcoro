#pragma once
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
        : handle_(h), valid_(h && !h.done()) {}

    // 从void句柄构造（特化版本）
    explicit safe_coroutine_handle(std::coroutine_handle<> h)
        : handle_(h), valid_(h && !h.done()) {}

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

    // 检查协程是否完成
    bool done() const noexcept {
        return !valid() || handle_.done();
    }

    // 恢复协程执行
    void resume();  // 实现在safe_handle_impl.h中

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

    // Mark invalid WITHOUT destroying: ownership is abandoned, the
    // frame leaks unless the caller destroys it via release().
    // Prefer reset() (destroy) or release() (hand over).
    void invalidate() noexcept {
        valid_.store(false, std::memory_order_release);
    }

    // 获取原始地址
    void* address() const noexcept {
        return handle_ ? handle_.address() : nullptr;
    }
};

} // namespace flowcoro

// 包含实现
#include "safe_handle_impl.h"
