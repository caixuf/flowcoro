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
//   · 唤醒已投递进调度池但尚未执行时宿主销毁该帧：帧被 pin，
//     真正销毁等 resume 执行完（核心销毁协议），不会 resume 到
//     已销毁帧；投递时帧已被认领销毁则 schedule_resume_ex 返回
//     FrameGone，本模块不 resume 并计数（见下）。摘队时唤醒在
//     途计入 stats().wake_detached_inflight 使其可观测。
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
//   · 唤醒投递用 schedule_resume_ex 分类，失败**不再一律吞掉
//     或一律 inline resume**（2026-12-22 复评 P1-6：旧实现把
//     FrameGone 当 schedule 失败 inline resume，被 drop 的
//     send/recv 复活执行 200/200 实测，ack 帧 double-free）：
//       - FrameGone（帧已完成/已认领销毁）：**绝不 resume**，
//         计入 stats().wake_frame_gone。唤醒批次携带帧的
//         FrameControl，投递前先 try_pin：标记与投递之间帧已
//         被真正销毁时 pin 失败直接按 FrameGone 处理，绝不
//         解引用已释放 handle（ASan 实锤的 done() UAF 窗口）；
//         pin 成功则投递期间帧不会被销毁。被 drop 的等待者留在
//         队列里直到帧真正销毁时析构摘队并链式唤醒新队首，
//         进度不丢、帧不复活。
//       - PoolStopped/AllocFailed：计入
//         stats().wake_schedule_failures，并由唤醒方线程
//         resume_inline 兜底（迭代式投递，唤醒链不递归爆栈；
//         resume_inline 自带销毁认领检查），等待者不会静默
//         永久挂死。兜底意味着被唤醒协程在唤醒方线程上运行
//         一段：它不得在该段里销毁/赋值正在执行 close/try_send
//         的那个 Channel 对象本身（常规对象生命周期契约，正常
//         schedule 路径无此重入）。
//       - Invalid：计数，不 resume 无效句柄。
//   · close() 单趟扫描标记全部等待者（代际标志防重复标记，
//     重复 close 在扫完后 O(1) 返回，不再 O(N^2) 逐个重扫
//     唤醒风暴）；标记数计入 stats().close_marked_waiters。
//     收集句柄的 vector 分配失败时退化为固定批次重扫（代际
//     标志保证不重复标记），close 在 OOM 下仍完成唤醒，析构
//     兜底关闭依赖这一点。
//   · 唤醒队列（thread_local）追加分配失败（OOM）时回滚已入队
//     前缀再直接投递整批，绝不双投递（旧实现前缀留在队列里
//     会被下一次投递再 resume 一遍）；计入
//     stats().wake_queue_oom_rollbacks。
//   · 故障注入缝（强制 schedule 失败 / 唤醒队列 OOM）编译期
//     门控 FLOWCORO_CHANNEL_TEST_HOOKS + per-state，生产构建
//     不定义宏即无注入后门、无热路径检查。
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
#include <new>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace flowcoro {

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
        // 变量），侵入式双向链表只存指针；仅队首等待者可消费新
        // 空间/新元素（防插队饿死）。节点析构自摘队，指针永不
        // 悬垂。侵入式链表使任意位置摘队 O(1)：旧 deque 实现
        // remove_waiter 线性扫描 + 中间擦除，close 后 N 个等待者
        // 退出即 O(N^2)（N=8000 实测 close 约 106ms 且不随标记
        // 扫描优化下降，瓶颈在此）。
        struct WaiterQueue {
            Waiter* head = nullptr;
            Waiter* tail = nullptr;
            size_t count = 0;
            bool empty() const noexcept { return head == nullptr; }
            Waiter* front() const noexcept { return head; }
            size_t size() const noexcept { return count; }
            void push_back(Waiter* w) noexcept;   // 定义见 Waiter 后
            void pop_front() noexcept;
            void remove(Waiter* w) noexcept;
        };
        WaiterQueue send_waiters;
        WaiterQueue recv_waiters;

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
        std::uint64_t wake_frame_gone = 0;
        std::uint64_t close_marked_waiters = 0;
        std::uint64_t wake_queue_oom_rollbacks = 0;
        std::uint64_t waiters_detached = 0;
        std::uint64_t wake_detached_inflight = 0;
        size_t high_watermark = 0;
        // close 代际：close 时 ++close_generation 并单趟标记全部
        // 等待者（Waiter::close_marked_gen 记已标记代际，防重复
        // 标记/唤醒风暴）；close_swept_gen == close_generation
        // 表示本代际已扫完，重复 close O(1) 返回。close 后新入队
        // 的 recv 等待者（缓冲非空且非队首）靠队首链式唤醒推进，
        // 不依赖重复 close 补扫。
        std::uint64_t close_generation = 0;
        std::uint64_t close_swept_gen = 0;
#ifdef FLOWCORO_CHANNEL_TEST_HOOKS
        // 故障注入缝（编译期门控 + per-state，生产构建不存在）：
        // force_schedule_failure 模拟 PoolStopped；wake_queue_
        // fail_after >= 0 时唤醒队列允许成功追加该次数后下一次
        // 追加模拟 bad_alloc（一次性，触发后自动解除）。
        std::atomic<bool> testing_force_schedule_failure{false};
        std::atomic<int> testing_wake_queue_fail_after{-1};
#endif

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
        std::uint64_t close_marked_gen = 0;  // 已被哪代 close 标记
        Waiter* q_prev = nullptr;  // 侵入式等待队列链表（持锁访问）
        Waiter* q_next = nullptr;
        std::coroutine_handle<> handle{};
        // 本帧的 FrameControl（首次挂起时经注册表捕获）：唤醒
        // 批次携带它，投递前 try_pin——帧已被 drop 销毁时 pin
        // 失败即 FrameGone，绝不解引用已释放的 handle（旧路径
        // schedule_resume_ex 对已注销帧读 handle.done() 是
        // UAF，ASan 实锤）；pin 成功则帧在投递完成前不会被
        // 销毁，分类/resume 读 handle 安全。
        detail::FrameControlPtr control;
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
    struct WakeItem {
        std::coroutine_handle<> handle{};
        detail::FrameControlPtr control;
    };
    struct WakeBatch {
        std::array<WakeItem, 2> items{};
        size_t count = 0;
        void add(std::coroutine_handle<> h,
                 const detail::FrameControlPtr& control) noexcept {
            if (h && count < items.size())
                items[count++] = WakeItem{h, control};
        }
    };

    std::shared_ptr<ChannelState> state_;

    // 持锁调用：仅 Suspended（ack 已确认真挂起）才收集 handle
    // 投递，其余状态一律只置 wake_pending。
    static void mark_wake(Waiter* w, WakeBatch& out) noexcept {
        if (w->phase == Waiter::Phase::Suspended) {
            w->phase = Waiter::Phase::WakeScheduled;
            w->wake_pending = false;
            out.add(w->handle, w->control);
        } else {
            w->wake_pending = true;
        }
    }

    // 解锁后投递唤醒。schedule 失败分类传导（见 deliver_one）。
    // inline resume 期间产生的嵌套唤醒进 thread_local 队列迭代
    // 处理，唤醒链再长也不递归爆栈。
    static void deliver_wakes(
        const std::shared_ptr<ChannelState>& state,
        const WakeBatch& batch) noexcept {
        deliver_wakes(state, batch.items.data(), batch.count);
    }

    static void deliver_wakes(
        const std::shared_ptr<ChannelState>& state,
        const WakeItem* items, size_t count) noexcept {
        if (count == 0) return;
        struct Pending {
            std::shared_ptr<ChannelState> state;
            WakeItem item;
        };
        thread_local std::vector<Pending> queue;
        thread_local bool delivering = false;
        const size_t queued_before = queue.size();
        try {
            for (size_t i = 0; i < count; ++i) {
#ifdef FLOWCORO_CHANNEL_TEST_HOOKS
                // 注入缝：允许成功追加 N 次后下一次模拟 bad_alloc
                const int fail_after =
                    state->testing_wake_queue_fail_after.load(
                        std::memory_order_relaxed);
                if (fail_after >= 0 &&
                    static_cast<int>(i) >= fail_after) {
                    state->testing_wake_queue_fail_after.store(
                        -1, std::memory_order_relaxed);
                    throw std::bad_alloc();
                }
#endif
                queue.push_back(Pending{state, items[i]});
            }
        } catch (...) {
            // 队列分配失败（OOM）：先回滚已入队前缀，再直接投递
            // 整批。旧实现不回滚，前缀留在队列里会被下一次
            // deliver_wakes 再投递一遍 → 同一帧双 resume。
            queue.resize(queued_before);
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                ++state->wake_queue_oom_rollbacks;
            }
            // 宁可递归也不丢唤醒（delivering 中时嵌套唤醒仍进
            // 队列由外层迭代处理；直接投递的这一批不在队列里，
            // 不会与外层重复）。
            for (size_t i = 0; i < count; ++i)
                deliver_one(state, items[i]);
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
            deliver_one(p.state, p.item);
        }
        queue.clear();
    }

    static void deliver_one(
        const std::shared_ptr<ChannelState>& state,
        const WakeItem& item) noexcept {
        const std::coroutine_handle<> h = item.handle;
        if (!h) return;
        using detail::ScheduleResult;
        // 先 pin 再碰 handle：标记收集与投递之间帧可能已被
        // drop 并真正销毁（摘队在销毁中完成），此时 handle 已
        // 释放，schedule_resume_ex 的 handle.done() 即 UAF。
        // pin 失败（已认领销毁）= FrameGone，不 resume 不解引用；
        // pin 成功保证投递期间帧不被销毁。
        detail::FramePin pin(item.control);
        if (item.control && !pin) {
            std::lock_guard<std::mutex> lock(state->mutex);
            ++state->wake_frame_gone;
            return;
        }
        ScheduleResult result;
#ifdef FLOWCORO_CHANNEL_TEST_HOOKS
        if (state->testing_force_schedule_failure.load(
                std::memory_order_relaxed)) {
            result = ScheduleResult::PoolStopped;  // 注入：模拟池停
        } else
#endif
        {
            result = CoroutineManager::get_instance()
                         .schedule_resume_ex(h);
        }
        switch (result) {
            case ScheduleResult::Scheduled:
                if (pin.reset())
                    CoroutineManager::get_instance().wake_reaper();
                return;
            case ScheduleResult::FrameGone:
                // 帧已完成/已认领销毁（等待者被 drop）：绝不
                // resume——旧实现把 FrameGone 当 schedule 失败
                // inline resume，被 drop 的 send/recv 复活执行
                // 并 double-free ack 帧（复评 P1-6，200/200
                // 实测）。单独计数；等待者留在队列里，帧真正
                // 销毁时析构摘队并链式唤醒新队首，进度不丢。
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    ++state->wake_frame_gone;
                }
                if (pin.reset())
                    CoroutineManager::get_instance().wake_reaper();
                return;
            case ScheduleResult::Invalid:
                // 无效句柄（不应发生）：计数，不 resume。
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    ++state->wake_schedule_failures;
                }
                if (pin.reset())
                    CoroutineManager::get_instance().wake_reaper();
                return;
            case ScheduleResult::PoolStopped:
            case ScheduleResult::AllocFailed:
            case ScheduleResult::Unregistered:
                break;
        }
        // schedule 失败传导：计数可观测 + inline resume 兜底，
        // 等待者不静默永久挂死。resume_inline 自带销毁认领/
        // executing 检查：分类与兜底之间帧被 drop 也不会复活。
        // Unregistered（等待者帧未注册控制块，如裸协程 co_await
        // channel）不是失败：按 core 协议内联恢复，不计 failure。
        if (result != ScheduleResult::Unregistered) {
            std::lock_guard<std::mutex> lock(state->mutex);
            ++state->wake_schedule_failures;
        }
        CoroutineManager::get_instance().resume_inline(h);
        if (pin.reset())
            CoroutineManager::get_instance().wake_reaper();
    }

    // 持锁调用：把等待者标记为已被本代 close 唤醒。Suspended
    // 转 WakeScheduled 并把句柄交给 collect（返回 false 表示
    // collect 失败、调用方须停扫稍后重扫，本等待者未标记）；
    // Running/Suspending 置 wake_pending（ack/循环顶部消费后
    // 按 closed 退出）；WakeScheduled 已有 resume 在途，帧恢复
    // 后循环顶部按 closed 退出，不再置标志制造额外唤醒理由。
    template<typename Collect>
    static bool mark_close_locked(ChannelState& state, Waiter* w,
                                  Collect&& collect) {
        if (w->phase == Waiter::Phase::Suspended) {
            if (!collect(WakeItem{w->handle, w->control}))
                return false;
            w->phase = Waiter::Phase::WakeScheduled;
            w->wake_pending = false;
        } else if (w->phase != Waiter::Phase::WakeScheduled) {
            w->wake_pending = true;
        }
        w->close_marked_gen = state.close_generation;
        ++state.close_marked_waiters;
        return true;
    }

    // 关闭共享状态：置 closed 后单趟扫描标记全部等待者并投递
    // 唤醒。代际标志防重复标记：重复/并发 close 在本代际扫完
    // 后 O(1) 返回（旧实现逐个等待者从队首重扫，O(N^2) +
    // 重复标记唤醒风暴）。返回是否本次完成关闭。
    // 句柄收集 vector 分配失败（OOM）时退化为固定批次重扫：
    // 代际标志保证已标记者不重复标记，close 仍完成全部唤醒，
    // 析构兜底关闭依赖这一点。
    static bool close_state(
        const std::shared_ptr<ChannelState>& state) noexcept {
        bool first = false;
        std::vector<WakeItem> handles;
        {
            bool sweep_complete = false;
            bool reserve_failed = false;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (!state->closed) {
                    state->closed = true;
                    ++state->close_generation;
                    first = true;
                }
                if (state->close_swept_gen ==
                    state->close_generation) {
                    return first;  // 本代际已扫完，O(1)
                }
                try {
                    handles.reserve(state->send_waiters.size() +
                                    state->recv_waiters.size());
                } catch (...) {
                    reserve_failed = true;
                }
                if (!reserve_failed) {
                    // reserve 成功后 push_back 不抛，单趟扫完
                    for (auto* q :
                         {&state->send_waiters, &state->recv_waiters}) {
                        for (Waiter* w = q->head; w; w = w->q_next) {
                            if (w->close_marked_gen ==
                                state->close_generation)
                                continue;
                            mark_close_locked(
                                *state, w,
                                [&](const WakeItem& item) {
                                    handles.push_back(item);
                                    return true;
                                });
                        }
                    }
                    state->close_swept_gen = state->close_generation;
                    sweep_complete = true;
                }
            }
            if (sweep_complete) {
                deliver_wakes(state, handles.data(), handles.size());
                return first;
            }
            // OOM 退化：固定批次逐批标记+投递，重扫靠代际标志
            // 跳过已标记者；每批至少新标记一个或确认扫完，
            // 必然终止。
            for (;;) {
                std::array<WakeItem, 64> batch{};
                size_t batch_count = 0;
                bool any_unmarked = false;
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if (state->close_swept_gen ==
                        state->close_generation) {
                        return first;
                    }
                    for (auto* q :
                         {&state->send_waiters, &state->recv_waiters}) {
                        for (Waiter* w = q->head; w; w = w->q_next) {
                            if (w->close_marked_gen ==
                                state->close_generation)
                                continue;
                            any_unmarked = true;
                            mark_close_locked(
                                *state, w,
                                [&](const WakeItem& item) {
                                    if (batch_count >= batch.size())
                                        return false;
                                    batch[batch_count++] = item;
                                    return true;
                                });
                        }
                    }
                    if (!any_unmarked) {
                        state->close_swept_gen =
                            state->close_generation;
                        return first;
                    }
                }
                deliver_wakes(state, batch.data(), batch_count);
                // 本批可能只标记了非 Suspended 等待者（无句柄
                // 投递），循环重扫继续推进，不会原地打转：
                // any_unmarked 的等待者要么已被标记，要么因批次
                // 满未标记——后者下一批必被收集投递。
            }
        }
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
            if (!waiter->control) {
                waiter->control =
                    CoroutineManager::get_instance()
                        .lookup_control(h);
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
        // schedule 失败次数（PoolStopped/AllocFailed/Invalid；
        // 前两者每次都已 inline resume 兜底）
        std::uint64_t wake_schedule_failures = 0;
        // 唤醒投递遇帧已完成/已认领销毁的次数（被 drop 的等待
        // 者；绝不 resume，见文件头 P1-6）
        std::uint64_t wake_frame_gone = 0;
        // close 单趟扫描标记的等待者总数（每等待者每代际至多
        // 一次；重复 close 不再重复标记）
        std::uint64_t close_marked_waiters = 0;
        // 唤醒队列追加 OOM 回滚已入队前缀并直接投递的次数
        // （回滚保证同一帧不双投递）
        std::uint64_t wake_queue_oom_rollbacks = 0;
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
                        state->send_waiters.remove(&waiter);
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
                        state->recv_waiters.remove(&waiter);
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
        s.wake_frame_gone = state_->wake_frame_gone;
        s.close_marked_waiters = state_->close_marked_waiters;
        s.wake_queue_oom_rollbacks =
            state_->wake_queue_oom_rollbacks;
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

#ifdef FLOWCORO_CHANNEL_TEST_HOOKS
    // 故障注入缝（编译期门控 + per-state）：生产构建不定义
    // FLOWCORO_CHANNEL_TEST_HOOKS 时以下接口与状态字段均不
    // 存在，无注入后门。定义宏的 TU 须与同一程序内其它包含
    // channel.h 的 TU 一致（仅测试二进制定义）。
    // 模拟唤醒投递 PoolStopped（计数 + inline resume 兜底）。
    void testing_force_schedule_failure(bool on) noexcept {
        if (state_)
            state_->testing_force_schedule_failure.store(
                on, std::memory_order_relaxed);
    }
    // 模拟唤醒队列追加 OOM：允许成功追加 pushes 次后下一次
    // 追加抛 bad_alloc（一次性）；传 -1 解除。
    void testing_fail_wake_queue_after(int pushes) noexcept {
        if (state_)
            state_->testing_wake_queue_fail_after.store(
                pushes, std::memory_order_relaxed);
    }
#endif
};

// 侵入式等待队列操作（全部持 ChannelState::mutex 调用，
// noexcept 不分配：入队/摘队永不因 OOM 失败，任意位置摘队 O(1)）。
template<typename T>
inline void Channel<T>::ChannelState::WaiterQueue::push_back(
    Waiter* w) noexcept {
    w->q_prev = tail;
    w->q_next = nullptr;
    if (tail) tail->q_next = w;
    else head = w;
    tail = w;
    ++count;
}

template<typename T>
inline void Channel<T>::ChannelState::WaiterQueue::pop_front() noexcept {
    Waiter* w = head;
    if (!w) return;
    head = w->q_next;
    if (head) head->q_prev = nullptr;
    else tail = nullptr;
    w->q_prev = w->q_next = nullptr;
    --count;
}

template<typename T>
inline void Channel<T>::ChannelState::WaiterQueue::remove(
    Waiter* w) noexcept {
    if (w->q_prev) w->q_prev->q_next = w->q_next;
    else if (head == w) head = w->q_next;
    if (w->q_next) w->q_next->q_prev = w->q_prev;
    else if (tail == w) tail = w->q_prev;
    w->q_prev = w->q_next = nullptr;
    --count;
}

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
        q.remove(this);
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
