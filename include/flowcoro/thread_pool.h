#pragma once
#include "cpu_affinity.h"
#include "idle_park.h"
#include "lockfree.h"
#include "memory_pool.h"
#include <thread>
#include <atomic>
#include <iostream>
#include <vector>
#include <functional>
#include <future>
#include <memory>
#include <mutex>

namespace lockfree {

// 无锁线程池实现
class ThreadPool {
private:
    lockfree::Queue<std::function<void()>> task_queue_;
    std::vector<std::thread> workers_;
    std::atomic<bool> stop_{false};
    std::atomic<size_t> active_threads_{0};
    flowcoro::IdlePark idle_;
    // 串行化「stop 检查 + 入队」与 shutdown 置位，消除入队竞态下
    // 任务落在 drain 之后静默丢失、future 永不就绪。worker 不取此锁。
    std::mutex enqueue_mtx_;

public:
    // cpus 非空时，把第 i 个 worker 绑到 cpus[i % cpus.size()]。
    // 传 physical_core_cpus() 即可保证每个 worker 独占一个物理核
    // （SMT 兄弟线程不会被派给两个 worker）。cpus 为空 = 不绑核（默认，行为不变）。
    explicit ThreadPool(size_t num_threads = std::thread::hardware_concurrency(),
                        std::vector<int> cpus = {}) {
        active_threads_.store(num_threads, std::memory_order_release);

        for (size_t i = 0; i < num_threads; ++i) {
            workers_.emplace_back([this, i, cpus] {
                if (!cpus.empty()) {
                    flowcoro::pin_current_thread_to_cpu(cpus[i % cpus.size()]);
                }
                worker_loop();
            });
        }
    }

    ~ThreadPool() {
        // 统一 stop + wake + join。旧实现超时后 detach worker，
        // worker 随后访问已析构的 this/task_queue_ = UAF；且
        // std::async join 与 detach 同一 std::thread 是数据竞态。
        shutdown();
    }

    // 提交任务并返回future
    template<typename F, typename... Args>
    auto enqueue(F&& f, Args&&... args) -> std::future<decltype(f(args...))> {
        using return_type = decltype(f(args...));

        // 使用内存池优化的智能指针分配
        auto task = std::allocate_shared<std::packaged_task<return_type()>>(
            flowcoro::PoolAllocator<std::packaged_task<return_type()>>{},
            std::bind(std::forward<F>(f), std::forward<Args>(args)...)
        );

        std::future<return_type> result = task->get_future();

        {
            std::lock_guard<std::mutex> lock(enqueue_mtx_);
            if (stop_.load(std::memory_order_acquire)) {
                throw std::runtime_error("ThreadPool is stopped");
            }
            task_queue_.enqueue([task]() { (*task)(); });
        }
        idle_.wake_one();

        return result;
    }

    // 提交简单的void任务
    void enqueue_void(std::function<void()> task) {
        {
            std::lock_guard<std::mutex> lock(enqueue_mtx_);
            if (stop_.load(std::memory_order_acquire)) {
                throw std::runtime_error("ThreadPool is stopped, cannot enqueue tasks");
            }
            task_queue_.enqueue(std::move(task));
        }
        idle_.wake_one();
    }

    // 停止接受新任务，等待 worker 把已入队任务执行完后退出。
    // 可重复调用；不得在 worker 线程内调用（自 join 死锁）。
    void shutdown() {
        {
            std::lock_guard<std::mutex> lock(enqueue_mtx_);
            stop_.store(true, std::memory_order_release);
        }
        idle_.wake_all();
        for (auto& worker : workers_) {
            if (worker.joinable()) {
                worker.join();
            }
        }
        workers_.clear();
        // worker 退出前已 drain 队列；此处兜底清理（正常为空），
        // 被丢弃的 packaged_task 析构会让对应 future 得到 broken_promise，
        // 不会永久挂起。
        std::function<void()> unused_task;
        while (task_queue_.dequeue(unused_task)) {
        }
    }

    size_t active_thread_count() const {
        return active_threads_.load(std::memory_order_acquire);
    }

    bool is_stopped() const {
        return stop_.load(std::memory_order_acquire);
    }

    // Bug#3 修复：estimated_queue_size() 从并发路径摘掉。
    //
    // 原 size_estimate() 沿 next 链遍历无 hazard 保护，并发 dequeue 会
    // retire+free 节点 → 遍历命中已释放内存 → UAF（活的 bug）。
    // 现标注为 quiesce-only：仅在确认无并发 dequeue 时（如线程池已停止、
    // 所有 worker 已 join）可调。禁止用于运行时监控轮询。
    //
    // 返回 0 表示「并发下不可用」——调用方不应依赖此值的精确性。
    size_t estimated_queue_size() const {
        // 并发运行时返回 0（不安全，不解引用节点）
        if (!stop_.load(std::memory_order_acquire)) {
            return 0;
        }
        // 仅在线程池已停止（quiesce）时才遍历
        return task_queue_.size_estimate();
    }

    // 新增：检查线程池健康状态
    void print_status() const {
        std::cout << "ThreadPool Status:" << std::endl;
        std::cout << "  Active threads: " << active_thread_count() << std::endl;
        std::cout << "  Is stopped: " << (is_stopped() ? "true" : "false") << std::endl;
        // estimated_queue_size() 在运行时返回 0（quiesce-only，避免 UAF）
        std::cout << "  Estimated queue size: " << estimated_queue_size()
                  << (is_stopped() ? "" : " (N/A while running)") << std::endl;
    }

private:
    void worker_loop() {
        std::function<void()> task;

        while (!stop_.load(std::memory_order_acquire)) {
            if (task_queue_.dequeue(task)) {
                try {
                    task();
                } catch (const std::exception& e) {
                    // 改进的异常处理：记录但不中断线程
                    std::cerr << "ThreadPool worker caught exception: " << e.what() << std::endl;
                } catch (...) {
                    std::cerr << "ThreadPool worker caught unknown exception" << std::endl;
                }
            } else {
                idle_.wait([this] {
                    return stop_.load(std::memory_order_acquire) || !task_queue_.empty();
                });
            }
        }

        // 线程退出前减少计数
        active_threads_.fetch_sub(1, std::memory_order_acq_rel);

        // 线程退出前再次尝试处理剩余任务
        while (task_queue_.dequeue(task)) {
            try {
                task();
            } catch (...) {
                // 忽略异常
            }
        }
    }
};

// 工作窃取线程池 —— 未被 CoroutinePool 使用。默认调度路径是
// 单 CoroutineScheduler + lockfree::ThreadPool。保留此类供实验/
// 进程内显式构造；空闲等待与 ThreadPool 相同（park，而非裸 yield）。
class WorkStealingThreadPool {
private:
    struct alignas(64) WorkerData {
        lockfree::Queue<std::function<void()>> local_queue;
        std::atomic<bool> has_work{false};
    };

    std::vector<std::unique_ptr<WorkerData>> worker_data_;
    std::vector<std::thread> workers_;
    lockfree::Queue<std::function<void()>> global_queue_;
    std::atomic<bool> stop_{false};
    std::atomic<size_t> active_workers_{0};
    flowcoro::IdlePark idle_;
    std::mutex enqueue_mtx_;

    static thread_local size_t worker_id_;

public:
    explicit WorkStealingThreadPool(size_t num_threads = std::thread::hardware_concurrency()) {
        worker_data_.reserve(num_threads);

        for (size_t i = 0; i < num_threads; ++i) {
            worker_data_.emplace_back(std::make_unique<WorkerData>());
        }

        active_workers_.store(num_threads, std::memory_order_release);

        for (size_t i = 0; i < num_threads; ++i) {
            workers_.emplace_back([this, i] {
                worker_id_ = i;
                worker_loop(i);
            });
        }
    }

    ~WorkStealingThreadPool() {
        shutdown();
    }

    template<typename F, typename... Args>
    auto enqueue(F&& f, Args&&... args) -> std::future<decltype(f(args...))> {
        using return_type = decltype(f(args...));

        // 使用内存池优化的智能指针分配
        auto task = std::allocate_shared<std::packaged_task<return_type()>>(
            flowcoro::PoolAllocator<std::packaged_task<return_type()>>{},
            std::bind(std::forward<F>(f), std::forward<Args>(args)...)
        );

        std::future<return_type> result = task->get_future();

        {
            std::lock_guard<std::mutex> lock(enqueue_mtx_);
            if (stop_.load(std::memory_order_acquire)) {
                throw std::runtime_error("WorkStealingThreadPool is stopped");
            }
            auto wrapper = [task]() { (*task)(); };

            // 如果当前线程是工作线程，优先放入本地队列
            if (worker_id_ != SIZE_MAX && worker_id_ < worker_data_.size()) {
                worker_data_[worker_id_]->local_queue.enqueue(wrapper);
                worker_data_[worker_id_]->has_work.store(true, std::memory_order_release);
            } else {
                global_queue_.enqueue(wrapper);
            }
        }
        idle_.wake_one();

        return result;
    }

    void shutdown() {
        {
            std::lock_guard<std::mutex> lock(enqueue_mtx_);
            stop_.store(true, std::memory_order_release);
        }
        idle_.wake_all();

        for (auto& worker : workers_) {
            if (worker.joinable()) {
                worker.join();
            }
        }

        workers_.clear();
        worker_data_.clear();
    }

    size_t active_worker_count() const {
        return active_workers_.load(std::memory_order_acquire);
    }

private:
    void worker_loop(size_t worker_index) {
        std::function<void()> task;

        while (!stop_.load(std::memory_order_acquire)) {
            bool found_work = false;

            // 1. 先检查本地队列
            if (worker_data_[worker_index]->local_queue.dequeue(task)) {
                found_work = true;
                if (worker_data_[worker_index]->local_queue.empty()) {
                    worker_data_[worker_index]->has_work.store(false, std::memory_order_release);
                }
            }
            // 2. 检查全局队列
            else if (global_queue_.dequeue(task)) {
                found_work = true;
            }
            // 3. 尝试从其他工作线程偷取任务
            else {
                for (size_t i = 0; i < worker_data_.size(); ++i) {
                    if (i != worker_index &&
                        worker_data_[i]->has_work.load(std::memory_order_acquire) &&
                        worker_data_[i]->local_queue.dequeue(task)) {
                        found_work = true;
                        break;
                    }
                }
            }

            if (found_work) {
                try {
                    task();
                } catch (const std::exception& e) {
                    // 异常处理
                }
            } else {
                idle_.wait([this, worker_index] {
                    if (stop_.load(std::memory_order_acquire)) {
                        return true;
                    }
                    if (!global_queue_.empty()) {
                        return true;
                    }
                    if (!worker_data_[worker_index]->local_queue.empty()) {
                        return true;
                    }
                    for (size_t i = 0; i < worker_data_.size(); ++i) {
                        if (i != worker_index &&
                            worker_data_[i]->has_work.load(std::memory_order_acquire) &&
                            !worker_data_[i]->local_queue.empty()) {
                            return true;
                        }
                    }
                    return false;
                });
            }
        }

        active_workers_.fetch_sub(1, std::memory_order_acq_rel);
    }
};

// 定义thread_local变量
} // namespace lockfree
