#include "flowcoro/cuda.h"
#include "flowcoro/task.h"
#include "flowcoro/sync_wait.h"
#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>

using namespace flowcoro;
using namespace flowcoro::cuda;

// P2-15: 裸句柄转换必须 explicit，moved-from 不能隐式洗成 legacy/空句柄。
static_assert(!std::is_convertible_v<CudaStream, CUstream>);
static_assert(!std::is_convertible_v<CudaEvent, CUevent>);
static_assert(!std::is_convertible_v<DeviceBuffer<float>, CUdeviceptr>);
static_assert(std::is_constructible_v<CUstream, CudaStream>);

// 诚实计数: 一次 CHECK = 一条独立断言。512 元素回环只算一条
// （先数 mismatch 再 CHECK），不再注水成 512 checks。
static std::atomic<int> g_checks{0};
#define CHECK(cond) do { \
    ++g_checks; \
    if (!(cond)) { \
        std::cerr << "CHECK failed: " #cond " at line " << __LINE__ << "\n"; \
        std::abort(); \
    } \
} while (0)

static long long elapsed_ms(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - t0)
        .count();
}

// 让 stream 真忙起来: 入队一个睡 delay_ms 的 host func，置 flag。
// 真 GPU 与 stub 下语义一致（host func 按 stream 顺序执行），
// 这样 co_await 必须真挂起，而不是 await_ready 直接放行。
struct SlowJob {
    std::atomic<bool> done{false};
    int delay_ms{60};
};
static void CUDA_CB slow_host_func(void* user_data) {
    auto* job = static_cast<SlowJob*>(user_data);
    std::this_thread::sleep_for(std::chrono::milliseconds(job->delay_ms));
    job->done.store(true);
}

static Task<int> run_cuda_async_coro() {
    CudaStream stream;
    CHECK(stream.valid());
    CHECK(stream.is_done());

    // 原生语法糖 + 函数式调用（空 stream，应立即完成）
    co_await stream;
    co_await await_stream(stream);

    // 真挂起路径: stream 忙 60ms，co_await 必须等 host func 跑完才 resume
    SlowJob job;
    FLOWCORO_CUDA_CHECK(
        cuLaunchHostFunc(stream.get(), &slow_host_func, &job));
    CHECK(!stream.is_done());
    auto t0 = std::chrono::steady_clock::now();
    co_await await_stream(stream);
    CHECK(job.done.load());
    CHECK(elapsed_ms(t0) >= 40); // 没等满就 resume = 挂起语义坏了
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

    co_await async_copy_h2d(stream, d_buf.get(), h_in.data(), N);
    co_await async_copy_d2h(stream, h_out.data(), d_buf.get(), N);
    size_t mismatches = 0;
    for (size_t i = 0; i < N; ++i)
        if (h_out[i] != h_in[i]) ++mismatches;
    CHECK(mismatches == 0); // 512 元素回环 = 一条断言

    // 零长度拷贝不入队、不抛
    co_await async_copy_h2d<float>(stream, 0, nullptr, 0);

    co_return 42;
}

// 跨 stream await_event: event 记在慢 stream A 上，在 stream B 上等。
// stub cuStreamWaitEvent 若是空操作，这里会提前 resume（评审复现
// 2ms vs 200ms）；同 stream 等待盖不住这个洞，必须跨 stream 测。
static Task<int> run_cross_stream_event() {
    CudaStream stream_a;
    CudaStream stream_b;
    SlowJob job;
    job.delay_ms = 120;
    FLOWCORO_CUDA_CHECK(
        cuLaunchHostFunc(stream_a.get(), &slow_host_func, &job));
    CudaEvent event;
    event.record(stream_a);
    CHECK(!event.is_done());
    auto t0 = std::chrono::steady_clock::now();
    co_await await_event(event, stream_b);
    CHECK(job.done.load());
    CHECK(elapsed_ms(t0) >= 90);
    CHECK(event.is_done());
    co_return 1;
}

// legacy stream（裸 nullptr）是真队列: 入队慢工作后 await nullptr
// 必须真等；async_copy(nullptr) 入队 legacy 且 awaiter 等它排空，
// 不能 DMA 在飞就返回（旧版 await_ready=true 假完成）。
static Task<int> run_legacy_stream() {
    SlowJob job;
    FLOWCORO_CUDA_CHECK(cuLaunchHostFunc(nullptr, &slow_host_func, &job));
    auto t0 = std::chrono::steady_clock::now();
    co_await await_stream(nullptr);
    CHECK(job.done.load());
    CHECK(elapsed_ms(t0) >= 40);

    const size_t N = 64;
    PinnedHostBuffer<float> h_in(N);
    PinnedHostBuffer<float> h_out(N);
    DeviceBuffer<float> d_buf(N);
    for (size_t i = 0; i < N; ++i) {
        h_in[i] = static_cast<float>(i) + 0.5f;
        h_out[i] = 0.0f;
    }
    SlowJob blocker; // 堵住 legacy 队列，拷贝排在其后
    FLOWCORO_CUDA_CHECK(
        cuLaunchHostFunc(nullptr, &slow_host_func, &blocker));
    co_await async_copy_h2d(nullptr, d_buf.get(), h_in.data(), N);
    CHECK(blocker.done.load()); // 拷贝等完说明 legacy 队列真排空了
    co_await async_copy_d2h(nullptr, h_out.data(), d_buf.get(), N);
    size_t mismatches = 0;
    for (size_t i = 0; i < N; ++i)
        if (h_out[i] != h_in[i]) ++mismatches;
    CHECK(mismatches == 0);
    co_return 1;
}

// moved-from / 空 event 统一契约: is_done=false，synchronize/record/
// co_await/async_copy 全部显式抛错，不假完成、不静默退化 legacy。
static Task<int> run_moved_from_contract() {
    int caught = 0;
    CudaStream stream;
    CudaStream moved_stream = std::move(stream);
    CHECK(!stream.valid());
    CHECK(!stream.is_done());
    CHECK(moved_stream.valid());
    try {
        stream.synchronize();
    } catch (const std::runtime_error&) {
        ++caught;
    }
    try {
        co_await await_stream(stream);
    } catch (const std::runtime_error&) {
        ++caught;
    }
    CudaEvent event;
    try {
        event.record(stream);
    } catch (const std::runtime_error&) {
        ++caught;
    }
    float host_value = 1.0f;
    DeviceBuffer<float> d_buf(1);
    try {
        auto awaiter = async_copy_h2d(stream, d_buf.get(), &host_value, 1);
        (void)awaiter;
    } catch (const std::invalid_argument&) {
        ++caught;
    }

    CudaEvent moved_event = std::move(event);
    CHECK(!event.valid());
    CHECK(!event.is_done());
    CHECK(moved_event.valid());
    try {
        event.synchronize();
    } catch (const std::runtime_error&) {
        ++caught;
    }
    try {
        event.record(moved_stream);
    } catch (const std::runtime_error&) {
        ++caught;
    }
    try {
        co_await await_event(event);
    } catch (const std::runtime_error&) {
        ++caught;
    }
    try {
        co_await await_event(nullptr); // 裸空 event 无效，抛错不假完成
    } catch (const std::runtime_error&) {
        ++caught;
    }
    co_return caught; // 期望 8
}

// keepalive 承诺: awaiter 造好后销毁 CudaStream/CudaEvent 对象本身，
// 等待仍须完成（底层句柄被 awaiter 保活）。ASan 下若保活失效，
// await_ready/await_suspend 会读已释放句柄。
static Task<int> run_keepalive() {
    SlowJob job;
    std::optional<CudaStreamAwaiter> stream_awaiter;
    {
        CudaStream stream;
        FLOWCORO_CUDA_CHECK(
            cuLaunchHostFunc(stream.get(), &slow_host_func, &job));
        stream_awaiter.emplace(await_stream(stream));
    } // CudaStream 对象销毁，句柄靠 awaiter 保活
    auto t0 = std::chrono::steady_clock::now();
    co_await std::move(*stream_awaiter);
    CHECK(job.done.load());
    CHECK(elapsed_ms(t0) >= 40);

    SlowJob job2;
    std::optional<CudaEventAwaiter> event_awaiter;
    {
        CudaStream stream;
        CudaEvent event;
        FLOWCORO_CUDA_CHECK(
            cuLaunchHostFunc(stream.get(), &slow_host_func, &job2));
        event.record(stream);
        event_awaiter.emplace(await_event(event, stream));
    } // stream 与 event 对象都销毁
    co_await std::move(*event_awaiter);
    CHECK(job2.done.load());
    co_return 1;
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

// complete() 派发失败传导: 注入 schedule 恒失败，协程仍须被兜底
// resume（旧版忽略返回值 = 静默永久挂死），且失败计数 +1。
static std::atomic<int> g_schedule_hook_calls{0};
static bool failing_schedule_hook(std::coroutine_handle<>) {
    g_schedule_hook_calls.fetch_add(1);
    return false;
}
static bool counting_schedule_hook(std::coroutine_handle<>) {
    g_schedule_hook_calls.fetch_add(1);
    return true;
}
static Task<int> run_schedule_failure_fallback() {
    CudaStream stream;
    SlowJob job;
    FLOWCORO_CUDA_CHECK(
        cuLaunchHostFunc(stream.get(), &slow_host_func, &job));
    co_await await_stream(stream);
    CHECK(job.done.load());
    co_return 7;
}

static void run_complete_arbitration_checks() {
    using cuda::detail::AwaitState;
    // 已挂起（phase=1）后 complete 两次: 只派发一次 resume。
    g_schedule_hook_calls.store(0);
    cuda::detail::schedule_hook_slot().store(&counting_schedule_hook);
    auto* state = new AwaitState();
    state->handle = std::noop_coroutine();
    state->phase.store(1);
    state->complete();
    state->complete(); // 重复完成必须是 no-op
    CHECK(g_schedule_hook_calls.load() == 1);
    state->release();
    // 未挂起（phase=0）先完成: 不派发，挂起方同步继续。
    auto* early = new AwaitState();
    early->handle = std::noop_coroutine();
    early->complete();
    CHECK(g_schedule_hook_calls.load() == 1);
    early->release();
    cuda::detail::schedule_hook_slot().store(nullptr);
}

static void run_pool_checks() {
    PinnedHostBufferPool<float> pool;
    const float* first_ptr = nullptr;
    {
        auto lease = pool.acquire(1024);
        CHECK(lease.size() == 1024);
        lease[0] = 3.25f;
        first_ptr = lease.data();
    } // 未标记归还: 即刻回池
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

// Pinned 池延迟回收: mark_inflight 后析构，stream 未排空前块不得被
// 复用（旧契约靠调用方自觉，析构回池对 DMA 零感知 = 静默数据损坏）。
static void run_pool_deferred_checks() {
    CudaStream stream;
    PinnedHostBufferPool<float> pool;
    const float* inflight_ptr = nullptr;
    SlowJob job;
    job.delay_ms = 80;
    {
        auto lease = pool.acquire(1024);
        inflight_ptr = lease.data();
        FLOWCORO_CUDA_CHECK(
            cuLaunchHostFunc(stream.get(), &slow_host_func, &job));
        lease.mark_inflight(stream);
    } // 析构走延迟回收，块排在慢工作之后才可复用
    CHECK(pool.pending_bytes() == 1024 * sizeof(float));
    CHECK(pool.cached_bytes() == 0);
    auto lease2 = pool.acquire(1024);
    CHECK(lease2.data() != inflight_ptr); // DMA 在飞的块绝不复用
    CHECK(pool.misses() == 2);
    stream.synchronize();
    CHECK(job.done.load());
    CHECK(pool.cached_bytes() == 1024 * sizeof(float)); // 提升进空闲表
    CHECK(pool.pending_bytes() == 0);
    auto lease3 = pool.acquire(1024);
    CHECK(lease3.data() == inflight_ptr); // 排空后才复用同一块
    CHECK(pool.hits() == 1);
    lease2 = PinnedHostBufferPool<float>::Lease{};
    lease3 = PinnedHostBufferPool<float>::Lease{};

    // return_after 显式延迟归还，同样不得提前复用。
    SlowJob job2;
    job2.delay_ms = 80;
    auto lease4 = pool.acquire(1024);
    const float* ptr4 = lease4.data();
    FLOWCORO_CUDA_CHECK(
        cuLaunchHostFunc(stream.get(), &slow_host_func, &job2));
    lease4.return_after(stream);
    CHECK(!lease4); // 归还后 lease 变空
    CHECK(pool.pending_bytes() == 1024 * sizeof(float));
    auto lease5 = pool.acquire(1024);
    CHECK(lease5.data() != ptr4);
    stream.synchronize();
    CHECK(job2.done.load());
    lease5 = PinnedHostBufferPool<float>::Lease{};
}

// stub destroy 不排空: 销毁带慢工作的 stream 立即返回（真驱动语义），
// 已入队工作继续跑完。旧版 destroy 同步排空掩盖「没同步就销毁」。
static void run_destroy_not_draining_checks() {
    CUstream raw = nullptr;
    FLOWCORO_CUDA_CHECK(cuStreamCreate(&raw, CU_STREAM_NON_BLOCKING));
    SlowJob job;
    job.delay_ms = 80;
    FLOWCORO_CUDA_CHECK(cuLaunchHostFunc(raw, &slow_host_func, &job));
    auto t0 = std::chrono::steady_clock::now();
    FLOWCORO_CUDA_CHECK(cuStreamDestroy(raw));
    CHECK(elapsed_ms(t0) < 40); // 没等慢工作就返回
    CHECK(!job.done.load());
    for (int i = 0; i < 200 && !job.done.load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(job.done.load()); // 已入队工作在销毁后仍跑完
}

// 析构线程无 context: 在全新线程销毁 stream/event/buffer，析构须先
// 绑 context 再销毁，失败计数不变；记账机制本身单独验一条。
static void run_destroy_thread_checks() {
    auto* stream = new CudaStream();
    auto* event = new CudaEvent();
    auto* device = new DeviceBuffer<float>(16);
    auto* pinned = new PinnedHostBuffer<float>(16);
    const long long before = cuda_destroy_error_count();
    std::thread([stream, event, device, pinned]() {
        delete stream;
        delete event;
        delete device;
        delete pinned;
    }).join();
    CHECK(cuda_destroy_error_count() == before);
    cuda::detail::checked_destroy(CUDA_ERROR_INVALID_VALUE);
    CHECK(cuda_destroy_error_count() == before + 1);
    CHECK(cuda_last_destroy_error() == CUDA_ERROR_INVALID_VALUE);
}

// P1-7: mark_inflight(const CudaStream&) 必须保活 stream 到归还完成。
// stream 对象先于 lease 销毁时，lease 析构的延迟归还仍排在真 stream
// 上（旧版只存裸句柄 = 析构归还 UAF，ASan 实锤）。
static bool wait_until_cached(PinnedHostBufferPool<float>& pool, size_t bytes,
                              int timeout_ms) {
    for (int waited = 0; waited < timeout_ms; waited += 5) {
        if (pool.cached_bytes() >= bytes) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pool.cached_bytes() >= bytes;
}
static void run_lease_keepalive_checks() {
    PinnedHostBufferPool<float> pool;
    const float* inflight_ptr = nullptr;
    SlowJob job;
    job.delay_ms = 80;
    {
        auto lease = pool.acquire(1024);
        inflight_ptr = lease.data();
        {
            CudaStream stream;
            FLOWCORO_CUDA_CHECK(
                cuLaunchHostFunc(stream.get(), &slow_host_func, &job));
            lease.mark_inflight(stream);
        } // CudaStream 对象销毁，底层 stream 靠 lease 保活
    } // lease 析构: 延迟归还排在保活的 stream 上，不得 UAF
    CHECK(pool.pending_bytes() == 1024 * sizeof(float));
    auto lease2 = pool.acquire(1024);
    CHECK(lease2.data() != inflight_ptr); // 未排空前不复用
    CHECK(wait_until_cached(pool, 1024 * sizeof(float), 3000));
    CHECK(job.done.load());
    CHECK(pool.pending_bytes() == 0);
    auto lease3 = pool.acquire(1024);
    CHECK(lease3.data() == inflight_ptr); // 归还完成后才复用
    lease2 = PinnedHostBufferPool<float>::Lease{};
    lease3 = PinnedHostBufferPool<float>::Lease{};

    // return_after(const CudaStream&) 同样保活到回调归还完成。
    PinnedHostBufferPool<float> pool2;
    SlowJob job2;
    job2.delay_ms = 80;
    auto lease4 = pool2.acquire(1024);
    {
        CudaStream stream;
        FLOWCORO_CUDA_CHECK(
            cuLaunchHostFunc(stream.get(), &slow_host_func, &job2));
        lease4.return_after(stream);
    } // stream 对象销毁，回调归还前底层 stream 仍保活
    CHECK(pool2.pending_bytes() == 1024 * sizeof(float));
    CHECK(wait_until_cached(pool2, 1024 * sizeof(float), 3000));
    CHECK(job2.done.load());
    CHECK(pool2.pending_bytes() == 0);
}

// P2-15 stub event 世代: wait 快照的是入队时的 record 世代，之后
// re-record 到快 stream 提前完成不得释放先前的 wait（旧版单 bool
// 被第二次 record 置 true，先前 wait 提前 resume）。
static void run_event_rerecord_generation_checks() {
    CudaStream slow_stream;
    CudaStream fast_stream;
    CudaStream waiter_stream;
    SlowJob job;
    job.delay_ms = 150;
    FLOWCORO_CUDA_CHECK(
        cuLaunchHostFunc(slow_stream.get(), &slow_host_func, &job));
    CudaEvent event;
    event.record(slow_stream); // 世代 1: 排在慢工作之后
    SlowJob wait_job;
    wait_job.delay_ms = 0;
    FLOWCORO_CUDA_CHECK(
        cuStreamWaitEvent(waiter_stream.get(), event.get(), 0));
    FLOWCORO_CUDA_CHECK(
        cuLaunchHostFunc(waiter_stream.get(), &slow_host_func, &wait_job));
    event.record(fast_stream); // 世代 2: 立即完成
    fast_stream.synchronize();
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    CHECK(!wait_job.done.load()); // 世代 2 完成不得释放世代 1 的 wait
    CHECK(!job.done.load());
    waiter_stream.synchronize();
    CHECK(job.done.load());
    CHECK(wait_job.done.load());
    CHECK(event.is_done());
}

// P2-15 noexcept 边界: schedule hook 抛异常不得穿出 complete()
// noexcept 触发 terminate，须收口为派发失败 + 兜底 resume。
static bool throwing_schedule_hook(std::coroutine_handle<>) {
    throw std::runtime_error("injected schedule failure");
}

int main(int argc, char** argv) {
    const std::string only = argc > 1 ? argv[1] : "";
    auto want = [&only](const char* name) {
        return only.empty() || only == name;
    };
    std::cout << "[FlowCoro CUDA] Testing C++20 CUDA Stream & DMA "
                 "Coroutine Awaiter...\n";
#if FLOWCORO_CUDA_HAS_DRIVER_HEADER
    std::cout << "  driver header: real <cuda.h>\n";
#else
    std::cout << "  driver header: none (host stub opt-in via FLOWCORO_CUDA_HOST_STUB; logic only, no GPU)\n";
    // ensure 不缓存瞬时失败 + 错误码不留洞（stub 注入前两次 cuInit 失败，
    // 新线程上 cuCtxSetCurrent 失败一次）。
    stub_cuinit_failures().store(2);
    CHECK(!cuda_available());
    CHECK(cuda_init_error() == CUDA_ERROR_UNKNOWN);
    CHECK(!cuda_available());
    CHECK(cuda_available());
    CHECK(cuda_init_error() == CUDA_SUCCESS);
    std::atomic<int> thread_stage{0};
    std::thread([&thread_stage]() {
        stub_cuctxsetcurrent_failures().store(1);
        bool first = ensure_cuda_initialized();
        CUresult first_error = cuda_init_error();
        bool second = ensure_cuda_initialized();
        thread_stage.store(
            (!first && first_error == CUDA_ERROR_UNKNOWN && second) ? 1 : 2);
    }).join();
    CHECK(thread_stage.load() == 1);
#endif
    if (!cuda_available()) {
        std::cout << "[SKIP] no CUDA device available, error code "
                  << cuda_init_error() << "\n";
        return 77; // ctest SKIP_RETURN_CODE: 无设备真 SKIP，不假绿
    }
    if (want("basic")) {
        CHECK(sync_wait(run_cuda_async_coro()) == 42);
        CHECK(sync_wait(run_cross_stream_event()) == 1);
        CHECK(sync_wait(run_legacy_stream()) == 1);
        CHECK(sync_wait(run_moved_from_contract()) == 8);
        CHECK(sync_wait(run_keepalive()) == 1);
        CHECK(sync_wait(run_error_paths()) == 3);
    }

    if (want("basic")) {
        run_complete_arbitration_checks();
        g_schedule_hook_calls.store(0);
        const long long schedule_failures_before =
            cuda_schedule_failure_count();
        cuda::detail::schedule_hook_slot().store(&failing_schedule_hook);
        CHECK(sync_wait(run_schedule_failure_fallback()) == 7);
        cuda::detail::schedule_hook_slot().store(nullptr);
        CHECK(g_schedule_hook_calls.load() == 1);
        CHECK(cuda_schedule_failure_count() ==
              schedule_failures_before + 1);
    }

    if (want("throwing_hook")) {
        const long long failures_before = cuda_schedule_failure_count();
        cuda::detail::schedule_hook_slot().store(&throwing_schedule_hook);
        CHECK(sync_wait(run_schedule_failure_fallback()) == 7);
        cuda::detail::schedule_hook_slot().store(nullptr);
        CHECK(cuda_schedule_failure_count() == failures_before + 1);
    }

    if (want("basic")) {
        run_pool_checks();
        run_pool_deferred_checks();
        run_destroy_not_draining_checks();
        run_destroy_thread_checks();
    }
    if (want("lease_keepalive")) run_lease_keepalive_checks();
    if (want("event_rerecord")) run_event_rerecord_generation_checks();
    std::cout << "[PASS] FlowCoro native CUDA coroutine awaiter passed! ("
              << g_checks.load() << " checks)\n";
    return 0;
}
