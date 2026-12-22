#pragma once

// ============================================================================
// FlowCoro - 原生 C++20 异步 CUDA 异构协程运行时 (Heterogeneous Coroutine Runtime)
//
// 架构定位:
//   1. 基于 CUDA Driver API (<cuda.h>)，自包含、无 CRT 冗余依赖；
//   2. 零阻塞 Stream 等待: co_await flowcoro::cuda::await_stream(stream);
//      利用 cuLaunchHostFunc 挂起当前 CPU 协程，GPU 执行完毕后由 CUDA 回调
//      线程把唤醒派发到 flowcoro 线程池（不在驱动回调线程上直接 resume）；
//   3. 零阻塞 Event 等待: co_await flowcoro::cuda::await_event(event[, stream]);
//   4. 资源 RAII 管理: CudaStream / CudaEvent / DeviceBuffer / PinnedHostBuffer，
//      以及可复用的 PinnedHostBufferPool。
//
// 语义与边界（重要）:
//   - 错误显式传播: 构造/拷贝/launch 失败抛 std::runtime_error（带 CUresult 码），
//     不再静默降级成空句柄。ensure_cuda_initialized() 例外：它返回 bool 并把
//     错误码留在 cuda_init_error()，供无 GPU 时优雅降级的调用方判断。
//   - 生命周期: await_stream(const CudaStream&) / await_event(const CudaEvent&)
//     会保活底层句柄直到等待完成，等待期间销毁 CudaStream/CudaEvent 对象
//     本身是安全的；裸 CUstream/CUevent 重载则要求调用方保证句柄在等待
//     完成前不被 destroy。
//   - 取消: 本模块不提供取消。协程被挂起后只能等 stream/event 完成；
//     上层若要放弃等待，必须等回调回来后再销毁协程帧，否则是 UAF。
//   - 空句柄契约（一套规则，不打架）: 裸 CUstream=nullptr 是 legacy
//     default stream，一条真队列——is_done/await/synchronize/record/
//     async_copy 全部按 legacy 队列语义真等，不假完成。moved-from 的
//     CudaStream/CudaEvent 对象则无效：is_done=false，synchronize/record/
//     co_await/async_copy 显式抛错。裸 CUevent=nullptr 同样无效，等待抛错
//     （没有 legacy event 这种东西）。
//   - 唤醒派发失败不挂死: 完成回调把 resume 派发到线程池失败（池已停等）
//     时，计数 cuda_schedule_failure_count() 并改用独立线程 resume，
//     线程创建也失败才在回调线程 inline resume——绝不静默永久挂起。
//   - Pinned 池复用安全: Lease::mark_inflight(stream) 后析构自动走
//     stream 顺序延迟回收（host-func 回调确认 DMA 排空后才进空闲表），
//     或显式 Lease::return_after(stream)。对象重载保活底层 stream 到
//     归还回调完成，CudaStream 对象可先于 Lease 销毁；裸 CUstream
//     重载则要求调用方保证句柄活到归还完成。未标记的 Lease 析构即刻
//     回池，只适用于从未 DMA 或已同步完成的块。
//   - 句柄转换 explicit: CudaStream/CudaEvent/DeviceBuffer 到裸句柄
//     须显式 cast 或 .get()，moved-from 对象不能隐式洗成 legacy
//     stream/空句柄绕过无效检查。
//   - 析构销毁显式记账: RAII 析构先给当前线程绑 context 再 destroy/free；
//     仍失败则计数 cuda_destroy_error_count() 并留 cuda_last_destroy_error()，
//     不静默泄漏。ensure_cuda_initialized() 只缓存成功：瞬时失败下次重试，
//     每条失败路径都写 cuda_init_error()。
//   - 无 CUDA 头文件时默认显式失败: stub 全部返回 NOT_INITIALIZED(3)，
//     cuda_available()==false、CudaStream 构造抛错，不静默假成功。
//     仅当显式定义 FLOWCORO_CUDA_HOST_STUB=1（测试注入路径）才启用
//     host 队列 stub: 每 stream 单 worker 串行执行 host-func/memcpy/event，
//     只验证逻辑面，不证明 GPU 行为。
// ============================================================================

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <queue>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#if __has_include(<cuda.h>)
#include <cuda.h>
#define FLOWCORO_HAS_CUDA 1
#define FLOWCORO_CUDA_HAS_DRIVER_HEADER 1
// 三分支统一定义（集成对账）：stub/无实现路径的错误码单一真相源，
// 值恒为 CUDA_ERROR_NOT_INITIALIZED(3)。rt_cuda 只引用本宏，不写死 3。
#define FLOWCORO_CUDA_STUB_ERROR CUDA_ERROR_NOT_INITIALIZED
#elif defined(FLOWCORO_CUDA_HOST_STUB) && FLOWCORO_CUDA_HOST_STUB
#define FLOWCORO_HAS_CUDA 0
#define FLOWCORO_CUDA_HAS_DRIVER_HEADER 0
// ---- Host stub（显式 opt-in: -DFLOWCORO_CUDA_HOST_STUB=1）--------------
// 仅供无 GPU 时真测挂起/唤醒/队列顺序的逻辑面（test_cuda_coro 经 CMake
// 注入）。默认不启用: 无 CUDA 头时走下面的显式失败 stub，不静默假成功。
// 注意: 本宏在同一二进制的所有 TU 中必须一致，否则 inline 定义 ODR 冲突。
// ---- Host stub（无 CUDA toolkit 时）-------------------------------------
// 与真 Driver API 的差异: 无真 GPU、memcpy 是 CPU memcpy 入队执行；
// 完成/查询/队列顺序语义尽量贴近真实行为，让挂起-唤醒路径在无 GPU
// 的 CI 上也能被真测到，而不是 await_ready 永远为 true。
// stub stream: 单 worker 线程串行执行入队工作，贴近真 stream 的队列
// 顺序语义（host func / memcpy / event record 严格按入队序完成）。
struct CUstream_st {
    // 队列状态放 shared Core: destroy 贴近真驱动语义——立即返回、不排空，
    // worker 把已入队工作跑完后自行退出，Core 由 worker 捕获保活。
    // 旧版 destroy 同步排空会掩盖「没同步就销毁/复用」的失效路径。
    struct Core {
        std::mutex mutex;
        std::condition_variable cv;
        std::queue<std::function<void()>> queue;
        std::atomic<int> pending{0};
        bool stop{false};
    };
    std::shared_ptr<Core> core = std::make_shared<Core>();

    CUstream_st() {
        auto c = core;
        std::thread([c]() {
            for (;;) {
                std::function<void()> job;
                {
                    std::unique_lock<std::mutex> lock(c->mutex);
                    c->cv.wait(lock,
                               [&]() { return c->stop || !c->queue.empty(); });
                    if (c->queue.empty()) return; // stop 且已排空
                    job = std::move(c->queue.front());
                    c->queue.pop();
                }
                try {
                    job();
                } catch (...) {
                    // host func 抛异常不得杀 worker/漏减 pending（真驱动
                    // 回调异常同样是 UB 边缘；stub 收口保队列继续排空）。
                }
                c->pending.fetch_sub(1);
            }
        }).detach();
    }
    void enqueue(std::function<void()> job) {
        {
            std::lock_guard<std::mutex> lock(core->mutex);
            core->pending.fetch_add(1);
            core->queue.push(std::move(job));
        }
        core->cv.notify_one();
    }
    void wait_idle() {
        while (core->pending.load() > 0)
            std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    int pending() const { return core->pending.load(); }
    // 异步销毁: 只置 stop，worker 排空已入队工作后退出（真驱动同语义）。
    void destroy_async() {
        {
            std::lock_guard<std::mutex> lock(core->mutex);
            core->stop = true;
        }
        core->cv.notify_one();
    }
};
// legacy default stream 也是真队列（nullptr 句柄），不是「已完成」。
inline CUstream_st& stub_legacy_stream() {
    static CUstream_st legacy;
    return legacy;
}
inline CUstream_st* stub_stream_or_legacy(CUstream_st* s) {
    return s ? s : &stub_legacy_stream();
}
// 测试注入: 让 cuInit / cuCtxSetCurrent 前 N 次失败（验证 ensure 不缓存
// 瞬时失败、错误码不留洞）。仅 host stub 分支存在，生产路径无此面。
inline std::atomic<int>& stub_cuinit_failures() {
    static std::atomic<int> n{0};
    return n;
}
inline std::atomic<int>& stub_cuctxsetcurrent_failures() {
    static std::atomic<int> n{0};
    return n;
}
inline bool stub_consume_failure(std::atomic<int>& n) {
    int v = n.load();
    while (v > 0) {
        if (n.compare_exchange_weak(v, v - 1)) return true;
    }
    return false;
}
struct CUevent_st {
    // 世代状态: record 递增 latest，队列里完成时推进 completed。
    // wait/sync 快照入队时的 latest 世代，之后 re-record 到别的
    // stream 提前完成不得释放先前世代的 wait（单 bool 会提前 resume）。
    struct State {
        std::mutex mutex;
        uint64_t latest{0};
        // 逐世代完成集（不用水位 max）: gen2 在快 stream 先完成
        // 不代表 gen1 的慢工作完成，wait(gen1) 必须等 gen1 本身。
        std::unordered_set<uint64_t> completed;
    };
    std::shared_ptr<State> state = std::make_shared<State>();
};
typedef struct CUstream_st* CUstream;
typedef struct CUevent_st* CUevent;
typedef struct CUctx_st* CUcontext;
typedef int CUdevice;
typedef unsigned long long CUdeviceptr;
typedef int CUresult;
#define CUDA_SUCCESS 0
#define CUDA_ERROR_INVALID_VALUE 1
#define CUDA_ERROR_OUT_OF_MEMORY 2
#define CUDA_ERROR_NOT_READY 600
#define CUDA_ERROR_UNKNOWN 999
#define CUDA_ERROR_NOT_INITIALIZED 3
#define FLOWCORO_CUDA_STUB_ERROR CUDA_ERROR_NOT_INITIALIZED
#define CU_STREAM_NON_BLOCKING 1
#define CU_EVENT_DISABLE_TIMING 2
#define CUDA_CB
inline CUresult cuInit(unsigned int) {
    if (stub_consume_failure(stub_cuinit_failures()))
        return CUDA_ERROR_UNKNOWN;
    return CUDA_SUCCESS;
}
inline CUresult cuDeviceGetCount(int* count) { *count = 1; return CUDA_SUCCESS; }
inline CUresult cuDeviceGet(CUdevice* dev, int) { *dev = 0; return CUDA_SUCCESS; }
inline CUresult cuDevicePrimaryCtxRetain(CUcontext* ctx, CUdevice) {
    *ctx = reinterpret_cast<CUcontext>(static_cast<uintptr_t>(1));
    return CUDA_SUCCESS;
}
inline CUresult cuDevicePrimaryCtxRelease(CUdevice) { return CUDA_SUCCESS; }
inline CUresult cuCtxSetCurrent(CUcontext) {
    if (stub_consume_failure(stub_cuctxsetcurrent_failures()))
        return CUDA_ERROR_UNKNOWN;
    return CUDA_SUCCESS;
}
inline CUresult cuStreamCreate(CUstream* s, unsigned int) {
    *s = new CUstream_st();
    return CUDA_SUCCESS;
}
inline CUresult cuStreamDestroy(CUstream s) {
    if (!s) return CUDA_ERROR_INVALID_VALUE; // legacy stream 不可销毁
    s->destroy_async(); // 立即返回，已入队工作继续跑完（真驱动语义）
    delete s;
    return CUDA_SUCCESS;
}
inline CUresult cuStreamQuery(CUstream s) {
    return stub_stream_or_legacy(s)->pending() > 0 ? CUDA_ERROR_NOT_READY
                                                   : CUDA_SUCCESS;
}
inline CUresult cuStreamSynchronize(CUstream s) {
    stub_stream_or_legacy(s)->wait_idle();
    return CUDA_SUCCESS;
}
inline CUresult cuLaunchHostFunc(CUstream s, void (*fn)(void*), void* arg) {
    if (!fn) return CUDA_ERROR_INVALID_VALUE;
    stub_stream_or_legacy(s)->enqueue([fn, arg]() { fn(arg); });
    return CUDA_SUCCESS;
}
inline CUresult cuEventCreate(CUevent* e, unsigned int) {
    *e = new CUevent_st();
    return CUDA_SUCCESS;
}
inline CUresult cuEventDestroy(CUevent e) {
    if (!e) return CUDA_ERROR_INVALID_VALUE;
    delete e; // 世代状态由 shared_ptr 保活，已入队的 wait/record 不受影响
    return CUDA_SUCCESS;
}
inline CUresult cuEventRecord(CUevent e, CUstream s) {
    if (!e) return CUDA_ERROR_INVALID_VALUE;
    auto state = e->state;
    uint64_t generation;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        generation = ++state->latest;
    }
    stub_stream_or_legacy(s)->enqueue([state, generation]() {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->completed.insert(generation);
    });
    return CUDA_SUCCESS;
}
inline CUresult cuEventQuery(CUevent e) {
    if (!e) return CUDA_ERROR_INVALID_VALUE;
    std::lock_guard<std::mutex> lock(e->state->mutex);
    return e->state->latest == 0 ||
                   e->state->completed.count(e->state->latest)
               ? CUDA_SUCCESS
               : CUDA_ERROR_NOT_READY;
}
// 真语义: 在目标 stream 队列里排一个等待点，event 完成前其后工作不执行。
// 旧版空操作让跨 stream await_event 提前 resume（同 stream 测试盖住了洞）。
inline CUresult cuStreamWaitEvent(CUstream s, CUevent e, unsigned int) {
    if (!e) return CUDA_ERROR_INVALID_VALUE;
    auto state = e->state;
    uint64_t generation; // 快照入队时的 record 世代
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        generation = state->latest;
    }
    stub_stream_or_legacy(s)->enqueue([state, generation]() {
        for (;;) {
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (generation == 0 || state->completed.count(generation)) return;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    });
    return CUDA_SUCCESS;
}
inline CUresult cuEventSynchronize(CUevent e) {
    if (!e) return CUDA_ERROR_INVALID_VALUE;
    auto state = e->state;
    uint64_t generation;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        generation = state->latest;
    }
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (generation == 0 || state->completed.count(generation))
                return CUDA_SUCCESS;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
}
inline CUresult cuMemAlloc(CUdeviceptr* dptr, size_t bytes) {
    void* p = std::malloc(bytes ? bytes : 1);
    if (!p) return CUDA_ERROR_OUT_OF_MEMORY;
    *dptr = reinterpret_cast<CUdeviceptr>(p);
    return CUDA_SUCCESS;
}
inline CUresult cuMemFree(CUdeviceptr dptr) {
    std::free(reinterpret_cast<void*>(dptr));
    return CUDA_SUCCESS;
}
inline CUresult cuMemAllocHost(void** pp, size_t bytes) {
    *pp = std::malloc(bytes ? bytes : 1);
    return *pp ? CUDA_SUCCESS : CUDA_ERROR_OUT_OF_MEMORY;
}
inline CUresult cuMemFreeHost(void* p) { std::free(p); return CUDA_SUCCESS; }
inline CUresult cuMemcpyHtoDAsync(CUdeviceptr dst, const void* src, size_t bytes, CUstream s) {
    if (bytes && (!dst || !src)) return CUDA_ERROR_INVALID_VALUE;
    if (!bytes) return CUDA_SUCCESS;
    stub_stream_or_legacy(s)->enqueue([dst, src, bytes]() {
        std::memcpy(reinterpret_cast<void*>(dst), src, bytes);
    });
    return CUDA_SUCCESS;
}
inline CUresult cuMemcpyDtoHAsync(void* dst, CUdeviceptr src, size_t bytes, CUstream s) {
    if (bytes && (!dst || !src)) return CUDA_ERROR_INVALID_VALUE;
    if (!bytes) return CUDA_SUCCESS;
    stub_stream_or_legacy(s)->enqueue([dst, src, bytes]() {
        std::memcpy(dst, reinterpret_cast<const void*>(src), bytes);
    });
    return CUDA_SUCCESS;
}
typedef struct CUmod_st* CUmodule;
typedef struct CUfunc_st* CUfunction;
inline CUresult cuModuleLoadData(CUmodule* mod, const void*) { *mod = nullptr; return FLOWCORO_CUDA_STUB_ERROR; /* host stub 无 module 实现 */ }
inline CUresult cuModuleUnload(CUmodule) { return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuModuleGetFunction(CUfunction* func, CUmodule, const char*) { *func = nullptr; return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuLaunchKernel(CUfunction, unsigned int, unsigned int, unsigned int, unsigned int, unsigned int, unsigned int, unsigned int, CUstream, void**, void**) { return FLOWCORO_CUDA_STUB_ERROR; }
#else
#define FLOWCORO_HAS_CUDA 0
#define FLOWCORO_CUDA_HAS_DRIVER_HEADER 0
// 无 CUDA 头文件时不再静默假成功: 所有 stub 返回 CUDA_ERROR_NOT_INITIALIZED(3),
// 调用方经 FLOWCORO_CUDA_CHECK / awaiter 错误传播显式失败。
#define CUDA_ERROR_NOT_INITIALIZED 3
#define FLOWCORO_CUDA_STUB_ERROR CUDA_ERROR_NOT_INITIALIZED
typedef struct CUstream_st* CUstream;
typedef struct CUevent_st* CUevent;
typedef struct CUctx_st* CUcontext;
typedef int CUdevice;
typedef unsigned long long CUdeviceptr;
typedef int CUresult;
#define CUDA_SUCCESS 0
#define CUDA_ERROR_INVALID_VALUE 1
#define CUDA_ERROR_OUT_OF_MEMORY 2
#define CUDA_ERROR_NOT_READY 600
#define CUDA_ERROR_UNKNOWN 999
#define CU_STREAM_NON_BLOCKING 1
#define CU_EVENT_DISABLE_TIMING 2
#define CUDA_CB
inline CUresult cuInit(unsigned int) { return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuDeviceGetCount(int* count) { *count = 0; return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuDeviceGet(CUdevice* dev, int) { *dev = 0; return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuDevicePrimaryCtxRetain(CUcontext* ctx, CUdevice) { *ctx = nullptr; return FLOWCORO_CUDA_STUB_ERROR; }
inline CUresult cuDevicePrimaryCtxRelease(CUdevice) { return FLOWCORO_CUDA_STUB_ERROR; }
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

/// stub/无实现路径错误码（= CUDA_ERROR_NOT_INITIALIZED），三分支统一。
inline constexpr int kStubError = FLOWCORO_CUDA_STUB_ERROR;

#define FLOWCORO_CUDA_CHECK(call) do { \
    CUresult _err = (call); \
    if (_err != CUDA_SUCCESS) { \
        throw std::runtime_error("FlowCoro CUDA error code " + std::to_string(_err) + \
                                 " at " + std::string(__FILE__) + ":" + std::to_string(__LINE__)); \
    } \
} while(0)

namespace detail {
inline std::atomic<int>& init_error_slot() {
    static std::atomic<int> slot{0};
    return slot;
}
// 析构/回收失败记账: RAII 析构不能抛，但失败不能静默（无 context 的
// 线程上 cu*Destroy/Free 会失败并泄漏，旧版全部吞掉）。
inline std::atomic<long long>& destroy_error_count_slot() {
    static std::atomic<long long> slot{0};
    return slot;
}
inline std::atomic<int>& last_destroy_error_slot() {
    static std::atomic<int> slot{0};
    return slot;
}
inline void checked_destroy(CUresult err) noexcept {
    if (err != CUDA_SUCCESS) {
        destroy_error_count_slot().fetch_add(1, std::memory_order_relaxed);
        last_destroy_error_slot().store(err, std::memory_order_relaxed);
    }
}
// 唤醒派发失败记账 + 测试注入钩子（detail 面，生产默认走线程池）。
inline std::atomic<long long>& schedule_failure_count_slot() {
    static std::atomic<long long> slot{0};
    return slot;
}
inline std::atomic<bool (*)(std::coroutine_handle<>)>& schedule_hook_slot() {
    static std::atomic<bool (*)(std::coroutine_handle<>)> slot{nullptr};
    return slot;
}
inline size_t checked_bytes(size_t count, size_t elem_size) {
    if (elem_size && count > std::numeric_limits<size_t>::max() / elem_size)
        throw std::length_error("FlowCoro CUDA buffer size overflow");
    return count * elem_size;
}
} // namespace detail

// 最近一次 ensure_cuda_initialized() 失败的 CUresult（成功为 CUDA_SUCCESS）。
inline CUresult cuda_init_error() noexcept {
    return detail::init_error_slot().load();
}

// 初始化 driver 并把 primary context 绑到当前线程（固定 device 0）。
// 返回 false 表示无可用 GPU/driver，错误码见 cuda_init_error()；不抛异常，
// 以便无 GPU 时需要降级的调用方（如 flowtrain 的 require_gpu=false 路径）
// 自行决定。线程退出时自动 release primary context 引用。
// 只缓存成功：driver 未就绪/设备瞬时不可用等失败下次调用重试，不做
// 进程级永久缓存；每条失败路径都写 cuda_init_error()，不留错误码洞。
namespace detail {
inline bool ensure_cuda_initialized_impl() {
    static std::atomic<bool> driver_ready{false};
    if (!driver_ready.load(std::memory_order_acquire)) {
        static std::mutex init_mutex;
        std::lock_guard<std::mutex> lock(init_mutex);
        if (!driver_ready.load(std::memory_order_relaxed)) {
            CUresult err = cuInit(0);
            if (err != CUDA_SUCCESS) {
                detail::init_error_slot().store(err);
                return false;
            }
            int count = 0;
            err = cuDeviceGetCount(&count);
            if (err != CUDA_SUCCESS || count <= 0) {
                detail::init_error_slot().store(
                    err != CUDA_SUCCESS ? err : CUDA_ERROR_INVALID_VALUE);
                return false;
            }
            driver_ready.store(true, std::memory_order_release);
        }
    }
    thread_local bool thread_bound = false;
    if (thread_bound) return true;
    CUdevice dev = 0;
    CUresult err = cuDeviceGet(&dev, 0);
    if (err != CUDA_SUCCESS) {
        detail::init_error_slot().store(err);
        return false;
    }
    CUcontext ctx = nullptr;
    err = cuDevicePrimaryCtxRetain(&ctx, dev);
    if (err != CUDA_SUCCESS || !ctx) {
        detail::init_error_slot().store(
            err != CUDA_SUCCESS ? err : CUDA_ERROR_INVALID_VALUE);
        return false;
    }
    err = cuCtxSetCurrent(ctx);
    if (err != CUDA_SUCCESS) {
        detail::init_error_slot().store(err);
        cuDevicePrimaryCtxRelease(dev);
        return false;
    }
    // 线程退出时释放 retain 的引用，避免长驻线程池每线程泄漏一份。
    thread_local struct CtxGuard {
        CUdevice dev{0};
        bool armed{false};
        ~CtxGuard() {
            if (armed) cuDevicePrimaryCtxRelease(dev);
        }
    } guard;
    guard.dev = dev;
    guard.armed = true;
    thread_bound = true;
    detail::init_error_slot().store(CUDA_SUCCESS);
    return true;
}
} // namespace detail
// noexcept 收口: 无 GPU/driver 一律返回 false + 错误码，内部异常
// （mutex 等）也不穿出——flowtrain require_gpu=false 路径依赖不抛。
inline bool ensure_cuda_initialized() noexcept {
    try {
        return detail::ensure_cuda_initialized_impl();
    } catch (...) {
        detail::init_error_slot().store(CUDA_ERROR_UNKNOWN);
        return false;
    }
}

inline bool cuda_available() { return ensure_cuda_initialized(); }

// RAII 析构/资源回收失败累计次数与最近错误码（析构不能抛，失败记账）。
inline long long cuda_destroy_error_count() noexcept {
    return detail::destroy_error_count_slot().load(
        std::memory_order_relaxed);
}
inline CUresult cuda_last_destroy_error() noexcept {
    return detail::last_destroy_error_slot().load(std::memory_order_relaxed);
}
// 完成回调派发 resume 到线程池失败的累计次数（每次都有兜底 resume，
// 计数只为可观测，不代表挂死）。
inline long long cuda_schedule_failure_count() noexcept {
    return detail::schedule_failure_count_slot().load(
        std::memory_order_relaxed);
}

namespace detail {
// 析构 destroy/free 前给当前线程绑 context（无 context 线程上销毁会
// INVALID_CONTEXT 并泄漏）。绑定失败仍尝试销毁，失败由 checked_destroy
// 记账。注意: 在线程 TLS 析构期首次调用 ensure 属未定义边缘，正常
// 析构路径（活线程）不受影响。
inline void ensure_for_destroy() noexcept {
    try {
        (void)ensure_cuda_initialized();
    } catch (...) {
    }
}
} // namespace detail

namespace detail {
// 挂起/完成握手状态。回调可能在 await_suspend 返回前就触发（stream 恰好
// 已空闲），直接 resume 会与挂起动作竞态；这里用 phase CAS 仲裁:
//   arming(0) --回调先到--> completed(2): await_suspend 返回 false，不挂起
//   arming(0) --挂起先到--> suspended(1): 回调派发到线程池 resume
// refs: awaiter 与完成方各持一份，最后释放者 delete。
struct AwaitState {
    std::atomic<int> phase{0};
    std::atomic<int> refs{2};
    std::coroutine_handle<> handle{};
    std::atomic<CUresult> error{CUDA_SUCCESS};

    void release() noexcept {
        if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete this;
    }
    // 完成方（host-func 回调 / event 等待线程）调用。两个 CAS 仲裁出
    // 唯一完成者：0->2 表示挂起方尚未决定（它会同步继续，不派发）；
    // 1->2 表示已挂起（本方负责派发 resume）。重复 complete() 是 no-op，
    // 不会二次 resume、不会多释放引用。
    void complete() noexcept {
        int expected = 0;
        if (phase.compare_exchange_strong(expected, 2,
                                          std::memory_order_acq_rel)) {
            release(); // 挂起方会看到 completed 并同步返回
            return;
        }
        expected = 1;
        if (!phase.compare_exchange_strong(expected, 2,
                                           std::memory_order_acq_rel)) {
            return; // 已被先到的完成方处理
        }
        auto h = handle;
        // 脱离 CUDA 驱动回调线程，派发到 flowcoro 工作线程池 resume。
        // 派发失败（池已停/拒绝）绝不能吞：计数 + 独立线程兜底 resume，
        // 线程创建也失败才 inline resume——静默挂死比在回调线程跑更糟。
        bool scheduled = false;
        try {
            if (auto hook =
                    schedule_hook_slot().load(std::memory_order_acquire)) {
                scheduled = hook(h);
            } else {
                scheduled = schedule_coroutine_enhanced(h);
            }
        } catch (...) {
            scheduled = false; // 派发抛异常 = 派发失败，走兜底不 terminate
        }
        if (!scheduled) {
            schedule_failure_count_slot().fetch_add(
                1, std::memory_order_relaxed);
            try {
                std::thread([h]() noexcept {
                    try {
                        h.resume();
                    } catch (...) {
                    }
                }).detach();
            } catch (...) {
                try {
                    h.resume();
                } catch (...) {
                }
            }
        }
        release();
    }
    static void CUDA_CB host_callback(void* user_data) {
        if (user_data) static_cast<AwaitState*>(user_data)->complete();
    }
};

// stream/event 共用的 awaiter 骨架。launch(state) 负责把完成通知挂到
// 驱动上（cuLaunchHostFunc 或等待线程），失败返回 CUresult。
class CompletionAwaiter {
public:
    // preset_error 非 SUCCESS 表示等待目标本身无效（moved-from 对象 /
    // 空 event）：不挂起，await_resume 抛错。
    explicit CompletionAwaiter(CUresult preset_error = CUDA_SUCCESS)
        : error_(preset_error) {}
    CompletionAwaiter(const CompletionAwaiter&) = delete;
    CompletionAwaiter& operator=(const CompletionAwaiter&) = delete;
    CompletionAwaiter(CompletionAwaiter&& other) noexcept
        : state_(other.state_), error_(other.error_),
          keepalive_(std::move(other.keepalive_)) {
        other.state_ = nullptr;
    }
    CompletionAwaiter& operator=(CompletionAwaiter&& other) noexcept {
        if (this != &other) {
            reset_state();
            state_ = other.state_;
            error_ = other.error_;
            keepalive_ = std::move(other.keepalive_);
            other.state_ = nullptr;
        }
        return *this;
    }
    ~CompletionAwaiter() { reset_state(); }

    bool has_preset_error() const noexcept {
        return error_ != CUDA_SUCCESS;
    }

    // query 结果: SUCCESS=已完成, NOT_READY=需挂起, 其它=错误（不挂起，
    // await_resume 抛）。由子类在 await_ready 中调用。
    bool ready_from_query(CUresult query) noexcept {
        if (has_preset_error()) return true;
        if (query == CUDA_SUCCESS) return true;
        if (query == CUDA_ERROR_NOT_READY) return false;
        error_ = query;
        return true;
    }

    template <typename Launch>
    bool suspend_with(std::coroutine_handle<> h, Launch&& launch) {
        if (has_preset_error()) return false;
        state_ = new AwaitState();
        state_->handle = h;
        CUresult err = launch(state_);
        if (err != CUDA_SUCCESS) {
            error_ = err;
            state_->release(); // 完成方那份（不会有回调了）
            return false;      // 不挂起，await_resume 抛错，防死锁
        }
        int expected = 0;
        if (state_->phase.compare_exchange_strong(
                expected, 1, std::memory_order_acq_rel)) {
            return true; // 真挂起，等回调派发 resume
        }
        return false; // 回调已先到，同步继续
    }

    void resume_or_throw() {
        if (state_) {
            CUresult state_error =
                state_->error.load(std::memory_order_acquire);
            if (state_error != CUDA_SUCCESS) error_ = state_error;
        }
        if (error_ != CUDA_SUCCESS) {
            throw std::runtime_error(
                "FlowCoro CUDA await failed with error code " +
                std::to_string(error_));
        }
        // resume 可能落在线程池线程上，确保该线程绑了 CUDA context，
        // 后续 cu* 调用才有当前 context 可用。
        if (!ensure_cuda_initialized()) {
            throw std::runtime_error(
                "FlowCoro CUDA context unavailable on resume thread, "
                "error code " + std::to_string(cuda_init_error()));
        }
    }

    void set_keepalive(std::shared_ptr<void> keepalive) {
        keepalive_ = std::move(keepalive);
    }

private:
    void reset_state() noexcept {
        if (state_) {
            state_->release();
            state_ = nullptr;
        }
    }
    AwaitState* state_{nullptr};
    CUresult error_{CUDA_SUCCESS};
    std::shared_ptr<void> keepalive_;
};
} // namespace detail

/**
 * @brief RAII 封装的 CUDA Stream，支持非阻塞并发执行与异步协程挂起。
 * 底层句柄由 shared impl 持有，awaiter 可保活到等待完成。
 */
class CudaStream {
    struct Impl {
        CUstream stream{nullptr}; // nullptr = legacy default stream
        bool own{true};
        ~Impl() {
            if (own && stream) {
                detail::ensure_for_destroy();
                detail::checked_destroy(cuStreamDestroy(stream));
            }
        }
    };

public:
    CudaStream() : impl_(std::make_shared<Impl>()) {
        if (!ensure_cuda_initialized()) {
            throw std::runtime_error(
                "FlowCoro CUDA unavailable, error code " +
                std::to_string(cuda_init_error()));
        }
        FLOWCORO_CUDA_CHECK(
            cuStreamCreate(&impl_->stream, CU_STREAM_NON_BLOCKING));
    }

    // 接管/借用已有句柄。own=false 时不负责 destroy。
    explicit CudaStream(CUstream stream, bool own = false)
        : impl_(std::make_shared<Impl>()) {
        impl_->stream = stream;
        impl_->own = own;
    }

    CudaStream(const CudaStream&) = delete;
    CudaStream& operator=(const CudaStream&) = delete;
    CudaStream(CudaStream&&) noexcept = default;
    CudaStream& operator=(CudaStream&&) noexcept = default;
    ~CudaStream() = default;

    CUstream get() const noexcept { return impl_ ? impl_->stream : nullptr; }
    explicit operator CUstream() const noexcept { return get(); }
    // valid=false 仅 moved-from；借用的 legacy stream（nullptr）是 valid。
    bool valid() const noexcept { return impl_ != nullptr; }
    explicit operator bool() const noexcept { return valid(); }

    // moved-from 返回 false（无效≠已完成）；legacy stream 查 legacy 队列。
    // 查询出错也返回 false，需要区分错误请用 synchronize()/co_await 异常路径。
    bool is_done() const noexcept {
        return valid() && cuStreamQuery(get()) == CUDA_SUCCESS;
    }

    void synchronize() {
        if (!valid())
            throw std::runtime_error(
                "FlowCoro CUDA synchronize on moved-from CudaStream");
        FLOWCORO_CUDA_CHECK(cuStreamSynchronize(get()));
    }

    std::shared_ptr<void> keepalive() const { return impl_; }

private:
    std::shared_ptr<Impl> impl_;
};

/**
 * @brief RAII 封装的 CUDA Event，用于精细粒度同步。
 */
class CudaEvent {
    struct Impl {
        CUevent event{nullptr};
        ~Impl() {
            if (event) {
                detail::ensure_for_destroy();
                detail::checked_destroy(cuEventDestroy(event));
            }
        }
    };

public:
    explicit CudaEvent(bool enable_timing = false)
        : impl_(std::make_shared<Impl>()) {
        if (!ensure_cuda_initialized()) {
            throw std::runtime_error(
                "FlowCoro CUDA unavailable, error code " +
                std::to_string(cuda_init_error()));
        }
        unsigned int flags = enable_timing ? 0 : CU_EVENT_DISABLE_TIMING;
        FLOWCORO_CUDA_CHECK(cuEventCreate(&impl_->event, flags));
    }

    CudaEvent(const CudaEvent&) = delete;
    CudaEvent& operator=(const CudaEvent&) = delete;
    CudaEvent(CudaEvent&&) noexcept = default;
    CudaEvent& operator=(CudaEvent&&) noexcept = default;
    ~CudaEvent() = default;

    CUevent get() const noexcept { return impl_ ? impl_->event : nullptr; }
    explicit operator CUevent() const noexcept { return get(); }
    bool valid() const noexcept { return impl_ && impl_->event != nullptr; }
    explicit operator bool() const noexcept { return valid(); }

    // stream=nullptr 记录到 legacy 队列；moved-from event/stream 抛错，
    // 不静默退化成 legacy。
    void record(CUstream stream) {
        if (!valid())
            throw std::runtime_error(
                "FlowCoro CUDA record on moved-from CudaEvent");
        FLOWCORO_CUDA_CHECK(cuEventRecord(get(), stream));
    }
    void record(const CudaStream& stream) {
        if (!stream.valid())
            throw std::runtime_error(
                "FlowCoro CUDA record on moved-from CudaStream");
        record(stream.get());
    }

    bool is_done() const noexcept {
        return valid() && cuEventQuery(get()) == CUDA_SUCCESS;
    }

    void synchronize() {
        if (!valid())
            throw std::runtime_error(
                "FlowCoro CUDA synchronize on moved-from CudaEvent");
        FLOWCORO_CUDA_CHECK(cuEventSynchronize(get()));
    }

    std::shared_ptr<void> keepalive() const { return impl_; }

private:
    std::shared_ptr<Impl> impl_;
};

/**
 * @brief CUDA Stream 原生协程 Awaiter
 * 在协程中直接: co_await flowcoro::cuda::await_stream(stream);
 * launch/query 失败在 await_resume 抛 std::runtime_error，不静默吞。
 */
class CudaStreamAwaiter : public detail::CompletionAwaiter {
public:
    // stream=nullptr 等 legacy 队列（真等，不假完成）；preset_error 用于
    // moved-from 对象，等待时抛错。
    explicit CudaStreamAwaiter(CUstream stream,
                               CUresult preset_error = CUDA_SUCCESS)
        : detail::CompletionAwaiter(preset_error), stream_(stream) {}

    bool await_ready() noexcept {
        return ready_from_query(cuStreamQuery(stream_));
    }

    bool await_suspend(std::coroutine_handle<> h) {
        CUstream stream = stream_;
        return suspend_with(h, [stream](detail::AwaitState* state) {
            return cuLaunchHostFunc(stream,
                                    &detail::AwaitState::host_callback,
                                    state);
        });
    }

    void await_resume() { resume_or_throw(); }

private:
    CUstream stream_;
};

// 裸句柄重载: 调用方保证 stream 在等待完成前不被 destroy；
// nullptr = legacy default stream，真等 legacy 队列排空。
inline CudaStreamAwaiter await_stream(CUstream stream) {
    return CudaStreamAwaiter(stream);
}

// 对象重载: 保活底层 stream 到等待完成，等待期间销毁 CudaStream 安全；
// moved-from 对象等待抛错。
inline CudaStreamAwaiter await_stream(const CudaStream& stream) {
    if (!stream.valid())
        return CudaStreamAwaiter(nullptr, CUDA_ERROR_INVALID_VALUE);
    CudaStreamAwaiter awaiter(stream.get());
    awaiter.set_keepalive(stream.keepalive());
    return awaiter;
}

inline CudaStreamAwaiter operator co_await(const CudaStream& stream) {
    return await_stream(stream);
}

/**
 * @brief CUDA Event 原生协程 Awaiter
 * co_await await_event(event, stream): 在 stream 上 cuStreamWaitEvent +
 * host func，零额外线程（推荐，stream 须是 event 记录后仍可用的队列）。
 * co_await await_event(event): 无 stream 时用一个等待线程阻塞在
 * cuEventSynchronize 上完成通知，每次等待占一个线程，慎用于高频路径。
 */
class CudaEventAwaiter : public detail::CompletionAwaiter {
public:
    // event=nullptr 无效（无 legacy event），等待抛错；use_stream 时
    // stream=nullptr 表示在 legacy 队列上等。
    explicit CudaEventAwaiter(CUevent event, CUstream stream = nullptr,
                               bool use_stream = false,
                               CUresult preset_error = CUDA_SUCCESS)
        : detail::CompletionAwaiter(
              preset_error != CUDA_SUCCESS
                  ? preset_error
                  : (event ? CUDA_SUCCESS : CUDA_ERROR_INVALID_VALUE)),
          event_(event), stream_(stream), use_stream_(use_stream) {}

    bool await_ready() noexcept {
        if (has_preset_error()) return true;
        return ready_from_query(cuEventQuery(event_));
    }

    bool await_suspend(std::coroutine_handle<> h) {
        CUevent event = event_;
        if (use_stream_) {
            CUstream stream = stream_;
            return suspend_with(h, [event, stream](detail::AwaitState* state) {
                CUresult err = cuStreamWaitEvent(stream, event, 0);
                if (err != CUDA_SUCCESS) return err;
                return cuLaunchHostFunc(
                    stream, &detail::AwaitState::host_callback, state);
            });
        }
        return suspend_with(h, [event](detail::AwaitState* state) {
            try {
                std::thread([event, state]() {
                    ensure_cuda_initialized();
                    state->error.store(cuEventSynchronize(event),
                                       std::memory_order_release);
                    state->complete();
                }).detach();
            } catch (...) {
                return static_cast<CUresult>(CUDA_ERROR_OUT_OF_MEMORY);
            }
            return static_cast<CUresult>(CUDA_SUCCESS);
        });
    }

    void await_resume() { resume_or_throw(); }

private:
    CUevent event_;
    CUstream stream_;
    bool use_stream_;
};

inline CudaEventAwaiter await_event(CUevent event) {
    return CudaEventAwaiter(event);
}
inline CudaEventAwaiter await_event(const CudaEvent& event) {
    if (!event.valid())
        return CudaEventAwaiter(nullptr, nullptr, false,
                                CUDA_ERROR_INVALID_VALUE);
    CudaEventAwaiter awaiter(event.get());
    awaiter.set_keepalive(event.keepalive());
    return awaiter;
}
inline CudaEventAwaiter await_event(CUevent event, CUstream stream) {
    return CudaEventAwaiter(event, stream, true);
}
inline CudaEventAwaiter await_event(const CudaEvent& event,
                                    const CudaStream& stream) {
    if (!event.valid() || !stream.valid())
        return CudaEventAwaiter(nullptr, nullptr, true,
                                CUDA_ERROR_INVALID_VALUE);
    CudaEventAwaiter awaiter(event.get(), stream.get(), true);
    // 同时保活 event 与 stream: 用一个持有两份 keepalive 的载体。
    struct Both {
        std::shared_ptr<void> a, b;
    };
    awaiter.set_keepalive(std::make_shared<Both>(
        Both{event.keepalive(), stream.keepalive()}));
    return awaiter;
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
            if (!ensure_cuda_initialized()) {
                throw std::runtime_error(
                    "FlowCoro CUDA unavailable, error code " +
                    std::to_string(cuda_init_error()));
            }
            FLOWCORO_CUDA_CHECK(cuMemAlloc(
                &dptr_, detail::checked_bytes(count_, sizeof(T))));
        }
    }

    ~DeviceBuffer() { reset(); }

    DeviceBuffer(const DeviceBuffer&) = delete;
    DeviceBuffer& operator=(const DeviceBuffer&) = delete;

    DeviceBuffer(DeviceBuffer&& other) noexcept
        : dptr_(other.dptr_), count_(other.count_) {
        other.dptr_ = 0;
        other.count_ = 0;
    }

    DeviceBuffer& operator=(DeviceBuffer&& other) noexcept {
        if (this != &other) {
            reset();
            dptr_ = other.dptr_;
            count_ = other.count_;
            other.dptr_ = 0;
            other.count_ = 0;
        }
        return *this;
    }

    // 释放显存（幂等）。注意: 若有未完成的 stream 工作在用这块显存，
    // 调用方须先同步；cuMemFree 本身会与已入队工作隐式同步（驱动语义），
    // 但跨 stream 依赖不在此保证内。
    void reset() noexcept {
        if (dptr_) {
            detail::ensure_for_destroy();
            detail::checked_destroy(cuMemFree(dptr_));
            dptr_ = 0;
        }
        count_ = 0;
    }

    CUdeviceptr release() noexcept {
        CUdeviceptr p = dptr_;
        dptr_ = 0;
        count_ = 0;
        return p;
    }

    CUdeviceptr get() const noexcept { return dptr_; }
    explicit operator CUdeviceptr() const noexcept { return dptr_; }
    explicit operator bool() const noexcept { return dptr_ != 0; }
    bool empty() const noexcept { return count_ == 0; }
    size_t size() const noexcept { return count_; }
    size_t bytes() const noexcept { return count_ * sizeof(T); }

private:
    CUdeviceptr dptr_{0};
    size_t count_{0};
};

/**
 * @brief RAII 封装的 CUDA 锁页内存 (Pinned Host Buffer)，
 * 支持 CPU 协程直接读写与 GPU DMA。反复分配请用 PinnedHostBufferPool。
 */
template <typename T>
class PinnedHostBuffer {
public:
    PinnedHostBuffer() = default;

    explicit PinnedHostBuffer(size_t count) : count_(count) {
        if (count_ > 0) {
            if (!ensure_cuda_initialized()) {
                throw std::runtime_error(
                    "FlowCoro CUDA unavailable, error code " +
                    std::to_string(cuda_init_error()));
            }
            void* ptr = nullptr;
            FLOWCORO_CUDA_CHECK(cuMemAllocHost(
                &ptr, detail::checked_bytes(count_, sizeof(T))));
            data_ = static_cast<T*>(ptr);
        }
    }

    ~PinnedHostBuffer() { reset(); }

    PinnedHostBuffer(const PinnedHostBuffer&) = delete;
    PinnedHostBuffer& operator=(const PinnedHostBuffer&) = delete;

    PinnedHostBuffer(PinnedHostBuffer&& other) noexcept
        : data_(other.data_), count_(other.count_) {
        other.data_ = nullptr;
        other.count_ = 0;
    }

    PinnedHostBuffer& operator=(PinnedHostBuffer&& other) noexcept {
        if (this != &other) {
            reset();
            data_ = other.data_;
            count_ = other.count_;
            other.data_ = nullptr;
            other.count_ = 0;
        }
        return *this;
    }

    // 释放当前块并（可选）接管一块已分配的 pinned 内存。
    void reset(T* ptr = nullptr, size_t count = 0) noexcept {
        if (data_) {
            detail::ensure_for_destroy();
            detail::checked_destroy(cuMemFreeHost(data_));
        }
        data_ = ptr;
        count_ = ptr ? count : 0;
    }

    T* release() noexcept {
        T* p = data_;
        data_ = nullptr;
        count_ = 0;
        return p;
    }

    T* data() noexcept { return data_; }
    const T* data() const noexcept { return data_; }
    T& operator[](size_t idx) { return data_[idx]; }
    const T& operator[](size_t idx) const { return data_[idx]; }
    T* begin() noexcept { return data_; }
    T* end() noexcept { return data_ ? data_ + count_ : nullptr; }
    const T* begin() const noexcept { return data_; }
    const T* end() const noexcept { return data_ ? data_ + count_ : nullptr; }
    explicit operator bool() const noexcept { return data_ != nullptr; }
    bool empty() const noexcept { return count_ == 0; }
    size_t size() const noexcept { return count_; }
    size_t bytes() const noexcept { return count_ * sizeof(T); }

private:
    T* data_{nullptr};
    size_t count_{0};
};

/**
 * @brief Pinned 内存池: 反复 DMA 场景（如 pipeline 每 stage 分配
 * hx/hw/hy）避免 cuMemAllocHost 的高昂固定开销。线程安全。
 *
 * 归还契约（可执行，不靠自觉）:
 *   - lease.mark_inflight(stream): 之后析构/移动赋值自动走 stream 顺序
 *     延迟回收——在该 stream 上排 host-func，回调跑到（即此前 DMA 已
 *     排空）后块才进空闲表，期间 acquire 绝不复用这块。
 *   - lease.return_after(stream): 立即按同样机制延迟归还，lease 变空。
 *   - 未标记的 lease 析构即刻回池，只适用于从未 DMA 或已同步的块。
 * 延迟回收的 host-func 入队失败时退化为同步该 stream 后归还；同步也
 * 失败时 return_after 抛错且 lease 仍持有块（可重试），析构路径则
 * 故意泄漏该块并记账 cuda_destroy_error_count()——泄漏好过 DMA 中
 * 复用造成静默数据损坏。
 * 池先于 lease 销毁是安全的：lease/延迟回调持有 Impl 引用，池已亡则
 * 回调完成后直接释放。
 */
template <typename T>
class PinnedHostBufferPool {
    struct Impl {
        std::mutex mutex;
        std::vector<std::pair<void*, size_t>> free_blocks; // ptr, bytes
        // 延迟回收已确认完成、待提升进 free_blocks 的块（回调只入此表，
        // 不在驱动回调线程里调 cuMemFreeHost；提升在 acquire/cached 时做）。
        std::vector<std::pair<void*, size_t>> deferred_done;
        size_t cached_bytes{0};
        size_t pending_bytes{0}; // 延迟归还中、尚未提升的字节数
        size_t max_cached_bytes;
        size_t hits{0};
        size_t misses{0};
        explicit Impl(size_t max_cached) : max_cached_bytes(max_cached) {}
        ~Impl() {
            detail::ensure_for_destroy();
            for (auto& [ptr, bytes] : free_blocks) {
                (void)bytes;
                detail::checked_destroy(cuMemFreeHost(ptr));
            }
            for (auto& [ptr, bytes] : deferred_done) {
                (void)bytes;
                detail::checked_destroy(cuMemFreeHost(ptr));
            }
        }
        // 持锁调用: deferred_done 提升进 free_blocks（受上限约束），
        // 超限块收集到返回值，调用方解锁后释放。
        std::vector<void*> promote_locked() {
            std::vector<void*> excess;
            for (auto& [ptr, bytes] : deferred_done) {
                pending_bytes -= bytes;
                if (cached_bytes + bytes <= max_cached_bytes) {
                    free_blocks.emplace_back(ptr, bytes);
                    cached_bytes += bytes;
                } else {
                    excess.push_back(ptr);
                }
            }
            deferred_done.clear();
            return excess;
        }
    };

    struct DeferredReturn {
        std::shared_ptr<Impl> impl;
        void* ptr;
        size_t bytes;
        // 保活 stream 到回调归还完成（P1-7）: 回调跑完 delete 本结构
        // 时才释放，期间 CudaStream 对象销毁不影响底层 stream。
        std::shared_ptr<void> stream_keepalive;
    };
    static void CUDA_CB deferred_return_callback(void* user_data) noexcept {
        auto* deferred = static_cast<DeferredReturn*>(user_data);
        try {
            std::lock_guard<std::mutex> lock(deferred->impl->mutex);
            deferred->impl->deferred_done.emplace_back(deferred->ptr,
                                                       deferred->bytes);
        } catch (...) {
            // noexcept 边界收口: 入表失败故意泄漏该块并记账，
            // pending 扣回，绝不 terminate、绝不在 DMA 中复用。
            detail::checked_destroy(CUDA_ERROR_UNKNOWN);
            try {
                std::lock_guard<std::mutex> lock(deferred->impl->mutex);
                deferred->impl->pending_bytes -= deferred->bytes;
            } catch (...) {
            }
        }
        delete deferred;
    }
    static void free_excess(std::vector<void*>& excess) noexcept {
        if (excess.empty()) return;
        detail::ensure_for_destroy();
        for (void* ptr : excess)
            detail::checked_destroy(cuMemFreeHost(ptr));
    }

public:
    class Lease {
    public:
        Lease() = default;
        Lease(PinnedHostBuffer<T>&& buffer, size_t block_bytes,
              std::weak_ptr<Impl> pool)
            : buffer_(std::move(buffer)), block_bytes_(block_bytes),
              pool_(std::move(pool)) {}
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        Lease(Lease&& other) noexcept
            : buffer_(std::move(other.buffer_)),
              block_bytes_(other.block_bytes_),
              pool_(std::move(other.pool_)),
              inflight_stream_(other.inflight_stream_),
              inflight_keepalive_(std::move(other.inflight_keepalive_)),
              has_inflight_(other.has_inflight_) {
            other.block_bytes_ = 0;
            other.has_inflight_ = false;
        }
        Lease& operator=(Lease&& other) noexcept {
            if (this != &other) {
                return_to_pool();
                buffer_ = std::move(other.buffer_);
                block_bytes_ = other.block_bytes_;
                pool_ = std::move(other.pool_);
                inflight_stream_ = other.inflight_stream_;
                inflight_keepalive_ = std::move(other.inflight_keepalive_);
                has_inflight_ = other.has_inflight_;
                other.block_bytes_ = 0;
                other.has_inflight_ = false;
            }
            return *this;
        }
        ~Lease() { return_to_pool(); }

        T* data() noexcept { return buffer_.data(); }
        const T* data() const noexcept { return buffer_.data(); }
        T& operator[](size_t idx) { return buffer_[idx]; }
        const T& operator[](size_t idx) const { return buffer_[idx]; }
        size_t size() const noexcept { return buffer_.size(); }
        explicit operator bool() const noexcept {
            return static_cast<bool>(buffer_);
        }

        // 标记本块正在 stream 上 DMA：析构自动延迟回收（见类注释）。
        // stream=nullptr 表示 legacy 队列。重复标记以最后一次为准——
        // 多 stream 使用时须标记最后使用的 stream，或逐个 return_after
        // 前自行同步其余 stream。
        // 裸句柄重载契约: 调用方保证该 CUstream 在归还完成（析构延迟
        // 回收回调跑完）前不被 cuStreamDestroy；做不到请用对象重载，
        // 它保活底层 stream 到归还完成，CudaStream 对象可先销毁。
        void mark_inflight(CUstream stream) noexcept {
            inflight_stream_ = stream;
            inflight_keepalive_.reset();
            has_inflight_ = true;
        }
        void mark_inflight(const CudaStream& stream) {
            if (!stream.valid())
                throw std::invalid_argument(
                    "FlowCoro CUDA mark_inflight on moved-from CudaStream");
            inflight_stream_ = stream.get();
            inflight_keepalive_ = stream.keepalive();
            has_inflight_ = true;
        }
        // 调用方已自行同步完成时清除标记，析构即刻回池。
        void clear_inflight() noexcept {
            has_inflight_ = false;
            inflight_keepalive_.reset();
        }

        // 立即按 stream 顺序延迟归还，lease 变空。失败抛错且 lease
        // 仍持有块（不静默丢块、不在 DMA 中复用）。
        // 裸句柄重载契约同 mark_inflight: stream 须活到归还回调跑完。
        void return_after(CUstream stream) {
            return_after(stream, nullptr);
        }
        // 对象重载保活 stream 到归还回调完成，对象可随即销毁。
        void return_after(const CudaStream& stream) {
            if (!stream.valid())
                throw std::invalid_argument(
                    "FlowCoro CUDA return_after on moved-from CudaStream");
            return_after(stream.get(), stream.keepalive());
        }

    private:
        void return_after(CUstream stream,
                          std::shared_ptr<void> keepalive) {
            if (!buffer_.data() || block_bytes_ == 0) return;
            CUresult err = defer_return(stream, std::move(keepalive));
            if (err != CUDA_SUCCESS) {
                throw std::runtime_error(
                    "FlowCoro CUDA pinned lease return_after failed with "
                    "error code " +
                    std::to_string(err));
            }
            inflight_keepalive_.reset();
        }
        // 即刻回池（调用方保证 DMA 已完成）。
        void return_immediate() noexcept {
            try {
                if (auto impl = pool_.lock()) {
                    std::lock_guard<std::mutex> lock(impl->mutex);
                    if (impl->cached_bytes + block_bytes_ <=
                        impl->max_cached_bytes) {
                        impl->free_blocks.emplace_back(buffer_.release(),
                                                       block_bytes_);
                        impl->cached_bytes += block_bytes_;
                        block_bytes_ = 0;
                        has_inflight_ = false;
                        inflight_keepalive_.reset();
                        return;
                    }
                }
            } catch (...) {
                // noexcept 边界收口: 入表失败故意泄漏并记账，不 terminate。
                detail::checked_destroy(CUDA_ERROR_UNKNOWN);
                buffer_.release();
                block_bytes_ = 0;
                has_inflight_ = false;
                inflight_keepalive_.reset();
                return;
            }
            buffer_.reset();
            block_bytes_ = 0;
            has_inflight_ = false;
            inflight_keepalive_.reset();
        }
        // stream 顺序延迟归还。成功返回 SUCCESS 且 lease 变空；失败
        // 返回错误码且 lease 仍持有块，由调用方决定抛错或泄漏记账。
        CUresult defer_return(CUstream stream,
                              std::shared_ptr<void> keepalive) noexcept {
            try {
                return defer_return_inner(stream, std::move(keepalive));
            } catch (...) {
                // noexcept 边界收口: 显式失败，lease 仍持有块。
                return CUDA_ERROR_UNKNOWN;
            }
        }
        CUresult defer_return_inner(CUstream stream,
                                    std::shared_ptr<void> keepalive) {
            auto impl = pool_.lock();
            if (!impl) {
                // 池已亡：等 stream 排空后直接释放。
                CUresult err = cuStreamSynchronize(stream);
                if (err != CUDA_SUCCESS) return err;
                buffer_.reset();
                block_bytes_ = 0;
                has_inflight_ = false;
                inflight_keepalive_.reset();
                return CUDA_SUCCESS;
            }
            DeferredReturn* deferred = nullptr;
            try {
                deferred = new DeferredReturn{impl, buffer_.data(),
                                              block_bytes_,
                                              std::move(keepalive)};
            } catch (...) {
                deferred = nullptr; // 走同步退化路径
            }
            if (deferred) {
                {
                    std::lock_guard<std::mutex> lock(impl->mutex);
                    impl->pending_bytes += block_bytes_;
                }
                CUresult err = cuLaunchHostFunc(
                    stream, &PinnedHostBufferPool::deferred_return_callback,
                    deferred);
                if (err == CUDA_SUCCESS) {
                    buffer_.release();
                    block_bytes_ = 0;
                    has_inflight_ = false;
                    inflight_keepalive_.reset();
                    return CUDA_SUCCESS;
                }
                {
                    std::lock_guard<std::mutex> lock(impl->mutex);
                    impl->pending_bytes -= block_bytes_;
                }
                delete deferred;
            }
            // 入队失败/分配失败: 同步 stream 后即刻归还（阻塞但安全）。
            CUresult err = cuStreamSynchronize(stream);
            if (err != CUDA_SUCCESS) return err;
            return_immediate();
            return CUDA_SUCCESS;
        }
        void return_to_pool() noexcept {
            if (!buffer_.data() || block_bytes_ == 0) return;
            if (has_inflight_) {
                CUresult err = defer_return(inflight_stream_,
                                            inflight_keepalive_);
                if (err != CUDA_SUCCESS) {
                    // 析构不能抛、不能在 DMA 中复用/释放：故意泄漏并记账。
                    detail::checked_destroy(err);
                    buffer_.release();
                    block_bytes_ = 0;
                    has_inflight_ = false;
                    inflight_keepalive_.reset();
                }
                return;
            }
            return_immediate();
        }
        PinnedHostBuffer<T> buffer_;
        size_t block_bytes_{0};
        std::weak_ptr<Impl> pool_;
        CUstream inflight_stream_{nullptr};
        std::shared_ptr<void> inflight_keepalive_;
        bool has_inflight_{false};
    };

    explicit PinnedHostBufferPool(
        size_t max_cached_bytes = 64ull * 1024 * 1024)
        : impl_(std::make_shared<Impl>(max_cached_bytes)) {}

    Lease acquire(size_t count) {
        if (count == 0) return Lease{};
        const size_t need = detail::checked_bytes(count, sizeof(T));
        promote_deferred();
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            // best-fit: 找能装下 need 的最小空闲块，避免大块被小请求占掉。
            auto best = impl_->free_blocks.end();
            for (auto it = impl_->free_blocks.begin();
                 it != impl_->free_blocks.end(); ++it) {
                if (it->second >= need &&
                    (best == impl_->free_blocks.end() ||
                     it->second < best->second)) {
                    best = it;
                }
            }
            if (best != impl_->free_blocks.end()) {
                void* ptr = best->first;
                size_t block_bytes = best->second;
                impl_->free_blocks.erase(best);
                impl_->cached_bytes -= block_bytes;
                ++impl_->hits;
                PinnedHostBuffer<T> buffer;
                buffer.reset(static_cast<T*>(ptr), count);
                return Lease(std::move(buffer), block_bytes, impl_);
            }
            ++impl_->misses;
        }
        PinnedHostBuffer<T> buffer(count); // 池外分配，锁外进行
        return Lease(std::move(buffer), need, impl_);
    }

    size_t cached_bytes() const {
        promote_deferred();
        std::lock_guard<std::mutex> lock(impl_->mutex);
        return impl_->cached_bytes;
    }
    // 延迟归还中（stream 未排空或未提升）的字节数，不含已缓存块。
    size_t pending_bytes() const {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        return impl_->pending_bytes;
    }
    size_t hits() const {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        return impl_->hits;
    }
    size_t misses() const {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        return impl_->misses;
    }

private:
    void promote_deferred() const {
        std::vector<void*> excess;
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            excess = impl_->promote_locked();
        }
        free_excess(excess);
    }
    std::shared_ptr<Impl> impl_;
};
namespace detail {
inline void validate_copy(const void* host_ptr, CUdeviceptr device_ptr,
                          size_t bytes) {
    if (bytes > 0 && (!host_ptr || !device_ptr)) {
        throw std::invalid_argument(
            "FlowCoro CUDA async_copy: null pointer with non-zero count");
    }
}
} // namespace detail

/**
 * @brief 异步 Host-to-Device DMA 拷贝，返回 Awaiter 支持 co_await 挂起。
 * 注意: 拷贝在调用时即入队，co_await 只是等它完成；src_host 须为
 * pinned 内存才是真异步，pageable 内存驱动会走 staging 同步路径。
 * 入队后到等待完成前，src_host 不得被改写/释放。
 * stream=nullptr 入队 legacy 队列且 awaiter 真等 legacy 排空；
 * moved-from CudaStream 对象重载抛 invalid_argument，不入队。
 */
template <typename T>
inline CudaStreamAwaiter async_copy_h2d(CUstream stream, CUdeviceptr dst_device,
                                        const T* src_host, size_t count) {
    const size_t bytes = detail::checked_bytes(count, sizeof(T));
    detail::validate_copy(src_host, dst_device, bytes);
    if (bytes > 0) {
        FLOWCORO_CUDA_CHECK(
            cuMemcpyHtoDAsync(dst_device, src_host, bytes, stream));
    }
    return CudaStreamAwaiter(stream);
}

template <typename T>
inline CudaStreamAwaiter async_copy_h2d(const CudaStream& stream,
                                        CUdeviceptr dst_device,
                                        const T* src_host, size_t count) {
    if (!stream.valid())
        throw std::invalid_argument(
            "FlowCoro CUDA async_copy_h2d on moved-from CudaStream");
    CudaStreamAwaiter awaiter =
        async_copy_h2d(stream.get(), dst_device, src_host, count);
    awaiter.set_keepalive(stream.keepalive());
    return awaiter;
}

/**
 * @brief 异步 Device-to-Host DMA 拷贝，返回 Awaiter 支持 co_await 挂起。
 * dst_host 须为 pinned 内存才是真异步；等待完成前不得读/释放 dst_host。
 */
template <typename T>
inline CudaStreamAwaiter async_copy_d2h(CUstream stream, T* dst_host,
                                        CUdeviceptr src_device, size_t count) {
    const size_t bytes = detail::checked_bytes(count, sizeof(T));
    detail::validate_copy(dst_host, src_device, bytes);
    if (bytes > 0) {
        FLOWCORO_CUDA_CHECK(
            cuMemcpyDtoHAsync(dst_host, src_device, bytes, stream));
    }
    return CudaStreamAwaiter(stream);
}

template <typename T>
inline CudaStreamAwaiter async_copy_d2h(const CudaStream& stream,
                                        T* dst_host, CUdeviceptr src_device,
                                        size_t count) {
    if (!stream.valid())
        throw std::invalid_argument(
            "FlowCoro CUDA async_copy_d2h on moved-from CudaStream");
    CudaStreamAwaiter awaiter =
        async_copy_d2h(stream.get(), dst_host, src_device, count);
    awaiter.set_keepalive(stream.keepalive());
    return awaiter;
}

} // namespace flowcoro::cuda
