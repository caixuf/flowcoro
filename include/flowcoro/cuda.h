#pragma once

// ============================================================================
// FlowCoro - 原生 C++20 异步 CUDA 异构协程运行时 (Heterogeneous Coroutine Runtime)
// 
// 架构定位:
//   1. 基于工业级 CUDA Driver API (<cuda.h>)，自包含、无 CRT 冗余依赖；
//   2. 零阻塞 Stream 等待: co_await flowcoro::cuda::await_stream(stream);
//      利用 cuLaunchHostFunc 挂起当前 CPU 协程，GPU 执行完毕后由 CUDA 回调线程唤醒；
//   3. 零阻塞 Event 等待: co_await flowcoro::cuda::await_event(event);
//   4. 资源 RAII 管理: CudaStream 与 CudaEvent 句柄安全释放。
// ============================================================================

#include <coroutine>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

#if __has_include(<cuda.h>)
#include <cuda.h>
#define FLOWCORO_HAS_CUDA 1
#else
#define FLOWCORO_HAS_CUDA 0
// 无 CUDA 头文件时不再静默假成功: 所有 stub 返回 CUDA_ERROR_NOT_INITIALIZED(3),
// 调用方经 FLOWCORO_CUDA_CHECK / awaiter 错误传播显式失败。
#define FLOWCORO_CUDA_STUB_ERROR 3
typedef struct CUstream_st* CUstream;
typedef struct CUevent_st* CUevent;
typedef struct CUctx_st* CUcontext;
typedef int CUdevice;
typedef unsigned long long CUdeviceptr;
typedef int CUresult;
#define CUDA_SUCCESS 0
#define CU_STREAM_NON_BLOCKING 1
#define CU_EVENT_DISABLE_TIMING 2
#define CUDA_CB
inline CUresult cuInit(unsigned int) { return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuDeviceGetCount(int* count) { *count = 0; return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuDeviceGet(CUdevice* dev, int) { *dev = 0; return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuDevicePrimaryCtxRetain(CUcontext* ctx, CUdevice) { *ctx = nullptr; return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuCtxSetCurrent(CUcontext) { return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuStreamCreate(CUstream* s, unsigned int) { *s = nullptr; return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuStreamDestroy(CUstream) { return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuStreamQuery(CUstream) { return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuStreamSynchronize(CUstream) { return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuLaunchHostFunc(CUstream, void (*)(void*), void*) { return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuStreamWaitEvent(CUstream, CUevent, unsigned int) { return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuEventCreate(CUevent* e, unsigned int) { *e = nullptr; return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuEventDestroy(CUevent) { return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuEventRecord(CUevent, CUstream) { return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuEventQuery(CUevent) { return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuEventSynchronize(CUevent) { return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuMemAlloc(CUdeviceptr* dptr, size_t bytes) { *dptr = 0; return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuMemFree(CUdeviceptr dptr) { (void)dptr; return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuMemAllocHost(void** pp, size_t bytes) { *pp = nullptr; return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuMemFreeHost(void* p) { (void)p; return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuMemcpyHtoDAsync(CUdeviceptr dst, const void* src, size_t bytes, CUstream) { (void)dst; (void)src; (void)bytes; return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuMemcpyDtoHAsync(void* dst, CUdeviceptr src, size_t bytes, CUstream) { (void)dst; (void)src; (void)bytes; return FLOWCORO_CUDA_STUB_ERROR; }
typedef struct CUmod_st* CUmodule;
typedef struct CUfunc_st* CUfunction;
inline CUresult cuModuleLoadData(CUmodule* mod, const void*) { *mod = nullptr; return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuModuleUnload(CUmodule) { return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuModuleGetFunction(CUfunction* func, CUmodule, const char*) { *func = nullptr; return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuLaunchKernel(CUfunction, unsigned int, unsigned int, unsigned int, unsigned int, unsigned int, unsigned int, unsigned int, CUstream, void**, void**) { return FLOWCORO_CUDA_STUB_ERROR; }
#endif

#include "flowcoro/scheduler_api.h"

namespace flowcoro::cuda {

#define FLOWCORO_CUDA_CHECK(call) do { \
    CUresult _err = (call); \
    if (_err != CUDA_SUCCESS) { \
        throw std::runtime_error("FlowCoro CUDA error code " + std::to_string(_err) + \
                                 " at " + std::string(__FILE__) + ":" + std::to_string(__LINE__)); \
    } \
} while(0)

inline void ensure_cuda_initialized() {
    static bool driver_inited = []() {
        if (cuInit(0) != CUDA_SUCCESS) return false;
        return true;
    }();
    if (driver_inited) {
        thread_local bool thread_bound = []() {
            int count = 0;
            if (cuDeviceGetCount(&count) == CUDA_SUCCESS && count > 0) {
                CUdevice dev = 0;
                if (cuDeviceGet(&dev, 0) == CUDA_SUCCESS) {
                    CUcontext ctx = nullptr;
                    if (cuDevicePrimaryCtxRetain(&ctx, dev) == CUDA_SUCCESS && ctx) {
                        cuCtxSetCurrent(ctx);
                    }
                }
            }
            return true;
        }();
        (void)thread_bound;
    }
}

class CudaEvent;

/**
 * @brief RAII 封装的 CUDA Stream，支持非阻塞并发执行与异步协程挂起
 */
class CudaStream {
public:
    CudaStream() {
        ensure_cuda_initialized();
        FLOWCORO_CUDA_CHECK(cuStreamCreate(&stream_, CU_STREAM_NON_BLOCKING));
    }

    explicit CudaStream(CUstream stream, bool own = false)
        : stream_(stream), own_(own) {}

    ~CudaStream() {
        if (own_ && stream_) {
            cuStreamDestroy(stream_);
            stream_ = nullptr;
        }
    }

    CudaStream(const CudaStream&) = delete;
    CudaStream& operator=(const CudaStream&) = delete;

    CudaStream(CudaStream&& other) noexcept
        : stream_(other.stream_), own_(other.own_) {
        other.stream_ = nullptr;
        other.own_ = false;
    }

    CudaStream& operator=(CudaStream&& other) noexcept {
        if (this != &other) {
            if (own_ && stream_) cuStreamDestroy(stream_);
            stream_ = other.stream_;
            own_ = other.own_;
            other.stream_ = nullptr;
            other.own_ = false;
        }
        return *this;
    }

    CUstream get() const noexcept { return stream_; }
    operator CUstream() const noexcept { return stream_; }

    bool is_done() const noexcept {
        return cuStreamQuery(stream_) == CUDA_SUCCESS;
    }

    void synchronize() {
        FLOWCORO_CUDA_CHECK(cuStreamSynchronize(stream_));
    }

private:
    CUstream stream_{nullptr};
    bool own_{true};
};

/**
 * @brief RAII 封装的 CUDA Event，用于精细粒度同步
 */
class CudaEvent {
public:
    CudaEvent(bool enable_timing = false) {
        ensure_cuda_initialized();
        unsigned int flags = enable_timing ? 0 : CU_EVENT_DISABLE_TIMING;
        FLOWCORO_CUDA_CHECK(cuEventCreate(&event_, flags));
    }

    ~CudaEvent() {
        if (event_) {
            cuEventDestroy(event_);
            event_ = nullptr;
        }
    }

    CudaEvent(const CudaEvent&) = delete;
    CudaEvent& operator=(const CudaEvent&) = delete;

    CudaEvent(CudaEvent&& other) noexcept : event_(other.event_) {
        other.event_ = nullptr;
    }

    CudaEvent& operator=(CudaEvent&& other) noexcept {
        if (this != &other) {
            if (event_) cuEventDestroy(event_);
            event_ = other.event_;
            other.event_ = nullptr;
        }
        return *this;
    }

    CUevent get() const noexcept { return event_; }
    operator CUevent() const noexcept { return event_; }

    void record(CUstream stream) {
        FLOWCORO_CUDA_CHECK(cuEventRecord(event_, stream));
    }

    bool is_done() const noexcept {
        return cuEventQuery(event_) == CUDA_SUCCESS;
    }

    void synchronize() {
        FLOWCORO_CUDA_CHECK(cuEventSynchronize(event_));
    }

private:
    CUevent event_{nullptr};
};

/**
 * @brief CUDA Stream 原生协程 Awaiter
 * 在协程中直接: co_await flowcoro::cuda::await_stream(stream);
 */
class CudaStreamAwaiter {
public:
    explicit CudaStreamAwaiter(CUstream stream) : stream_(stream) {}

    bool await_ready() const noexcept {
        if (!stream_) return true;
        // 如果 GPU stream 已经执行完毕，直接不挂起当前协程
        return cuStreamQuery(stream_) == CUDA_SUCCESS;
    }

    bool await_suspend(std::coroutine_handle<> h) noexcept {
        if (!stream_) {
            error_ = FLOWCORO_HAS_CUDA ? 0 : 3;  // 无 CUDA 头: 显式失败, 不假成功
            return false;
        }
        // 向 stream 中发射宿主回调函数，当 GPU 执行到此处时由 CUDA 回调线程唤醒协程
        CUresult err = cuLaunchHostFunc(stream_, &CudaStreamAwaiter::resume_coroutine, h.address());
        if (err != CUDA_SUCCESS) {
            // launch 失败: 不挂起, 错误在 await_resume 显式抛出 (不再静默 resume)
            error_ = err;
            return false;
        }
        return true;
    }

    void await_resume() const {
        if (error_ != CUDA_SUCCESS) {
            throw std::runtime_error("FlowCoro CUDA await_stream failed, code " +
                                     std::to_string(error_));
        }
        ensure_cuda_initialized();
    }

private:
    static void CUDA_CB resume_coroutine(void* userData) {
        if (userData) {
            auto handle = std::coroutine_handle<>::from_address(userData);
            // 将唤醒事件派发至 flowcoro 工作线程池，脱离 CUDA 驱动通知线程
            schedule_coroutine_enhanced(handle);
        }
    }

    CUstream stream_;
    CUresult error_{CUDA_SUCCESS};
};

inline CudaStreamAwaiter await_stream(CUstream stream) {
    return CudaStreamAwaiter(stream);
}

inline CudaStreamAwaiter await_stream(const CudaStream& stream) {
    return CudaStreamAwaiter(stream.get());
}

inline CudaStreamAwaiter operator co_await(const CudaStream& stream) {
    return CudaStreamAwaiter(stream.get());
}

/**
 * @brief RAII 封装的 CUDA 显存缓冲区 (Device Buffer)
 */
template <typename T>
class DeviceBuffer {
public:
    DeviceBuffer() = default;

    explicit DeviceBuffer(size_t count) : count_(count) {
        if (count_ > 0) {
            ensure_cuda_initialized();
            FLOWCORO_CUDA_CHECK(cuMemAlloc(&dptr_, count_ * sizeof(T)));
        }
    }

    ~DeviceBuffer() {
        if (dptr_) {
            cuMemFree(dptr_);
            dptr_ = 0;
        }
    }

    DeviceBuffer(const DeviceBuffer&) = delete;
    DeviceBuffer& operator=(const DeviceBuffer&) = delete;

    DeviceBuffer(DeviceBuffer&& other) noexcept : dptr_(other.dptr_), count_(other.count_) {
        other.dptr_ = 0;
        other.count_ = 0;
    }

    DeviceBuffer& operator=(DeviceBuffer&& other) noexcept {
        if (this != &other) {
            if (dptr_) cuMemFree(dptr_);
            dptr_ = other.dptr_;
            count_ = other.count_;
            other.dptr_ = 0;
            other.count_ = 0;
        }
        return *this;
    }

    CUdeviceptr get() const noexcept { return dptr_; }
    operator CUdeviceptr() const noexcept { return dptr_; }
    size_t size() const noexcept { return count_; }
    size_t bytes() const noexcept { return count_ * sizeof(T); }

private:
    CUdeviceptr dptr_{0};
    size_t count_{0};
};

/**
 * @brief RAII 封装的 CUDA 锁页内存 (Pinned Host Buffer)，支持 CPU 协程直接读写与 GPU 零拷贝 DMA
 */
template <typename T>
class PinnedHostBuffer {
public:
    PinnedHostBuffer() = default;

    explicit PinnedHostBuffer(size_t count) : count_(count) {
        if (count_ > 0) {
            ensure_cuda_initialized();
            void* ptr = nullptr;
            FLOWCORO_CUDA_CHECK(cuMemAllocHost(&ptr, count_ * sizeof(T)));
            data_ = static_cast<T*>(ptr);
        }
    }

    ~PinnedHostBuffer() {
        if (data_) {
            cuMemFreeHost(data_);
            data_ = nullptr;
        }
    }

    PinnedHostBuffer(const PinnedHostBuffer&) = delete;
    PinnedHostBuffer& operator=(const PinnedHostBuffer&) = delete;

    PinnedHostBuffer(PinnedHostBuffer&& other) noexcept : data_(other.data_), count_(other.count_) {
        other.data_ = nullptr;
        other.count_ = 0;
    }

    PinnedHostBuffer& operator=(PinnedHostBuffer&& other) noexcept {
        if (this != &other) {
            if (data_) cuMemFreeHost(data_);
            data_ = other.data_;
            count_ = other.count_;
            other.data_ = nullptr;
            other.count_ = 0;
        }
        return *this;
    }

    T* data() noexcept { return data_; }
    const T* data() const noexcept { return data_; }
    T& operator[](size_t idx) { return data_[idx]; }
    const T& operator[](size_t idx) const { return data_[idx]; }
    size_t size() const noexcept { return count_; }
    size_t bytes() const noexcept { return count_ * sizeof(T); }

private:
    T* data_{nullptr};
    size_t count_{0};
};

/**
 * @brief 异步 Host-to-Device 锁页内存 DMA 拷贝，返回 Awaiter 支持 co_await 零阻塞挂起
 */
template <typename T>
inline CudaStreamAwaiter async_copy_h2d(CUstream stream, CUdeviceptr dst_device, const T* src_host, size_t count) {
    FLOWCORO_CUDA_CHECK(cuMemcpyHtoDAsync(dst_device, src_host, count * sizeof(T), stream));
    return CudaStreamAwaiter(stream);
}

/**
 * @brief 异步 Device-to-Host 锁页内存 DMA 拷贝，返回 Awaiter 支持 co_await 零阻塞挂起
 */
template <typename T>
inline CudaStreamAwaiter async_copy_d2h(CUstream stream, T* dst_host, CUdeviceptr src_device, size_t count) {
    FLOWCORO_CUDA_CHECK(cuMemcpyDtoHAsync(dst_host, src_device, count * sizeof(T), stream));
    return CudaStreamAwaiter(stream);
}

} // namespace flowcoro::cuda
