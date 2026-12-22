// =====================================================================
// flowcoro/bounded_channel.h
//
// 有界 MPMC 无锁队列（Vyukov 逐 slot sequence 算法）。
//
// 为什么不是复用现成的两个容器：
//
//   · lockfree::RingBuffer<T, Size>（lockfree.h）是 SPSC，不是 MPMC。
//     pop() 里 head 走 load→check→store（非 CAS），两个消费者会读到同一个
//     head 并把同一元素投递两次；更糟的是其中一方可能用陈旧的 current_head
//     把 head 写回去，造成 head 回退 + 该位置的元素永久滞留。它的 Size 还是
//     编译期模板参数，无法运行时指定容量。
//
//   · lockfree::Queue<T> 本身是正确的 Michael-Scott MPMC，但它是无界的，
//     且每条消息都要 pool_malloc 一个节点、dequeue 要占 2 个 hazard slot、
//     retire() 走自旋锁（hazard_pointer.h），而 hazard 线程表上限 128
//     （hazard_pointer.h 中 MAX_HAZARD_THREADS，超限共享 slot 的注释自己
//     承认不安全）。高频路径上这是全局争用点，Python 侧多线程调用还会
//     撞上线程数上限。
//
// Vyukov 环：无分配、无 SMR、容量运行时可定（向上取 2 的幂）、push/pop 均非
// 阻塞（满/空立即返回 false）。每个 slot 自带 sequence，用它同时表达
// 「该 slot 属于第几轮」和「空/满」两件事，因此不需要 head/tail 哨兵，
// 满容量 N 个元素全部可用。
//
// 类型要求：T 需 nothrow 可移动构造/赋值且可析构 —— 位置一旦 CAS 占用就无法
// 回滚，若移动构造抛异常会让队列状态与 sequence 不一致。std::string /
// std::vector / std::shared_ptr 等均满足。
//
// 容量上界语义：size() 是近似值（采样跨两个原子读），但恒有
// size() <= capacity()。
//
// 内存序（复核结论，2026-12-22）：
//   · slot->sequence 的 acquire load / release store 是唯一的同步边：
//     生产者 release 发布 sequence=pos+1，消费者 acquire 读到后，元素构造
//     对消费者可见；消费者 release 交还 sequence=pos+capacity，生产者
//     acquire 读到后，元素析构对生产者可见。enqueue/dequeue_pos 的 CAS
//     只做位置认领（claim），不承载数据可见性，故 relaxed 足够 —— 这是
//     Vyukov 原算法的内存序，不要「顺手」加强成 seq_cst 热路径。
//   · closed_ 用 release store / acquire load，保证 close() 之前的写入
//     对观察到 closed 的 try_push 可见。
//
// 关闭语义（显式化，2026-12-22；对齐 Kun message_bus 的教训：丢弃必须
// 显式报错+计数，绝不静默）：
//   · close() 幂等，返回是否由本次调用完成关闭。
//   · close() 之后**开始**的 try_push 一律拒绝并计入 rejected_closed。
//   · 与 close() 并发、已通过 closed 检查但尚未认领位置的 try_push
//     **可能仍成功入队**（in-flight 落地）。这是无锁环的固有语义：
//     位置一旦 CAS 认领无法回滚。成功即计入 pushed，元素保证可被
//     try_pop 取走，不会静默丢失。需要「close 返回后绝无新元素」的
//     调用方必须先停生产者再 close（与 Kun 总线 destroy 前先停发布
//     的契约一致）。
//   · drained() == is_closed() && size()==0；仅当生产者已静默
//     （quiesced）时该结论稳定，否则 in-flight 元素可能随后落地。
//   · 析构前必须无并发访问（常规容器契约）；析构先 close() 再析构
//     环中残留元素，不泄漏 T 的资源。
//   · 不可拷贝、不可移动（环地址即身份，moved-from 语义不存在）；
//     需要共享/转移所有权时用 std::shared_ptr<BoundedChannel> 包裹。
//
// 满/空策略可观测：
//   · try_push 满拒绝计 rejected_full，close 后拒绝计 rejected_closed
//     （冷路径计数，热路径零额外原子 RMW）。
//   · pushed/popped 由 enqueue/dequeue 位置游标直接导出，无热计数器；
//     静默时精确，飞行中包含已认领未发布的位置。
//   · high_watermark 需每次成功入队采样 size()，有热路径成本，故
//     模板参数 TrackWatermark 默认关，opt-in 开启。
//   · try_push(T) 按值传参：满/关闭拒绝时传入值随形参析构（move 载荷
//     不可回收）。需要回收载荷用 try_push_recoverable(T&)：仅成功时
//     才 move 出入参，拒绝时入参原样保留，可重试或转存。
// =====================================================================

#ifndef FLOWCORO_BOUNDED_CHANNEL_H
#define FLOWCORO_BOUNDED_CHANNEL_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace flowcoro {

template <typename T, bool TrackWatermark = false>
class BoundedChannel {
    static_assert(std::is_nothrow_move_constructible_v<T>,
                  "BoundedChannel<T>: T 必须 nothrow 可移动构造");
    static_assert(std::is_nothrow_move_assignable_v<T>,
                  "BoundedChannel<T>: T 必须 nothrow 可移动赋值");
    static_assert(std::is_destructible_v<T>,
                  "BoundedChannel<T>: T 必须可析构");

private:
    // slot 独占 cache line：小载荷时相邻 slot 的 sequence 原子操作
    // 不再互相伪共享。代价是每 slot 至少 64B，容量大时内存放大 ——
    // 有界通道容量通常 ≤ 数万，可接受；超大容量请评估。
    struct alignas(64) Slot {
        std::atomic<size_t> sequence;
        alignas(T) unsigned char storage[sizeof(T)];
    };

public:
    struct Stats {
        std::uint64_t pushed = 0;           // 成功入队（静默时精确）
        std::uint64_t popped = 0;           // 成功出队（静默时精确）
        std::uint64_t rejected_full = 0;    // 满拒绝次数（显式丢弃计数）
        std::uint64_t rejected_closed = 0;  // close 后拒绝次数
        std::size_t high_watermark = 0;     // 仅 TrackWatermark=true 时有效
    };

    static constexpr bool kTrackWatermark = TrackWatermark;

    // capacity 需 >= 1；内部向上取到 2 的幂，且最小为 2：Vyukov
    // sequence 方案在容量 1 时「满」与「空」的 sequence 差同为 0，
    // 无法区分（旧实现容量 1 会覆盖未消费元素，2026-12-22 实测抓出）。
    // 故 capacity(1) 实际 capacity()==2。0 非法。
    explicit BoundedChannel(size_t capacity) {
        if (capacity == 0) {
            throw std::invalid_argument("BoundedChannel: capacity must be >= 1");
        }
        if (capacity > (std::numeric_limits<size_t>::max)() / 2) {
            throw std::length_error("BoundedChannel: capacity too large");
        }
        size_t pow2 = 2;
        while (pow2 < capacity) pow2 <<= 1;
        capacity_ = pow2;
        mask_ = pow2 - 1;

        slots_ = new Slot[capacity_];
        for (size_t i = 0; i < capacity_; ++i) {
            slots_[i].sequence.store(i, std::memory_order_relaxed);
        }
    }

    // 析构先 close 再析构残留元素（不泄漏 T 资源）。
    // 前置条件：无并发 try_push/try_pop。
    ~BoundedChannel() {
        close();
        const size_t begin = dequeue_pos_.load(std::memory_order_relaxed);
        const size_t end = enqueue_pos_.load(std::memory_order_relaxed);
        for (size_t pos = begin; pos < end; ++pos) {
            Slot& slot = slots_[pos & mask_];
            // 静默状态下 [begin,end) 的位置必然已发布（sequence==pos+1）；
            // 校验后再析构，防契约被破坏时重复析构放大成内存破坏。
            if (slot.sequence.load(std::memory_order_relaxed) == pos + 1) {
                reinterpret_cast<T*>(static_cast<void*>(slot.storage))->~T();
            }
        }
        delete[] slots_;
    }

    BoundedChannel(const BoundedChannel&) = delete;
    BoundedChannel& operator=(const BoundedChannel&) = delete;
    BoundedChannel(BoundedChannel&&) = delete;
    BoundedChannel& operator=(BoundedChannel&&) = delete;

    // 非阻塞入队。满或已 close 时返回 false；注意按值传参，拒绝时
    // value 随形参析构（不可回收，需要回收用 try_push_recoverable）。
    bool try_push(T value) {
        size_t pos = 0;
        Slot* slot = claim_slot(pos);
        if (!slot) return false;
        ::new (static_cast<void*>(slot->storage)) T(std::move(value));
        publish(slot, pos);
        return true;
    }

    // 非阻塞入队，拒绝时入参原样保留（不 move），成功时才 move 出。
    // 适合 move-only / 昂贵载荷的背压重试与显式转存。
    bool try_push_recoverable(T& value) {
        size_t pos = 0;
        Slot* slot = claim_slot(pos);
        if (!slot) return false;
        ::new (static_cast<void*>(slot->storage)) T(std::move(value));
        publish(slot, pos);
        return true;
    }

    // 非阻塞出队。队列为空时返回 false 且不修改 out。
    // close 后仍可把已有（含 in-flight 落地）元素取完。
    bool try_pop(T& out) {
        Slot* slot = nullptr;
        size_t pos = dequeue_pos_.load(std::memory_order_relaxed);
        for (;;) {
            slot = &slots_[pos & mask_];
            const size_t seq = slot->sequence.load(std::memory_order_acquire);
            const std::intptr_t dif = static_cast<std::intptr_t>(seq) -
                                      static_cast<std::intptr_t>(pos + 1);

            if (dif == 0) {
                if (dequeue_pos_.compare_exchange_weak(
                        pos, pos + 1, std::memory_order_relaxed)) {
                    break;  // 占位成功；此时元素必然已被生产者发布
                }
            } else if (dif < 0) {
                return false;  // 生产者尚未发布该位置 → 空
            } else {
                pos = dequeue_pos_.load(std::memory_order_relaxed);
            }
        }

        T* data = reinterpret_cast<T*>(static_cast<void*>(slot->storage));
        out = std::move(*data);
        data->~T();
        // release：交还 slot 给生产者；sequence 前进一整轮
        slot->sequence.store(pos + capacity_, std::memory_order_release);
        return true;
    }

    // 近似元素数。用 enqueue_pos_ - dequeue_pos_ 表达：Vyukov 环的不变量保证
    // 任何时刻该差值 ∈ [0, capacity]（第 pos 个位置只有在 pos - capacity 被
    // 出队后才可再次入队），因此**不会**超过 capacity()。
    // 采样跨两个原子读：已认领未发布的入队会被算进去（相对已发布元素
    // 可能短暂高估），绝不会超过 capacity，故可作为有界性的硬上界依据。
    size_t size() const noexcept {
        const size_t e = enqueue_pos_.load(std::memory_order_acquire);
        const size_t d = dequeue_pos_.load(std::memory_order_acquire);
        return e > d ? e - d : 0;
    }

    size_t capacity() const noexcept { return capacity_; }

    bool empty() const noexcept { return size() == 0; }

    // 关闭通道：之后开始的 try_push 一律拒绝并计数；已有元素仍可取完。
    // 返回 true 表示本次调用完成关闭，false 表示此前已关闭（幂等）。
    // 与 close 并发的 in-flight try_push 可能仍落地，见文件头语义说明。
    bool close() noexcept {
        return !closed_.exchange(true, std::memory_order_acq_rel);
    }

    bool is_closed() const noexcept {
        return closed_.load(std::memory_order_acquire);
    }

    // 已关闭且环内无元素。仅生产者静默后结论稳定（见文件头）。
    bool drained() const noexcept { return is_closed() && size() == 0; }

    Stats stats() const noexcept {
        Stats s;
        s.pushed = enqueue_pos_.load(std::memory_order_acquire);
        s.popped = dequeue_pos_.load(std::memory_order_acquire);
        s.rejected_full = rejected_full_.load(std::memory_order_relaxed);
        s.rejected_closed = rejected_closed_.load(std::memory_order_relaxed);
        s.high_watermark = high_watermark_.load(std::memory_order_relaxed);
        return s;
    }

private:
    // 认领一个入队位置。成功返回 slot 并写 pos；满/关闭返回 nullptr
    // 并累加对应拒绝计数。closed 只在入口查一次：查后并发 close 的
    // in-flight 语义见文件头（可能落地，但绝不静默丢失）。
    Slot* claim_slot(size_t& pos_out) noexcept {
        if (closed_.load(std::memory_order_acquire)) {
            rejected_closed_.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        size_t pos = enqueue_pos_.load(std::memory_order_relaxed);
        for (;;) {
            Slot* slot = &slots_[pos & mask_];
            const size_t seq = slot->sequence.load(std::memory_order_acquire);
            const std::intptr_t dif =
                static_cast<std::intptr_t>(seq) - static_cast<std::intptr_t>(pos);

            if (dif == 0) {
                if (enqueue_pos_.compare_exchange_weak(
                        pos, pos + 1, std::memory_order_relaxed)) {
                    pos_out = pos;
                    return slot;  // 占位成功，pos 归本线程所有
                }
                // CAS 失败：pos 已被更新为当前值，重试
            } else if (dif < 0) {
                rejected_full_.fetch_add(1, std::memory_order_relaxed);
                return nullptr;  // slot 还在上一轮 → 队列满
            } else {
                pos = enqueue_pos_.load(std::memory_order_relaxed);
            }
        }
    }

    void publish(Slot* slot, size_t pos) noexcept {
        slot->sequence.store(pos + 1, std::memory_order_release);
        if constexpr (TrackWatermark) {
            const size_t s = size();
            size_t prev = high_watermark_.load(std::memory_order_relaxed);
            while (s > prev &&
                   !high_watermark_.compare_exchange_weak(
                       prev, s, std::memory_order_relaxed)) {
            }
        }
    }

    Slot* slots_ = nullptr;
    size_t capacity_ = 0;
    size_t mask_ = 0;

    alignas(64) std::atomic<size_t> enqueue_pos_{0};
    alignas(64) std::atomic<size_t> dequeue_pos_{0};
    alignas(64) std::atomic<bool> closed_{false};
    alignas(64) std::atomic<std::uint64_t> rejected_full_{0};
    std::atomic<std::uint64_t> rejected_closed_{0};
    std::atomic<size_t> high_watermark_{0};
};

}  // namespace flowcoro

#endif  // FLOWCORO_BOUNDED_CHANNEL_H
