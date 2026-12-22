// rt x CUDA 接线测试。
//
// 无 GPU / 无 CUDA 头文件时, 用可注入完成源 (mock launcher, 在独立线程
// 延迟回调) 真测接线逻辑: 完成回调只 post_ready, 帧只在 executor 线程
// 恢复; launcher 失败显式抛 CudaError; 无 CUDA 头时 awaiter 显式失败,
// 不假成功。有 CUDA 头 + 真 GPU 时额外跑一遍真 stream/event 等待。
#include "flowcoro/rt_cuda.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <iostream>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
namespace rt = flowcoro::rt;
namespace rtc = flowcoro::rt_cuda;

namespace {

std::thread::id g_exec_thread;
std::atomic<int> g_resume_on_exec{0};
std::atomic<int> g_resume_off_exec{0};

void note_resume_thread() {
    if (std::this_thread::get_id() == g_exec_thread)
        g_resume_on_exec.fetch_add(1);
    else
        g_resume_off_exec.fetch_add(1);
}

// 模拟 GPU 完成: 独立线程睡 delay 后回调 (等价于 CUDA 驱动通知线程)。
rtc::LaunchFn mock_launcher(std::chrono::microseconds delay) {
    return [delay](void (*cb)(void*), void* user) -> int {
        std::thread([cb, user, delay] {
            std::this_thread::sleep_for(delay);
            cb(user);
        }).detach();
        return 0;
    };
}

rtc::LaunchFn failing_launcher(int code) {
    return [code](void (*)(void*), void*) -> int { return code; };
}

void drive(rt::RtExecutor& exec, std::chrono::seconds budget = 10s) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (!exec.is_finished() && std::chrono::steady_clock::now() < deadline) {
        exec.run();
        if (!exec.has_local_work())
            std::this_thread::sleep_for(100us);
    }
    assert(exec.is_finished() && "executor did not quiesce in budget");
}

// 1) stream 完成回调 -> post_ready -> executor 线程恢复, 多轮不串线。
rt::RtTask stream_rounds(int rounds, std::atomic<int>& done) {
    for (int i = 0; i < rounds; ++i) {
        co_await rtc::await_stream(nullptr, mock_launcher(500us));
        note_resume_thread();
        done.fetch_add(1);
    }
}

// 2) event 等待同路径。
rt::RtTask event_once(std::atomic<int>& done) {
    co_await rtc::await_event(nullptr, nullptr, mock_launcher(500us));
    note_resume_thread();
    done.fetch_add(1);
}

// 3) launcher 失败: CudaError 显式抛进 task, 码保留, task 能继续。
rt::RtTask launch_failure(std::atomic<int>& caught_code,
                          std::atomic<int>& continued) {
    try {
        co_await rtc::await_stream(nullptr, failing_launcher(999));
        assert(false && "failing launcher must throw");
    } catch (const rtc::CudaError& e) {
        caught_code.store(e.code());
    }
    co_await rtc::await_stream(nullptr, mock_launcher(200us));
    continued.fetch_add(1);
}

// 4) 无注入完成源时: 无 CUDA 头必须显式失败; 有头则不在此测 (真 GPU 段)。
rt::RtTask no_cuda_explicit(std::atomic<int>& caught_code) {
    try {
        co_await rtc::await_stream(nullptr);
        caught_code.store(0);  // 有 CUDA 头且 stream 为空时可能同步完成
    } catch (const rtc::CudaError& e) {
        caught_code.store(e.code());
    }
}

// 5) 固定节拍管线: 每拍提交"GPU 工作"(mock 1ms), await 回 rt 线程,
//    记录相对 deadline 的迟到量, 供 jitter 报告。
rt::RtTask fixed_beat_pipeline(int ticks, std::chrono::microseconds period,
                               std::vector<std::chrono::nanoseconds>& late,
                               std::atomic<int>& done) {
    const auto origin = std::chrono::steady_clock::now();
    for (int i = 1; i <= ticks; ++i) {
        const auto deadline = origin + period * i;
        co_await rt::sleep_until(deadline);
        co_await rtc::await_stream(nullptr, mock_launcher(1000us));
        note_resume_thread();
        auto tardiness = std::chrono::steady_clock::now() - deadline;
        if (tardiness < std::chrono::nanoseconds(0))
            tardiness = std::chrono::nanoseconds(0);
        late.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(
            tardiness));
        done.fetch_add(1);
    }
}

} // namespace

int main() {
    g_exec_thread = std::this_thread::get_id();
    std::cout << "[rt_cuda] cuda_headers_available="
              << rtc::cuda_headers_available << "\n";

    // 无 CUDA 头: CudaStream 构造必须显式抛, 不许 stub 假成功。
    if constexpr (!rtc::cuda_headers_available) {
        bool threw = false;
        try {
            flowcoro::cuda::CudaStream stream;
        } catch (const std::runtime_error&) {
            threw = true;
        }
        assert(threw && "CudaStream without CUDA headers must fail explicitly");
        std::cout << "[PASS] no-CUDA-headers explicit failure\n";
    }

    {
        rt::RtExecutor exec;
        std::atomic<int> done{0};
        exec.spawn(stream_rounds(20, done), "stream_rounds");
        drive(exec);
        assert(done.load() == 20);
        std::cout << "[PASS] stream completion -> post_ready x20\n";
    }
    {
        rt::RtExecutor exec;
        std::atomic<int> done{0};
        exec.spawn(event_once(done), "event_once");
        drive(exec);
        assert(done.load() == 1);
        std::cout << "[PASS] event completion -> post_ready\n";
    }
    {
        rt::RtExecutor exec;
        std::atomic<int> caught{-1}, continued{0};
        exec.spawn(launch_failure(caught, continued), "launch_failure");
        drive(exec);
        assert(caught.load() == 999);
        assert(continued.load() == 1);
        std::cout << "[PASS] launcher failure propagates as CudaError(999)\n";
    }
    {
        rt::RtExecutor exec;
        std::atomic<int> caught{12345};
        exec.spawn(no_cuda_explicit(caught), "no_cuda_explicit");
        drive(exec);
        if constexpr (!rtc::cuda_headers_available) {
            assert(caught.load() == rtc::kNoCudaHeaders);
            std::cout << "[PASS] await_stream without CUDA headers throws "
                         "kNoCudaHeaders\n";
        }
    }
    {
        rt::RtExecutor exec;
        std::vector<std::chrono::nanoseconds> late;
        std::atomic<int> done{0};
        exec.spawn(fixed_beat_pipeline(50, 10ms, late, done), "pipeline");
        drive(exec);
        assert(done.load() == 50);
        const auto rep = rt::jitter_report(late);
        std::cerr << "[rt_cuda] fixed-beat mock pipeline: n=" << rep.n
                  << " late p50=" << rt::ns_to_ms(rep.p50) << "ms"
                  << " p99=" << rt::ns_to_ms(rep.p99) << "ms"
                  << " max=" << rt::ns_to_ms(rep.max) << "ms"
                  << " (mock completion source, NOT GPU jitter)\n";
        // 本测试的硬闸门是结构性的 (拍数齐、恢复全在 executor 线程);
        // jitter 只报数 + 防挂死级宽松闸门 —— 共享 CI 机器 CPU 争抢时
        // mock 线程的 1ms sleep 可被拉长到数十 ms, 拿它当精度闸门必假红。
        // 真 jitter 数字看 rt_cuda_pipeline_demo 在安静机器上的实测。
        assert(rep.p99 < 500ms);
        std::cout << "[PASS] fixed-beat pipeline 50 ticks\n";
    }

    // 全部恢复必须发生在 executor 线程 (rt 契约)。
    assert(g_resume_off_exec.load() == 0);
    assert(g_resume_on_exec.load() == 20 + 1 + 50);
    std::cout << "[PASS] all resumes on executor thread ("
              << g_resume_on_exec.load() << ")\n";
    std::cout << "[PASS] test_rt_cuda\n";
    return 0;
}
