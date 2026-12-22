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
    // 串行化 shutdown 本身：并发 shutdown 双 join 同一 std::thread
    // 是 UB（评审核心 #9），第二调用者等第一完成再返回。
    std::mutex shutdown_mtx_;
    std::mutex worker_ids_mtx_;
    // 队列长度计数（estimated_queue_size 的判据）：入队前 ++、
    // 出队后 --，并发下可读，不遍历节点链。
    std::atomic<long long> queued_{0};
    std::vector<std::thread::id> worker_ids_;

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
            worker_ids_.push_back(workers_.back().get_id());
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
            queued_.fetch_add(1, std::memory_order_relaxed);
            if (!task_queue_.enqueue([task]() { (*task)(); })) {
                queued_.fetch_sub(1, std::memory_order_relaxed);
                throw std::bad_alloc();
            }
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
            queued_.fetch_add(1, std::memory_order_relaxed);
            if (!task_queue_.enqueue(std::move(task))) {
                queued_.fetch_sub(1, std::memory_order_relaxed);
                throw std::bad_alloc();
            }
        }
        idle_.wake_one();
    }

    // 停止接受新任务，等待 worker 把已入队任务执行完后退出。
    // 可重复调用；不得在 worker 线程内调用（自 join 死锁）。
    void shutdown() {
        // worker 内调用会自 join 死锁：显式抛错而非挂死。
        std::vector<std::thread::id> ids_snapshot;
        {
            std::lock_guard<std::mutex> ids_lock(worker_ids_mtx_);
            ids_snapshot = worker_ids_;
        }
        for (auto id : ids_snapshot) {
            if (id == std::this_thread::get_id()) {
                throw std::runtime_error(
                    "ThreadPool::shutdown called from worker thread");
            }
        }
        std::lock_guard<std::mutex> shutdown_lock(shutdown_mtx_);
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
        {
            std::lock_guard<std::mutex> ids_lock(worker_ids_mtx_);
            worker_ids_.clear();
        }
        // worker 退出前已 drain 队列；此处兜底清理（正常为空），
        // 被丢弃的 packaged_task 析构会让对应 future 得到 broken_promise，
        // 不会永久挂起。
        std::function<void()> unused_task;
        while (task_queue_.dequeue(unused_task)) {
            queued_.fetch_sub(1, std::memory_order_relaxed);
        }
    }

    size_t active_thread_count() const {
        return active_threads_.load(std::memory_order_acquire);
    }

    bool is_stopped() const {
        return stop_.load(std::memory_order_acquire);
    }

    // 队列长度估计：维护入队/出队计数器，并发下安全可读。
    // 旧实现以 stop_ 为判据决定是否遍历节点链——stop 置位后
    // worker 仍在 dequeue，遍历命中已回收节点 = UAF（评审 #9
    // 判据错）。计数在入队前 ++、出队后 --，瞬时可差 ±在途数。
    size_t estimated_queue_size() const {
        long long q = queued_.load(std::memory_order_relaxed);
        return q > 0 ? static_cast<size_t>(q) : 0;
    }

    // 新增：检查线程池健康状态
    void print_status() const {
        std::cout << "ThreadPool Status:" << std::endl;
        std::cout << "  Active threads: " << active_thread_count() << std::endl;
        std::cout << "  Is stopped: " << (is_stopped() ? "true" : "false") << std::endl;
        // estimated_queue_size() 在运行时返回 0（quiesce-only，避免 UAF）
        std::cout << "  Estimated queue size: " << estimated_queue_size()
                  << std::endl;
    }

private:
    void worker_loop() {
        std::function<void()> task;

        while (!stop_.load(std::memory_order_acquire)) {
            if (task_queue_.dequeue(task)) {
                queued_.fetch_sub(1, std::memory_order_relaxed);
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

        // 线程退出前 drain 剩余任务（shutdown 不丢已入队任务）
        while (task_queue_.dequeue(task)) {
            queued_.fetch_sub(1, std::memory_order_relaxed);
            try {
                task();
            } catch (...) {
                // 忽略异常
            }
        }
        // 退出前回收本线程 retired 节点（理由见 coroutine_pool
        // scheduler worker：防 reclaim 进已析构的内存池 TLS）。
        flowcoro::smr::HazardManager::instance().drain_current_thread();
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
    std::mutex shutdown_mtx_;  // 防并发 shutdown 双 join UB
    std::mutex worker_ids_mtx_;
    std::atomic<long long> queued_{0};
    std::vector<std::thread::id> worker_ids_;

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
            worker_ids_.push_back(workers_.back().get_id());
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

            queued_.fetch_add(1, std::memory_order_relaxed);
            bool ok = false;
            // 如果当前线程是工作线程，优先放入本地队列
            if (worker_id_ != SIZE_MAX && worker_id_ < worker_data_.size()) {
                ok = worker_data_[worker_id_]->local_queue.enqueue(wrapper);
                if (ok) {
                    worker_data_[worker_id_]->has_work.store(true, std::memory_order_release);
                }
            } else {
                ok = global_queue_.enqueue(wrapper);
            }
            if (!ok) {
                queued_.fetch_sub(1, std::memory_order_relaxed);
                throw std::bad_alloc();
            }
        }
        idle_.wake_one();

        return result;
    }

    // 停止接受新任务，worker drain 全部队列（本地+全局）后退出。
    // 可并发重复调用（串行化，防双 join UB）；worker 内调用抛错。
    void shutdown() {
        std::vector<std::thread::id> ids_snapshot;
        {
            std::lock_guard<std::mutex> ids_lock(worker_ids_mtx_);
            ids_snapshot = worker_ids_;
        }
        for (auto id : ids_snapshot) {
            if (id == std::this_thread::get_id()) {
                throw std::runtime_error(
                    "WorkStealingThreadPool::shutdown from worker thread");
            }
        }
        std::lock_guard<std::mutex> shutdown_lock(shutdown_mtx_);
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
        {
            std::lock_guard<std::mutex> ids_lock(worker_ids_mtx_);
            worker_ids_.clear();
        }
        // worker 已 drain；兜底清理（正常为空），packaged_task
        // 析构让 future 得到 broken_promise 而非永久挂起。
        std::function<void()> unused;
        while (global_queue_.dequeue(unused)) {
            queued_.fetch_sub(1, std::memory_order_relaxed);
        }
        for (auto& wd : worker_data_) {
            while (wd->local_queue.dequeue(unused)) {
                queued_.fetch_sub(1, std::memory_order_relaxed);
            }
        }
        worker_data_.clear();
    }

    size_t estimated_queue_size() const {
        long long q = queued_.load(std::memory_order_relaxed);
        return q > 0 ? static_cast<size_t>(q) : 0;
    }
    bool is_stopped() const {
        return stop_.load(std::memory_order_acquire);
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
                queued_.fetch_sub(1, std::memory_order_relaxed);
                try {
                    task();
                } catch (const std::exception& e) {
                    // 异常处理
                } catch (...) {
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

        // stop 后 drain：本地队列只有本 worker 能保证取完，
        // 全局队列多 worker 竞争取。旧实现 stop 即退出，
        // 已入队任务被静默丢弃（评审核心 #9）。
        {
            std::function<void()> task;
            while (worker_data_[worker_index]->local_queue.dequeue(task)) {
                queued_.fetch_sub(1, std::memory_order_relaxed);
                try { task(); } catch (...) {}
            }
            while (global_queue_.dequeue(task)) {
                queued_.fetch_sub(1, std::memory_order_relaxed);
                try { task(); } catch (...) {}
            }
            // 其他 worker 本地队列的残留由其本人 drain；本人
            // drain 完后协助偷取，避免某个 worker 先退、其本地
            // 任务无人执行（enqueue 已停，任务总量只减不增，
            // 全员 drain 到空才退出由 join 保证）。
            bool stole = true;
            while (stole) {
                stole = false;
                for (size_t i = 0; i < worker_data_.size(); ++i) {
                    if (i != worker_index &&
                        worker_data_[i]->local_queue.dequeue(task)) {
                        queued_.fetch_sub(1, std::memory_order_relaxed);
                        try { task(); } catch (...) {}
                        stole = true;
                    }
                }
            }
        }
        flowcoro::smr::HazardManager::instance().drain_current_thread();
        active_workers_.fetch_sub(1, std::memory_order_acq_rel);
    }
};

// 定义thread_local变量
} // namespace lockfree
