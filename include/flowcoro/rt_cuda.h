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
// 与 cuda.h 对齐的语义 (同一 API 形状, 同一安全等级):
//   - 对象重载 await_stream(const CudaStream&) / await_event(const CudaEvent&,
//     const CudaStream&) 保活底层句柄直到等待终结 (keepalive 存入完成状态,
//     等待期间销毁 CudaStream/CudaEvent 对象本身安全); 裸句柄重载要求调用方
//     保证句柄在等待完成前不被 destroy。
//   - executor 线程在 query/launch/wait 前经 cuda::ensure_cuda_initialized()
//     绑定 primary context (thread_local, 幂等), 不再因 executor 线程无
//     current context 吃 CUDA_ERROR_INVALID_CONTEXT 假报错; context 真不可用
//     时抛 cuda_init_error() 的真实码, 与 INVALID_CONTEXT 可区分。
//   - 宏真相源只有一个: cuda.h 的 FLOWCORO_CUDA_HAS_DRIVER_HEADER。
//     cuda_headers_available = 有真 driver 头; host_stub_available =
//     FLOWCORO_CUDA_HOST_STUB=1 的 host 队列 stub (逻辑面真测, 非 GPU 证据);
//     两者皆无时 awaiter 显式抛 CudaError(kNoCudaHeaders), 其值与 cuda.h
//     显式失败 stub 的 FLOWCORO_CUDA_STUB_ERROR 一致 (= CUDA_ERROR_NOT_
//     INITIALIZED = 3), 不再是自创的 -1。
//   - 空 event (nullptr) 是无效等待目标, 显式抛 CudaError(kInvalidValue)
//     (与 cuda::await_event 同口径, 含注入 launcher 时不调用 launcher);
//     moved-from 的 CudaStream/CudaEvent 对象、moved-from awaiter 同样
//     显式失败, 不把 get()==nullptr 当 legacy/已完成假成功。空 stream
//     (nullptr 裸句柄) 是 legacy default stream, 按 CUDA 语义
//     query/launch (带全局同步语义, 慎用)。
//
// 完成源防御 (LaunchFn 是公开注入接口, 不假设注入方守约):
//   回调拿到的 user 不是裸指针, 而是 (slot, generation) 编码的 token;
//   回调先查注册表校验 token 再动作。因此:
//   - 重复回调: 第二次起只计数 (duplicate_callbacks), 不 double-free、
//     不重复 post_ready;
//   - 取消/失败后迟到回调: 只计数 (late_callbacks; 槽位已被回收时代次
//     已前进, 计入 stale_callbacks), 不 post 已恢复的帧;
//   - token 失效/伪造: 只计数 (stale_callbacks), 不解引用已释放内存;
//   - launcher 抛异常: 异常原样存入 awaiter, await_resume 重抛, 完成状态
//     不泄漏 (launcher_exceptions 计数);
//   - launcher 返回非 0 却已安排回调 (违约): 迟到回调按 late 计数丢弃;
//   - 回调丢失 (launcher 返回 0 却永不回调): inflight 计数可见, watchdog
//     超过阈值计 suspected_lost; request_stop 可取消该等待 (见下), 帧不会
//     无声永久挂死且无人知晓。
//
// shutdown 契约 (可执行, 不靠注释):
//   - inflight_count() / inflight_count(exec) / stats(): 在途等待数随时
//     可查, 且 inflight 含「已完成/已取消但 post_ready 尚未落地」的
//     pending-post (stats().pending_posts): 递减发生在 post_ready 返回
//     之后。销毁 RtExecutor 前该 executor 的 inflight 必须为 0 ——
//     归零即保证再无回调会触碰 executor, 是可检测的前置条件而非口头
//     约定 (旧版先减后 post, 照文档销毁仍 UAF, 复评 P1-8)。
//     post_ready 抛异常时计数 (post_failures) 并由 watchdog 重投,
//     inflight 保持计数直到投递成功, 不静默丢帧。
//   - inflight 按 executor 分账: shutdown(exec)/wait_inflight_zero(exec)
//     只看该 executor 的在途等待, 不被其它 executor 绑住。
//   - request_stop() 取消在途 GPU 等待: watchdog 线程 (仅 inflight>0 时
//     存活, 1ms 扫描) 把等待置 cancelled 并 post_ready 唤醒帧,
//     await_resume 抛 CudaError(kCancelled); 真回调之后到达按 late 丢弃。
//     取消延迟上界约 watchdog 周期 (1ms) + 一次 run() tick。任务可捕获
//     kCancelled 优雅退出; 不捕获则 RtTask 按既有语义记日志并结束。
//   - rt_cuda::shutdown(exec, timeout): request_stop + 驱动 run() 直到
//     executor 静止且 inflight==0, 空闲时按 idle_wait_hint 睡眠不忙旋;
//     超时返回 false (显式失败, 如任务捕获取消后反复重等)。
//   - 帧在等待中被销毁 (executor 析构兜底 destroy_all_tasks): 等待转
//     abandoned, 之后到达的回调不触碰 executor/帧, 只计数并释放 keepalive
//     (abandoned_callbacks); 回调永不到达则条目留在注册表,
//     stats().abandoned_pending 可见, keepalive 不提前释放。
//   - 仍不可防御的: inflight>0 时直接销毁 RtExecutor 且帧未被销毁
//     (违反上面可检测前置条件) —— 回调 post_ready 到已销毁 executor 是
//     UAF, 本层无从感知 executor 析构。先 shutdown() 或查 inflight_count()。
//
// 约束: 只能在 rt::RtTask 协程内 co_await (post_ready 的帧必须是 RtTask 帧,
// RtExecutor::run() 按 RtTask promise 解读 handle)。
// ============================================================================

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "flowcoro/cuda.h"
#include "flowcoro/rt_executor.h"

namespace flowcoro::rt_cuda {

// 宏真相源: cuda.h。真 driver 头 / host stub / 显式失败 stub 三态由此判定,
// 本头文件不再自己 __has_include 一遍 (两处真相源必然漂移)。
inline constexpr bool cuda_headers_available =
    FLOWCORO_CUDA_HAS_DRIVER_HEADER != 0;
#if defined(FLOWCORO_CUDA_HOST_STUB) && FLOWCORO_CUDA_HOST_STUB
inline constexpr bool host_stub_available = !cuda_headers_available;
#else
inline constexpr bool host_stub_available = false;
#endif
/// cuLaunchHostFunc 路径可用 (真 driver 或 host stub 队列)。
inline constexpr bool driver_path_available =
    cuda_headers_available || host_stub_available;

/// 无 CUDA 头且未启用 host stub 时的错误码。与 cuda.h 显式失败 stub 的
/// FLOWCORO_CUDA_STUB_ERROR 同值 (= CUDA_ERROR_NOT_INITIALIZED = 3),
/// 同一张错误码表, 不再自创哨兵。
// cuda.h 三分支统一定义 FLOWCORO_CUDA_STUB_ERROR（集成对账后无写死 3）。
inline constexpr int kNoCudaHeaders = cuda::kStubError;
/// CUDA_ERROR_NOT_READY 的数值 (真头里是枚举非宏, host stub 定义为 600)。
inline constexpr int kCudaNotReady = 600;
#ifdef CUDA_ERROR_NOT_READY
static_assert(kCudaNotReady == CUDA_ERROR_NOT_READY,
              "kCudaNotReady must match CUDA_ERROR_NOT_READY");
#endif
/// rt_cuda 本地哨兵: 等待被 request_stop 取消。负数保证不与 CUresult
/// (非负) 冲突; 这是本层语义, CUDA 错误码表里没有对应项。
inline constexpr int kCancelled = -2;
/// CUDA_ERROR_INVALID_VALUE 的数值: 空 event / moved-from 对象或 awaiter
/// 的显式失败码, 与 cuda.h 对象重载 preset_error 同值同义。
inline constexpr int kInvalidValue = CUDA_ERROR_INVALID_VALUE;
static_assert(kInvalidValue == 1, "kInvalidValue must be INVALID_VALUE");

/// CUDA 错误显式传播载体。code() 为 CUresult 数值, 或 kCancelled。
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
/// 返回 0 = 已安排 (回调应恰好一次); 非 0 = 失败 (回调不应被调用)。
/// 注入方违约 (重复/迟到/丢失回调、抛异常) 的后果见文件头「完成源防御」:
/// 计数并丢弃, 不 double-free、不重复恢复帧。
using LaunchFn = std::function<int(void (*cb)(void*), void* user)>;

/// 在途等待与违约计数的快照 (stats() 返回)。
struct Stats {
    uint64_t inflight = 0;            // 在途等待数 (含 pending-post, 见下)
    uint64_t pending_posts = 0;       // 已终结、post_ready 未落地的投递数
    uint64_t post_failures = 0;       // post_ready 抛异常次数 (watchdog 重投)
    uint64_t abandoned_pending = 0;   // 帧已销毁、回调仍未到达的条目数
    uint64_t completed = 0;           // 回调正常完成 (含武装期同步完成)
    uint64_t cancelled = 0;           // 被 request_stop 取消的等待数
    uint64_t duplicate_callbacks = 0; // 完成后再来的回调 (丢弃)
    uint64_t late_callbacks = 0;      // 取消/launch 失败后、槽位回收前迟到的回调
    uint64_t stale_callbacks = 0;     // token 失效 (含槽位回收后的迟到) /伪造
    uint64_t abandoned_callbacks = 0; // 帧销毁后到达的回调 (丢弃+释放保活)
    uint64_t abandoned_waits = 0;     // 等待中帧被销毁的次数
    uint64_t launcher_failures = 0;   // launcher/launch 返回非 0
    uint64_t launcher_exceptions = 0; // launcher 抛异常
    uint64_t suspected_lost = 0;      // 超过丢失阈值仍无回调的等待数
    int64_t oldest_inflight_ms = 0;   // 最老在途等待的年龄 (无在途为 0)
};

namespace detail {

// 完成状态机 (全部迁移在注册表 mutex 下, post_ready 在锁外):
//   arming(0)    武装中: launcher 尚未返回, 回调/取消先到只改状态不 post,
//                由 await_suspend 看到终态后返回 false 同步继续;
//   suspended(1) 帧已挂起: 回调/取消 post_ready 唤醒;
//   completed(2) 回调已完成 (终态);
//   terminated(3) 取消或 launch 失败/抛异常 (终态, 回调再来算 late);
//   abandoned(4) 帧在等待中被销毁 (终态, 回调再来只释放保活)。
struct Completion {
    rt::RtExecutor* exec = nullptr;
    std::coroutine_handle<> handle{};
    std::shared_ptr<void> keepalive_a;  // stream (对象重载)
    std::shared_ptr<void> keepalive_b;  // event (对象重载)
    int phase = 0;
    int error = 0;  // terminated 时的原因 (kCancelled / launch 错误码)
    bool awaiter_done = false;
    bool lost_counted = false;
    std::chrono::steady_clock::time_point armed_at{};
};

struct Slot {
    std::shared_ptr<Completion> completion;
    uintptr_t generation = 1;  // 0 = 槽位已退役 (代次回绕, 永不复用)
};

struct Registry {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<Slot> slots;
    std::vector<size_t> free_slots;
    // 待释放的 Completion (keepalive 可能触发 cuStreamDestroy, 不许在
    // 驱动回调线程上释放; 交 watchdog 线程, 它先绑 context)。
    std::vector<std::shared_ptr<Completion>> retire_queue;
    bool watchdog_running = false;
    uint64_t inflight = 0;
    // per-executor 分账: key 为 executor 地址, 归零即删条目 (地址复用
    // 安全)。全局 inflight 恒等于各 executor 之和。
    std::unordered_map<const rt::RtExecutor*, uint64_t> inflight_by_exec;
    uint64_t pending_posts = 0;
    uint64_t post_failures = 0;
    // post_ready 失败待 watchdog 重投的 (exec, handle); inflight 与
    // pending_posts 在投递成功前保持计数。
    std::vector<std::pair<rt::RtExecutor*, std::coroutine_handle<>>>
        post_retry_queue;
    uint64_t abandoned_pending = 0;
    uint64_t completed = 0;
    uint64_t cancelled = 0;
    uint64_t duplicate_callbacks = 0;
    uint64_t late_callbacks = 0;
    uint64_t stale_callbacks = 0;
    uint64_t abandoned_callbacks = 0;
    uint64_t abandoned_waits = 0;
    uint64_t launcher_failures = 0;
    uint64_t launcher_exceptions = 0;
    uint64_t suspected_lost = 0;
    std::atomic<uint64_t> lost_threshold_ms{10'000};
};

// 故意泄漏的单例: watchdog/驱动回调可能在进程退出期到达, 注册表内存
// 必须始终有效。条目本身正常回收, 泄漏的只是空注册表骨架 (静态指针
// 可达, LSan 不报)。
inline Registry& registry() {
    static Registry* r = new Registry();
    return *r;
}

// 调用方持锁。inflight 增减的唯一入口, 全局与 per-executor 同步记账。
inline void inc_inflight_locked(Registry& r, const rt::RtExecutor* exec) {
    ++r.inflight;
    ++r.inflight_by_exec[exec];
}
inline void dec_inflight_locked(Registry& r, const rt::RtExecutor* exec) {
    if (r.inflight > 0) --r.inflight;
    auto it = r.inflight_by_exec.find(exec);
    if (it != r.inflight_by_exec.end() && --it->second == 0)
        r.inflight_by_exec.erase(it);
    r.cv.notify_all();
}

// token 编码: 低半部 slot+1, 高半部 generation。user 指针永不被解引用,
// 只解码查表 —— 这是重复/迟到/伪造回调不 UAF 的根基。
inline constexpr int kSlotBits = static_cast<int>(sizeof(uintptr_t) * 4);
inline void* encode_token(size_t slot, uintptr_t generation) noexcept {
    const uintptr_t tok = (generation << kSlotBits) |
                          static_cast<uintptr_t>(slot + 1);
    return reinterpret_cast<void*>(tok);
}
inline bool decode_token(void* user, size_t& slot,
                         uintptr_t& generation) noexcept {
    const uintptr_t tok = reinterpret_cast<uintptr_t>(user);
    const uintptr_t low = tok & ((uintptr_t{1} << kSlotBits) - 1);
    if (low == 0) return false;
    slot = static_cast<size_t>(low - 1);
    generation = tok >> kSlotBits;
    return generation != 0;
}

// 调用方持锁。槽位可回收条件: awaiter 已结束且状态终结 (2/3);
// abandoned(4) 须等回调到达后由回调回收 (保活释放时机归它)。
inline void maybe_free_slot_locked(Registry& r, size_t slot) {
    Slot& s = r.slots[slot];
    if (!s.completion || !s.completion->awaiter_done) return;
    if (s.completion->phase != 2 && s.completion->phase != 3) return;
    s.completion.reset();
    // 代次前进: 旧 token 立刻失效, 不等槽位复用。回绕到 0 则退役槽位,
    // 宁可少一个槽也不让 ABA 旧 token 误中新等待。
    const uintptr_t next = s.generation + 1;
    if (next == 0 || next >= (uintptr_t{1} << kSlotBits)) {
        s.generation = 0;
        return;
    }
    s.generation = next;
    r.free_slots.push_back(slot);
}

inline void watchdog_loop();  // 前置声明, kick_watchdog 引用

// 调用方持锁。watchdog 仅在有在途/待释放工作时存活。
inline void kick_watchdog_locked(Registry& r) {
    if (r.watchdog_running) {
        r.cv.notify_all();
        return;
    }
    r.watchdog_running = true;
    try {
        std::thread(&watchdog_loop).detach();
    } catch (...) {
        // 线程创建失败: 取消/丢失检测不可用, 但完成路径不受影响。
        // inflight 计数仍可见, shutdown() 超时显式返回 false。
        r.watchdog_running = false;
    }
}

// 投递一次 post_ready 并在成功后才递减 inflight/pending_posts
// (调用方已在锁内把等待转终态并 ++pending_posts, inflight 未减)。
// 这是 P1-8 的核心顺序: inflight 归零 => post 已落地 => 销毁 executor
// 安全。post_ready 抛异常 (现 rt 签名 noexcept/void, 属防御面) 时
// 计数并入 watchdog 重投队列, inflight 保持计数, 不静默丢帧、不假装
// 已投递。只 post_ready, 不 inline resume、不进线程池, 语义不变。
inline void deliver_post(rt::RtExecutor* exec,
                         std::coroutine_handle<> handle) noexcept {
    Registry& r = registry();
    try {
        exec->post_ready(handle);
    } catch (...) {
        std::lock_guard<std::mutex> lock(r.mutex);
        ++r.post_failures;
        try {
            r.post_retry_queue.emplace_back(exec, handle);
        } catch (...) {
            // 重投队列也分配失败: 只能计数并释放 inflight 兜底,
            // 否则 wait/shutdown 永久挂死且无证据。帧仍 parked,
            // post_failures 是显式证据 (极端 OOM 面)。
            ++r.post_failures;
            if (r.pending_posts > 0) --r.pending_posts;
            dec_inflight_locked(r, exec);
            return;
        }
        kick_watchdog_locked(r);
        r.cv.notify_all();
        return;
    }
    std::lock_guard<std::mutex> lock(r.mutex);
    if (r.pending_posts > 0) --r.pending_posts;
    dec_inflight_locked(r, exec);
}

// CUDA 驱动通知线程 / 注入完成源线程上运行。只 post_ready, 不 resume,
// 不调用任何 CUDA API (cuLaunchHostFunc 回调的既有约束); keepalive 的
// 释放 (可能 cuStreamDestroy) 推迟到 watchdog 线程。
inline void completion_cb(void* user) noexcept {
    try {
        Registry& r = registry();
        size_t slot = 0;
        uintptr_t generation = 0;
        rt::RtExecutor* exec = nullptr;
        std::coroutine_handle<> handle{};
        bool post = false;
        {
            std::lock_guard<std::mutex> lock(r.mutex);
            if (!decode_token(user, slot, generation) ||
                slot >= r.slots.size() ||
                r.slots[slot].generation != generation ||
                !r.slots[slot].completion) {
                ++r.stale_callbacks;
                return;
            }
            Completion& c = *r.slots[slot].completion;
            switch (c.phase) {
                case 0:  // 武装期同步完成: 无 post, 直接递减
                    c.phase = 2;
                    dec_inflight_locked(r, c.exec);
                    ++r.completed;
                    break;
                case 1:  // 正常完成: inflight 待 post 落地后由
                         // deliver_post 递减 (pending-post 计入)
                    c.phase = 2;
                    ++r.pending_posts;
                    ++r.completed;
                    exec = c.exec;
                    handle = c.handle;
                    post = true;
                    break;
                case 2:
                    ++r.duplicate_callbacks;
                    break;
                case 3:
                    ++r.late_callbacks;
                    break;
                case 4:  // 帧已销毁: 不碰 executor, 释放保活并回收槽位
                    ++r.abandoned_callbacks;
                    --r.abandoned_pending;
                    r.retire_queue.push_back(r.slots[slot].completion);
                    r.slots[slot].completion.reset();
                    {
                        const uintptr_t next = r.slots[slot].generation + 1;
                        if (next == 0 ||
                            next >= (uintptr_t{1} << kSlotBits)) {
                            r.slots[slot].generation = 0;
                        } else {
                            r.slots[slot].generation = next;
                            r.free_slots.push_back(slot);
                        }
                    }
                    kick_watchdog_locked(r);
                    break;
                default:
                    ++r.stale_callbacks;
                    break;
            }
            r.cv.notify_all();
        }
        if (post) deliver_post(exec, handle);
    } catch (...) {
        // noexcept 边界: 注册表锁异常等极端情况吞掉, 不让驱动线程崩。
        // 代价是该等待可能丢失 —— inflight/watchdog 仍可观测并取消。
    }
}

struct ArmOutcome {
    bool suspend = false;  // true: 帧挂起等 post; false: 同步继续
    int error = 0;         // launch 失败码 (await_resume 抛 CudaError)
    std::exception_ptr exception;  // launcher 抛的异常 (await_resume 重抛)
};

// 武装一次等待: 注册完成状态 -> 调 launcher(cb, token) -> 定终态。
// completion/slot_out 供 awaiter 持有 (读取消原因、析构时收尾)。
template <typename Launch>
ArmOutcome arm(rt::RtExecutor* exec, std::coroutine_handle<> handle,
               std::shared_ptr<void> keepalive_a,
               std::shared_ptr<void> keepalive_b, Launch&& launch,
               std::shared_ptr<Completion>& completion_out,
               size_t& slot_out) {
    Registry& r = registry();
    auto completion = std::make_shared<Completion>();
    completion->exec = exec;
    completion->handle = handle;
    completion->keepalive_a = std::move(keepalive_a);
    completion->keepalive_b = std::move(keepalive_b);
    completion->armed_at = std::chrono::steady_clock::now();

    size_t slot = 0;
    uintptr_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(r.mutex);
        if (!r.free_slots.empty()) {
            slot = r.free_slots.back();
            r.free_slots.pop_back();
        } else {
            slot = r.slots.size();
            r.slots.emplace_back();
        }
        r.slots[slot].completion = completion;
        generation = r.slots[slot].generation;
        inc_inflight_locked(r, exec);
        kick_watchdog_locked(r);
    }
    completion_out = completion;
    slot_out = slot;

    ArmOutcome out;
    int err = 0;
    try {
        err = launch(&completion_cb, encode_token(slot, generation));
    } catch (...) {
        out.exception = std::current_exception();
        std::lock_guard<std::mutex> lock(r.mutex);
        ++r.launcher_exceptions;
        if (completion->phase == 0 || completion->phase == 1) {
            // launcher 抛异常 = 未成功安排 (若它已安排回调又抛, 迟到
            // 回调按 late 丢弃)。完成状态在此终结, 不泄漏。
            completion->phase = 3;
            completion->error = kCancelled;  // 占位, 异常优先于错误码
            dec_inflight_locked(r, exec);
        }
        r.cv.notify_all();
        return out;
    }
    if (err != 0) {
        out.error = err;
        std::lock_guard<std::mutex> lock(r.mutex);
        ++r.launcher_failures;
        if (completion->phase == 0 || completion->phase == 1) {
            completion->phase = 3;
            completion->error = err;
            dec_inflight_locked(r, exec);
        }
        r.cv.notify_all();
        return out;
    }
    std::lock_guard<std::mutex> lock(r.mutex);
    if (completion->phase == 0) {
        completion->phase = 1;  // 真挂起, 等回调/取消 post
        out.suspend = true;
    }
    // phase 2: 武装期已同步完成; phase 3: 武装期已被取消。
    // 两者都不挂起, await_resume 按状态抛/过。
    return out;
}

// awaiter 析构收尾 (executor 线程, 或帧销毁线程)。
inline void awaiter_done(size_t slot,
                         const std::shared_ptr<Completion>& completion) {
    if (!completion) return;
    Registry& r = registry();
    std::lock_guard<std::mutex> lock(r.mutex);
    completion->awaiter_done = true;
    if (completion->phase == 0 || completion->phase == 1) {
        // 帧在等待中被销毁: 转 abandoned。回调之后到达不碰 executor,
        // 只释放保活; 永不到达则条目留在注册表可见 (abandoned_pending)。
        completion->phase = 4;
        dec_inflight_locked(r, completion->exec);
        ++r.abandoned_pending;
        ++r.abandoned_waits;
    } else {
        maybe_free_slot_locked(r, slot);
    }
    r.cv.notify_all();
}

// watchdog: 取消 stop 已请求的在途等待、计 suspected_lost、
// 在本线程释放 retire 队列的保活 (先绑 context, 不在驱动回调线程
// 调 cuStreamDestroy)。无在途且 retire 空时退出, 下次武装再拉起。
inline void watchdog_loop() {
    Registry& r = registry();
    for (;;) {
        std::vector<std::pair<rt::RtExecutor*, std::coroutine_handle<>>>
            to_post;
        std::vector<std::shared_ptr<Completion>> to_retire;
        {
            std::unique_lock<std::mutex> lock(r.mutex);
            r.cv.wait_for(lock, std::chrono::milliseconds(1));
            const auto now = std::chrono::steady_clock::now();
            const uint64_t threshold = r.lost_threshold_ms.load(
                std::memory_order_relaxed);
            for (auto& s : r.slots) {
                if (!s.completion) continue;
                Completion& c = *s.completion;
                if (c.phase != 0 && c.phase != 1) continue;
                if (c.exec->stop_requested()) {
                    const bool was_suspended = c.phase == 1;
                    c.phase = 3;
                    c.error = kCancelled;
                    ++r.cancelled;
                    if (was_suspended) {
                        // pending-post 计入 inflight, post 落地后递减。
                        ++r.pending_posts;
                        to_post.emplace_back(c.exec, c.handle);
                    } else {
                        dec_inflight_locked(r, c.exec);
                    }
                    // phase 0: await_suspend 看到终态同步返回, 不 post
                    // (帧还在 executor 线程的 resume 栈上)。
                } else if (threshold != 0 && !c.lost_counted &&
                           now - c.armed_at >
                               std::chrono::milliseconds(threshold)) {
                    c.lost_counted = true;
                    ++r.suspected_lost;
                }
            }
            to_retire.swap(r.retire_queue);
            // post 失败重投队列一并取走 (inflight 含 pending-post,
            // 重投未成功前 inflight>0, watchdog 不会误退出)。
            to_post.insert(to_post.end(), r.post_retry_queue.begin(),
                           r.post_retry_queue.end());
            r.post_retry_queue.clear();
            if (r.inflight == 0 && to_retire.empty() && to_post.empty()) {
                r.watchdog_running = false;
                r.cv.notify_all();
                return;
            }
            r.cv.notify_all();
        }
        for (auto& [exec, handle] : to_post) deliver_post(exec, handle);
        if (!to_retire.empty()) {
            // 保活释放可能 cuStreamDestroy/cuEventDestroy: 本线程先绑
            // context。绑不上 (无 GPU) 时 destroy 返回错误码被 Impl 忽略,
            // 与 cuda.h 既有语义一致, 不在此假装成功。
            if constexpr (driver_path_available) {
                (void)cuda::ensure_cuda_initialized();
            }
            to_retire.clear();  // 在 watchdog 线程释放
        }
    }
}

// 真路径前置: 绑定当前线程 CUDA context。成功返回 0; 失败返回真实
// init 错误码 (与 INVALID_CONTEXT 假报错可区分)。无 driver 路径时
// 返回 kNoCudaHeaders。注入 launcher 路径不调用本函数。
inline int ensure_context() noexcept {
    if constexpr (!driver_path_available) {
        return kNoCudaHeaders;
    } else {
        try {
            if (cuda::ensure_cuda_initialized()) return 0;
        } catch (...) {
        }
        const int err = static_cast<int>(cuda::cuda_init_error());
        return err != 0 ? err : kNoCudaHeaders;
    }
}

inline int launch_host_func(CUstream stream, void (*cb)(void*), void* user) {
    if constexpr (!driver_path_available) {
        (void)stream; (void)cb; (void)user;
        return kNoCudaHeaders;
    } else {
        return static_cast<int>(cuLaunchHostFunc(stream, cb, user));
    }
}

// stream/event awaiter 共用骨架: 武装、终态读取、析构收尾。
class AwaiterBase {
public:
    // preset_error 非 0 表示等待目标本身无效 (空 event / moved-from
    // 对象): 不挂起、不 launch, await_resume 抛 CudaError(preset)。
    // 与 cuda.h CompletionAwaiter preset_error 同口径。
    explicit AwaiterBase(int preset_error = 0)
        : error_(preset_error), preset_(preset_error != 0) {}
    AwaiterBase(const AwaiterBase&) = delete;
    AwaiterBase& operator=(const AwaiterBase&) = delete;
    AwaiterBase(AwaiterBase&& other) noexcept
        : error_(other.error_),
          preset_(other.preset_),
          completion_(std::move(other.completion_)),
          slot_(other.slot_),
          exception_(std::move(other.exception_)) {
        other.slot_ = kNoSlot;
        // moved-from awaiter 再被 co_await 是无效等待, 显式失败,
        // 不拿残留句柄重查/重 launch 假成功。
        other.moved_from_ = true;
        other.error_ = kInvalidValue;
    }
    AwaiterBase& operator=(AwaiterBase&&) = delete;
    ~AwaiterBase() {
        if (slot_ != kNoSlot) awaiter_done(slot_, completion_);
    }

protected:
    static constexpr size_t kNoSlot = static_cast<size_t>(-1);

    bool invalid_target() const noexcept { return preset_ || moved_from_; }

    template <typename Promise, typename Launch>
    bool suspend_with(std::coroutine_handle<Promise> h,
                      std::shared_ptr<void> keepalive_a,
                      std::shared_ptr<void> keepalive_b, Launch&& launch) {
        if (invalid_target()) return false;  // await_resume 抛 preset
        ArmOutcome out = arm(h.promise().rt_executor(), h,
                             std::move(keepalive_a), std::move(keepalive_b),
                             std::forward<Launch>(launch), completion_,
                             slot_);
        error_ = out.error;
        exception_ = out.exception;
        return out.suspend;
    }

    // await_resume 的错误优先级: launcher 异常 > launch 错误码 >
    // 取消。无错返回 0。调用方在此之后做真路径 post-query。
    int terminal_error() {
        if (exception_) std::rethrow_exception(exception_);
        if (error_ != 0) return error_;
        if (completion_) {
            Registry& r = registry();
            std::lock_guard<std::mutex> lock(r.mutex);
            if (completion_->phase == 3) return completion_->error;
        }
        return 0;
    }

    int error_ = 0;

private:
    bool preset_ = false;
    bool moved_from_ = false;
    std::shared_ptr<Completion> completion_;
    size_t slot_ = kNoSlot;
    std::exception_ptr exception_;
};

} // namespace detail

/// 全部 executor 的在途等待总数 (含 pending-post)。
inline uint64_t inflight_count() {
    detail::Registry& r = detail::registry();
    std::lock_guard<std::mutex> lock(r.mutex);
    return r.inflight;
}

/// 单个 executor 的在途等待数 (含 pending-post)。销毁该 executor 前
/// 必须为 0; 归零保证再无完成/取消回调会 post_ready 触碰它。
inline uint64_t inflight_count(const rt::RtExecutor& exec) {
    detail::Registry& r = detail::registry();
    std::lock_guard<std::mutex> lock(r.mutex);
    auto it = r.inflight_by_exec.find(&exec);
    return it == r.inflight_by_exec.end() ? 0 : it->second;
}

/// 全部计数快照, 见 Stats 字段注释。
inline Stats stats() {
    detail::Registry& r = detail::registry();
    std::lock_guard<std::mutex> lock(r.mutex);
    Stats s;
    s.inflight = r.inflight;
    s.pending_posts = r.pending_posts;
    s.post_failures = r.post_failures;
    s.abandoned_pending = r.abandoned_pending;
    s.completed = r.completed;
    s.cancelled = r.cancelled;
    s.duplicate_callbacks = r.duplicate_callbacks;
    s.late_callbacks = r.late_callbacks;
    s.stale_callbacks = r.stale_callbacks;
    s.abandoned_callbacks = r.abandoned_callbacks;
    s.abandoned_waits = r.abandoned_waits;
    s.launcher_failures = r.launcher_failures;
    s.launcher_exceptions = r.launcher_exceptions;
    s.suspected_lost = r.suspected_lost;
    const auto now = std::chrono::steady_clock::now();
    int64_t oldest = 0;
    for (auto& slot : r.slots) {
        if (!slot.completion) continue;
        const auto& c = *slot.completion;
        if (c.phase != 0 && c.phase != 1) continue;
        const int64_t age = std::chrono::duration_cast<std::chrono::milliseconds>(
                                now - c.armed_at)
                                .count();
        if (age > oldest) oldest = age;
    }
    s.oldest_inflight_ms = oldest;
    return s;
}

/// 回调丢失嫌疑阈值: 等待超过此时长仍无回调计一次 suspected_lost
/// (只计数不取消 —— 长 kernel 合法)。0 = 关闭。默认 10s。
inline void set_lost_callback_threshold(std::chrono::milliseconds threshold) {
    detail::registry().lost_threshold_ms.store(
        static_cast<uint64_t>(threshold.count()), std::memory_order_relaxed);
}

/// 等全部 inflight 归零 (不驱动 executor)。超时返回 false。
inline bool wait_inflight_zero(std::chrono::milliseconds timeout) {
    detail::Registry& r = detail::registry();
    std::unique_lock<std::mutex> lock(r.mutex);
    return r.cv.wait_for(lock, timeout, [&] { return r.inflight == 0; });
}

/// 等单个 executor 的 inflight 归零 (不驱动 executor, 不被其它
/// executor 的在途等待绑住)。超时返回 false。
inline bool wait_inflight_zero(const rt::RtExecutor& exec,
                               std::chrono::milliseconds timeout) {
    detail::Registry& r = detail::registry();
    std::unique_lock<std::mutex> lock(r.mutex);
    return r.cv.wait_for(lock, timeout, [&] {
        auto it = r.inflight_by_exec.find(&exec);
        return it == r.inflight_by_exec.end() || it->second == 0;
    });
}

/// 可执行 shutdown: request_stop (watchdog 取消在途 GPU 等待, 帧以
/// CudaError(kCancelled) 唤醒) + 驱动 run() 直到 executor 静止且
/// 该 executor 的 inflight==0 (其它 executor 在途不绑本 shutdown)。
/// 空闲按 idle_wait_hint 睡眠, 不忙旋。必须在 executor
/// 线程调用 (run() 契约)。超时返回 false —— 如任务捕获取消后反复
/// 重等; 此时 inflight/stats() 给出卡住的证据, 不假装关停成功。
inline bool shutdown(rt::RtExecutor& exec, std::chrono::milliseconds timeout) {
    exec.request_stop();
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        exec.run();
        if (exec.is_finished() && inflight_count(exec) == 0) return true;
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return false;
        auto hint = exec.idle_wait_hint(std::chrono::milliseconds(1));
        if (hint.count() == 0 && !exec.has_local_work())
            hint = std::chrono::microseconds(200);  // 等外部回调, 不忙旋
        const auto remaining =
            std::chrono::duration_cast<std::chrono::microseconds>(deadline - now);
        if (hint > remaining) hint = remaining;
        if (hint.count() > 0) std::this_thread::sleep_for(hint);
    }
}

// ---------------------------------------------------------------------------
// await_stream: 等 stream 中此前提交的工作完成, 在 executor 线程恢复。
// ---------------------------------------------------------------------------
class stream_awaiter : public detail::AwaiterBase {
public:
    explicit stream_awaiter(CUstream stream, LaunchFn launcher = {},
                            std::shared_ptr<void> keepalive = {},
                            int preset_error = 0)
        : detail::AwaiterBase(preset_error),
          stream_(stream),
          launcher_(std::move(launcher)),
          keepalive_(std::move(keepalive)) {}

    bool await_ready() noexcept {
        if (invalid_target()) return true;  // await_resume 抛 preset
        if (launcher_) return false;  // 注入完成源: 必须真挂起走回调路径
        if (const int err = detail::ensure_context(); err != 0) {
            error_ = err;
            return true;  // 不挂起, await_resume 抛 —— 显式失败, 不假成功
        }
        const int q = static_cast<int>(cuStreamQuery(stream_));
        if (q == CUDA_SUCCESS) return true;   // 已完成: 同步继续 (仍在 rt 线程)
        if (q == kCudaNotReady) return false; // 在途: 挂起等回调
        error_ = q;
        return true;  // 真实错误: 不挂起, await_resume 抛
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> h) {
        if (invalid_target()) return false;
        if (launcher_) {
            return suspend_with(h, keepalive_, nullptr,
                                [this](void (*cb)(void*), void* user) {
                                    return launcher_(cb, user);
                                });
        }
        return suspend_with(h, keepalive_, nullptr,
                            [this](void (*cb)(void*), void* user) {
                                return detail::launch_host_func(stream_, cb,
                                                                user);
                            });
    }

    void await_resume() {
        if (const int err = terminal_error(); err != 0)
            throw CudaError(err, "await_stream failed");
        if (!launcher_ && driver_path_available) {
            // host func 已触发 = 此前工作已完成; 若 query 仍报真实错误
            // (如异步执行错误), 在此显式抛出。NOT_READY 只可能来自回调之后
            // 新提交的工作, 不算本次等待的错误。
            if (const int err = detail::ensure_context(); err != 0)
                throw CudaError(err, "await_stream context unavailable");
            const int q = static_cast<int>(cuStreamQuery(stream_));
            if (q != CUDA_SUCCESS && q != kCudaNotReady)
                throw CudaError(q, "stream error after completion");
        }
    }

private:
    CUstream stream_;
    LaunchFn launcher_;
    std::shared_ptr<void> keepalive_;
};

/// 裸句柄: 调用方保证 stream 在等待完成前不被 destroy。
inline stream_awaiter await_stream(CUstream stream) {
    return stream_awaiter(stream);
}
/// 对象重载: 保活底层 stream 到等待终结, 等待期间销毁 CudaStream 安全
/// (与 cuda::await_stream(const CudaStream&) 同语义)。
inline stream_awaiter await_stream(const cuda::CudaStream& stream) {
    if (!stream.valid())  // moved-from: 不当 legacy stream 假成功
        return stream_awaiter(nullptr, {}, {}, kInvalidValue);
    return stream_awaiter(stream.get(), {}, stream.keepalive());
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
// event 必须已 record; 空 event/moved-from 对象显式抛 kInvalidValue
// (与 cuda::await_event 一致)。
// ---------------------------------------------------------------------------
class event_awaiter : public detail::AwaiterBase {
public:
    event_awaiter(CUevent event, CUstream stream, LaunchFn launcher = {},
                  std::shared_ptr<void> keepalive_event = {},
                  std::shared_ptr<void> keepalive_stream = {},
                  int preset_error = 0)
        : detail::AwaiterBase(preset_error),
          event_(event),
          stream_(stream),
          launcher_(std::move(launcher)),
          keepalive_event_(std::move(keepalive_event)),
          keepalive_stream_(std::move(keepalive_stream)) {}

    bool await_ready() noexcept {
        if (invalid_target()) return true;  // await_resume 抛 preset
        if (launcher_) return false;
        if (const int err = detail::ensure_context(); err != 0) {
            error_ = err;
            return true;
        }
        const int q = static_cast<int>(cuEventQuery(event_));
        if (q == CUDA_SUCCESS) return true;
        if (q == kCudaNotReady) return false;
        error_ = q;
        return true;
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> h) {
        if (invalid_target()) return false;
        if (!launcher_) {
            if (const int err = detail::ensure_context(); err != 0) {
                error_ = err;
                return false;
            }
            const int w = static_cast<int>(
                cuStreamWaitEvent(stream_, event_, 0));
            if (w != CUDA_SUCCESS) {
                error_ = w;
                return false;
            }
            return suspend_with(h, keepalive_stream_, keepalive_event_,
                                [this](void (*cb)(void*), void* user) {
                                    return detail::launch_host_func(stream_,
                                                                    cb, user);
                                });
        }
        return suspend_with(h, keepalive_stream_, keepalive_event_,
                            [this](void (*cb)(void*), void* user) {
                                return launcher_(cb, user);
                            });
    }

    void await_resume() {
        if (const int err = terminal_error(); err != 0)
            throw CudaError(err, "await_event failed");
        if (!launcher_ && driver_path_available && event_) {
            if (const int err = detail::ensure_context(); err != 0)
                throw CudaError(err, "await_event context unavailable");
            const int q = static_cast<int>(cuEventQuery(event_));
            if (q != CUDA_SUCCESS && q != kCudaNotReady)
                throw CudaError(q, "event error after completion");
        }
    }

private:
    CUevent event_;
    CUstream stream_;
    LaunchFn launcher_;
    std::shared_ptr<void> keepalive_event_;
    std::shared_ptr<void> keepalive_stream_;
};

/// 裸句柄: 调用方保证 event/stream 在等待完成前不被 destroy。
/// event=nullptr 无 legacy event 语义, 显式失败 (cuda.h 同口径)。
inline event_awaiter await_event(CUevent event, CUstream stream) {
    return event_awaiter(event, stream, {}, {}, {},
                         event ? 0 : kInvalidValue);
}
/// 对象重载: 同时保活 event 与 stream 到等待终结, 等待期间销毁
/// CudaEvent/CudaStream 对象安全 (与 cuda::await_event 同语义)。
inline event_awaiter await_event(const cuda::CudaEvent& event,
                                 const cuda::CudaStream& stream) {
    if (!event.valid() || !stream.valid())  // moved-from 显式失败
        return event_awaiter(nullptr, nullptr, {}, {}, {}, kInvalidValue);
    return event_awaiter(event.get(), stream.get(), {}, event.keepalive(),
                         stream.keepalive());
}
/// 注入完成源版本 (测试 / 自定义通知机制)。空 event 仍显式失败,
/// launcher 不会被调用。
inline event_awaiter await_event(CUevent event, CUstream stream,
                                 LaunchFn launcher) {
    return event_awaiter(event, stream, std::move(launcher), {}, {},
                         event ? 0 : kInvalidValue);
}

} // namespace flowcoro::rt_cuda
