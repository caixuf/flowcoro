#pragma once

// ============================================================================
// FlowCoro - rt x CUDA 接线 (deterministic executor <-> GPU completion)
//
// 背景: flowcoro::rt 的契约是「所有 resume/destroy 只发生在 executor 线程,
// 跨线程事件只能 post_ready 递回来」; flowcoro::cuda 的 await_stream 则把
// 完成回调派发到普通线程池 (schedule_coroutine_enhanced)。两者此前没接线:
// 在 RtTask 里 co_await cuda::await_stream 会让帧在线程池线程被 resume,
// 直接违反 rt 契约。本头文件补上这条线, 纯加法, 不改现有 API 语义:
//
//   co_await flowcoro::rt_cuda::await_stream(stream);        // RtTask 内
//   co_await flowcoro::rt_cuda::await_event(event, stream);  // RtTask 内
//
// 机制: cuLaunchHostFunc 把完成回调挂到 stream 尾部; 回调运行在 CUDA 驱动
// 通知线程上, 只做一件事 —— exec->post_ready(handle), 绝不 inline resume。
// 帧在下一次 run() tick 于 executor 线程恢复, 与 timer/yield 同一路径。
//
// 错误传播 (显式, 不假成功):
//   - cuLaunchHostFunc / cuStreamWaitEvent 失败: 不挂起, await_resume 抛
//     CudaError (带 CUresult 码), 帧仍在 executor 线程, 可被 task 捕获。
//   - stream/event query 返回真实错误 (非 NOT_READY): await_resume 抛。
//   - 编译时无 <cuda.h>: cuda_headers_available == false, awaiter 直接抛
//     CudaError(kNoCudaHeaders), 不走 cuda.h 的 host stub 假成功路径。
//
// 约束: 只能在 rt::RtTask 协程内 co_await (post_ready 的帧必须是 RtTask 帧,
// RtExecutor::run() 按 RtTask promise 解读 handle)。executor 必须比所有
// 在途完成回调长命 —— 与 RtExecutor 既有「外部生产者先 join」前置条件一致:
// shutdown 前先同步 stream 或等全部 await 完成。
//
// 可注入完成源: await_stream(stream, launcher) 允许传入自定义 launcher
// (签名见 LaunchFn), 用于无 GPU 时真测接线逻辑, 或接入其它完成通知机制。
// launcher 必须保证: 返回 0 时回调恰好被调用一次 (任意线程); 返回非 0 时
// 回调永不被调用。违反此契约 = 重复 post_ready / 帧泄漏, 与 RtExecutor
// post_ready 的既有契约同级。
// ============================================================================

#include <coroutine>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <utility>

#include "flowcoro/cuda.h"
#include "flowcoro/rt_executor.h"

namespace flowcoro::rt_cuda {

#if __has_include(<cuda.h>)
inline constexpr bool cuda_headers_available = true;
#else
inline constexpr bool cuda_headers_available = false;
#endif

/// 无 CUDA 头文件时的哨兵错误码 (不与真实 CUresult 冲突: 真实码非负)。
inline constexpr int kNoCudaHeaders = -1;
/// CUDA_ERROR_NOT_READY 的数值; stub 头里没有这个枚举, 故写死并注明。
inline constexpr int kCudaNotReady = 600;

/// CUDA 错误显式传播载体。code() 为 CUresult 数值, 或 kNoCudaHeaders。
class CudaError : public std::runtime_error {
public:
    explicit CudaError(int code, const char* what)
        : std::runtime_error(std::string("flowcoro::rt_cuda: ") + what +
                             " (code " + std::to_string(code) + ")"),
          code_(code) {}
    int code() const noexcept { return code_; }

private:
    int code_;
};

/// 完成源 launcher: 把 cb(user) 安排到 stream 工作完成后调用。
/// 返回 0 = 已安排 (回调恰好一次); 非 0 = 失败 (回调永不调用)。
using LaunchFn = std::function<int(void (*cb)(void*), void* user)>;

namespace detail {

struct Completion {
    rt::RtExecutor* exec;
    std::coroutine_handle<> handle;
};

// CUDA 驱动通知线程 / 注入完成源线程上运行。只 post_ready, 不 resume,
// 不调用任何 CUDA API (cuLaunchHostFunc 回调的既有约束)。
inline void completion_cb(void* user) noexcept {
    auto* c = static_cast<Completion*>(user);
    c->exec->post_ready(c->handle);
    delete c;
}

inline int launch_host_func(CUstream stream, void (*cb)(void*), void* user) {
    if constexpr (!cuda_headers_available) {
        (void)stream; (void)cb; (void)user;
        return kNoCudaHeaders;
    } else {
        return static_cast<int>(cuLaunchHostFunc(stream, cb, user));
    }
}

} // namespace detail

// ---------------------------------------------------------------------------
// await_stream: 等 stream 中此前提交的工作完成, 在 executor 线程恢复。
// ---------------------------------------------------------------------------
class stream_awaiter {
public:
    explicit stream_awaiter(CUstream stream, LaunchFn launcher = {})
        : stream_(stream), launcher_(std::move(launcher)) {}

    bool await_ready() noexcept {
        if (launcher_) return false;  // 注入完成源: 必须真挂起走回调路径
        if constexpr (!cuda_headers_available) {
            error_ = kNoCudaHeaders;
            return true;  // 不挂起, await_resume 抛 —— 显式失败, 不假成功
        } else {
            const int q = static_cast<int>(cuStreamQuery(stream_));
            if (q == CUDA_SUCCESS) return true;   // 已完成: 同步继续 (仍在 rt 线程)
            if (q == kCudaNotReady) return false; // 在途: 挂起等回调
            error_ = q;
            return true;  // 真实错误: 不挂起, await_resume 抛
        }
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> h) {
        rt::RtExecutor* exec = h.promise().rt_executor();
        auto* c = new detail::Completion{exec, h};
        const int err = launcher_
            ? launcher_(&detail::completion_cb, c)
            : detail::launch_host_func(stream_, &detail::completion_cb, c);
        if (err != 0) {
            delete c;
            error_ = err;
            return false;  // 不挂起; 帧留在 executor 线程, await_resume 抛
        }
        return true;  // 挂起; 回调 post_ready 后由 run() 在 executor 线程恢复
    }

    void await_resume() {
        if (error_ != 0) throw CudaError(error_, "await_stream failed");
        if (!launcher_ && cuda_headers_available) {
            // host func 已触发 = 此前工作已完成; 若 query 仍报真实错误
            // (如异步执行错误), 在此显式抛出。NOT_READY 只可能来自回调之后
            // 新提交的工作, 不算本次等待的错误。
            const int q = static_cast<int>(cuStreamQuery(stream_));
            if (q != CUDA_SUCCESS && q != kCudaNotReady)
                throw CudaError(q, "stream error after completion");
        }
    }

private:
    CUstream stream_;
    LaunchFn launcher_;
    int error_ = 0;
};

inline stream_awaiter await_stream(CUstream stream) {
    return stream_awaiter(stream);
}
inline stream_awaiter await_stream(const cuda::CudaStream& stream) {
    return stream_awaiter(stream.get());
}
/// 注入完成源版本 (测试 / 自定义通知机制)。
inline stream_awaiter await_stream(CUstream stream, LaunchFn launcher) {
    return stream_awaiter(stream, std::move(launcher));
}

// ---------------------------------------------------------------------------
// await_event: 等 event 完成, 在 executor 线程恢复。
// event 本身没有完成回调, 故先 cuStreamWaitEvent(stream, event) 把等待
// 排进 stream, 再在 stream 尾部挂 host func。stream 应为调用方自己的
// 辅助 stream (不要用 legacy default stream, 会引入全局同步语义)。
// event 必须已 record; 未 record 的 event 视为已完成 (CUDA 语义)。
// ---------------------------------------------------------------------------
class event_awaiter {
public:
    event_awaiter(CUevent event, CUstream stream, LaunchFn launcher = {})
        : event_(event), stream_(stream), launcher_(std::move(launcher)) {}

    bool await_ready() noexcept {
        if (launcher_) return false;
        if constexpr (!cuda_headers_available) {
            error_ = kNoCudaHeaders;
            return true;
        } else {
            const int q = static_cast<int>(cuEventQuery(event_));
            if (q == CUDA_SUCCESS) return true;
            if (q == kCudaNotReady) return false;
            error_ = q;
            return true;
        }
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> h) {
        if (!launcher_) {
            if constexpr (!cuda_headers_available) {
                error_ = kNoCudaHeaders;
                return false;
            } else {
                const int w = static_cast<int>(
                    cuStreamWaitEvent(stream_, event_, 0));
                if (w != CUDA_SUCCESS) {
                    error_ = w;
                    return false;
                }
            }
        }
        rt::RtExecutor* exec = h.promise().rt_executor();
        auto* c = new detail::Completion{exec, h};
        const int err = launcher_
            ? launcher_(&detail::completion_cb, c)
            : detail::launch_host_func(stream_, &detail::completion_cb, c);
        if (err != 0) {
            delete c;
            error_ = err;
            return false;
        }
        return true;
    }

    void await_resume() {
        if (error_ != 0) throw CudaError(error_, "await_event failed");
        if (!launcher_ && cuda_headers_available) {
            const int q = static_cast<int>(cuEventQuery(event_));
            if (q != CUDA_SUCCESS && q != kCudaNotReady)
                throw CudaError(q, "event error after completion");
        }
    }

private:
    CUevent event_;
    CUstream stream_;
    LaunchFn launcher_;
    int error_ = 0;
};

inline event_awaiter await_event(CUevent event, CUstream stream) {
    return event_awaiter(event, stream);
}
inline event_awaiter await_event(const cuda::CudaEvent& event,
                                 const cuda::CudaStream& stream) {
    return event_awaiter(event.get(), stream.get());
}
/// 注入完成源版本 (测试 / 自定义通知机制)。
inline event_awaiter await_event(CUevent event, CUstream stream,
                                 LaunchFn launcher) {
    return event_awaiter(event, stream, std::move(launcher));
}

} // namespace flowcoro::rt_cuda
