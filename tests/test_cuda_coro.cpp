#include "flowcoro/cuda.h"
#include "flowcoro/task.h"
#include "flowcoro/sync_wait.h"
#include <atomic>
#include <cassert>
#include <chrono>
#include <iostream>
#include <limits>
#include <thread>

using namespace flowcoro;
using namespace flowcoro::cuda;

static std::atomic<int> g_checks{0};
#define CHECK(cond) do { \
    ++g_checks; \
    if (!(cond)) { \
        std::cerr << "CHECK failed: " #cond " at line " << __LINE__ << "\n"; \
        std::abort(); \
    } \
} while (0)

// 让 stream 真忙起来: 入队一个睡 60ms 的 host func。
// 真 GPU 与 stub 下语义一致（host func 按 stream 顺序执行），
// 这样 co_await 必须真挂起，而不是 await_ready 直接放行。
static std::atomic<bool> g_host_func_done{false};
static void CUDA_CB slow_host_func(void*) {
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    g_host_func_done.store(true);
}

static Task<int> run_cuda_async_coro() {
    CudaStream stream;
    CHECK(stream.is_done());

    // 原生语法糖 + 函数式调用（空 stream，应立即完成）
    co_await stream;
    co_await await_stream(stream);

    // 真挂起路径: stream 忙 60ms，co_await 必须等 host func 跑完才 resume
    g_host_func_done.store(false);
    FLOWCORO_CUDA_CHECK(
        cuLaunchHostFunc(stream.get(), &slow_host_func, nullptr));
    CHECK(!stream.is_done());
    auto t0 = std::chrono::steady_clock::now();
    co_await await_stream(stream);
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - t0)
                       .count();
    CHECK(g_host_func_done.load());
    CHECK(elapsed >= 40); // 没等满就 resume = 挂起语义坏了
    CHECK(stream.is_done());

    // Event 等待: 两条路径（stream host-func / 等待线程）
    {
        CudaEvent event;
        event.record(stream);
        co_await await_event(event, stream);
        CHECK(event.is_done());
    }
    {
        CudaEvent event;
        event.record(stream);
        co_await await_event(event);
        CHECK(event.is_done());
    }

    // 异构 DMA 锁页内存与显存双向传输协程流水线
    const size_t N = 512;
    PinnedHostBuffer<float> h_in(N);
    PinnedHostBuffer<float> h_out(N);
    DeviceBuffer<float> d_buf(N);
    CHECK(h_in.size() == N && d_buf.bytes() == N * sizeof(float));

    for (size_t i = 0; i < N; ++i) {
        h_in[i] = static_cast<float>(i) * 2.5f + 1.0f;
        h_out[i] = 0.0f;
    }

    co_await async_copy_h2d(stream, d_buf, h_in.data(), N);
    co_await async_copy_d2h(stream, h_out.data(), d_buf, N);
    for (size_t i = 0; i < N; ++i) CHECK(h_out[i] == h_in[i]);

    // 零长度拷贝不入队、不抛
    co_await async_copy_h2d<float>(stream, 0, nullptr, 0);

    co_return 42;
}

// 错误显式传播: 空指针非零拷贝 / 尺寸溢出必须抛，不能静默。
static Task<int> run_error_paths() {
    CudaStream stream;
    int caught = 0;
    try {
        co_await async_copy_h2d<float>(stream, 0, nullptr, 16);
    } catch (const std::invalid_argument&) {
        ++caught;
    }
    try {
        DeviceBuffer<double> huge(
            std::numeric_limits<size_t>::max() / 2);
        (void)huge;
    } catch (const std::length_error&) {
        ++caught;
    }
    try {
        PinnedHostBuffer<double> huge(
            std::numeric_limits<size_t>::max() / 2);
        (void)huge;
    } catch (const std::length_error&) {
        ++caught;
    }
    co_return caught;
}

static void run_pool_checks() {
    PinnedHostBufferPool<float> pool;
    const float* first_ptr = nullptr;
    {
        auto lease = pool.acquire(1024);
        CHECK(lease.size() == 1024);
        lease[0] = 3.25f;
        first_ptr = lease.data();
    } // 归还
    CHECK(pool.cached_bytes() == 1024 * sizeof(float));
    CHECK(pool.misses() == 1 && pool.hits() == 0);
    {
        auto lease = pool.acquire(512); // best-fit 复用同一块
        CHECK(lease.data() == first_ptr);
        CHECK(pool.hits() == 1);
    }
    // 池先亡、lease 后亡: 不崩、不 double-free
    PinnedHostBufferPool<float>::Lease orphan;
    {
        PinnedHostBufferPool<float> short_pool;
        orphan = short_pool.acquire(256);
        orphan[0] = 1.5f;
    }
    CHECK(orphan[0] == 1.5f);
    orphan = PinnedHostBufferPool<float>::Lease{};

    // 超上限不缓存
    PinnedHostBufferPool<float> tiny_pool(1024);
    {
        auto lease = tiny_pool.acquire(4096);
        CHECK(lease.size() == 4096);
    }
    CHECK(tiny_pool.cached_bytes() == 0);
}

int main() {
    std::cout << "[FlowCoro CUDA] Testing C++20 CUDA Stream & DMA "
                 "Coroutine Awaiter...\n";
#if FLOWCORO_CUDA_HAS_DRIVER_HEADER
    std::cout << "  driver header: real <cuda.h>\n";
#else
    std::cout << "  driver header: none (host stub opt-in via FLOWCORO_CUDA_HOST_STUB; logic only, no GPU)\n";
#endif
    if (!cuda_available()) {
        std::cout << "[SKIP] no CUDA device available, error code "
                  << cuda_init_error() << "\n";
        return 0;
    }
    int result = sync_wait(run_cuda_async_coro());
    CHECK(result == 42);
    int errors = sync_wait(run_error_paths());
    CHECK(errors == 3);
    run_pool_checks();
    std::cout << "[PASS] FlowCoro native CUDA coroutine awaiter passed! ("
              << g_checks.load() << " checks)\n";
    return 0;
}
