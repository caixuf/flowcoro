#include "flowcoro/core.h"
#include "flowcoro/cpu_affinity.h"
#include "flowcoro/idle_park.h"
#include "flowcoro/thread_pool.h"
#include "flowcoro/lockfree.h"
#include <iostream>
#include <iomanip>
#include <atomic>
#include <thread>
#include <vector>
#include <random>
#include <mutex>
#include <condition_variable>
#include <limits>

#ifndef FLOWCORO_NUM_SCHEDULERS
#define FLOWCORO_NUM_SCHEDULERS 1
#endif

namespace flowcoro {

// ==========================================
// 单个协程调度器 - 每个调度器独立运行在自己的线程中
// ==========================================

class CoroutineScheduler {
private:
    size_t scheduler_id_;
    std::thread worker_thread_;
    std::atomic<bool> stop_flag_{false};
    
    // 无锁协程队列 - 高性能无锁实现
    lockfree::Queue<std::coroutine_handle<>> coroutine_queue_;
    
    // 精确的队列长度统计
    std::atomic<size_t> queue_size_{0};
    
    // 统计信息
    std::atomic<size_t> total_coroutines_{0};
    std::atomic<size_t> completed_coroutines_{0};
    std::chrono::steady_clock::time_point start_time_;

    // 可唤醒的空闲等待：短自旋后 park（futex / cv），enqueue 时 wake
    IdlePark idle_;

    // CPU亲和性设置
    void set_cpu_affinity() {
        // 将调度器绑定到特定CPU核心，避免线程迁移
        pin_current_thread_to_cpu(
            static_cast<int>(scheduler_id_ % std::thread::hardware_concurrency()));
    }

    void worker_loop() {
        // 设置CPU亲和性优化多核性能
        set_cpu_affinity();
        
        const size_t BATCH_SIZE = 256; // 进一步增加批处理大小
        std::vector<std::coroutine_handle<>> batch;
        batch.reserve(BATCH_SIZE);
        
        // 延迟获取管理器，避免初始化竞态。负载均衡仅在多调度器 opt-in 时使用。
        SmartLoadBalancer* load_balancer_ptr = nullptr;
        if (FLOWCORO_NUM_SCHEDULERS > 1) {
            load_balancer_ptr = &flowcoro::CoroutineManager::get_instance().get_load_balancer();
        }

        // 预取优化：用于减少内存访问延迟
        std::coroutine_handle<> prefetch_handle = nullptr;

        auto on_completed = [&]() {
            completed_coroutines_.fetch_add(1, std::memory_order_relaxed);
            if (load_balancer_ptr) {
                load_balancer_ptr->on_task_completed(scheduler_id_);
            }
        };

        while (!stop_flag_.load(std::memory_order_relaxed)) {
            batch.clear();

            // 批量提取协程 - 使用无锁队列，带预取
            std::coroutine_handle<> handle;
            if (prefetch_handle) {
                batch.push_back(prefetch_handle);
                prefetch_handle = nullptr;
                queue_size_.fetch_sub(1, std::memory_order_relaxed);
            }

            while (batch.size() < BATCH_SIZE && coroutine_queue_.dequeue(handle)) {
                batch.push_back(handle);
                queue_size_.fetch_sub(1, std::memory_order_relaxed);

                // 预取下一个协程的内存
                if (batch.size() < BATCH_SIZE - 1) {
                    __builtin_prefetch(handle.address(), 0, 3);
                }
            }

            if (__builtin_expect(batch.empty(), false)) [[unlikely]] {
                idle_.wait([this] {
                    return stop_flag_.load(std::memory_order_relaxed)
                        || !coroutine_queue_.empty();
                });
                continue;
            }

            // 批量执行协程 - 添加适当的异常处理
            for (auto handle : batch) {
                if (handle && stop_flag_.load()) {
                    // stop 后 batch 剩余帧显式销毁；旧实现既不 resume
                    // 也不 destroy，帧泄漏且等待者永久挂起无信号。
                    try { handle.destroy(); } catch (...) {}
                    on_completed();
                    continue;
                }
                if (handle && !handle.done()) {
                    // 增强的安全检查
                    void* addr = handle.address();
                    if (!addr) {
                        on_completed();
                        continue;
                    }

                    // 检查地址合理性
                    uintptr_t addr_val = reinterpret_cast<uintptr_t>(addr);
                    if (addr_val < 0x1000 || addr_val == 0xffffffffffffffff) {
                        on_completed();
                        continue;
                    }

                    try {
                        handle.resume();
                        on_completed();
                    } catch (const std::exception& e) {
                        // 记录异常但不退出线程，确保线程池稳定性
                        std::cerr << "协程执行异常 (调度器 " << scheduler_id_ << "): "
                                  << e.what() << std::endl;
                        on_completed();
                    } catch (...) {
                        // 处理未知异常
                        std::cerr << "协程执行未知异常 (调度器 " << scheduler_id_ << ")" << std::endl;
                        on_completed();
                    }
                }
            }

            if (load_balancer_ptr) {
                load_balancer_ptr->update_load(scheduler_id_, queue_size_.load());
            }
        }
    }

public:
    CoroutineScheduler(size_t id) 
        : scheduler_id_(id), start_time_(std::chrono::steady_clock::now()) {
        // 不在构造函数中启动线程，避免初始化时的竞态条件
    }
    
    void start() {
        if (!worker_thread_.joinable()) {
            worker_thread_ = std::thread(&CoroutineScheduler::worker_loop, this);
        }
    }
    
    ~CoroutineScheduler() {
        stop();
    }
    
    void stop() {
        if (!stop_flag_.exchange(true)) {
            idle_.wake_all();

            if (worker_thread_.joinable()) {
                worker_thread_.join();
            }

            // 清理剩余协程 - 使用无锁队列
            std::coroutine_handle<> handle;
            while (coroutine_queue_.dequeue(handle)) {
                if (handle && !handle.done()) {
                    try {
                        handle.destroy();
                    } catch (...) {
                        // 忽略销毁时的异常
                    }
                }
                queue_size_.fetch_sub(1, std::memory_order_relaxed);
            }
        }
    }

    bool schedule_coroutine(std::coroutine_handle<> handle) {
        if (!handle || handle.done() || stop_flag_.load()) {
            return false;
        }
        void* addr = handle.address();
        if (!addr) return false;
        uintptr_t addr_val = reinterpret_cast<uintptr_t>(addr);
        if (addr_val < 0x1000 || addr_val == 0xffffffffffffffff) {
            return false;
        }

        total_coroutines_.fetch_add(1, std::memory_order_relaxed);

        coroutine_queue_.enqueue(handle);
        queue_size_.fetch_add(1, std::memory_order_relaxed);
        idle_.wake_one();

        if (FLOWCORO_NUM_SCHEDULERS > 1) {
            auto& load_balancer = flowcoro::CoroutineManager::get_instance().get_load_balancer();
            load_balancer.update_load(scheduler_id_, queue_size_.load());
        }
        return true;
    }

    size_t get_queue_size() const {
        return queue_size_.load(std::memory_order_relaxed);
    }

    size_t get_total_coroutines() const { return total_coroutines_.load(); }
    size_t get_completed_coroutines() const { return completed_coroutines_.load(); }
    size_t get_scheduler_id() const { return scheduler_id_; }
    
    std::chrono::milliseconds get_uptime() const {
        auto now = std::chrono::steady_clock::now();
        return std::chrono::duration_cast<std::chrono::milliseconds>(now - start_time_);
    }
};

// ==========================================
// 协程池：默认 1 个 CoroutineScheduler + 后台 ThreadPool
// FLOWCORO_NUM_SCHEDULERS>1 为实验性 opt-in（入队时 round-robin/负载选择，
// 无工作窃取）。云上微型基准未显示多调度器优于单调度器。
// ==========================================

class CoroutinePool {
private:
    static std::atomic<CoroutinePool*> instance_;

    const size_t NUM_SCHEDULERS;

    std::vector<std::unique_ptr<CoroutineScheduler>> schedulers_;

    // 后台线程池 - 处理 CPU / 阻塞任务（与协程调度器分离）
    std::unique_ptr<lockfree::ThreadPool> thread_pool_;
    size_t thread_pool_size_{0};

    std::atomic<bool> stop_flag_{false};
    
    // 统计信息
    std::atomic<size_t> total_tasks_{0};
    std::atomic<size_t> completed_tasks_{0};
    std::chrono::steady_clock::time_point start_time_;

public:
    CoroutinePool()
        : NUM_SCHEDULERS(static_cast<size_t>(FLOWCORO_NUM_SCHEDULERS)),
          start_time_(std::chrono::steady_clock::now()) {
        schedulers_.reserve(NUM_SCHEDULERS);
        for (size_t i = 0; i < NUM_SCHEDULERS; ++i) {
            schedulers_.emplace_back(std::make_unique<CoroutineScheduler>(i));
        }

        // 线程池大小配置：优先使用编译时常量，否则自动检测
        // 对混合架构 CPU（如 Alder Lake），建议设置为 P-core 数量
        // cmake: -DFLOWCORO_THREAD_POOL_SIZE=<N>
#ifdef FLOWCORO_THREAD_POOL_SIZE
        size_t thread_count = static_cast<size_t>(FLOWCORO_THREAD_POOL_SIZE);
        if (thread_count == 0) {
            thread_count = std::thread::hardware_concurrency();
        }
#else
        size_t thread_count = std::thread::hardware_concurrency();
        if (thread_count == 0) thread_count = 8;
#endif
        // 合理上下界：[4, 32]
        thread_count = std::max(thread_count, static_cast<size_t>(4));
        thread_count = std::min(thread_count, static_cast<size_t>(32));
        thread_pool_size_ = thread_count;

        thread_pool_ = std::make_unique<lockfree::ThreadPool>(thread_count);

        static bool first_init = true;
        if (first_init) {
            std::cout << "FlowCoro coroutine pool: " << NUM_SCHEDULERS
                      << " scheduler(s) + " << thread_count
                      << " thread-pool workers"
                      << (NUM_SCHEDULERS > 1 ? " (experimental multi-scheduler)" : "")
                      << std::endl;
            first_init = false;
        }

        for (auto& scheduler : schedulers_) {
            scheduler->start();
        }

        if (NUM_SCHEDULERS > 1) {
            auto& load_balancer = flowcoro::CoroutineManager::get_instance().get_load_balancer();
            load_balancer.set_scheduler_count(NUM_SCHEDULERS);
        }
    }

    ~CoroutinePool() {
        stop_flag_.store(true);

        for (auto& scheduler : schedulers_) {
            if (scheduler) {
                scheduler->stop();
            }
        }

        schedulers_.clear();
        std::cout << "FlowCoro coroutine pool stopped (" << NUM_SCHEDULERS
                  << " scheduler(s))" << std::endl;
    }

    static CoroutinePool& get_instance() {
        CoroutinePool* current = instance_.load(std::memory_order_acquire);
        if (current == nullptr) {
            static std::mutex init_mutex;
            std::lock_guard<std::mutex> lock(init_mutex);
            current = instance_.load(std::memory_order_relaxed);
            if (current == nullptr) {
                current = new CoroutinePool();
                instance_.store(current, std::memory_order_release);
            }
        }
        return *current;
    }

    static void shutdown() {
        CoroutinePool* current = instance_.exchange(nullptr, std::memory_order_acq_rel);
        if (current) {
            delete current;
        }
    }

    // 协程调度：默认单调度器直达；N>1 时才走负载选择
    bool schedule_coroutine(std::coroutine_handle<> handle) {
        if (!handle || handle.done() || stop_flag_.load()) {
            return false;
        }

        size_t scheduler_index = 0;
        if (NUM_SCHEDULERS > 1) {
            scheduler_index = flowcoro::CoroutineManager::get_instance()
                                  .get_load_balancer()
                                  .select_scheduler();
            if (scheduler_index >= NUM_SCHEDULERS) {
                scheduler_index = 0;
            }
        }
        return schedulers_[scheduler_index]->schedule_coroutine(handle);
    }

    // CPU密集型任务 - 提交到后台线程池 (增强异常处理)
    bool schedule_task(std::function<void()> task) {
        if (stop_flag_.load()) return false;

        total_tasks_.fetch_add(1, std::memory_order_relaxed);

        // 将任务提交到后台线程池执行 - 增强异常处理
        thread_pool_->enqueue([this, task = std::move(task)]() {
            try {
                task();
                completed_tasks_.fetch_add(1, std::memory_order_relaxed);
            } catch (const std::exception& e) {
                std::cerr << "任务执行异常: " << e.what() << std::endl;
                completed_tasks_.fetch_add(1, std::memory_order_relaxed);
            } catch (...) {
                std::cerr << "任务执行未知异常" << std::endl;
                completed_tasks_.fetch_add(1, std::memory_order_relaxed);
            }
        });
        return true;
    }

    // 驱动协程池 - 增强版本：主动处理队列并推进协程执行
    void drive() {
        if (stop_flag_.load(std::memory_order_relaxed)) return;
        
        // 获取协程管理器并处理其队列
        auto& manager = flowcoro::CoroutineManager::get_instance();
        
        // 1. 处理定时器队列 - 将到期的定时器移到就绪队列
        manager.process_timer_queue();
        
        // 2. 处理就绪队列 - 立即执行就绪的协程
        manager.process_ready_queue();
        
        // 3. 给调度器线程一些时间处理
        // 这对于异步任务很重要
        for (auto& scheduler : schedulers_) {
            if (scheduler) {
                std::this_thread::yield();
            }
        }
        
        // 4. 处理待销毁的协程 - 清理资源
        manager.process_pending_tasks();
    }

    // 获取统计信息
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
        auto now = std::chrono::steady_clock::now();
        auto uptime = std::chrono::duration_cast<std::chrono::milliseconds>(now - start_time_);

        size_t pending = 0;
        size_t total_cor = 0;
        size_t completed_cor = 0;
        
        // 汇总所有调度器的统计信息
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
            uptime
        };
    }

    void print_stats() const {
        auto stats = get_stats();

        std::cout << "\n=== FlowCoro coroutine pool ===" << std::endl;
        std::cout << " uptime: " << stats.uptime.count() << " ms" << std::endl;
        std::cout << " architecture: " << stats.num_schedulers
                  << " coroutine scheduler(s) + thread pool" << std::endl;
        std::cout << " thread-pool workers: " << stats.thread_pool_workers << std::endl;
        std::cout << " pending coroutines: " << stats.pending_coroutines << std::endl;
        std::cout << " total coroutines: " << stats.total_coroutines << std::endl;
        std::cout << " completed coroutines: " << stats.completed_coroutines << std::endl;
        std::cout << " total tasks: " << stats.total_tasks << std::endl;
        std::cout << " completed tasks: " << stats.completed_tasks << std::endl;
        std::cout << " coroutine completion: " << std::fixed << std::setprecision(1)
                  << (stats.coroutine_completion_rate * 100) << "%" << std::endl;
        std::cout << " task completion: " << std::fixed << std::setprecision(1)
                  << (stats.task_completion_rate * 100) << "%" << std::endl;

        std::cout << "\n--- schedulers ---" << std::endl;
        for (const auto& scheduler : schedulers_) {
            if (scheduler) {
                std::cout << "scheduler #" << scheduler->get_scheduler_id()
                          << " - queue: " << scheduler->get_queue_size()
                          << ", total: " << scheduler->get_total_coroutines()
                          << ", done: " << scheduler->get_completed_coroutines()
                          << ", uptime: " << scheduler->get_uptime().count() << "ms" << std::endl;
            }
        }

        if (NUM_SCHEDULERS > 1) {
            auto& load_balancer = flowcoro::CoroutineManager::get_instance().get_load_balancer();
            auto load_stats = load_balancer.get_load_stats();

            std::cout << "\n--- load balancer (experimental multi-scheduler) ---" << std::endl;
            for (const auto& stat : load_stats) {
                std::cout << "scheduler #" << stat.scheduler_id
                          << " - queue: " << stat.queue_load
                          << ", processed: " << stat.total_processed
                          << ", score: " << std::fixed << std::setprecision(2) << stat.load_score
                          << std::endl;
            }
        }

        std::cout << "===============================" << std::endl;
    }

    size_t num_schedulers() const noexcept { return NUM_SCHEDULERS; }
};

// 静态成员定义
std::atomic<CoroutinePool*> CoroutinePool::instance_{nullptr};

// ==========================================
// 全局接口函数 - 协程池驱动接口
// ==========================================

// 协程调度接口
bool schedule_coroutine_enhanced(std::coroutine_handle<> handle) {
    return CoroutinePool::get_instance().schedule_coroutine(handle);
}

// 任务调度接口 (提交到线程池)
bool schedule_task_enhanced(std::function<void()> task) {
    return CoroutinePool::get_instance().schedule_task(std::move(task));
}

// 驱动协程池 - 需要在主线程中定期调用
void drive_coroutine_pool() {
    CoroutinePool::get_instance().drive();
}

// 统计信息接口
void print_pool_stats() {
    CoroutinePool::get_instance().print_stats();
}

size_t coroutine_pool_num_schedulers() {
    return CoroutinePool::get_instance().num_schedulers();
}

// 关闭接口
void shutdown_coroutine_pool() {
    CoroutinePool::shutdown();
}

// 运行协程直到完成的高性能实现 - 改进版本，减少CPU浪费
void run_until_complete(Task<void>& task) {
    std::atomic<bool> completed{false};

    // 获取协程管理器
    auto& manager = CoroutineManager::get_instance();

    // 创建完成回调 - 改进版本，添加异常处理
    auto completion_task = [&]() -> Task<void> {
        try {
            co_await task;
            completed.store(true, std::memory_order_release);
        } catch (const std::exception& e) {
            std::cerr << "协程执行异常: " << e.what() << std::endl;
            completed.store(true, std::memory_order_release);
        } catch (...) {
            std::cerr << "协程执行未知异常" << std::endl;
            completed.store(true, std::memory_order_release);
        }
    }();

    // 启动任务
    manager.schedule_resume(completion_task.handle);

    // 使用自适应等待策略，减少CPU浪费
    auto wait_duration = std::chrono::microseconds(1);
    constexpr auto max_wait = std::chrono::milliseconds(1);
    size_t iterations = 0;
    
    while (!completed.load(std::memory_order_acquire)) {
        manager.drive(); // 驱动协程调度
        
        iterations++;
        
        // 自适应等待策略
        if (iterations < 100) {
            // 前100次快速轮询
            std::this_thread::yield();
        } else if (iterations < 1000) {
            // 中等等待
            std::this_thread::sleep_for(wait_duration);
            wait_duration = std::min(wait_duration * 2, std::chrono::microseconds(100));
        } else {
            // 长时间等待，减少CPU使用
            std::this_thread::sleep_for(max_wait);
        }
    }

    // 最终清理
    manager.drive();
}

template<typename T>
void run_until_complete(Task<T>& task) {
    std::atomic<bool> completed{false};

    // 获取协程管理器
    auto& manager = CoroutineManager::get_instance();

    // 创建完成回调 - 改进版本，添加异常处理
    auto completion_task = [&]() -> Task<void> {
        try {
            co_await task;
            completed.store(true, std::memory_order_release);
        } catch (const std::exception& e) {
            std::cerr << "协程执行异常: " << e.what() << std::endl;
            completed.store(true, std::memory_order_release);
        } catch (...) {
            std::cerr << "协程执行未知异常" << std::endl;
            completed.store(true, std::memory_order_release);
        }
    }();

    // 启动任务
    manager.schedule_resume(completion_task.handle);

    // 使用自适应等待策略，减少CPU浪费
    auto wait_duration = std::chrono::microseconds(1);
    constexpr auto max_wait = std::chrono::milliseconds(1);
    size_t iterations = 0;
    
    while (!completed.load(std::memory_order_acquire)) {
        manager.drive(); // 驱动协程调度
        
        iterations++;
        
        // 自适应等待策略
        if (iterations < 100) {
            // 前100次快速轮询
            std::this_thread::yield();
        } else if (iterations < 1000) {
            // 中等等待
            std::this_thread::sleep_for(wait_duration);
            wait_duration = std::min(wait_duration * 2, std::chrono::microseconds(100));
        } else {
            // 长时间等待，减少CPU使用
            std::this_thread::sleep_for(max_wait);
        }
    }

    // 最终清理
    manager.drive();
}

// 显式实例化常用类型
template void run_until_complete<int>(Task<int>&);
template void run_until_complete<void>(Task<void>&);

} // namespace flowcoro
