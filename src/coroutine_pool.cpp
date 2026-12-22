#include "flowcoro/core.h"
#include "flowcoro/cpu_affinity.h"
#include "flowcoro/idle_park.h"
#include "flowcoro/thread_pool.h"
#include "flowcoro/lockfree.h"
#include <cstdlib>
#include <iostream>
#include <iomanip>
#include <atomic>
#include <thread>
#include <vector>
#include <mutex>
#include <condition_variable>
#include <limits>

#ifndef FLOWCORO_NUM_SCHEDULERS
#define FLOWCORO_NUM_SCHEDULERS 1
#endif

namespace flowcoro {
namespace {

// =====================================================================
// 单个协程调度器
//
// 评审核心 #3/#4 修复：
//   - schedule 与 stop 串行化（enqueue_mtx_）：stop 后入队恒失败，
//     不再「查 stop -> 入队」竞态假成功；
//   - 入队即 pin 帧控制块，销毁等 pin 归零（happens-before）；
//   - stop 时队列帧不直接 destroy，移交 manager 统一认领销毁权
//     并通知等待者；宿主后续 safe_destroy 认领失败不二次销毁。
// =====================================================================
class CoroutineScheduler {
public:
    struct Entry {
        std::coroutine_handle<> handle{};
        detail::FrameControlPtr control;
        int deferrals{0};
    };

private:
    size_t scheduler_id_;
    std::thread worker_thread_;
    std::atomic<bool> stop_flag_{false};
    std::mutex enqueue_mtx_;
    lockfree::Queue<Entry> coroutine_queue_;
    std::atomic<size_t> queue_size_{0};
    std::atomic<size_t> total_coroutines_{0};
    std::atomic<size_t> completed_coroutines_{0};
    std::chrono::steady_clock::time_point start_time_;
    IdlePark idle_;


    // 执行一个队列条目。返回 true = 帧在他处执行(Busy)，调用方
    // 须延后重试；false = 已处置（恢复/认领移交/跳过）。
    bool execute_entry(Entry& e) {
        auto on_completed = [this] {
            completed_coroutines_.fetch_add(1, std::memory_order_relaxed);
            if (FLOWCORO_NUM_SCHEDULERS > 1) {
                CoroutineManager::get_instance().get_load_balancer()
                    .on_task_completed(scheduler_id_);
            }
        };
        if (!e.handle) {
            on_completed();
            return false;
        }
        if (stop_flag_.load(std::memory_order_acquire)) {
            CoroutineManager::get_instance().defer_frame_claim(e.handle);
            if (e.control && e.control->unpin()) {
                CoroutineManager::get_instance().wake_reaper();
            }
            on_completed();
            return false;
        }
        if (e.control) {
            auto exec = e.control->begin_execute();
            if (exec == detail::FrameControl::ExecuteResult::
                            DestroyClaimed) {
                if (e.control->unpin()) {
                    CoroutineManager::get_instance().wake_reaper();
                }
                on_completed();
                return false;
            }
            if (exec == detail::FrameControl::ExecuteResult::Busy) {
                ++e.deferrals;
                return true;
            }
            try {
                e.handle.resume();
            } catch (const std::exception& ex) {
                std::cerr << "协程执行异常 (调度器 " << scheduler_id_
                          << "): " << ex.what() << std::endl;
            } catch (...) {
                std::cerr << "协程执行未知异常 (调度器 "
                          << scheduler_id_ << ")" << std::endl;
            }
            e.control->end_execute();
            if (e.control->unpin()) {
                CoroutineManager::get_instance().wake_reaper();
            }
            on_completed();
        } else {
            if (!e.handle.done()) {
                try {
                    e.handle.resume();
                } catch (const std::exception& ex) {
                    std::cerr << "协程执行异常 (调度器 "
                              << scheduler_id_ << "): "
                              << ex.what() << std::endl;
                } catch (...) {
                }
            }
            on_completed();
        }
        return false;
    }

    void worker_loop() {
        unsigned hw = std::thread::hardware_concurrency();
        if (hw > 0) {
            pin_current_thread_to_cpu(
                static_cast<int>(scheduler_id_ % hw));
        }
        SmartLoadBalancer* load_balancer_ptr = nullptr;
        if (FLOWCORO_NUM_SCHEDULERS > 1) {
            load_balancer_ptr =
                &CoroutineManager::get_instance().get_load_balancer();
        }
        constexpr size_t BATCH_SIZE = 256;
        std::vector<Entry> batch;
        batch.reserve(BATCH_SIZE);
        std::vector<Entry> deferred;

        while (!stop_flag_.load(std::memory_order_acquire)) {
            batch.clear();
            Entry entry;
            while (batch.size() < BATCH_SIZE &&
                   coroutine_queue_.dequeue(entry)) {
                queue_size_.fetch_sub(1, std::memory_order_relaxed);
                batch.push_back(std::move(entry));
            }
            if (batch.empty()) {
                idle_.wait([this] {
                    return stop_flag_.load(std::memory_order_acquire) ||
                           !coroutine_queue_.empty();
                });
                continue;
            }

            deferred.clear();
            for (auto& e : batch) {
                if (execute_entry(e)) {
                    deferred.push_back(std::move(e));
                }
            }
            if (!deferred.empty()) {
                bool all_deferred = deferred.size() == batch.size();
                for (auto& e : deferred) {
                    queue_size_.fetch_add(1, std::memory_order_relaxed);
                    if (!coroutine_queue_.enqueue(std::move(e))) {
                        queue_size_.fetch_sub(1, std::memory_order_relaxed);
                        // 入队分配失败：移交认领，不静默丢帧。
                        CoroutineManager::get_instance()
                            .defer_frame_claim(e.handle);
                        if (e.control) e.control->unpin();
                    }
                }
                idle_.wake_one();
                if (all_deferred) {
                    // 全部帧都在他处执行：短暂让出避免忙旋。
                    std::this_thread::sleep_for(
                        std::chrono::microseconds(50));
                }
            }
            if (load_balancer_ptr) {
                load_balancer_ptr->update_load(
                    scheduler_id_, queue_size_.load());
            }
        }
        // 退出前回收本线程 retired 节点：hazard 注册的 TLS 析构
        // 可能晚于内存池 TLS 缓存析构，届时 reclaim 的 pool_free
        // 进已析构的 TLS 缓存、无人 flush，LSan 报整批节点泄漏
        // （实测 50 次 yield 泄漏 18 节点）。趁 TLS 还活着回收，
        // 块进本线程缓存、线程退出 flush 回 global。
        smr::HazardManager::instance().drain_current_thread();
    }

public:
    explicit CoroutineScheduler(size_t id)
        : scheduler_id_(id),
          start_time_(std::chrono::steady_clock::now()) {}

    void start() {
        if (!worker_thread_.joinable()) {
            worker_thread_ =
                std::thread(&CoroutineScheduler::worker_loop, this);
        }
    }
    ~CoroutineScheduler() { stop(); }

    std::thread::id worker_id() const noexcept {
        return worker_thread_.get_id();
    }


    // 合作式 pump：仅供本 scheduler 的 worker 线程在阻塞等待
    // 期间调用（如 TcpServer::stop 等 accept_loop settle，而
    // accept 的 resume 就排在本队列里——不 pump 即自饿死，
    // 超时 detach 后 shutdown 再 resume 已销毁对象 = UAF）。
    // 执行至多 max_entries 个条目，返回实际执行数。
    size_t pump(size_t max_entries) {
        size_t executed = 0;
        std::vector<Entry> deferred;
        while (executed + deferred.size() < max_entries) {
            Entry entry;
            if (!coroutine_queue_.dequeue(entry)) break;
            queue_size_.fetch_sub(1, std::memory_order_relaxed);
            if (execute_entry(entry)) {
                deferred.push_back(std::move(entry));
            } else {
                ++executed;
            }
        }
        for (auto& e : deferred) {
            queue_size_.fetch_add(1, std::memory_order_relaxed);
            if (!coroutine_queue_.enqueue(std::move(e))) {
                queue_size_.fetch_sub(1, std::memory_order_relaxed);
                CoroutineManager::get_instance()
                    .defer_frame_claim(e.handle);
                if (e.control) e.control->unpin();
            }
        }
        if (!deferred.empty()) idle_.wake_one();
        return executed;
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(enqueue_mtx_);
            if (stop_flag_.exchange(true, std::memory_order_acq_rel)) {
                // 已 stop：仍需保证 join 完成（并发 stop 串行化
                // 由 pool 状态机保证，这里只做幂等兜底）。
                if (worker_thread_.joinable() &&
                    worker_thread_.get_id() != std::this_thread::get_id()) {
                    worker_thread_.join();
                }
                return;
            }
        }
        idle_.wake_all();
        if (worker_thread_.joinable() &&
            worker_thread_.get_id() != std::this_thread::get_id()) {
            worker_thread_.join();
        }
        // 队列剩余帧移交 manager 认领销毁 + 通知等待者。
        Entry entry;
        while (coroutine_queue_.dequeue(entry)) {
            queue_size_.fetch_sub(1, std::memory_order_relaxed);
            if (entry.handle) {
                CoroutineManager::get_instance()
                    .defer_frame_claim(entry.handle);
            }
            if (entry.control && entry.control->unpin()) {
                CoroutineManager::get_instance().wake_reaper();
            }
        }
    }

    detail::ScheduleResult schedule_coroutine(
            std::coroutine_handle<> handle,
            const detail::FrameControlPtr& control) {
        if (!handle || !handle.address()) {
            return detail::ScheduleResult::Invalid;
        }
        {
            std::lock_guard<std::mutex> lock(enqueue_mtx_);
            if (stop_flag_.load(std::memory_order_acquire)) {
                return detail::ScheduleResult::PoolStopped;
            }
            if (control) {
                if (control->is_settled() ||
                    control->is_destroy_claimed()) {
                    return detail::ScheduleResult::FrameGone;
                }
                if (!control->try_pin()) {
                    return detail::ScheduleResult::FrameGone;
                }
            }
            // 未注册帧不解引用 done()（schedule_resume_ex 已在
            // 入口返回 Unregistered，此处仅防御直达路径）。
            total_coroutines_.fetch_add(1, std::memory_order_relaxed);
            queue_size_.fetch_add(1, std::memory_order_relaxed);
            if (!coroutine_queue_.enqueue(Entry{handle, control, 0})) {
                queue_size_.fetch_sub(1, std::memory_order_relaxed);
                if (control) control->unpin();
                return detail::ScheduleResult::AllocFailed;
            }
        }
        idle_.wake_one();
        if (FLOWCORO_NUM_SCHEDULERS > 1) {
            auto& lb = CoroutineManager::get_instance().get_load_balancer();
            lb.update_load(scheduler_id_, queue_size_.load());
        }
        return detail::ScheduleResult::Scheduled;
    }

    size_t get_queue_size() const {
        return queue_size_.load(std::memory_order_relaxed);
    }
    size_t get_total_coroutines() const { return total_coroutines_.load(); }
    size_t get_completed_coroutines() const {
        return completed_coroutines_.load();
    }
    size_t get_scheduler_id() const { return scheduler_id_; }
    std::chrono::milliseconds get_uptime() const {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start_time_);
    }
};

// =====================================================================
// 协程池：默认 1 个 CoroutineScheduler + 后台 ThreadPool。
// 生命周期由下方状态机串行化：shutdown 后 schedule 恒失败，
// 不复活；restart 显式重建。并发 shutdown 不双删/双 join。
// =====================================================================
class CoroutinePool {
private:
    const size_t NUM_SCHEDULERS;
    std::vector<std::unique_ptr<CoroutineScheduler>> schedulers_;
    std::unique_ptr<lockfree::ThreadPool> thread_pool_;
    size_t thread_pool_size_{0};
    std::atomic<size_t> total_tasks_{0};
    std::atomic<size_t> completed_tasks_{0};
    std::chrono::steady_clock::time_point start_time_;

public:
    CoroutinePool()
        : NUM_SCHEDULERS(static_cast<size_t>(FLOWCORO_NUM_SCHEDULERS)),
          start_time_(std::chrono::steady_clock::now()) {
        detail::ensure_flowcoro_atexit();
        schedulers_.reserve(NUM_SCHEDULERS);
        for (size_t i = 0; i < NUM_SCHEDULERS; ++i) {
            schedulers_.emplace_back(
                std::make_unique<CoroutineScheduler>(i));
        }
#ifdef FLOWCORO_THREAD_POOL_SIZE
        size_t thread_count = static_cast<size_t>(FLOWCORO_THREAD_POOL_SIZE);
        if (thread_count == 0) {
            thread_count = std::thread::hardware_concurrency();
        }
#else
        size_t thread_count = std::thread::hardware_concurrency();
        if (thread_count == 0) thread_count = 8;
#endif
        thread_count = std::max(thread_count, static_cast<size_t>(4));
        thread_count = std::min(thread_count, static_cast<size_t>(32));
        thread_pool_size_ = thread_count;
        thread_pool_ = std::make_unique<lockfree::ThreadPool>(thread_count);

        static std::atomic<bool> first_init{true};
        if (first_init.exchange(false)) {
            std::cout << "FlowCoro coroutine pool: " << NUM_SCHEDULERS
                      << " scheduler(s) + " << thread_count
                      << " thread-pool workers"
                      << (NUM_SCHEDULERS > 1
                              ? " (experimental multi-scheduler)"
                              : "")
                      << std::endl;
        }
        for (auto& scheduler : schedulers_) {
            scheduler->start();
        }
        if (NUM_SCHEDULERS > 1) {
            auto& lb = CoroutineManager::get_instance().get_load_balancer();
            lb.set_scheduler_count(NUM_SCHEDULERS);
        }
    }

    ~CoroutinePool() {
        for (auto& scheduler : schedulers_) {
            if (scheduler) scheduler->stop();
        }
        schedulers_.clear();
        if (thread_pool_) {
            try {
                thread_pool_->shutdown();
            } catch (...) {
            }
            thread_pool_.reset();
        }
        std::cout << "FlowCoro coroutine pool stopped (" << NUM_SCHEDULERS
                  << " scheduler(s))" << std::endl;
    }

    bool is_pool_thread() const noexcept {
        auto self = std::this_thread::get_id();
        for (auto& s : schedulers_) {
            if (s && s->worker_id() == self) return true;
        }
        return false;
    }

    // 当前线程是某 scheduler worker 时 pump 其队列；否则 0。
    size_t pump_from_worker(size_t max_entries) {
        auto self = std::this_thread::get_id();
        for (auto& s : schedulers_) {
            if (s && s->worker_id() == self) {
                return s->pump(max_entries);
            }
        }
        return 0;
    }

    detail::ScheduleResult schedule_coroutine(
            std::coroutine_handle<> handle) {
        auto control =
            CoroutineManager::get_instance().lookup_control(handle);
        size_t scheduler_index = 0;
        if (NUM_SCHEDULERS > 1) {
            scheduler_index = CoroutineManager::get_instance()
                                  .get_load_balancer()
                                  .select_scheduler();
            if (scheduler_index >= NUM_SCHEDULERS) scheduler_index = 0;
        }
        return schedulers_[scheduler_index]->schedule_coroutine(
            handle, control);
    }

    bool schedule_task(std::function<void()> task) {
        total_tasks_.fetch_add(1, std::memory_order_relaxed);
        try {
            thread_pool_->enqueue_void([this, task = std::move(task)] {
                try {
                    task();
                } catch (const std::exception& e) {
                    std::cerr << "任务执行异常: " << e.what() << std::endl;
                } catch (...) {
                    std::cerr << "任务执行未知异常" << std::endl;
                }
                completed_tasks_.fetch_add(1, std::memory_order_relaxed);
            });
        } catch (...) {
            // ThreadPool 已停 / 分配失败：显式返回 false。
            return false;
        }
        return true;
    }

    void drive() {
        auto& manager = CoroutineManager::get_instance();
        manager.process_timer_queue();
        manager.process_ready_queue();
        for (auto& scheduler : schedulers_) {
            if (scheduler) std::this_thread::yield();
        }
        manager.process_pending_tasks();
    }

    struct PoolStats {
        size_t num_schedulers;
        size_t thread_pool_workers;
        size_t pending_coroutines;
        size_t total_coroutines;
        size_t completed_coroutines;
        size_t total_tasks;
        size_t completed_tasks;
        double coroutine_completion_rate;
        double task_completion_rate;
        std::chrono::milliseconds uptime;
    };

    PoolStats get_stats() const {
        auto uptime = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start_time_);
        size_t pending = 0, total_cor = 0, completed_cor = 0;
        for (const auto& scheduler : schedulers_) {
            if (scheduler) {
                pending += scheduler->get_queue_size();
                total_cor += scheduler->get_total_coroutines();
                completed_cor += scheduler->get_completed_coroutines();
            }
        }
        size_t total_task = total_tasks_.load();
        size_t completed_task = completed_tasks_.load();
        return PoolStats{
            NUM_SCHEDULERS,
            thread_pool_size_,
            pending,
            total_cor,
            completed_cor,
            total_task,
            completed_task,
            total_cor > 0 ? (double)completed_cor / total_cor : 0.0,
            total_task > 0 ? (double)completed_task / total_task : 0.0,
            uptime};
    }

    void print_stats() const {
        auto stats = get_stats();
        std::cout << "\n=== FlowCoro coroutine pool ===" << std::endl;
        std::cout << " uptime: " << stats.uptime.count() << " ms" << std::endl;
        std::cout << " architecture: " << stats.num_schedulers
                  << " coroutine scheduler(s) + thread pool" << std::endl;
        std::cout << " thread-pool workers: " << stats.thread_pool_workers
                  << std::endl;
        std::cout << " pending coroutines: " << stats.pending_coroutines
                  << std::endl;
        std::cout << " total coroutines: " << stats.total_coroutines
                  << std::endl;
        std::cout << " completed coroutines: " << stats.completed_coroutines
                  << std::endl;
        std::cout << " total tasks: " << stats.total_tasks << std::endl;
        std::cout << " completed tasks: " << stats.completed_tasks
                  << std::endl;
        std::cout << " coroutine completion: " << std::fixed
                  << std::setprecision(1)
                  << (stats.coroutine_completion_rate * 100) << "%"
                  << std::endl;
        std::cout << " task completion: " << std::fixed
                  << std::setprecision(1)
                  << (stats.task_completion_rate * 100) << "%" << std::endl;
        std::cout << "\n--- schedulers ---" << std::endl;
        for (const auto& scheduler : schedulers_) {
            if (scheduler) {
                std::cout << "scheduler #" << scheduler->get_scheduler_id()
                          << " - queue: " << scheduler->get_queue_size()
                          << ", total: " << scheduler->get_total_coroutines()
                          << ", done: "
                          << scheduler->get_completed_coroutines()
                          << ", uptime: " << scheduler->get_uptime().count()
                          << "ms" << std::endl;
            }
        }
        std::cout << "===============================" << std::endl;
    }

    size_t num_schedulers() const noexcept { return NUM_SCHEDULERS; }
};

// ---- pool 生命周期状态机 ----
struct PoolLifecycle {
    std::mutex mtx;
    std::condition_variable cv;
    enum class State { NotCreated, Running, Stopping, Stopped };
    State state{State::NotCreated};
    CoroutinePool* pool{nullptr};
    int refs{0};  // 正在使用 pool 的调用计数，shutdown 等其归零
};
PoolLifecycle& lifecycle() {
    // 故意泄漏：atexit teardown 在静态析构期运行，mutex/cv 若已
    // 析构，winpthread 上 lock/wait 抛 system_error(EINVAL) 直接
    // terminate（MinGW CI 实锤，glibc 上析构近乎 no-op 掩盖）。
    static PoolLifecycle* lc = new PoolLifecycle();
    return *lc;
}

// 取得 pool 引用（NotCreated 时创建；Stopping/Stopped 返回
// nullptr 且不复活）。调用方用完必须 release_pool_ref()。
CoroutinePool* acquire_pool_ref(bool create_if_needed) {
    auto& lc = lifecycle();
    std::unique_lock<std::mutex> lock(lc.mtx);
    if (lc.state == PoolLifecycle::State::NotCreated &&
        create_if_needed) {
        // 构造在锁内：worker 启动后只访问 manager，不回调 lifecycle。
        lc.pool = new CoroutinePool();
        lc.state = PoolLifecycle::State::Running;
    }
    if (lc.state != PoolLifecycle::State::Running) {
        return nullptr;
    }
    ++lc.refs;
    return lc.pool;
}
void release_pool_ref() {
    auto& lc = lifecycle();
    std::lock_guard<std::mutex> lock(lc.mtx);
    if (--lc.refs == 0) lc.cv.notify_all();
}
struct PoolRef {
    CoroutinePool* pool;
    explicit PoolRef(bool create = true)
        : pool(acquire_pool_ref(create)) {}
    ~PoolRef() {
        if (pool) release_pool_ref();
    }
    PoolRef(const PoolRef&) = delete;
    PoolRef& operator=(const PoolRef&) = delete;
    explicit operator bool() const noexcept { return pool != nullptr; }
};

bool current_thread_is_runtime_worker() {
    if (CoroutineManager::get_instance().is_manager_thread()) {
        return true;
    }
    auto& lc = lifecycle();
    std::lock_guard<std::mutex> lock(lc.mtx);
    return lc.pool && lc.pool->is_pool_thread();
}

// restart/shutdown 同一把串行化锁（复评 P2-10）：旧实现 restart
// 在 lc.mtx 外重启 manager/建 pool，与并发 shutdown 交错可出现
// shutdown 返回后 pool 又被 restart 拉起。op 锁串行化全过程；
// 同线程重入（shutdown 内联恢复的等待者调 restart）显式拒绝。
std::mutex& lifecycle_op_mtx() {
    static std::mutex* mtx = new std::mutex();  // 同 lifecycle：防静态析构期使用
    return *mtx;
}
bool& in_lifecycle_op() {
    thread_local bool flag = false;
    return flag;
}
struct LifecycleOpGuard {
    std::unique_lock<std::mutex> lock;
    bool acquired{false};
    LifecycleOpGuard() {
        if (in_lifecycle_op()) return;
        lock = std::unique_lock<std::mutex>(lifecycle_op_mtx());
        in_lifecycle_op() = true;
        acquired = true;
    }
    ~LifecycleOpGuard() {
        if (acquired) in_lifecycle_op() = false;
    }
};

void shutdown_flowcoro_impl() {
    LifecycleOpGuard op;
    if (!op.acquired) return;
    auto& lc = lifecycle();
    CoroutinePool* pool = nullptr;
    {
        std::unique_lock<std::mutex> lock(lc.mtx);
        if (lc.state == PoolLifecycle::State::Stopped) {
            return;
        }
        if (lc.state == PoolLifecycle::State::Stopping) {
            // 并发 shutdown：等第一调用者完成。
            lc.cv.wait(lock, [&] {
                return lc.state == PoolLifecycle::State::Stopped;
            });
            return;
        }
        lc.state = PoolLifecycle::State::Stopping;
        pool = lc.pool;
        lc.pool = nullptr;
        // 等在途 schedule/drive 调用退出，避免与 pool 析构竞态。
        lc.cv.wait(lock, [&] { return lc.refs == 0; });
    }
    // 1. pool：join worker，队列帧移交 manager 认领。
    delete pool;
    // 2. manager：停 timer，认领全部已注册帧，drain 销毁。
    CoroutineManager::get_instance().shutdown();
    {
        std::lock_guard<std::mutex> lock(lc.mtx);
        lc.state = PoolLifecycle::State::Stopped;
    }
    lc.cv.notify_all();
}

} // namespace

namespace detail {
void ensure_flowcoro_atexit() {
    static std::once_flag once;
    std::call_once(once, [] {
        // 先触摸依赖单例再注册 atexit：静态析构顺序与注册顺序
        // 相反，保证 teardown（删 pool 队列 -> pool_free、帧析构
        // -> 性能计数）运行时这些单例仍存活。旧实现 pool
        // 泄漏不析构掩盖了此序，退出 segfault 与之相关。
        (void)SimpleMemoryPool::instance();
        (void)smr::HazardManager::instance();
        (void)PerformanceMonitor::get_instance();
        std::atexit([] {
            // 退出 teardown 抛异常即 terminate 掩盖真退出码：显式
            // 捕获上报，不静默（stderr 留痕）。
            try {
                shutdown_flowcoro();
            } catch (const std::exception& e) {
                std::fprintf(stderr,
                             "flowcoro: exit teardown failed: %s\n",
                             e.what());
            } catch (...) {
                std::fprintf(stderr,
                             "flowcoro: exit teardown failed (unknown)\n");
            }
        });
    });
}
} // namespace detail

detail::ScheduleResult CoroutineManager::schedule_coroutine_enhanced_ex(
        std::coroutine_handle<> handle) {
    PoolRef ref;
    if (!ref) {
        return detail::ScheduleResult::PoolStopped;
    }
    return ref.pool->schedule_coroutine(handle);
}

bool schedule_coroutine_enhanced(std::coroutine_handle<> handle) {
    return CoroutineManager::schedule_coroutine_enhanced_ex(handle) ==
           detail::ScheduleResult::Scheduled;
}

bool schedule_task_enhanced(std::function<void()> task) {
    PoolRef ref;
    if (!ref) return false;
    return ref.pool->schedule_task(std::move(task));
}

void drive_coroutine_pool() {
    PoolRef ref;
    if (!ref) return;  // 已 shutdown：显式 no-op，不复活
    ref.pool->drive();
}

size_t pump_coroutine_pool(size_t max_entries) {
    PoolRef ref(false);  // 不创建、不复活已停的 pool
    if (!ref) return 0;
    return ref.pool->pump_from_worker(max_entries);
}

void print_pool_stats() {
    PoolRef ref;
    if (!ref) {
        std::cout << "FlowCoro coroutine pool: stopped" << std::endl;
        return;
    }
    ref.pool->print_stats();
}

size_t coroutine_pool_num_schedulers() {
    PoolRef ref;
    if (!ref) return 0;
    return ref.pool->num_schedulers();
}

void shutdown_flowcoro() {
    if (current_thread_is_runtime_worker()) {
        // worker 内 shutdown 会自 join 死锁：转异步 teardown。
        // 状态机保证只执行一次；调用方以 schedule 持续失败
        // 判断 teardown 已开始。
        std::thread([] { shutdown_flowcoro(); }).detach();
        return;
    }
    // teardown 必须在新线程上跑并 join：队列析构 drain_all
    // reclaim 的节点经 pool_free 进执行线程的 TLS 缓存。atexit
    // 时 main 线程 TLS 析构已先跑完，在 main 上 reclaim 的块
    // 进了已析构的 TLS 缓存、无人 flush，LSan 报整批节点泄漏
    // （实测 test_timeout 29 节点/2784B）。新线程退出时 TLS
    // flush 回 global 列表，内存池单例析构再统一释放。
    thread_local bool in_teardown_thread = false;
    if (in_teardown_thread) {
        shutdown_flowcoro_impl();
        return;
    }
    std::thread teardown([] {
        in_teardown_thread = true;
        shutdown_flowcoro_impl();
    });
    teardown.join();
}

void shutdown_coroutine_pool() {
    shutdown_flowcoro();
}

bool restart_coroutine_pool() {
    LifecycleOpGuard op;
    if (!op.acquired) return false;
    auto& lc = lifecycle();
    {
        std::unique_lock<std::mutex> lock(lc.mtx);
        if (lc.state == PoolLifecycle::State::Running) return true;
        if (lc.state == PoolLifecycle::State::Stopping) {
            lc.cv.wait(lock, [&] {
                return lc.state == PoolLifecycle::State::Stopped;
            });
        }
        if (lc.state == PoolLifecycle::State::Running) return true;
    }
    // manager 先重启（timer/reaper），再建 pool。
    CoroutineManager::get_instance().restart();
    std::lock_guard<std::mutex> lock(lc.mtx);
    if (lc.state == PoolLifecycle::State::Running) return true;
    lc.pool = new CoroutinePool();
    lc.state = PoolLifecycle::State::Running;
    return true;
}

// run_until_complete 已移至 task.h 头文件内联实现（旧 cpp 定义无
// 头文件声明且 wrapper 帧提前恢复确定性 segfault，复评 P1-2）。
// ABI 注：旧符号 run_until_complete(Task<void>&) /
// run_until_complete<int> 不再导出，源码兼容（重编译即可）。

} // namespace flowcoro
