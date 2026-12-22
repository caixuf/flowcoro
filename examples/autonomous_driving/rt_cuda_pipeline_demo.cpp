/**
 * @file rt_cuda_pipeline_demo.cpp
 * @brief 固定节拍 rt x CUDA 管线演示: RtExecutor 周期 tick 内提交 GPU
 *        工作, co_await rt_cuda::await_stream 等完成, 帧在 executor 线程
 *        恢复 (完成回调只 post_ready, 不进线程池、不 inline resume)。
 *
 * 构建与运行:
 *   cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
 *   cmake --build build --target rt_cuda_pipeline_demo
 *   ./build/examples/autonomous_driving/rt_cuda_pipeline_demo [秒数=2] [hz=100] [--mock]
 *
 * 无 CUDA 头文件时自动走 mock 完成源并明确标注 (测的是接线与节拍,
 * 不是 GPU jitter)。有头文件但无可用 GPU 时显式报错退出, 不假跑;
 * 加 --mock 可强制 mock。
 */

#include "flowcoro/rt_cuda.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <optional>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
namespace rt = flowcoro::rt;
namespace rtc = flowcoro::rt_cuda;

namespace {

struct Pipeline {
    bool mock = true;
    CUstream stream = nullptr;
    // 真 GPU 路径的 DMA 缓冲 (mock 路径不用)。
    flowcoro::cuda::PinnedHostBuffer<float>* h_in = nullptr;
    flowcoro::cuda::DeviceBuffer<float>* d_buf = nullptr;
    std::vector<std::chrono::nanoseconds> late;
    std::atomic<int> ticks{0};
    std::atomic<int> errors{0};
};

rtc::LaunchFn mock_launcher() {
    // 模拟 1ms GPU 工作: 独立线程延迟回调, 等价于驱动通知线程。
    return [](void (*cb)(void*), void* user) -> int {
        std::thread([cb, user] {
            std::this_thread::sleep_for(1ms);
            cb(user);
        }).detach();
        return 0;
    };
}

rt::RtTask pipeline_task(Pipeline& p, std::chrono::microseconds period,
                         int total_ticks) {
    const auto origin = std::chrono::steady_clock::now();
    for (int i = 1; i <= total_ticks; ++i) {
        const auto deadline = origin + period * i;
        co_await rt::sleep_until(deadline);
        try {
            if (p.mock) {
                co_await rtc::await_stream(nullptr, mock_launcher());
            } else {
                // 提交一笔 H2D DMA 后等 stream 完成回 rt 线程。
                FLOWCORO_CUDA_CHECK(cuMemcpyHtoDAsync(
                    p.d_buf->get(), p.h_in->data(), p.h_in->bytes(),
                    p.stream));
                co_await rtc::await_stream(p.stream);
            }
        } catch (const rtc::CudaError& e) {
            std::cerr << "tick " << i << " CUDA error: " << e.what() << "\n";
            p.errors.fetch_add(1);
        }
        auto tardiness = std::chrono::steady_clock::now() - deadline;
        if (tardiness < std::chrono::nanoseconds(0))
            tardiness = std::chrono::nanoseconds(0);
        p.late.push_back(
            std::chrono::duration_cast<std::chrono::nanoseconds>(tardiness));
        p.ticks.fetch_add(1);
    }
}

} // namespace

int main(int argc, char** argv) {
    double seconds = 2.0;
    int hz = 100;
    bool force_mock = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--mock") == 0) force_mock = true;
        else if (i == 1) seconds = std::atof(argv[i]);
        else if (i == 2) hz = std::atoi(argv[i]);
    }
    if (hz <= 0) hz = 100;
    const int total_ticks = static_cast<int>(seconds * hz);
    const auto period = std::chrono::microseconds(1'000'000 / hz);

    Pipeline p;
    std::optional<flowcoro::cuda::CudaStream> stream;  // 无 CUDA 头时构造即抛, 故 optional
    flowcoro::cuda::PinnedHostBuffer<float> h_in;
    flowcoro::cuda::DeviceBuffer<float> d_buf;

    if (force_mock || !rtc::cuda_headers_available) {
        p.mock = true;
        std::cout << "[rt_cuda demo] MOCK completion source"
                  << (rtc::cuda_headers_available ? " (forced)"
                                                  : " (no CUDA headers)")
                  << " -- jitter below is wiring/beat only, NOT GPU jitter\n";
    } else {
        try {
            stream.emplace();
            h_in = flowcoro::cuda::PinnedHostBuffer<float>(4096);
            d_buf = flowcoro::cuda::DeviceBuffer<float>(4096);
        } catch (const std::exception& e) {
            std::cerr << "[rt_cuda demo] CUDA present but unusable: "
                      << e.what() << "\nRefusing to fake-run; "
                      << "rerun with --mock for wiring-only numbers.\n";
            return 1;
        }
        p.mock = false;
        p.stream = stream->get();
        p.h_in = &h_in;
        p.d_buf = &d_buf;
        std::cout << "[rt_cuda demo] real CUDA stream, H2D DMA per tick\n";
    }

    rt::RtExecutor exec;
    exec.spawn(pipeline_task(p, period, total_ticks), "rt_cuda_pipeline");
    const auto give_up = std::chrono::steady_clock::now() +
                         std::chrono::duration<double>(seconds + 5.0);
    while (!exec.is_finished() && std::chrono::steady_clock::now() < give_up) {
        exec.run();
        if (!exec.has_local_work())
            std::this_thread::sleep_for(50us);
    }
    if (!exec.is_finished()) {
        std::cerr << "[rt_cuda demo] executor did not quiesce\n";
        return 1;
    }

    const auto rep = rt::jitter_report(p.late);
    std::cout << "[rt_cuda demo] hz=" << hz << " ticks=" << p.ticks.load()
              << "/" << total_ticks << " errors=" << p.errors.load()
              << " late p50=" << rt::ns_to_ms(rep.p50) << "ms"
              << " p99=" << rt::ns_to_ms(rep.p99) << "ms"
              << " max=" << rt::ns_to_ms(rep.max) << "ms"
              << (p.mock ? " (mock)" : " (real GPU)") << "\n";
    return p.errors.load() == 0 && p.ticks.load() == total_ticks ? 0 : 1;
}
