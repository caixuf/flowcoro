// rt x CUDA 接线测试。
//
// 证据口径 (诚实版):
//   - 无 GPU 时用可注入完成源 (mock launcher, 独立线程延迟回调) 真测接线
//     逻辑与完成源防御: 重复/迟到/丢失回调、launcher 抛异常、request_stop
//     取消、shutdown、帧销毁后回调。mock 证明的是接线, 不是 GPU 行为。
//   - FLOWCORO_CUDA_HOST_STUB=1 构建时额外真测 host stub 队列路径:
//     对象重载 keepalive (等待中销毁 CudaStream/CudaEvent 对象)、
//     executor 线程 context 绑定。stub 证明逻辑面, 不是 GPU 行为。
//   - 真 CUDA 头 + 真 GPU 时才跑真 stream/event 段 (运行时探测
//     cuda_available()); 无 GPU 时明确 SKIP 并计数, 不宣称测过。
//   - 无 CUDA 头且无 host stub 时: awaiter 显式抛 kNoCudaHeaders(=3)。
//
// 检查方式: 真检查计数 + 失败退出码。禁止 assert —— Release/NDEBUG 下
// assert 被编译掉会让测试空心 PASS (评审共性病③)。
#include "flowcoro/rt_cuda.h"

#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
namespace rt = flowcoro::rt;
namespace rtc = flowcoro::rt_cuda;

namespace {

int g_checks = 0;
int g_failures = 0;
int g_skips = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        ++g_checks;                                                     \
        if (!(cond)) {                                                  \
            ++g_failures;                                               \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__       \
                      << " CHECK(" #cond ")\n";                         \
        }                                                               \
    } while (0)

#define SKIP(reason)                                                    \
    do {                                                                \
        ++g_skips;                                                      \
        std::cout << "[SKIP] " << reason << "\n";                       \
    } while (0)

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

// 违约 launcher: 返回 0 却永不回调 (回调丢失)。
rtc::LaunchFn lost_launcher() {
    return [](void (*)(void*), void*) -> int { return 0; };
}

bool drive(rt::RtExecutor& exec, std::chrono::milliseconds budget = 10s) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (!exec.is_finished() && std::chrono::steady_clock::now() < deadline) {
        exec.run();
        if (!exec.has_local_work())
            std::this_thread::sleep_for(100us);
    }
    return exec.is_finished();
}

// 驱动固定时长 (任务应保持 parked 时用)。
void drive_for(rt::RtExecutor& exec, std::chrono::milliseconds duration) {
    const auto deadline = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < deadline) {
        exec.run();
        if (!exec.has_local_work())
            std::this_thread::sleep_for(100us);
    }
}

bool wait_until(const std::function<bool()>& pred,
                std::chrono::milliseconds budget = 2s) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(1ms);
    }
    return pred();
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
        caught_code.store(-999);  // 不该到这
    } catch (const rtc::CudaError& e) {
        caught_code.store(e.code());
    }
    co_await rtc::await_stream(nullptr, mock_launcher(200us));
    continued.fetch_add(1);
}

// 4) 无注入完成源: 无 CUDA 头必须显式失败; 有头无 GPU 抛 init 真码。
rt::RtTask no_cuda_explicit(std::atomic<int>& caught_code) {
    try {
        co_await rtc::await_stream(nullptr);
        caught_code.store(0);
    } catch (const rtc::CudaError& e) {
        caught_code.store(e.code());
    }
}

// 5) 固定节拍管线: 每拍提交"GPU 工作"(mock 1ms), await 回 rt 线程。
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

// 6) 重复回调 (同步双调): 帧只恢复一次, 第二次计数丢弃不 double-free。
rt::RtTask duplicate_sync(std::atomic<int>& done) {
    co_await rtc::await_stream(nullptr,
                               [](void (*cb)(void*), void* user) -> int {
                                   cb(user);
                                   cb(user);  // 重复回调
                                   return 0;
                               });
    done.fetch_add(1);
}

// 7) 重复回调 (异步双调, 第二次在帧恢复后): token 已失效, stale 丢弃。
struct Latch {
    std::atomic<bool> open{false};
    void wait() const {
        while (!open.load()) std::this_thread::sleep_for(100us);
    }
};
rt::RtTask duplicate_async(std::atomic<int>& done, Latch& second_cb_gate) {
    co_await rtc::await_stream(
        nullptr, [&second_cb_gate](void (*cb)(void*), void* user) -> int {
            std::thread([cb, user, &second_cb_gate] {
                std::this_thread::sleep_for(1ms);
                cb(user);
                second_cb_gate.wait();
                cb(user);  // 帧已恢复、awaiter 已销毁后再调
            }).detach();
            return 0;
        });
    done.fetch_add(1);
}

// 8) launcher 抛异常: 原异常进 task, 完成状态不泄漏, 后续等待可用。
rt::RtTask launcher_throws(std::atomic<int>& caught,
                           std::atomic<int>& continued) {
    try {
        co_await rtc::await_stream(
            nullptr, [](void (*)(void*), void*) -> int {
                throw std::runtime_error("launcher boom");
            });
        caught.store(-1);
    } catch (const std::runtime_error& e) {
        caught.store(std::string(e.what()) == "launcher boom" ? 1 : 2);
    }
    co_await rtc::await_stream(nullptr, mock_launcher(200us));
    continued.fetch_add(1);
}

// 9) launcher 已安排回调却返回错误码 (违约): task 先拿到错误,
//    迟到回调计数丢弃, 不恢复已继续的帧。
rt::RtTask late_after_failure(std::atomic<int>& caught_code,
                              std::atomic<int>& done) {
    try {
        co_await rtc::await_stream(
            nullptr, [](void (*cb)(void*), void* user) -> int {
                std::thread([cb, user] {
                    std::this_thread::sleep_for(30ms);
                    cb(user);
                }).detach();
                return 777;  // 已安排回调却报失败
            });
        caught_code.store(-1);
    } catch (const rtc::CudaError& e) {
        caught_code.store(e.code());
    }
    done.fetch_add(1);
}

// 10) 回调丢失 + request_stop 取消: 帧以 kCancelled 唤醒, 不永久挂死。
rt::RtTask lost_then_cancelled(std::atomic<int>& caught_code) {
    try {
        co_await rtc::await_stream(nullptr, lost_launcher());
        caught_code.store(-1);
    } catch (const rtc::CudaError& e) {
        caught_code.store(e.code());
    }
}

// 11) 长等待被 shutdown 取消; 真回调之后到达按 late 丢弃。
rt::RtTask long_wait(std::atomic<int>& caught_code) {
    try {
        co_await rtc::await_stream(nullptr, mock_launcher(400ms));
        caught_code.store(0);
    } catch (const rtc::CudaError& e) {
        caught_code.store(e.code());
    }
}

// 12) 捕获取消后反复重等: shutdown 必须超时返回 false, 不假装成功。
rt::RtTask stubborn_rewait(std::atomic<int>& attempts,
                           std::atomic<bool>& give_up) {
    while (!give_up.load()) {
        try {
            co_await rtc::await_stream(nullptr, lost_launcher());
        } catch (const rtc::CudaError& e) {
            if (e.code() == rtc::kCancelled) attempts.fetch_add(1);
        }
    }
}

// 13) 等待中帧被销毁 (executor 析构兜底): 回调之后到达不碰 executor。
// latch 门控回调时机, 不靠 sleep 猜时序 (负载下 timed mock 会竞态)。
rt::RtTask abandoned_wait(std::atomic<int>& done, Latch& cb_gate) {
    co_await rtc::await_stream(
        nullptr, [&cb_gate](void (*cb)(void*), void* user) -> int {
            std::thread([cb, user, &cb_gate] {
                cb_gate.wait();
                cb(user);
            }).detach();
            return 0;
        });
    done.fetch_add(1);  // 帧已被销毁, 不应执行
}

#if defined(FLOWCORO_CUDA_HOST_STUB) && FLOWCORO_CUDA_HOST_STUB
// host stub 专用: 用阻塞 host func 把 stub stream 队列堵住,
// 制造真实的 NOT_READY 等待窗口。
struct Blocker {
    Latch gate;
    std::atomic<bool> entered{false};
};
void blocker_fn(void* user) {
    auto* b = static_cast<Blocker*>(user);
    b->entered.store(true);
    b->gate.wait();
}

rt::RtTask await_stream_obj(flowcoro::cuda::CudaStream& stream,
                            std::atomic<int>& done) {
    co_await rtc::await_stream(stream);  // 对象重载: keepalive
    note_resume_thread();
    done.fetch_add(1);
}

rt::RtTask await_event_objs(flowcoro::cuda::CudaEvent& event,
                            flowcoro::cuda::CudaStream& stream,
                            std::atomic<int>& done) {
    co_await rtc::await_event(event, stream);  // 双对象 keepalive
    done.fetch_add(1);
}
#endif

} // namespace

int main() {
    g_exec_thread = std::this_thread::get_id();
    std::cout << "[rt_cuda] cuda_headers_available="
              << rtc::cuda_headers_available
              << " host_stub_available=" << rtc::host_stub_available
              << " driver_path_available=" << rtc::driver_path_available
              << "\n";

    // 错误码表对齐: kNoCudaHeaders 与 cuda.h stub 同值 3, kCancelled
    // 为负数本地哨兵, kCudaNotReady=600。
    CHECK(rtc::kNoCudaHeaders == 3);
    CHECK(rtc::kCancelled < 0);
    CHECK(rtc::kCudaNotReady == 600);
    CHECK(rtc::inflight_count() == 0);

    if constexpr (!rtc::driver_path_available) {
        // 无 CUDA 头且无 host stub: CudaStream 构造显式抛, 不假成功。
        bool threw = false;
        try {
            flowcoro::cuda::CudaStream stream;
        } catch (const std::runtime_error&) {
            threw = true;
        }
        CHECK(threw);
        std::cout << "[PASS] no-CUDA explicit failure\n";
    }

    {
        rt::RtExecutor exec;
        std::atomic<int> done{0};
        exec.spawn(stream_rounds(20, done), "stream_rounds");
        CHECK(drive(exec));
        CHECK(done.load() == 20);
        CHECK(rtc::inflight_count() == 0);
        std::cout << "[PASS] stream completion -> post_ready x20\n";
    }
    {
        rt::RtExecutor exec;
        std::atomic<int> done{0};
        exec.spawn(event_once(done), "event_once");
        CHECK(drive(exec));
        CHECK(done.load() == 1);
        std::cout << "[PASS] event completion -> post_ready\n";
    }
    {
        const auto before = rtc::stats();
        rt::RtExecutor exec;
        std::atomic<int> caught{-1}, continued{0};
        exec.spawn(launch_failure(caught, continued), "launch_failure");
        CHECK(drive(exec));
        CHECK(caught.load() == 999);
        CHECK(continued.load() == 1);
        CHECK(rtc::stats().launcher_failures == before.launcher_failures + 1);
        CHECK(rtc::inflight_count() == 0);
        std::cout << "[PASS] launcher failure propagates as CudaError(999)\n";
    }
    {
        rt::RtExecutor exec;
        std::atomic<int> caught{12345};
        exec.spawn(no_cuda_explicit(caught), "no_cuda_explicit");
        CHECK(drive(exec));
        if constexpr (!rtc::driver_path_available) {
            CHECK(caught.load() == rtc::kNoCudaHeaders);
            std::cout << "[PASS] await_stream without CUDA throws "
                         "kNoCudaHeaders(3)\n";
        } else if constexpr (rtc::cuda_headers_available) {
            if (!flowcoro::cuda::cuda_available()) {
                // 有头无 GPU: 抛 init 真码, 不是 INVALID_CONTEXT(201) 假报错。
                CHECK(caught.load() ==
                      static_cast<int>(flowcoro::cuda::cuda_init_error()));
                CHECK(caught.load() != 201);
                std::cout << "[PASS] headers-but-no-GPU throws init error "
                          << caught.load() << " (not INVALID_CONTEXT)\n";
            } else {
                SKIP("no_cuda_explicit: real GPU present, legacy stream "
                     "query path covered by real-GPU segment");
            }
        } else {
            // host stub: legacy stream query 同步完成, 不抛错。
            CHECK(caught.load() == 0);
            std::cout << "[PASS] host-stub legacy stream completes\n";
        }
    }
    {
        rt::RtExecutor exec;
        std::vector<std::chrono::nanoseconds> late;
        std::atomic<int> done{0};
        exec.spawn(fixed_beat_pipeline(50, 10ms, late, done), "pipeline");
        CHECK(drive(exec));
        CHECK(done.load() == 50);
        const auto rep = rt::jitter_report(late);
        std::cerr << "[rt_cuda] fixed-beat mock pipeline: n=" << rep.n
                  << " late p50=" << rt::ns_to_ms(rep.p50) << "ms"
                  << " p99=" << rt::ns_to_ms(rep.p99) << "ms"
                  << " max=" << rt::ns_to_ms(rep.max) << "ms"
                  << " (mock completion source, NOT GPU jitter)\n";
        // 硬闸门结构性 (拍数齐、恢复全在 executor 线程); jitter 只报数 +
        // 防挂死级宽松闸门, 共享 CI 机器争抢时 mock sleep 可被拉长。
        CHECK(rep.p99 < 500ms);
        std::cout << "[PASS] fixed-beat pipeline 50 ticks\n";
    }

    // 重复回调同步双调: 只恢复一次, duplicate 计数 +1。
    {
        const auto before = rtc::stats();
        rt::RtExecutor exec;
        std::atomic<int> done{0};
        exec.spawn(duplicate_sync(done), "duplicate_sync");
        CHECK(drive(exec));
        CHECK(done.load() == 1);
        CHECK(rtc::stats().duplicate_callbacks ==
              before.duplicate_callbacks + 1);
        CHECK(rtc::inflight_count() == 0);
        std::cout << "[PASS] duplicate callback (sync) dropped+counted\n";
    }
    // 重复回调异步迟到 (awaiter 已销毁): stale 计数 +1, 不 UAF。
    {
        const auto before = rtc::stats();
        rt::RtExecutor exec;
        std::atomic<int> done{0};
        Latch gate;
        exec.spawn(duplicate_async(done, gate), "duplicate_async");
        CHECK(drive(exec));
        CHECK(done.load() == 1);
        gate.open.store(true);
        CHECK(wait_until([&] {
            return rtc::stats().stale_callbacks ==
                   before.stale_callbacks + 1;
        }));
        CHECK(done.load() == 1);
        std::cout << "[PASS] duplicate callback (async, post-resume) "
                     "stale-dropped+counted\n";
    }
    // launcher 抛异常: 原异常传播, inflight 归零 (无泄漏), 可继续等待。
    {
        const auto before = rtc::stats();
        rt::RtExecutor exec;
        std::atomic<int> caught{0}, continued{0};
        exec.spawn(launcher_throws(caught, continued), "launcher_throws");
        CHECK(drive(exec));
        CHECK(caught.load() == 1);
        CHECK(continued.load() == 1);
        CHECK(rtc::stats().launcher_exceptions ==
              before.launcher_exceptions + 1);
        CHECK(rtc::inflight_count() == 0);
        std::cout << "[PASS] launcher exception propagates, no leak\n";
    }
    // 已安排回调却返回错误码: 错误先到 task, 迟到回调 late 丢弃。
    {
        const auto before = rtc::stats();
        rt::RtExecutor exec;
        std::atomic<int> caught{-1}, done{0};
        exec.spawn(late_after_failure(caught, done), "late_after_failure");
        CHECK(drive(exec));
        CHECK(caught.load() == 777);
        CHECK(done.load() == 1);
        // 迟到回调计数: 槽位回收前算 late, 回收后代次前进算 stale。
        CHECK(wait_until([&] {
            const auto now = rtc::stats();
            return now.late_callbacks + now.stale_callbacks ==
                   before.late_callbacks + before.stale_callbacks + 1;
        }));
        std::cout << "[PASS] late callback after launch failure dropped\n";
    }
    // 回调丢失: inflight 可见 + suspected_lost 计数 + request_stop 取消。
    {
        const auto before = rtc::stats();
        rtc::set_lost_callback_threshold(50ms);
        rt::RtExecutor exec;
        std::atomic<int> caught{-1};
        exec.spawn(lost_then_cancelled(caught), "lost_then_cancelled");
        drive_for(exec, 200ms);
        CHECK(!exec.is_finished());          // 帧确实 parked 在丢失等待上
        CHECK(rtc::inflight_count() == 1);   // 销毁 executor 前可检测
        CHECK(rtc::stats().suspected_lost >= before.suspected_lost + 1);
        CHECK(rtc::stats().oldest_inflight_ms >= 50);
        exec.request_stop();
        CHECK(drive(exec, 2s));
        CHECK(caught.load() == rtc::kCancelled);
        CHECK(rtc::inflight_count() == 0);
        CHECK(rtc::stats().cancelled == before.cancelled + 1);
        rtc::set_lost_callback_threshold(10s);
        std::cout << "[PASS] lost callback visible, stop cancels wait\n";
    }
    // shutdown 取消长等待: 远快于 mock 完成时间返回; 真回调 late 丢弃。
    {
        const auto before = rtc::stats();
        rt::RtExecutor exec;
        std::atomic<int> caught{-1};
        exec.spawn(long_wait(caught), "long_wait");
        drive_for(exec, 30ms);  // 让帧挂到 400ms mock 等待上
        CHECK(rtc::inflight_count() == 1);
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(rtc::shutdown(exec, 2s));
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0);
        CHECK(elapsed < 250ms);  // 没等 400ms mock, 是取消唤醒的
        CHECK(caught.load() == rtc::kCancelled);
        CHECK(rtc::inflight_count() == 0);
        CHECK(wait_until(
            [&] {
                const auto now = rtc::stats();
                return now.late_callbacks + now.stale_callbacks ==
                       before.late_callbacks + before.stale_callbacks + 1;
            },
            2s));
        std::cout << "[PASS] shutdown cancels GPU wait in " << elapsed.count()
                  << "ms, late callback dropped\n";
    }
    // 捕获取消反复重等: shutdown 超时显式 false; 放行后干净收尾。
    {
        rt::RtExecutor exec;
        std::atomic<int> attempts{0};
        std::atomic<bool> give_up{false};
        exec.spawn(stubborn_rewait(attempts, give_up), "stubborn_rewait");
        drive_for(exec, 30ms);
        CHECK(!rtc::shutdown(exec, 300ms));
        CHECK(attempts.load() >= 1);  // 取消确实反复送达, 任务在重等
        give_up.store(true);
        CHECK(rtc::shutdown(exec, 2s));
        CHECK(rtc::inflight_count() == 0);
        std::cout << "[PASS] shutdown timeout explicit false, then clean\n";
    }
    // 等待中销毁 executor (帧被兜底销毁): 回调之后到达不碰 executor,
    // abandoned 计数, 注册表条目回收。
    {
        const auto before = rtc::stats();
        std::atomic<int> done{0};
        Latch cb_gate;
        {
            rt::RtExecutor exec;
            exec.spawn(abandoned_wait(done, cb_gate), "abandoned_wait");
            // 等帧确实挂到等待上 (inflight==1) 再销毁, 不猜时序。
            const auto deadline =
                std::chrono::steady_clock::now() + 2s;
            while (rtc::inflight_count() != 1 &&
                   std::chrono::steady_clock::now() < deadline) {
                exec.run();
                std::this_thread::sleep_for(100us);
            }
            CHECK(rtc::inflight_count() == 1);
        }  // ~RtExecutor 销毁 parked 帧 -> 等待转 abandoned
        CHECK(rtc::inflight_count() == 0);
        CHECK(rtc::stats().abandoned_pending ==
              before.abandoned_pending + 1);
        cb_gate.open.store(true);  // 帧销毁后回调才到达
        CHECK(wait_until(
            [&] {
                const auto s = rtc::stats();
                return s.abandoned_callbacks ==
                           before.abandoned_callbacks + 1 &&
                       s.abandoned_pending == before.abandoned_pending;
            },
            2s));
        CHECK(done.load() == 0);  // 帧已销毁, 恢复代码永不执行
        std::cout << "[PASS] callback after frame destruction guarded\n";
    }

#if defined(FLOWCORO_CUDA_HOST_STUB) && FLOWCORO_CUDA_HOST_STUB
    // host stub 真队列路径: 对象重载 keepalive —— 等待中销毁
    // CudaStream 对象, 底层句柄被保活到等待终结才释放。
    {
        Blocker blocker;
        std::optional<flowcoro::cuda::CudaStream> stream;
        stream.emplace();
        std::weak_ptr<void> weak = stream->keepalive();
        // 堵住 stub stream 队列, 制造 NOT_READY 窗口。
        CHECK(cuLaunchHostFunc(stream->get(), &blocker_fn, &blocker) ==
              CUDA_SUCCESS);
        CHECK(wait_until([&] { return blocker.entered.load(); }));
        rt::RtExecutor exec;
        std::atomic<int> done{0};
        exec.spawn(await_stream_obj(*stream, done), "await_stream_obj");
        drive_for(exec, 50ms);
        CHECK(done.load() == 0);             // 确实在等
        CHECK(rtc::inflight_count() == 1);
        stream.reset();                      // 等待中销毁对象
        CHECK(!weak.expired());              // keepalive 保活底层句柄
        blocker.gate.open.store(true);
        CHECK(drive(exec, 2s));
        CHECK(done.load() == 1);
        CHECK(wait_until([&] { return weak.expired(); }));
        CHECK(rtc::inflight_count() == 0);
        std::cout << "[PASS] host-stub stream keepalive across object "
                     "destruction\n";
    }
    // host stub: event+stream 双对象 keepalive。
    {
        Blocker blocker;
        std::optional<flowcoro::cuda::CudaStream> stream;
        std::optional<flowcoro::cuda::CudaEvent> event;
        stream.emplace();
        event.emplace();
        std::weak_ptr<void> weak_stream = stream->keepalive();
        std::weak_ptr<void> weak_event = event->keepalive();
        CHECK(cuLaunchHostFunc(stream->get(), &blocker_fn, &blocker) ==
              CUDA_SUCCESS);
        CHECK(wait_until([&] { return blocker.entered.load(); }));
        event->record(*stream);  // event 在阻塞工作之后完成
        rt::RtExecutor exec;
        std::atomic<int> done{0};
        exec.spawn(await_event_objs(*event, *stream, done),
                   "await_event_objs");
        drive_for(exec, 50ms);
        CHECK(done.load() == 0);
        stream.reset();
        event.reset();
        CHECK(!weak_stream.expired());
        CHECK(!weak_event.expired());
        blocker.gate.open.store(true);
        CHECK(drive(exec, 2s));
        CHECK(done.load() == 1);
        CHECK(wait_until(
            [&] { return weak_stream.expired() && weak_event.expired(); }));
        std::cout << "[PASS] host-stub event+stream keepalive\n";
    }
    // host stub: 空 event 视为已完成 (与 cuda.h 同语义), 不抛错。
    {
        rt::RtExecutor exec;
        std::atomic<int> done{0};
        auto task = [](std::atomic<int>& d) -> rt::RtTask {
            flowcoro::cuda::CudaStream stream;
            co_await rtc::await_event(nullptr, stream.get());
            d.fetch_add(1);
        };
        exec.spawn(task(done), "null_event");
        CHECK(drive(exec, 2s));
        CHECK(done.load() == 1);
        std::cout << "[PASS] host-stub null event completes\n";
    }
#else
    if constexpr (!rtc::cuda_headers_available) {
        SKIP("keepalive object-overload segment: needs host stub build "
             "(-DFLOWCORO_CUDA_HOST_STUB=1) or real GPU");
    }
    // 有真头时 keepalive 由下方 real GPU 段覆盖 (无 GPU 则该段 SKIP)。
#endif

    if constexpr (rtc::cuda_headers_available) {
        if (flowcoro::cuda::cuda_available()) {
            // 真 GPU 段: 真 stream 阻塞 host func + 对象重载 keepalive。
            // 本机无 GPU 时此段不执行 (上面已按 init 错误码验证)。
            struct Gate {
                Latch latch;
                std::atomic<bool> entered{false};
            };
            Gate gate;
            std::optional<flowcoro::cuda::CudaStream> stream;
            stream.emplace();
            std::weak_ptr<void> weak = stream->keepalive();
            auto blocker = [](void* user) {
                auto* g = static_cast<Gate*>(user);
                g->entered.store(true);
                g->latch.wait();
            };
            CHECK(cuLaunchHostFunc(stream->get(), blocker, &gate) ==
                  CUDA_SUCCESS);
            CHECK(wait_until([&] { return gate.entered.load(); }, 5s));
            rt::RtExecutor exec;
            std::atomic<int> done{0};
            auto task = [](flowcoro::cuda::CudaStream& s,
                           std::atomic<int>& d) -> rt::RtTask {
                co_await rtc::await_stream(s);
                d.fetch_add(1);
            };
            exec.spawn(task(*stream, done), "real_gpu_stream");
            drive_for(exec, 100ms);
            CHECK(done.load() == 0);
            stream.reset();
            CHECK(!weak.expired());
            gate.latch.open.store(true);
            CHECK(drive(exec, 5s));
            CHECK(done.load() == 1);
            CHECK(wait_until([&] { return weak.expired(); }, 5s));
            std::cout << "[PASS] real GPU stream keepalive\n";
        } else {
            SKIP("real GPU segment: CUDA headers present but no usable GPU");
        }
    } else if constexpr (!rtc::host_stub_available) {
        SKIP("real GPU segment: no CUDA headers in this build");
    }

    // 全部恢复必须发生在 executor 线程 (rt 契约)。
    CHECK(g_resume_off_exec.load() == 0);
    CHECK(g_resume_on_exec.load() >= 20 + 1 + 50);
    std::cout << "[PASS] all resumes on executor thread ("
              << g_resume_on_exec.load() << ")\n";

    const auto final_stats = rtc::stats();
    std::cout << "[rt_cuda] checks=" << g_checks
              << " failures=" << g_failures << " skips=" << g_skips
              << " inflight=" << final_stats.inflight
              << " abandoned_pending=" << final_stats.abandoned_pending
              << " completed=" << final_stats.completed
              << " cancelled=" << final_stats.cancelled
              << " duplicate=" << final_stats.duplicate_callbacks
              << " late=" << final_stats.late_callbacks
              << " stale=" << final_stats.stale_callbacks << "\n";
    if (g_failures != 0) {
        std::cerr << "[FAIL] test_rt_cuda: " << g_failures << " check(s)\n";
        return 1;
    }
    std::cout << "[PASS] test_rt_cuda\n";
    return 0;
}
