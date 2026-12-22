#pragma once

// =====================================================================
// flowcoro/channel.h — 协程有界/无界通道（mutex + FIFO 等待队列）
//
// 语义契约（2026-12-22 显式化，对齐 Kun message_bus 的实战教训：
// 满/关/丢弃必须显式可观测，绝不静默；同日两席评审修复波补齐
// 取消摘队 / schedule 失败传导 / 异常安全 / 拷贝移动析构语义）：
//
//   · send() 返回 true ⇔ 元素已入队；返回 false ⇔ 通道已关闭。
//     **不会**因「满」或竞态被唤醒后虚假失败 —— 满时挂起等待，
//     被唤醒后若空间又被先到者占走，会重新排队继续等（FIFO 公平：
//     后到发送者不得插队到已排队发送者之前）。
//   · recv() 返回有值 ⇔ 取到元素；返回 nullopt ⇔ 通道已关闭且
//     缓冲已空。**不会**因竞态虚假返回 nullopt 冒充关闭 —— 多个
//     接收者竞争时落败者重新排队继续等。关闭后缓冲元素仍可取完，
//     取完才返回 nullopt（drain 语义）。
//   · close() 幂等，返回是否由本次调用完成关闭；唤醒全部等待者：
//     等待中的 send 返回 false（计入 send_rejected_closed），等待中
//     的 recv 先取完缓冲、空了返回 nullopt。
//   · capacity==0 表示无界（永不因满挂起），其余为有界背压。
//   · try_send/try_recv 非阻塞版（任意线程可调）：满/空/关闭立即
//     返回，拒绝计数。try_send 按值传参，拒绝时 value 随形参析构
//     （不可回收，需要回收载荷请用 BoundedChannel::
//     try_push_recoverable，或先 stats()/size() 预检）。
//   · stats() 暴露 sent/received/拒绝计数/高水位/等待者数/
//     schedule 失败数/摘队数，背压与丢弃在运行期可观测，不靠猜。
//
// 拷贝 / 移动 / 析构（句柄语义，类似 shared_ptr）：
//   · 拷贝 Channel **共享同一底层通道**（同一缓冲/队列/计数），
//     不是复制一份新通道。拷贝赋值改绑到对方的通道。
//   · 移动后源对象是「已关闭的空通道」：capacity()/size()==0、
//     is_closed()/drained()==true、try_send 返回 false、try_recv
//     返回 nullopt、send 返回 false、recv 返回 nullopt、close()
//     返回 false、stats() 全零且 closed==true。绝不空指针解引用。
//   · **最后一个** Channel 句柄析构时自动 close() 并唤醒全部等待
//     者（等待者靠帧内持有的共享状态保活到退出，不会悬垂）；
//     还有其它句柄存活时单个句柄析构不关闭通道。显式 close()
//     仍然推荐：析构关闭是兜底，不是流程控制手段。
//
// 取消 / 帧销毁（RAII 摘队，对齐 task.h 的 awaitable 契约）：
//   · 等待者节点活在 send/recv 协程帧里并自带析构摘队：帧在排队
//     等待期间被销毁（Task 被丢弃/取消走延迟销毁、或异常展开），
//     节点自动从等待队列摘除，队列里永不留悬垂 Waiter*；若摘的是
//     队首且新队首已可推进（有空间/有元素/已关闭），链式唤醒新
//     队首，不留「空间空着、队首没了、后面的人挂死」。
//   · 残差（明说）：唤醒**已经投递**进调度池、但尚未执行时宿主
//     销毁该帧，池队列里的 resume 无法撤回（调度池无取消令牌
//     API），可能 resume 到已销毁帧。此窗口归核心调度的销毁协议
//     治理；本模块把该情形计入 stats().wake_detached_inflight
//     使其可观测，但不假装已消除。摘队本身保证的是：销毁之后
//     不再有**新的**唤醒投递给该帧。
//
// 唤醒投递与 schedule 失败传导（共性病①在本模块的落地）：
//   · 唤醒经 CoroutineManager::schedule_resume 投递（不在持锁状态
//     下 resume，避免重入死锁与回调风暴）。等待者状态机
//     （Running/Suspending/Suspended/WakeScheduled，见 Waiter）
//     保证同一帧至多一个 resume 在途：运行中的帧绝不被 schedule
//     （旧实现第二轮等待起 handle 残留，运行中也能被投递 resume
//     → 双 resume / UAF 级竞态，2026-12-22 评审抓出）；且只有
//     ack 协程在帧真正挂起后确认的 Suspended 态才允许 schedule，
//     resume 绝不赶在挂起完成之前与挂起线程并发写同一帧
//     （ASan 压测实锤窗口，基线代码同病，本次一并关闭）。真正
//     等待时每 send/recv 懒分配一个 ack 协程帧并复用，无竞争
//     快路径零额外分配。
//   · schedule_resume 返回 false（调度池已停等）**不再吞掉**：
//     计入 stats().wake_schedule_failures，并由唤醒方线程 inline
//     resume 兜底（迭代式投递，唤醒链不递归爆栈），等待者不会
//     静默永久挂死。兜底意味着被唤醒协程在唤醒方线程上运行一
//     段：它不得在该段里销毁/赋值正在执行 close/try_send 的那个
//     Channel 对象本身（常规对象生命周期契约，正常 schedule 路径
//     无此重入）。
//
// 类型要求与异常安全：
//   · T 必须 nothrow 可移动构造/赋值且可析构（static_assert，
//     与 BoundedChannel 同口径）。std::string / std::vector /
//     std::shared_ptr 等均满足。
//   · 状态变更顺序保证抛异常不留半截状态：入队先 push_back 成功
//     才摘队/计数/唤醒；出队先把元素 move 进结果才 pop/摘队；
//     唤醒收集用固定大小批次、close 迭代式逐个唤醒，均不分配
//     内存。分配失败（bad_alloc）显式抛给调用方，等待者仍在队
//     中或由析构摘队+链式唤醒接力，不静默挂死/丢消息。
// =====================================================================

#include "core.h"
#include "memory_pool.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace flowcoro {

namespace detail {
// 测试/混沌注入缝：置 true 时 Channel 的唤醒投递模拟
// schedule_resume 失败，走计数 + inline resume 兜底路径。
// 生产代码不要动它；默认 false，唤醒热路径只多一次 relaxed load。
inline std::atomic<bool>& channel_force_schedule_failure() noexcept {
    static std::atomic<bool> flag{false};
    return flag;
}
}  // namespace detail

template<typename T>
class Channel {
    static_assert(std::is_nothrow_move_constructible_v<T>,
                  "Channel<T>: T 必须 nothrow 可移动构造");
    static_assert(std::is_nothrow_move_assignable_v<T>,
                  "Channel<T>: T 必须 nothrow 可移动赋值");
    static_assert(std::is_destructible_v<T>,
                  "Channel<T>: T 必须可析构");

private:
    struct Waiter;

    struct ChannelState {
        std::deque<T> buffer;
        mutable std::mutex mutex;
        bool closed = false;
        size_t capacity;  // 0 = 无界

        // FIFO 等待队列：节点由等待者协程帧持有（send/recv 局部
        // 变量），队列只存指针；仅队首等待者可消费新空间/新元素
        // （防插队饿死）。节点析构自摘队，指针永不悬垂。
        std::deque<Waiter*> send_waiters;
        std::deque<Waiter*> recv_waiters;

        // 存活的 Channel 句柄数（拷贝 +1、析构 -1、移动转移）。
        // 归零时最后一个句柄析构负责 close。帧内保活的
        // shared_ptr<ChannelState> 不计入此数。
        std::atomic<size_t> channel_refs{0};

        std::uint64_t sent = 0;
        std::uint64_t received = 0;
        std::uint64_t send_rejected_closed = 0;
        std::uint64_t send_rejected_full = 0;
        std::uint64_t recv_rejected_empty = 0;
        std::uint64_t wake_schedule_failures = 0;
        std::uint64_t waiters_detached = 0;
        std::uint64_t wake_detached_inflight = 0;
        size_t high_watermark = 0;

        explicit ChannelState(size_t cap) : capacity(cap) {}

        bool has_space() const {
            return capacity == 0 || buffer.size() < capacity;
        }
    };

    // 等待者节点：活在 send/recv 协程帧里，析构自摘队。
    //
    // 三态状态机（全部字段由 ChannelState::mutex 保护）：
    //   Running       帧正在运行（尚未挂起 / 已被唤醒重新判定 /
    //                 判定完等待、await_suspend 尚未执行）。
    //                 此态 mark_wake 只置 wake_pending，**绝不**
    //                 schedule_resume —— handle 此时可能是上一
    //                 轮残留的，投递即双 resume（旧实现 bug）。
    //   Suspending    await_suspend 已登记 handle、正对称转移到
    //                 ack 协程，帧挂起尚未被确认。此态 mark_wake
    //                 只置 wake_pending，ack 见标志把控制转回
    //                 waiter 重新判定，绝不 schedule —— 否则
    //                 resume 可能赶在挂起完成之前执行，与挂起
    //                 线程并发写同一帧（ASan 压测实锤的 UAF
    //                 窗口，基线代码同病）。
    //   Suspended     ack 协程已在 waiter 真正挂起之后确认。
    //                 此态 mark_wake 转 WakeScheduled 并收集
    //                 handle 投递，恰好一次，且 resume 必然
    //                 发生在挂起完成之后。
    //   WakeScheduled resume 已收集/在途。mark_wake 只置
    //                 wake_pending 记一笔额外唤醒理由，帧恢复后
    //                 循环重新判定条件，理由不丢、也不重复投递。
    // wake_pending 的消费点：ack 协程见它则转回 waiter 重判；
    // 循环顶部在锁内清它并按最新条件重判（置位前的条件变更与
    // 置位同锁序，重判必然看得见）。
    struct Waiter {
        enum class Phase { Running, Suspending, Suspended, WakeScheduled };

        std::shared_ptr<ChannelState> state;  // 析构摘队时保活状态
        bool is_sender;
        Phase phase = Phase::Running;
        bool wake_pending = false;
        bool queued = false;
        std::coroutine_handle<> handle{};
        // 挂起确认协程（ack_loop）句柄，首次真正等待时懒创建、
        // 本次 send/recv 内复用，~Waiter 销毁其帧。ack 只在
        // waiter 帧执行 await_suspend/循环顶部时被对称转移/
        // inline resume，永不在其它线程运行，故可安全回指本
        // Waiter。创建失败（bad_alloc）显式抛给 send/recv。
        std::coroutine_handle<> ack_handle{};
        bool ack_needs_resume = false;

        Waiter(std::shared_ptr<ChannelState> s, bool sender)
            : state(std::move(s)), is_sender(sender) {}
        Waiter(const Waiter&) = delete;
        Waiter& operator=(const Waiter&) = delete;
        Waiter(Waiter&&) = delete;
        Waiter& operator=(Waiter&&) = delete;

        // 帧销毁/异常展开时摘队 + 链式唤醒新队首，并销毁 ack
        // 帧。正常完成路径循环已自行摘队（queued==false），
        // 摘队部分为 no-op。
        ~Waiter() {
            detach();
            if (ack_handle) ack_handle.destroy();
        }

        void detach() noexcept;  // 定义在 Channel 静态助手之后
    };

    // ack 协程载体：final_suspend suspend_never 自销毁帧；
    // 正常路径永不 co_return（循环等待下一轮确认），由
    // ~Waiter destroy() 收尾。
    struct AckTask {
        struct promise_type {
            AckTask get_return_object() {
                return {std::coroutine_handle<promise_type>::from_promise(
                    *this)};
            }
            std::suspend_never initial_suspend() noexcept { return {}; }
            std::suspend_never final_suspend() noexcept { return {}; }
            void return_void() noexcept {}
            void unhandled_exception() noexcept { std::terminate(); }
        };
        std::coroutine_handle<promise_type> handle;
    };

    // 挂起确认循环：每轮由 waiter 的 await_suspend 对称转移
    // 唤醒，此时 waiter 帧已真正挂起。无待处理唤醒则置
    // Suspended 放行 waker schedule；有 wake_pending 则对称
    // 转移回 waiter 重新判定（waiter 循环顶部再 inline resume
    // 本协程回到等待点）。
    static AckTask ack_loop(std::shared_ptr<ChannelState> state,
                            Waiter* waiter) {
        for (;;) {
            co_await std::suspend_always{};
            std::coroutine_handle<> waiter_handle{};
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (waiter->wake_pending) {
                    waiter->wake_pending = false;
                    waiter->phase = Waiter::Phase::Running;
                    waiter->ack_needs_resume = true;
                    waiter_handle = waiter->handle;
                } else {
                    waiter->phase = Waiter::Phase::Suspended;
                }
            }
            if (waiter_handle) {
                struct Transfer {
                    std::coroutine_handle<> target;
                    bool await_ready() const noexcept { return false; }
                    std::coroutine_handle<> await_suspend(
                        std::coroutine_handle<>) const noexcept {
                        return target;
                    }
                    void await_resume() const noexcept {}
                };
                co_await Transfer{waiter_handle};
            }
        }
    }

    // 固定大小唤醒批次：单次操作至多唤醒 2 个等待者（跨队列 1 +
    // 同队列链式 1）。不分配内存，mark_wake 不会因 bad_alloc 在
    // 已改状态后丢唤醒（旧实现 vector push 抛异常三处之一）。
    struct WakeBatch {
        std::array<std::coroutine_handle<>, 2> handles{};
        size_t count = 0;
        void add(std::coroutine_handle<> h) noexcept {
            if (h && count < handles.size()) handles[count++] = h;
        }
    };

    std::shared_ptr<ChannelState> state_;

    // 持锁调用：仅 Suspended（ack 已确认真挂起）才收集 handle
    // 投递，其余状态一律只置 wake_pending。
    static void mark_wake(Waiter* w, WakeBatch& out) noexcept {
        if (w->phase == Waiter::Phase::Suspended) {
            w->phase = Waiter::Phase::WakeScheduled;
            w->wake_pending = false;
            out.add(w->handle);
        } else {
            w->wake_pending = true;
        }
    }

    static void remove_waiter(std::deque<Waiter*>& q, Waiter* w) noexcept {
        for (auto it = q.begin(); it != q.end(); ++it) {
            if (*it == w) {
                q.erase(it);
                return;
            }
        }
    }

    // 解锁后投递唤醒。schedule 失败不吞：计数 + inline resume
    // 兜底。inline resume 期间产生的嵌套唤醒进 thread_local 队列
    // 迭代处理，唤醒链再长也不递归爆栈。
    static void deliver_wakes(
        const std::shared_ptr<ChannelState>& state,
        const WakeBatch& batch) noexcept {
        if (batch.count == 0) return;
        struct Pending {
            std::shared_ptr<ChannelState> state;
            std::coroutine_handle<> handle;
        };
        thread_local std::vector<Pending> queue;
        thread_local bool delivering = false;
        try {
            for (size_t i = 0; i < batch.count; ++i)
                queue.push_back(Pending{state, batch.handles[i]});
        } catch (...) {
            // 队列分配失败（OOM）：退化为直接投递，宁可递归也
            // 不丢唤醒。
            for (size_t i = 0; i < batch.count; ++i)
                deliver_one(state, batch.handles[i]);
            return;
        }
        if (delivering) return;  // 外层循环会迭代处理
        delivering = true;
        struct Guard {
            bool& flag;
            ~Guard() { flag = false; }
        } guard{delivering};
        // 索引游标迭代：deliver_one 期间嵌套唤醒只往队尾追加，
        // 本循环顺带处理，不递归、不 O(N^2) 擦除。
        for (size_t i = 0; i < queue.size(); ++i) {
            Pending p = std::move(queue[i]);
            deliver_one(p.state, p.handle);
        }
        queue.clear();
    }

    static void deliver_one(
        const std::shared_ptr<ChannelState>& state,
        std::coroutine_handle<> h) noexcept {
        if (!h) return;
        const bool forced =
            detail::channel_force_schedule_failure().load(
                std::memory_order_relaxed);
        if (!forced &&
            CoroutineManager::get_instance().schedule_resume(h)) {
            return;
        }
        // schedule 失败传导：计数可观测 + inline resume 兜底，
        // 等待者不静默永久挂死。h.done() 说明帧已完成（不应
        // 发生于三态机正常路径），此时 resume 是 UB，只计数。
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            ++state->wake_schedule_failures;
        }
        if (!h.done()) {
            try {
                h.resume();
            } catch (...) {
                // 协程异常应由其 promise 收口；此处吞掉只为
                // 保 deliver 的 noexcept 契约（析构路径依赖它）。
            }
        }
    }

    // 关闭共享状态：置 closed 后迭代式逐个唤醒全部等待者。
    // 不预分配收集数组（等待者数无界），close 在 OOM 下也能
    // 完成唤醒，析构兜底关闭依赖这一点。返回是否本次完成关闭。
    // 已关闭时仍扫一遍未唤醒等待者（幂等且补漏），返回 false。
    static bool close_state(
        const std::shared_ptr<ChannelState>& state) noexcept {
        bool first = false;
        for (;;) {
            WakeBatch batch;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (!state->closed) {
                    state->closed = true;
                    first = true;
                }
                Waiter* target = nullptr;
                for (auto* q :
                     {&state->send_waiters, &state->recv_waiters}) {
                    for (Waiter* w : *q) {
                        if (w->phase != Waiter::Phase::WakeScheduled &&
                            !w->wake_pending) {
                            target = w;
                            break;
                        }
                    }
                    if (target) break;
                }
                if (!target) break;
                mark_wake(target, batch);
            }
            deliver_wakes(state, batch);
            // 每轮恰标记一个等待者（转 WakeScheduled 或置
            // wake_pending）；被标记者运行后自行摘队或消费标志
            // 后重判退出，新等待者在 closed 后不会再入队，
            // 故循环必然终止。扫描 O(N^2) 仅在 close 冷路径。
        }
        return first;
    }

    // 释放本句柄对共享状态的引用；最后一个句柄析构/改绑时
    // 自动 close 并唤醒等待者。
    void release_state() noexcept {
        if (!state_) return;
        auto state = std::move(state_);
        if (state->channel_refs.fetch_sub(1, std::memory_order_acq_rel) ==
            1) {
            close_state(state);
        }
    }

    // ack 协程转回 waiter 后，waiter 循环顶部 inline resume
    // ack 使其回到等待点。返回是否处理了 ack 回收。
    static bool resume_ack_if_needed(Waiter& waiter) {
        std::coroutine_handle<> ack{};
        {
            std::lock_guard<std::mutex> lock(waiter.state->mutex);
            if (waiter.ack_needs_resume) {
                ack = waiter.ack_handle;
                waiter.ack_needs_resume = false;
            }
        }
        if (!ack) return false;
        ack.resume();  // ack 回到 suspend_always 等待点
        return true;
    }

    // 等待挂起：登记 handle、转 Suspending，对称转移到 ack
    // 协程确认真挂起（见 ack_loop）。wake_pending 已置位时
    // ack 立即转回 waiter 重新判定，不 schedule、不真挂起。
    struct WaitAwaiter {
        Waiter* waiter;
        bool await_ready() const noexcept { return false; }
        std::coroutine_handle<> await_suspend(std::coroutine_handle<> h) {
            if (!waiter->ack_handle) {
                // 首次等待懒创建 ack 帧（分配失败显式上抛，
                // waiter 仍在队中，帧展开时摘队接力）
                waiter->ack_handle =
                    ack_loop(waiter->state, waiter).handle;
            }
            std::lock_guard<std::mutex> lock(waiter->state->mutex);
            waiter->handle = h;
            waiter->phase = Waiter::Phase::Suspending;
            return waiter->ack_handle;
        }
        void await_resume() const noexcept {}
    };

public:
    struct Stats {
        std::uint64_t sent = 0;
        std::uint64_t received = 0;
        std::uint64_t send_rejected_closed = 0;
        std::uint64_t send_rejected_full = 0;
        std::uint64_t recv_rejected_empty = 0;
        // schedule_resume 失败次数（每次都已 inline resume 兜底）
        std::uint64_t wake_schedule_failures = 0;
        // 帧销毁/异常展开时析构摘队的等待者数
        std::uint64_t waiters_detached = 0;
        // 摘队时唤醒已在途的次数（见文件头残差说明）
        std::uint64_t wake_detached_inflight = 0;
        size_t size = 0;
        size_t capacity = 0;  // 0 = 无界（moved-from 亦为 0，
                              // 用 closed 区分）
        size_t high_watermark = 0;
        size_t send_waiters = 0;
        size_t recv_waiters = 0;
        bool closed = false;
    };

    explicit Channel(size_t capacity = 0)
        : state_(std::allocate_shared<ChannelState>(
              flowcoro::PoolAllocator<ChannelState>{}, capacity)) {
        state_->channel_refs.store(1, std::memory_order_relaxed);
    }

    // 拷贝共享同一底层通道（见文件头）。moved-from 源拷贝出
    // 的也是 moved-from 空通道。
    Channel(const Channel& other) : state_(other.state_) {
        if (state_)
            state_->channel_refs.fetch_add(1, std::memory_order_relaxed);
    }

    Channel(Channel&& other) noexcept : state_(std::move(other.state_)) {}

    Channel& operator=(const Channel& other) {
        if (this == &other || state_ == other.state_) return *this;
        if (other.state_)
            other.state_->channel_refs.fetch_add(
                1, std::memory_order_relaxed);
        release_state();
        state_ = other.state_;
        return *this;
    }

    Channel& operator=(Channel&& other) noexcept {
        if (this == &other) return *this;
        release_state();
        state_ = std::move(other.state_);
        return *this;
    }

    // 最后一个句柄析构自动 close 并唤醒等待者；仍有其它句柄
    // 时不关闭。moved-from 析构为 no-op。
    ~Channel() { release_state(); }

    // 发送：满时挂起（FIFO 排队），关闭时返回 false。见文件头契约。
    Task<bool> send(T value) {
        auto state = state_;  // 挂起期间保活状态
        if (!state) co_return false;  // moved-from：已关闭空通道
        Waiter waiter(state, /*is_sender=*/true);
        for (;;) {
            if (resume_ack_if_needed(waiter)) continue;
            WakeBatch wake;
            bool done = false;
            bool result = false;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                waiter.phase = Waiter::Phase::Running;
                waiter.handle = nullptr;
                waiter.wake_pending = false;
                if (state->closed) {
                    ++state->send_rejected_closed;
                    if (waiter.queued) {
                        remove_waiter(state->send_waiters, &waiter);
                        waiter.queued = false;
                    }
                    // 链式唤醒剩余发送者逐个退出，不留挂死等待者
                    if (!state->send_waiters.empty())
                        mark_wake(state->send_waiters.front(), wake);
                    done = true;
                    result = false;
                } else {
                    // 仅无人排队、或自己是队首时可占用空间（防插队）
                    const bool my_turn = state->send_waiters.empty() ||
                        (waiter.queued &&
                         state->send_waiters.front() == &waiter);
                    if (my_turn && state->has_space()) {
                        // 先入队成功才摘队/计数/唤醒：push_back 抛
                        // 异常（bad_alloc）时等待者仍在队中、计数
                        // 未动，异常显式抛给发送方，帧展开时析构
                        // 摘队并链式唤醒下一个发送者接力。
                        state->buffer.push_back(std::move(value));
                        if (waiter.queued) {
                            state->send_waiters.pop_front();
                            waiter.queued = false;
                        }
                        ++state->sent;
                        if (state->buffer.size() > state->high_watermark)
                            state->high_watermark = state->buffer.size();
                        if (!state->recv_waiters.empty())
                            mark_wake(state->recv_waiters.front(), wake);
                        // 链式唤醒：仍有空间则叫醒下一个排队发送者
                        if (state->has_space() &&
                            !state->send_waiters.empty())
                            mark_wake(state->send_waiters.front(), wake);
                        done = true;
                        result = true;
                    } else if (!waiter.queued) {
                        state->send_waiters.push_back(&waiter);
                        waiter.queued = true;
                    }
                }
            }
            deliver_wakes(state, wake);
            if (done) co_return result;
            co_await WaitAwaiter{&waiter};
        }
    }

    // 接收：空时挂起（FIFO 排队），关闭且取空后返回 nullopt。
    Task<std::optional<T>> recv() {
        auto state = state_;
        if (!state) co_return std::nullopt;  // moved-from
        Waiter waiter(state, /*is_sender=*/false);
        for (;;) {
            if (resume_ack_if_needed(waiter)) continue;
            WakeBatch wake;
            std::optional<T> result;
            bool done = false;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                waiter.phase = Waiter::Phase::Running;
                waiter.handle = nullptr;
                waiter.wake_pending = false;
                const bool my_turn = state->recv_waiters.empty() ||
                    (waiter.queued &&
                     state->recv_waiters.front() == &waiter);
                if (my_turn && !state->buffer.empty()) {
                    // 先把元素 move 进结果才 pop/摘队：抛异常时
                    // 元素与等待者都原地不动（T nothrow move 下
                    // 此处实际不抛，顺序为防御纵深）。
                    result = std::move(state->buffer.front());
                    state->buffer.pop_front();
                    if (waiter.queued) {
                        state->recv_waiters.pop_front();
                        waiter.queued = false;
                    }
                    ++state->received;
                    // 空间释放唤醒队首发送者（旧实现此处漏唤醒，
                    // 发送者会静默挂死到下一次 recv）
                    if (!state->send_waiters.empty())
                        mark_wake(state->send_waiters.front(), wake);
                    // 链式唤醒：缓冲仍有元素、或已关闭（剩余接收
                    // 者须醒来取空/退出）则叫醒下一个排队接收者。
                    // 缺 closed 条件时 close 竞态下队尾接收者会
                    // 在缓冲被队首取空后无人唤醒而挂死。
                    if ((!state->buffer.empty() || state->closed) &&
                        !state->recv_waiters.empty())
                        mark_wake(state->recv_waiters.front(), wake);
                    done = true;
                } else if (state->closed && state->buffer.empty()) {
                    if (waiter.queued) {
                        remove_waiter(state->recv_waiters, &waiter);
                        waiter.queued = false;
                    }
                    // 链式唤醒剩余接收者逐个退出，不留挂死等待者
                    if (!state->recv_waiters.empty())
                        mark_wake(state->recv_waiters.front(), wake);
                    done = true;  // result 保持 nullopt
                } else if (!waiter.queued) {
                    state->recv_waiters.push_back(&waiter);
                    waiter.queued = true;
                }
            }
            deliver_wakes(state, wake);
            if (done) co_return result;
            co_await WaitAwaiter{&waiter};
        }
    }

    // 非阻塞发送：成功 true；满/关闭 false 并计数。拒绝时 value
    // 随形参析构（不可回收，见文件头）。
    bool try_send(T value) {
        if (!state_) return false;  // moved-from
        WakeBatch wake;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (state_->closed) {
                ++state_->send_rejected_closed;
                return false;
            }
            if (!state_->send_waiters.empty() || !state_->has_space()) {
                ++state_->send_rejected_full;
                return false;
            }
            // 先入队成功才计数/唤醒；抛异常时状态未动，显式上抛
            state_->buffer.push_back(std::move(value));
            ++state_->sent;
            if (state_->buffer.size() > state_->high_watermark)
                state_->high_watermark = state_->buffer.size();
            if (!state_->recv_waiters.empty())
                mark_wake(state_->recv_waiters.front(), wake);
        }
        deliver_wakes(state_, wake);
        return true;
    }

    // 非阻塞接收：有值取走；空返回 nullopt 并计数（关闭且空同样
    // nullopt，用 is_closed()/drained() 区分）。
    std::optional<T> try_recv() {
        if (!state_) return std::nullopt;  // moved-from
        WakeBatch wake;
        std::optional<T> result;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (state_->buffer.empty() || !state_->recv_waiters.empty()) {
                ++state_->recv_rejected_empty;
                return std::nullopt;
            }
            result = std::move(state_->buffer.front());
            state_->buffer.pop_front();
            ++state_->received;
            if (!state_->send_waiters.empty())
                mark_wake(state_->send_waiters.front(), wake);
        }
        deliver_wakes(state_, wake);
        return result;
    }

    // 关闭：幂等，返回是否本次完成关闭。唤醒全部等待者（解锁后
    // 投递）；等待者自行摘队并按契约返回，缓冲元素仍可 drain。
    bool close() {
        if (!state_) return false;  // moved-from
        return close_state(state_);
    }

    bool is_closed() const {
        if (!state_) return true;
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->closed;
    }

    bool drained() const {
        if (!state_) return true;
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->closed && state_->buffer.empty();
    }

    size_t size() const {
        if (!state_) return 0;
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->buffer.size();
    }

    size_t capacity() const noexcept {
        return state_ ? state_->capacity : 0;
    }

    Stats stats() const {
        Stats s;
        if (!state_) {
            s.closed = true;  // moved-from：已关闭空通道
            return s;
        }
        std::lock_guard<std::mutex> lock(state_->mutex);
        s.sent = state_->sent;
        s.received = state_->received;
        s.send_rejected_closed = state_->send_rejected_closed;
        s.send_rejected_full = state_->send_rejected_full;
        s.recv_rejected_empty = state_->recv_rejected_empty;
        s.wake_schedule_failures = state_->wake_schedule_failures;
        s.waiters_detached = state_->waiters_detached;
        s.wake_detached_inflight = state_->wake_detached_inflight;
        s.size = state_->buffer.size();
        s.capacity = state_->capacity;
        s.high_watermark = state_->high_watermark;
        s.send_waiters = state_->send_waiters.size();
        s.recv_waiters = state_->recv_waiters.size();
        s.closed = state_->closed;
        return s;
    }
};

// Waiter 析构摘队：帧销毁/异常展开时从等待队列移除自己，
// 队列永不留悬垂指针；摘的是队首且新队首可推进时链式唤醒。
template<typename T>
void Channel<T>::Waiter::detach() noexcept {
    if (!state) return;
    WakeBatch wake;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!queued) return;
        auto& q = is_sender ? state->send_waiters : state->recv_waiters;
        const bool was_front = !q.empty() && q.front() == this;
        remove_waiter(q, this);
        queued = false;
        ++state->waiters_detached;
        if (phase == Phase::WakeScheduled)
            ++state->wake_detached_inflight;
        if (was_front && !q.empty()) {
            const bool can_progress =
                is_sender
                    ? (state->has_space() || state->closed)
                    : (!state->buffer.empty() || state->closed);
            if (can_progress) mark_wake(q.front(), wake);
        }
    }
    deliver_wakes(state, wake);
}

// 便利函数 - 使用内存池优化
template<typename T>
auto make_channel(size_t capacity = 0) {
    return std::allocate_shared<Channel<T>>(
        flowcoro::PoolAllocator<Channel<T>>{}, capacity);
}

} // namespace flowcoro
