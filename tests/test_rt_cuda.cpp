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

// 2) event 等待同路径。注入完成源时句柄不被解引用, 但空 event 本身是
// 无效等待目标 (与 cuda.h 同口径 INVALID_VALUE), 故用非空哨兵句柄。
rt::RtTask event_once(std::atomic<int>& done) {
    auto fake_event = reinterpret_cast<CUevent>(static_cast<uintptr_t>(1));
    co_await rtc::await_event(fake_event, nullptr, mock_launcher(500us));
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

// 14) 空 event 显式失败 (与 cuda::await_event 同口径 INVALID_VALUE=1):
// 无注入源不假完成; 有注入源也不调用 launcher 假成功。
rt::RtTask null_event_no_launcher(std::atomic<int>& caught_code) {
    try {
        co_await rtc::await_event(nullptr, nullptr);
        caught_code.store(0);
    } catch (const rtc::CudaError& e) {
        caught_code.store(e.code());
    }
}
rt::RtTask null_event_with_launcher(std::atomic<int>& caught_code,
                                    std::atomic<int>& launcher_calls) {
    try {
        co_await rtc::await_event(
            nullptr, nullptr,
            [&launcher_calls](void (*cb)(void*), void* user) -> int {
                launcher_calls.fetch_add(1);
                cb(user);
                return 0;
            });
        caught_code.store(0);
    } catch (const rtc::CudaError& e) {
        caught_code.store(e.code());
    }
}

// 15) 门控等待: 回调时机由 latch 控制, 供销毁时序竞态回归。
rt::RtTask gated_wait(std::atomic<int>& done, Latch& cb_gate) {
    co_await rtc::await_stream(
        nullptr, [&cb_gate](void (*cb)(void*), void* user) -> int {
            std::thread([cb, user, &cb_gate] {
                cb_gate.wait();
                cb(user);
            }).detach();
            return 0;
        });
    done.fetch_add(1);
}

// 16) 独立 executor 线程恢复记录 (不走 g_exec_thread 全局口径)。
rt::RtTask record_resume_thread(std::atomic<int>& done,
                                std::thread::id& resume_id) {
    co_await rtc::await_stream(nullptr, mock_launcher(1ms));
    resume_id = std::this_thread::get_id();
    done.fetch_add(1);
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

rt::RtTask await_stream_obj_record(flowcoro::cuda::CudaStream& stream,
                                   std::atomic<int>& done,
                                   std::thread::id& resume_id) {
    co_await rtc::await_stream(stream);
    resume_id = std::this_thread::get_id();
    done.fetch_add(1);
}

// moved-from 对象等待显式失败 (与 cuda.h 同口径 INVALID_VALUE=1),
// 不得把 get()==nullptr 当 legacy stream / 空 event 假成功。
rt::RtTask catch_await_stream_obj(flowcoro::cuda::CudaStream& stream,
                                  std::atomic<int>& caught_code) {
    try {
        co_await rtc::await_stream(stream);
        caught_code.store(0);
    } catch (const rtc::CudaError& e) {
        caught_code.store(e.code());
    }
}
rt::RtTask catch_await_event_objs(flowcoro::cuda::CudaEvent& event,
                                  flowcoro::cuda::CudaStream& stream,
                                  std::atomic<int>& caught_code) {
    try {
        co_await rtc::await_event(event, stream);
        caught_code.store(0);
    } catch (const rtc::CudaError& e) {
        caught_code.store(e.code());
    }
}
// moved-from awaiter 本身再 co_await 也显式失败; moved-to 正常可用。
rt::RtTask moved_from_awaiter(flowcoro::cuda::CudaStream& stream,
                              std::atomic<int>& caught_code,
                              std::atomic<int>& done_valid) {
    auto aw = rtc::await_stream(stream);
    auto aw2 = std::move(aw);
    try {
        co_await aw;  // moved-from awaiter
        caught_code.store(0);
    } catch (const rtc::CudaError& e) {
        caught_code.store(e.code());
    }
    co_await aw2;
    done_valid.fetch_add(1);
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
    CHECK(rtc::kInvalidValue == 1);
    CHECK(wait_until([] { return rtc::inflight_count() == 0; }, 5s));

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
        CHECK(wait_until([] { return rtc::inflight_count() == 0; }, 5s));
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
        CHECK(wait_until([] { return rtc::inflight_count() == 0; }, 5s));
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
        const int resume_before = g_resume_on_exec.load();
        const auto t0 = std::chrono::steady_clock::now();
        exec.spawn(fixed_beat_pipeline(50, 10ms, late, done), "pipeline");
        CHECK(drive(exec));
        const auto elapsed = std::chrono::steady_clock::now() - t0;
        CHECK(done.load() == 50);
        const auto rep = rt::jitter_report(late);
        std::cerr << "[rt_cuda] fixed-beat mock pipeline: n=" << rep.n
                  << " late p50=" << rt::ns_to_ms(rep.p50) << "ms"
                  << " p99=" << rt::ns_to_ms(rep.p99) << "ms"
                  << " max=" << rt::ns_to_ms(rep.max) << "ms"
                  << " (mock completion source, NOT GPU jitter)\n";
        // 闸门纯结构性 (复评 P2-16): 拍数齐、每拍恢复都在 executor
        // 线程、节拍下界成立 (sleep_until 不早醒, 50 拍 x 10ms 的
        // 总时长不可能被压缩)。绝对抖动数只报数不设闸 —— 共享 CI
        // 机器抢 CPU 时 mock sleep 被拉长是环境噪声, 不是接线缺陷;
        // 挂死由 drive() 的预算超时兜底显式失败。
        CHECK(rep.n == 50);
        CHECK(late.size() == 50);
        CHECK(g_resume_on_exec.load() == resume_before + 50);
        CHECK(g_resume_off_exec.load() == 0);
        CHECK(elapsed >= 450ms);
        std::cout << "[PASS] fixed-beat pipeline 50 ticks (structural)\n";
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
        CHECK(wait_until([] { return rtc::inflight_count() == 0; }, 5s));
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
        CHECK(wait_until([] { return rtc::inflight_count() == 0; }, 5s));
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
        CHECK(wait_until([] { return rtc::inflight_count() == 0; }, 5s));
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
        CHECK(wait_until([] { return rtc::inflight_count() == 0; }, 5s));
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
        CHECK(wait_until([] { return rtc::inflight_count() == 0; }, 5s));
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
        CHECK(wait_until([] { return rtc::inflight_count() == 0; }, 5s));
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

    // 空 event 显式失败 INVALID_VALUE=1 (与 cuda.h 同口径), 不假完成;
    // 注入 launcher 时也不调用 launcher。
    {
        rt::RtExecutor exec;
        std::atomic<int> caught{-1}, caught2{-1}, launcher_calls{0};
        exec.spawn(null_event_no_launcher(caught), "null_event_no_launcher");
        exec.spawn(null_event_with_launcher(caught2, launcher_calls),
                   "null_event_with_launcher");
        CHECK(drive(exec, 2s));
        CHECK(caught.load() == 1);
        CHECK(caught2.load() == 1);
        CHECK(launcher_calls.load() == 0);
        CHECK(wait_until([] { return rtc::inflight_count() == 0; }, 5s));
        std::cout << "[PASS] null event explicit INVALID_VALUE\n";
    }
    // P1-8 销毁时序: inflight==0 必须是「post_ready 已完成」的可检测
    // 前置条件。完成回调批量到达后立刻按文档销毁 executor: 若 inflight
    // 在 post 之前递减, 回调线程会对已释放 executor post_ready (UAF,
    // ASan 实锤)。20 轮 x 32 任务放大窗口; 修复后 inflight 归零即
    // 全部 post 已落地, 销毁只走帧兜底回收, done 永不执行。
    {
        const auto before = rtc::stats();
        constexpr int kRounds = 20;
        constexpr int kTasks = 32;
        for (int round = 0; round < kRounds; ++round) {
            auto* exec = new rt::RtExecutor();
            std::atomic<int> done{0};
            Latch gate;
            for (int i = 0; i < kTasks; ++i)
                exec->spawn(gated_wait(done, gate), "gated_wait");
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            while (rtc::inflight_count() != kTasks &&
                   std::chrono::steady_clock::now() < deadline) {
                exec->run();
                std::this_thread::sleep_for(100us);
            }
            CHECK(rtc::inflight_count() == kTasks);
            gate.open.store(true);
            while (rtc::inflight_count() != 0)
                std::this_thread::yield();
            delete exec;  // 文档前置条件满足后立刻销毁
            CHECK(done.load() == 0);
        }
        CHECK(wait_until([&] {
            return rtc::stats().completed ==
                   before.completed + kRounds * kTasks;
        }));
        CHECK(wait_until([] { return rtc::inflight_count() == 0; }, 5s));
        std::cout << "[PASS] destroy executor at inflight==0 (completion "
                     "post race) x"
                  << kRounds << "\n";
    }
    // P1-8 同病 watchdog 取消路: request_stop 批量取消后 inflight==0
    // 立刻销毁, watchdog 的 post_ready 不得落在已释放 executor 上。
    {
        constexpr int kRounds = 20;
        constexpr int kTasks = 32;
        for (int round = 0; round < kRounds; ++round) {
            auto* exec = new rt::RtExecutor();
            std::atomic<int> caught{-1};
            for (int i = 0; i < kTasks; ++i)
                exec->spawn(lost_then_cancelled(caught), "lost_cancel_race");
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            while (rtc::inflight_count() != kTasks &&
                   std::chrono::steady_clock::now() < deadline) {
                exec->run();
                std::this_thread::sleep_for(100us);
            }
            CHECK(rtc::inflight_count() == kTasks);
            exec->request_stop();
            while (rtc::inflight_count() != 0)
                std::this_thread::yield();
            delete exec;
        }
        CHECK(wait_until([] { return rtc::inflight_count() == 0; }, 5s));
        std::cout << "[PASS] destroy executor at inflight==0 (watchdog "
                     "cancel post race) x"
                  << kRounds << "\n";
    }
    // P2-16 双 executor inflight 独立: B 的在途等待不得绑住 A 的
    // shutdown (旧实现 shutdown 查全局 inflight, A 已静止仍超时)。
    {
        rt::RtExecutor exec_a;
        rt::RtExecutor exec_b;
        std::atomic<int> caught_b{-1}, done_a{0};
        exec_b.spawn(lost_then_cancelled(caught_b), "dual_b_lost");
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (rtc::inflight_count() != 1 &&
               std::chrono::steady_clock::now() < deadline) {
            exec_b.run();
            std::this_thread::sleep_for(100us);
        }
        CHECK(rtc::inflight_count() == 1);
        CHECK(rtc::inflight_count(exec_b) == 1);
        CHECK(rtc::inflight_count(exec_a) == 0);
        CHECK(!rtc::wait_inflight_zero(exec_b, 10ms));
        CHECK(rtc::wait_inflight_zero(exec_a, 10ms));
        exec_a.spawn(stream_rounds(3, done_a), "dual_a_rounds");
        CHECK(drive(exec_a, 5s));
        CHECK(done_a.load() == 3);
        CHECK(rtc::shutdown(exec_a, 500ms));  // B 在途不绑 A
        CHECK(rtc::inflight_count(exec_a) == 0);
        CHECK(rtc::inflight_count(exec_b) == 1);
        CHECK(rtc::inflight_count() == 1);    // B 的等待仍在
        CHECK(rtc::shutdown(exec_b, 2s));
        CHECK(caught_b.load() == rtc::kCancelled);
        CHECK(wait_until([] { return rtc::inflight_count() == 0; }, 5s));
        std::cout << "[PASS] dual executor inflight independence\n";
    }
    // executor 独立线程: spawn/run 全在专属线程, 完成回调 post 回该
    // 线程恢复 (不是主线程, 不是回调线程)。
    {
        auto exec = std::make_unique<rt::RtExecutor>();
        std::atomic<int> done{0};
        std::atomic<bool> drive_ok{false};
        std::thread::id resume_id;
        std::thread exec_thread([&] {
            exec->spawn(record_resume_thread(done, resume_id),
                        "record_resume_thread");
            drive_ok.store(drive(*exec, 5s));
        });
        const std::thread::id exec_tid = exec_thread.get_id();
        exec_thread.join();
        CHECK(drive_ok.load());
        CHECK(done.load() == 1);
        CHECK(resume_id == exec_tid);
        CHECK(resume_id != std::this_thread::get_id());
        CHECK(wait_until([] { return rtc::inflight_count() == 0; }, 5s));
        std::cout << "[PASS] executor on dedicated thread resumes there\n";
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
        CHECK(wait_until([] { return rtc::inflight_count() == 0; }, 5s));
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
    // host stub: 空 event 显式失败 INVALID_VALUE (与 cuda.h 同语义;
    // 旧「空 event 视为已完成」是语义漂移的假成功, 已统一)。
    {
        rt::RtExecutor exec;
        std::atomic<int> caught{-1};
        auto task = [](std::atomic<int>& c) -> rt::RtTask {
            flowcoro::cuda::CudaStream stream;
            try {
                co_await rtc::await_event(nullptr, stream.get());
                c.store(0);
            } catch (const rtc::CudaError& e) {
                c.store(e.code());
            }
        };
        exec.spawn(task(caught), "null_event");
        CHECK(drive(exec, 2s));
        CHECK(caught.load() == 1);
        std::cout << "[PASS] host-stub null event explicit failure\n";
    }
    // moved-from 对象/awaiter 显式失败 INVALID_VALUE, 不当 legacy/
    // 空 event 假成功 (与 cuda.h 对象重载同口径)。
    {
        flowcoro::cuda::CudaStream stream_src;
        flowcoro::cuda::CudaStream stream_dst(std::move(stream_src));
        flowcoro::cuda::CudaEvent event_src;
        flowcoro::cuda::CudaEvent event_dst(std::move(event_src));
        CHECK(!stream_src.valid());
        CHECK(!event_src.valid());
        rt::RtExecutor exec;
        std::atomic<int> caught_stream{-1}, caught_event{-1},
            caught_awaiter{-1}, done_valid{0};
        exec.spawn(catch_await_stream_obj(stream_src, caught_stream),
                   "moved_from_stream");
        exec.spawn(catch_await_event_objs(event_src, stream_dst, caught_event),
                   "moved_from_event");
        exec.spawn(catch_await_event_objs(event_dst, stream_src, caught_event),
                   "moved_from_stream_in_event");
        exec.spawn(moved_from_awaiter(stream_dst, caught_awaiter, done_valid),
                   "moved_from_awaiter");
        CHECK(drive(exec, 2s));
        CHECK(caught_stream.load() == 1);
        CHECK(caught_event.load() == 1);
        CHECK(caught_awaiter.load() == 1);
        CHECK(done_valid.load() == 1);
        CHECK(wait_until([] { return rtc::inflight_count() == 0; }, 5s));
        std::cout << "[PASS] moved-from stream/event/awaiter explicit "
                     "INVALID_VALUE\n";
    }
    // executor 独立线程 + host stub keepalive: 等待在专属线程挂起
    // (context 绑该线程), 主线程销毁 CudaStream 对象, 恢复仍回
    // executor 线程。
    {
        Blocker blocker;
        std::optional<flowcoro::cuda::CudaStream> stream;
        stream.emplace();
        std::weak_ptr<void> weak = stream->keepalive();
        CHECK(cuLaunchHostFunc(stream->get(), &blocker_fn, &blocker) ==
              CUDA_SUCCESS);
        CHECK(wait_until([&] { return blocker.entered.load(); }));
        auto exec = std::make_unique<rt::RtExecutor>();
        std::atomic<int> done{0};
        std::atomic<bool> drive_ok{false};
        std::thread::id resume_id;
        std::thread exec_thread([&] {
            exec->spawn(await_stream_obj_record(*stream, done, resume_id),
                        "await_stream_obj_record");
            drive_ok.store(drive(*exec, 5s));
        });
        const std::thread::id exec_tid = exec_thread.get_id();
        CHECK(wait_until([&] { return rtc::inflight_count() == 1; }));
        stream.reset();  // 等待中主线程销毁对象
        CHECK(!weak.expired());
        blocker.gate.open.store(true);
        exec_thread.join();
        CHECK(drive_ok.load());
        CHECK(done.load() == 1);
        CHECK(resume_id == exec_tid);
        CHECK(resume_id != std::this_thread::get_id());
        CHECK(wait_until([&] { return weak.expired(); }));
        CHECK(wait_until([] { return rtc::inflight_count() == 0; }, 5s));
        std::cout << "[PASS] host-stub keepalive on dedicated executor "
                     "thread\n";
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
