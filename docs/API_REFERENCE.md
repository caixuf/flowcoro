# FlowCoro API 参考文档

## 概述

FlowCoro 是一个基于 C++20 协程的高性能异步编程库，采用**同步启动+挂起调度**的独特并发模型。

### 核心特性

- **同步启动**: 协程创建时在调用者线程上同步执行直到首个挂起点
- **无锁架构**: 无锁队列实现协程调度
- **单调度器**: 默认 1 个 CoroutineScheduler；CPU 亲和性可选
- **内存池优化**: Redis/Nginx风格的内存管理
- **批量处理**: 256协程批次处理，减少调度开销

## 目录

### 核心概念

- [并发机制深度解析](#并发机制深度解析) - Task创建时同步执行，co_await挂起后进入调度
- [架构限制](#架构限制) - 不支持的使用模式
- [适用场景](#适用场景) - 推荐和不推荐的用法

### API参考

- [1. Task](#1-task) - 协程任务接口
- [2. sync_wait()](#2-sync_wait) - 同步等待
- [3. when_all()](#3-when_all) - 批量等待语法糖
- [4. sleep_for()](#4-sleep_for) - 协程友好的延时
- [5. Channel](#5-channel) - 协程间通信通道
- [6. 线程池](#6-线程池) - 后台任务处理
- [7. 内存管理](#7-内存管理) - 内存池和对象池
- [8. 取消 (CancellationToken)](#8-取消-cancellationtoken) - 结构化取消
- [9. 确定性实时执行 (RtExecutor)](#9-确定性实时执行-rtexecutor) - 单线程实时执行模型

---

## 并发机制深度解析

### FlowCoro的独特并发模型

FlowCoro采用**同步启动+挂起调度**的并发模型，与传统Go/Rust协程有本质区别：

#### 1. 协程同步启动然后挂起 (suspend_never)

```cpp
// FlowCoro: 协程创建时在调用者线程上同步开始执行
Task<int> async_compute(int value) {
    // 这个协程在创建时在调用者线程上同步开始执行
    // 不需要立即投递到调度器
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    co_return value * 2;
}

Task<void> concurrent_processing() {
    // 三个协程依次同步开始执行，遇到挂起点后进入调度系统
    auto task1 = async_compute(1);  // 同步执行直到挂起，然后调度
    auto task2 = async_compute(2);  // 同步执行直到挂起，然后调度  
    auto task3 = async_compute(3);  // 同步执行直到挂起，然后调度
    
    // co_await等待结果，协程可能已经完成或在调度器中
    auto r1 = co_await task1;  // 可能立即返回结果或等待
    auto r2 = co_await task2;  // 可能立即返回结果或等待
    auto r3 = co_await task3;  // 可能立即返回结果或等待
    
    std::cout << "Results: " << r1 << ", " << r2 << ", " << r3 << std::endl;
}
```

#### 2. 多层调度器架构

```cpp
// 协程调度器内部实现（简化版）
class CoroutineScheduler {
    // 无锁队列：高性能协程分发
    lockfree::Queue<std::coroutine_handle<>> coroutine_queue_;
    
    void worker_loop() {
        // CPU亲和性：绑定特定CPU核心
        set_cpu_affinity();
        
        // 批量处理：256个协程一批
        const size_t BATCH_SIZE = 256;
        std::vector<std::coroutine_handle<>> batch;
        
        while (!stop_flag_) {
            // 批量提取协程
            while (batch.size() < BATCH_SIZE && coroutine_queue_.dequeue(handle)) {
                batch.push_back(handle);
            }
            
            // 批量执行（减少调度开销）
            for (auto handle : batch) {
                handle.resume();
            }
            
            idle_.wait([this] { return stop_ || !queue.empty(); });
        }
    }
};
```

#### 3. 负载均衡（实验性，非默认）

默认 `FLOWCORO_NUM_SCHEDULERS=1`，入队直达唯一调度器。`SmartLoadBalancer` 只在 cmake 把调度器数设为 >1 时使用。不要把「智能负载均衡」当成默认行为。

### 并发性能特征

#### 高吞吐量场景

```cpp
Task<void> high_throughput_processing() {
    // 批量创建10000个任务
    std::vector<Task<int>> tasks;
    tasks.reserve(10000);
    
    // 创建10000个协程（每个同步执行直到首个挂起点）
    for (int i = 0; i < 10000; ++i) {
        tasks.emplace_back(async_process_data(i));
    }
    
    // 批量等待结果
    std::vector<int> results;
    for (auto& task : tasks) {
        results.push_back(co_await task);
    }
    
    co_return;
}
```

#### 内存池优化

```cpp
// 基于Redis/Nginx设计的内存池
class SimpleMemoryPool {
    // 多尺寸类别支持
    static constexpr size_t SIZE_CLASSES[] = {32, 64, 128, 256, 512, 1024};
    
    // 线程本地自由列表（无锁）
    struct FreeList {
        std::atomic<MemoryBlock*> head{nullptr};
        std::atomic<size_t> count{0};
    };
    
    void* pool_malloc(size_t size) {
        // 快速路径：从缓存获取
        if (auto* block = pop_from_freelist(size)) {
            return block;
        }
        // 慢速路径：系统分配
        return system_malloc(size);
    }
};
```

### 与其他框架的区别

#### vs Go Goroutines

```cpp
// Go: 需要调度器唤醒
go func() {
    time.Sleep(100 * time.Millisecond)  // 让出CPU，等待调度
    return value * 2
}()

// FlowCoro: 同步启动，挂起后调度
auto task = async_compute(value);  // 同步开始执行直到挂起点
```

#### vs Rust async/await

```rust
// Rust: 需要执行器轮询
let future = async {
    tokio::time::sleep(Duration::from_millis(100)).await;
    value * 2
};

// FlowCoro: 协程创建时同步开始执行
auto task = async_compute(value);  // 同步执行直到挂起
```

### 性能优化技术

#### 1. CPU亲和性优化

```cpp
void CoroutineScheduler::set_cpu_affinity() {
#ifdef __linux__
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    // 绑定到特定CPU核心，避免线程迁移
    CPU_SET(scheduler_id_ % std::thread::hardware_concurrency(), &cpuset);
    pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
#endif
}
```

#### 2. 内存预取优化

```cpp
// 预取下一个协程的内存，减少缓存未命中
while (batch.size() < BATCH_SIZE && coroutine_queue_.dequeue(handle)) {
    batch.push_back(handle);
    
    if (batch.size() < BATCH_SIZE - 1) {
        __builtin_prefetch(handle.address(), 0, 3);  // 预取指令
    }
}
```

#### 3. 空闲等待（IdlePark）

```cpp
// 短自旋 + yield，然后 park（Linux futex / 否则 cv）
// enqueue 时若有 waiter 则 wake_one —— 可打断，不像 sleep_for
idle_.wait([this] { return stop_ || !queue.empty(); });
```

---

## 架构限制

FlowCoro 设计为**单向数据流协程**，不支持复杂的协程间通信模式。

### 不支持的模式

```cpp
// 错误：协程间直接通信
Task<void> wrong_pattern() {
    auto task1 = producer_coroutine();
    auto task2 = consumer_coroutine(task1);  // 依赖关系
    co_await task2;
}

// 错误：协程链式调用
Task<void> chained_wrong() {
    auto result1 = co_await step1();
    auto result2 = co_await step2(result1);
    auto result3 = co_await step3(result2);
}
```

### 推荐的模式

**批量任务处理:**

```cpp
// 正确：批量处理模式
Task<void> batch_requests() {
    std::vector<Task<Response>> tasks;
    
    // 批量创建任务（同步执行直到挂起点）
    for (const auto& request : requests) {
        tasks.emplace_back(process_request(request));
    }
    
    // 批量等待结果
    std::vector<Response> responses;
    for (auto& task : tasks) {
        responses.push_back(co_await task);
    }
    
    co_return;
}
```

### 强烈推荐

- **Web服务器**: 大量独立HTTP请求处理
- **数据处理**: 批量数据转换、计算
- **I/O密集型**: 并发文件读写、网络请求
- **批量数据处理**: 批量查询、文件处理
- **压力测试工具**: 大量并发请求
- **爬虫系统**: 并发网页抓取

### 不适合

- **实时系统**: 需要协程间持续通信
- **流处理**: 需要协程链式协作
- **事件驱动**: 需要协程间消息传递

---

## 1. Task

FlowCoro 的核心协程任务类，封装协程的生命周期管理。

### Task基本用法

```cpp
#include "flowcoro.hpp"
using namespace flowcoro;

// 定义协程函数
Task<int> compute_value(int x) {
    co_await sleep_for(std::chrono::milliseconds(10));
    co_return x * x;
}

// 使用协程
Task<void> example() {
    auto task = compute_value(5);  // 创建时立即开始执行
    int result = co_await task;    // 等待结果
    std::cout << "Result: " << result << std::endl;
}
```

### 主要方法

#### co_await 操作符

等待协程完成并获取结果：

```cpp
Task<int> async_operation() {
    co_await sleep_for(std::chrono::milliseconds(100));
    co_return 42;
}

Task<void> caller() {
    int result = co_await async_operation();  // 阻塞直到完成
    std::cout << "Got: " << result << std::endl;
}
```

#### 立即获取 (非阻塞检查)

```cpp
Task<void> non_blocking_check() {
    auto task = async_operation();
    
    // 检查是否已完成（非阻塞）
    if (task.is_ready()) {
        int result = co_await task;  // 立即返回
        std::cout << "Already done: " << result << std::endl;
    } else {
        std::cout << "Still running..." << std::endl;
        int result = co_await task;  // 等待完成
    }
}
```

### 生命周期

1. **创建**: `auto task = func()` - 协程同步开始执行直到首个挂起点
2. **挂起**: 遇到co_await时进入调度器队列
3. **执行**: 在协程池的工作线程中恢复执行
4. **等待**: `co_await task` - 获取结果（可能立即返回）
5. **销毁**: 超出作用域自动清理

### 状态查询与结果获取 (Promise 风格)

Task 提供一组查询/获取方法（对应 JavaScript Promise 语义，见 `task.h`）：

```cpp
T get(std::chrono::milliseconds timeout = 5s);  // 阻塞等待结果；超时抛 TaskTimeoutException
T get_result();                                 // 同 get()（SafeTask 兼容；void 特化）
std::optional<T> try_get() noexcept;            // 非阻塞获取：未完成/出错返回 nullopt

bool is_ready() const noexcept;                 // 是否已完成（等价 await_ready）
bool is_pending() const noexcept;               // 未完成且未取消
bool is_settled() const noexcept;               // 已结束（完成或取消）
bool is_fulfilled() const noexcept;             // 正常完成且无错误
bool is_rejected() const noexcept;              // 已取消或有错误
bool is_active() const noexcept;                // 句柄有效、未完成且未取消
bool is_cancelled() const noexcept;             // 是否已请求取消

void cancel();                                  // 请求取消（协作式）
void detach() noexcept;                         // 放弃帧所有权，交 CoroutineManager 回收
void attach_cancellation_token(const CancellationToken& t); // token 取消时本任务自动取消
```

**说明**: `cancel()`、`attach_cancellation_token()` 均为协作式取消——置取消标志并通知等待者，协程仍需在挂起点自行响应结束。`get()` 在协程未完成时阻塞等待，若在 `timeout` 内未完成则抛出 `TaskTimeoutException`（而非静默返回默认值）。

---

## 2. sync_wait

将协程转换为同步阻塞调用的工具函数。

### sync_wait函数签名

```cpp
template<typename T>
T sync_wait(Task<T>&& task);

void sync_wait(Task<void>&& task);

template<typename Func>
auto sync_wait(Func&& func);   // 调用函数并同步等待其返回的 Task
```

### sync_wait基本用法

```cpp
// 在非协程上下文中使用
int main() {
    auto task = compute_value(10);
    
    // 同步等待结果
    int result = sync_wait(task);
    std::cout << "Final result: " << result << std::endl;
    
    return 0;
}
```

### 注意事项

- `sync_wait` 是**同步阻塞**函数，会暂停当前线程执行
- 只能在**非协程**函数中使用
- 在协程内部应使用 `co_await` 而不是 `sync_wait`

---

## 3. when_all

批量等待多个协程完成的语法糖函数。

### when_all函数签名

```cpp
template<typename... Tasks>
auto when_all(Tasks&&... tasks);
```

### when_all基本用法

```cpp
Task<void> batch_processing() {
    // 创建多个并发任务
    auto task1 = process_data(1);
    auto task2 = process_data(2);
    auto task3 = process_data(3);
    
    // 批量等待所有任务完成
    auto [result1, result2, result3] = co_await when_all(task1, task2, task3);
    
    std::cout << "All results: " << result1 << ", " << result2 << ", " << result3 << std::endl;
}
```

### 动态数量任务

```cpp
Task<void> dynamic_batch() {
    std::vector<Task<int>> tasks;
    
    // 动态创建任务
    for (int i = 0; i < 10; ++i) {
        tasks.emplace_back(compute_value(i));
    }
    
    // 等待所有任务（手动循环）
    std::vector<int> results;
    for (auto& task : tasks) {
        results.push_back(co_await task);
    }
}
```

### 适用场景

- **固定数量任务**: 2-10个已知的协程任务
- **需要所有结果**: 批量API调用、并行计算

### 大量任务的替代方案

对于大量任务（>100个），推荐使用手动循环：

```cpp
Task<void> large_batch() {
    std::vector<Task<Response>> tasks;
    tasks.reserve(1000);
    
    // 批量创建
    for (int i = 0; i < 1000; ++i) {
        tasks.emplace_back(api_request(i));
    }
    
    // 批量等待
    std::vector<Response> responses;
    for (auto& task : tasks) {
        responses.push_back(co_await task);
    }
}
```

### when_any

等待多个任务中任意一个最先完成（事件驱动，取代早期 1ms 轮询实现，见 `when_any.h`）：

```cpp
template<typename... Tasks>
Task<std::pair<std::size_t, std::any>> when_any(Tasks&&... tasks);
```

返回 `{胜者索引, 结果}`：胜者索引为 0..N-1；结果存放在 `std::any` 中（异常也被封装进 `std::any`，`void` 结果存为空 `any`）。

```cpp
Task<void> race() {
    auto t1 = compute_value(1);
    auto t2 = compute_value(2);
    auto [index, result] = co_await when_any(t1, t2);  // 索引 + 结果
    std::cout << "最先完成: task" << index << std::endl;
}
```

**超时竞速**: `when_any_timeout(task, timeout)` 将超时建模为一个额外任务参与 race —— 胜者索引 0 表示原任务完成，1 表示超时。

**注意**: 落败的 selector 协程由 `CoroutineManager` 统一回收；`when_any` 内部对 selector `Task` 使用 `detach()` 放弃所有权，避免跨线程读取协程帧（TSAN 安全）。

---

## 4. sleep_for

协程友好的异步等待函数，不会阻塞线程。

### sleep_for函数签名

```cpp
template<typename Rep, typename Period>
auto sleep_for(std::chrono::duration<Rep, Period> duration);  // 返回 ClockAwaiter，可直接 co_await
```

### sleep_for基本用法

```cpp
Task<void> delayed_operation() {
    std::cout << "Starting..." << std::endl;
    
    // 异步等待1秒（不阻塞线程）
    co_await sleep_for(std::chrono::seconds(1));
    
    std::cout << "Done after 1 second!" << std::endl;
}
```

### 精度示例

```cpp
Task<void> precise_timing() {
    // 毫秒级精度
    co_await sleep_for(std::chrono::milliseconds(500));
    
    // 微秒级精度
    co_await sleep_for(std::chrono::microseconds(100));
    
    // 纳秒级精度（系统限制）
    co_await sleep_for(std::chrono::nanoseconds(1000));
}
```

### 定时任务

```cpp
Task<void> periodic_task() {
    for (int i = 0; i < 10; ++i) {
        do_work();
        co_await sleep_for(std::chrono::seconds(5));  // 每5秒执行一次
    }
}
```

### 与 std::this_thread::sleep_for 的区别

```cpp
// 错误：阻塞整个线程
Task<void> blocking_sleep() {
    std::this_thread::sleep_for(std::chrono::seconds(1));  // 阻塞线程
    co_return;
}

// 正确：协程友好的等待
Task<void> async_sleep() {
    co_await sleep_for(std::chrono::seconds(1));  // 不阻塞线程
    co_return;
}
```

---

## 5. Channel

协程间通信的线程安全通道（互斥锁 + FIFO 等待队列，唤醒经 `CoroutineManager` 投递），支持生产者-消费者模式。`T` 必须 nothrow 可移动构造/赋值且可析构（`static_assert`，与 `BoundedChannel` 同口径）。

### Channel函数签名

```cpp
template<typename T>
class Channel {
public:
    explicit Channel(size_t capacity = 0);   // 0 = 无界；其余为有界背压

    Task<bool> send(T value);                 // 发送，满时挂起排队；返回 false ⇔ 已关闭
    Task<std::optional<T>> recv();            // 接收，空时挂起排队；返回 nullopt ⇔ 已关闭且取空

    bool try_send(T value);                   // 非阻塞（任意线程）：满/关闭立即 false 并计数；
                                              // 按值传参，拒绝时 value 随形参析构、不可回收
    std::optional<T> try_recv();              // 非阻塞：空返回 nullopt 并计数

    bool close();                             // 幂等，返回是否由本次调用完成关闭；
                                              // 唤醒全部等待者，缓冲元素仍可 drain
    bool is_closed() const;
    bool drained() const;                     // 已关闭且缓冲已空
    size_t size() const;
    size_t capacity() const noexcept;         // 0 = 无界
    Stats stats() const;                      // sent/received/拒绝计数/高水位/等待者数/
                                              // wake_schedule_failures/waiters_detached 等
};
```

句柄语义（类似 `shared_ptr`）：**拷贝 `Channel` 共享同一底层通道**，不是复制新通道；移动后源对象是「已关闭的空通道」（`capacity()/size()==0`、`is_closed()/drained()==true`、`send` 返回 `false`、`recv` 返回 `nullopt`），全部接口有定义；**最后一个句柄析构时自动 `close()` 并唤醒全部等待者**，仍有其它句柄时单个析构不关闭。等待协程帧被销毁/取消时等待节点自摘队，不留悬垂句柄。唤醒投递失败（调度池已停等）不静默丢弃：计入 `stats().wake_schedule_failures` 并由唤醒方 inline resume 兜底。

> 便捷工厂：`make_channel<T>(capacity)` 返回 `std::shared_ptr<Channel<T>>`（内部用内存池分配）。

### Channel基本用法

```cpp
Task<void> producer(Channel<int>& channel) {
    for (int i = 0; i < 100; ++i) {
        co_await channel.send(i);
        co_await sleep_for(std::chrono::milliseconds(10));
    }
    channel.close();
}

Task<void> consumer(Channel<int>& channel) {
    // 以 recv 返回 nullopt（已关闭且取空）为终止条件；
    // 不要用 is_closed() 做循环条件——关闭后缓冲元素仍需 drain，
    // 且 is_closed 检查与 recv 之间存在竞态。
    while (auto value = co_await channel.recv()) {
        std::cout << "Received: " << *value << std::endl;
    }
}

Task<void> channel_example() {
    Channel<int> channel(64);  // 容量64
    
    // 启动生产者和消费者
    auto prod = producer(channel);
    auto cons = consumer(channel);
    
    // 等待完成
    co_await when_all(prod, cons);
}
```

### 生产者-消费者模式

```cpp
// 多生产者单消费者
Task<void> multi_producer_example() {
    Channel<std::string> channel(128);
    
    // 启动多个生产者
    auto producer1 = data_producer("source1", channel);
    auto producer2 = data_producer("source2", channel);
    auto producer3 = data_producer("source3", channel);
    
    // 单个消费者
    auto consumer = data_consumer(channel);
    
    // 等待所有完成
    co_await when_all(producer1, producer2, producer3, consumer);
}

Task<void> data_producer(const std::string& name, Channel<std::string>& channel) {
    for (int i = 0; i < 50; ++i) {
        co_await channel.send(name + "_" + std::to_string(i));
        co_await sleep_for(std::chrono::milliseconds(20));
    }
}
```

### 多生产者多消费者

```cpp
Task<void> mpmc_example() {
    Channel<WorkItem> work_channel(256);
    Channel<Result> result_channel(256);
    
    // 多个工作者协程
    std::vector<Task<void>> workers;
    for (int i = 0; i < 4; ++i) {
        workers.emplace_back(worker_coroutine(work_channel, result_channel));
    }
    
    // 工作分发器
    auto dispatcher = work_dispatcher(work_channel);
    
    // 结果收集器
    auto collector = result_collector(result_channel);
    
    // 等待所有协程
    co_await when_all(dispatcher, collector);
    for (auto& worker : workers) {
        co_await worker;
    }
}
```

### Channel性能特点

- **线程安全实现**: 互斥锁保护缓冲与 FIFO 等待队列，唤醒经 `CoroutineManager::schedule_resume` 投递（不在持锁状态下 resume）
- **可配置容量**: 固定容量防止内存无限增长（容量 0 表示无界）
- **背压支持**: 缓冲区满时发送者挂起等待，FIFO 公平排队、后到者不插队
- **多线程安全**: 支持多生产者多消费者；`try_send/try_recv` 任意线程可调

### Channel适用场景

- **流水线处理**: 多阶段数据处理
- **工作队列**: 任务分发和处理
- **事件驱动**: 事件生产和消费

### Channel注意事项

- 发送协程在缓冲区满时会挂起；`send` 返回 `false` 当且仅当通道已关闭，不会因竞态虚假失败
- 接收协程在缓冲区空时会挂起；`recv` 返回 `nullopt` 当且仅当已关闭且缓冲取空
- 关闭Channel后，剩余数据仍可接收，缓冲清空后再 recv 返回 nullopt；`close()` 幂等并返回是否本次完成关闭
- 向已关闭的Channel发送数据会返回 `false`，不会抛出异常；满/关闭/空的拒绝都计入 `stats()`
- 拷贝共享同一底层通道、移动后源为已关闭空通道、最后句柄析构自动关闭（见上方句柄语义）

---

## 6. 线程池

FlowCoro 提供后台线程池用于执行阻塞操作。

### 配置

线程池大小通过 `flowcoro::initialize()` 在启动时配置（`0` 表示按 `hardware_concurrency` 自动检测）：

```cpp
flowcoro::initialize(8);  // 8 个后台线程

// 查询当前线程池大小（运行时统计）
auto stats = flowcoro::get_runtime_stats();
size_t pool_size = stats.thread_pool_size;

// 程序退出前清理
flowcoro::shutdown();
```

### 线程池性能特点

- **后台执行**: 不占用协程调度器线程
- **阻塞操作友好**: 适合文件I/O、数据库访问
- **自动负载均衡**: 工作窃取算法
- **异常安全**: 异常传播到调用协程

### 内存池

FlowCoro 内置基于 Redis/Nginx 设计的内存池（`SimpleMemoryPool`，见 `memory_pool.h`），通过 `PoolAllocator` 为内部数据结构（如 Channel 的共享状态对象、lockfree 队列/栈节点）提供快速分配：

```cpp
// 使用 PoolAllocator 的容器/对象
std::vector<int, flowcoro::PoolAllocator<int>> vec;

// make_channel 用 PoolAllocator 分配 Channel 对象及其共享状态
// （通道内部元素缓冲是 std::deque，走标准分配器）
auto ch = flowcoro::make_channel<int>(10);
```

### 对象池

`flowcoro::ObjectPool<T>` 提供对象复用（`acquire()` / `release()`，见 `object_pool.h`）：

```cpp
flowcoro::ObjectPool<ExpensiveObject> pool;   // 初始预分配 16 个对象

// 获取对象（空池时自动 new）
auto obj = pool.acquire();
obj->do_work();

// 用完后归还池中复用
pool.release(std::move(obj));
```

---

## 7. 内存管理

FlowCoro 实现了多层内存管理系统，确保高性能和低延迟。

### 简洁的语法糖

对于常见的批量等待模式，FlowCoro 提供语法糖：

```cpp
// 传统写法
Task<void> traditional_way() {
    auto task1 = fetch_data(1);
    auto task2 = fetch_data(2);
    auto task3 = fetch_data(3);
    
    auto result1 = co_await task1;
    auto result2 = co_await task2;
    auto result3 = co_await task3;
}

// 语法糖写法
Task<void> sugar_way() {
    auto [result1, result2, result3] = co_await when_all(
        fetch_data(1),
        fetch_data(2),
        fetch_data(3)
    );
}
```

### 批量处理的最佳实践

```cpp
Task<void> best_practice_batch() {
    // 1. 预分配容器
    std::vector<Task<Response>> tasks;
    tasks.reserve(expected_count);
    
    // 2. 批量创建任务
    for (const auto& request : requests) {
        tasks.emplace_back(process_request(request));
    }
    
    // 3. 批量等待结果
    std::vector<Response> responses;
    responses.reserve(tasks.size());
    
    for (auto& task : tasks) {
        responses.push_back(co_await task);
    }
    
    // 4. 处理结果
    process_responses(responses);
}
```

### 适用场景总结

FlowCoro 最适合以下场景：

- **需要同时获取多个任务结果时**
- **批量API调用和数据处理**
- **高并发Web服务器**
- **并行计算和数据转换**
- **I/O密集型应用**

---

## API 速查表

### Task协程任务接口

```cpp
// 创建和使用
Task<int> task = async_function();  // 同步执行直到挂起点
int result = co_await task;         // 等待结果
bool ready = task.is_ready();       // 检查是否完成
```

### sync_wait - 同步等待协程

```cpp
// 在main()或非协程函数中使用
int result = sync_wait(async_function());
```

### when_all - 批量等待语法糖

```cpp
// 固定数量任务
auto [r1, r2, r3] = co_await when_all(task1, task2, task3);

// 动态数量任务 - 使用循环
for (auto& task : tasks) {
    results.push_back(co_await task);
}
```

### sleep_for - 协程友好的异步等待

```cpp
co_await sleep_for(std::chrono::milliseconds(100));
co_await sleep_for(std::chrono::seconds(1));
```

### Channel - 协程间通信

```cpp
Channel<int> ch(capacity);         // capacity==0 为无界
co_await ch.send(value);           // 发送（满时挂起；返回 false ⇔ 已关闭）
auto value = co_await ch.recv();   // 接收（空时挂起；nullopt ⇔ 已关闭且取空）
ch.try_send(value);                // 非阻塞发送（任意线程；满/关闭返回 false）
auto v2 = ch.try_recv();           // 非阻塞接收（空返回 nullopt）
ch.close();                        // 关闭通道（幂等，返回是否本次关闭）
```

### 线程池配置

```cpp
flowcoro::initialize(thread_count);            // 启动时设置线程池大小（0=自动）
auto rs = flowcoro::get_runtime_stats();       // 查询运行时统计（含 thread_pool_size）
```

---

## 8. 取消 (CancellationToken)

结构化取消支持（见 `cancellation.h`），用于跨多个子任务共享取消状态、在 `co_await` 路径上嵌入协作式取消检查点：

```cpp
flowcoro::CancellationTokenSource source;
auto token = source.token();   // 派发多个共享同一状态的 token

// 协程内：在取消点检查，已取消则抛 CancellationTokenException
co_await flowcoro::cancellation_point(token);

// 绑定到 Task：token 取消时该 Task 自动请求取消
task.attach_cancellation_token(token);

// 任意处触发取消（线程安全）
source.cancel();
```

主要接口（`CancellationToken` / `CancellationTokenSource`）：

```cpp
class CancellationToken {
    bool is_cancelled() const noexcept;
    void throw_if_cancellation_requested() const;  // 已取消则抛 CancellationTokenException
    void* register_callback(void (*fn)(void*), void* ctx) const;
    void unregister_callback(void* handle) const;
};
class CancellationTokenSource {
    CancellationToken token() const noexcept;
    void cancel() const;                    // 置取消标志并触发所有已注册回调
    bool is_cancelled() const noexcept;
};
```

---

## 9. 确定性实时执行 (RtExecutor)

`flowcoro::rt`（`rt_executor.h`）是**另一套**调度器：单线程亲和、周期 tick、协作式停止。
它不替代 `Task<T>` / `CoroutinePool`。FlowEngine 式控制回路应依赖下面这条正确性契约，
而不是高吞吐调度器上的「尽量低延迟」。

### 核心契约

所有 `resume` / `destroy` 只发生在 `run()` 的调用线程。别的线程上的事件只能
`post_ready(h)` 递回句柄，**禁止** `h.resume()`。

- `spawn()` 与 `run()` 必须同线程、不并发。
- `spawn` 空 / moved-from `RtTask` 抛 `std::invalid_argument`；`request_stop()` /
  `shutdown()` 后再 `spawn` 抛 `std::logic_error` 并计入 `rejected_spawns()`——
  executor 是**单生命周期**，重启请新建实例。被拒任务一帧都不跑，不静默。
- `post_ready()` / `request_stop()` 可从任意线程调用。
- `RtTask` 必须是自由函数或无捕获 lambda：带捕获的临时 lambda 在 `spawn` 表达式结束后销毁，帧里的 `this` 悬垂。

### `run()` vs `run_blocking()`

| | `run()` | `run_blocking()` |
|---|---------|------------------|
| 语义 | 非阻塞 tick：到期 timer → 快照 ready → resume/destroy | 循环 `run()` 直到 `is_finished()` |
| 空闲 | 立即返回，由宿主决定何时再 tick | 无本地活/到期 timer/外部队列时条件变量等待，`request_stop()` / `post_ready()` 立刻唤醒 |
| 实时 | **控制回路应走这条**：自己按周期或 `next_timer_deadline()` 等待 | 便捷/演示路径，**不是**硬实时 |
| 系统调用 | 本地路径预热后无 syscall；抽干跨线程队列会走 hazard pointer | 空闲等待是 syscall；关停/投递延迟不再等于 `idle_sleep_us` |

`idle_sleep_us`（默认 1000）只是 `run_blocking` 空闲等待的上限（有更早 timer 睡到该
deadline）；`request_stop()` / `post_ready()` 会提前唤醒它，不必等满上限。
`idle_sleep_us = 0` 表示空闲忙等（不 sleep，占满一核）。

宿主推荐写法：

```cpp
while (!ex.is_finished()) {
    ex.run();
    // idle_wait_hint 无唤醒机制: 上限就是 post_ready/request_stop 的
    // 最坏响应延迟。Kun node_pump 用 200us; 别无上限 sleep_until 到
    // next_timer_deadline(), 那会把关停和外部事件一起睡过去。
    const auto hint = ex.idle_wait_hint(std::chrono::microseconds(200));
    if (hint.count() > 0) std::this_thread::sleep_for(hint);
}
```

### `pin_cpu`

`Config{.pin_cpu = N}` 在**第一次** `run()` / `run_blocking()` / `apply_affinity()` 时
把**当前线程**绑到逻辑 CPU `N`（Linux `sched_setaffinity`）。`-1` 或不在 Linux 上则不绑、返回 false。
不会给 `post_ready` 的生产者线程绑核。可在进入循环前显式 `apply_affinity()`。

### `post_ready` 跨线程规则

- 每个 parked 帧只能有**唯一**恢复源。对同一 handle 重复或陈旧 `post_ready`，帧 destroy 后再出队 = UAF。
- `post_ready` **会分配** lockfree 队列节点（`pool_malloc`），retire 路径可能自旋。这不是零分配 / 零 syscall 热路径。
- 需要跨线程完成通知时这是唯一合法出口；它会唤醒 `run_blocking` 的空闲等待。
  周期控制热路径应优先 `periodic_tick` / `yield`（走 `local_ready_`）。

### 两段式 `request_stop`

```
request_stop()          // 任意线程, 只置标志, 不抢占
  → 下一次 run() 取消剩余 timer
  → 任务在周期边界 co_await stop_requested() 后 co_return
  → 再一次 run() 在 executor 线程 destroy 帧
  → active==0 ⇒ is_finished()
```

`shutdown()` = `request_stop` + 反复 `run()` 直到 quiesce。前置条件：所有会 `post_ready` 的生产者已 join。
仍 parked 等外部唤醒且生产者已走 → 无限循环（调用方违约）。析构只是未 `shutdown` 时的兜底 `destroy`。

### 什么是 / 不是 realtime-safe

**是（在契约内）：**

- 单线程 resume/destroy；tick 快照让 `yield` 单 tick 不重入
- `local_ready_` 预留后稳态无堆分配
- `periodic_tick` / `sleep_for` / `sleep_until` / `yield` / `stop_requested`（仅 `RtTask` 内 `co_await`）
- `request_stop` 原子标志

**不是：**

- `run_blocking` 的 idle sleep（syscall + OS 唤醒抖动）
- `post_ready` 的分配与 hazard retire
- `spawn` 的 `std::string` 名字、首次 vector 扩容
- 任何跨线程 inline `resume`
- 「共享 CI runner 上的微秒级 p99」——测的是这次墙钟，不是证书

### 周期网格：`PeriodicSchedule` + `periodic_tick`

周期回路不要手写 `sleep_until(origin + period * i)`：stall 后所有过期 deadline
的 `await_ready` 立刻为真，任务无界 burst 补跑每一拍（无计数、无上限，饿死
同 executor 其他任务）。用绝对网格 + 显式 miss 策略：

```cpp
rt::PeriodicSchedule sched{std::chrono::milliseconds(10), rt::MissPolicy::Skip};
rt::RtTask control(rt::PeriodicSchedule& sched) {
    while (!co_await rt::stop_requested()) {
        const auto info = co_await rt::periodic_tick(sched);
        if (info.index == 0) break;  // stop 取消了 timer
        // info.missed / info.skipped_before: 本拍 miss 与跳过拍数
        // info.stall_lateness: 真 stall 幅度(测量喂这个);
        // info.lateness: 相对实际执行网格点(Skip 下被截断, 别拿它测抖动)
    }
}
```

- 策略：`Skip`（控制环默认，只跑最新到期拍，中间拍计 `skipped`）、
  `CatchUp`（逐拍补跑，连续上限 `max_catchup`，超出跳过计数）、
  `Report`（同 Skip + `set_on_miss` 回调）。`stats()` 给
  ticks/misses/skipped/catchups/max/total lateness；miss 按 episode 去重——
  一次 stall 只计一次，但补跑途中再发生的独立 stall 独立计数。
- 构造校验：`period > 0`；`miss_threshold`（0 = period）须在 `(0, period]`；
  CatchUp 须 `max_catchup >= 1`。违规抛 `invalid_argument`。
- **单 schedule 单任务**：首个 `periodic_tick` 的任务 claim 该 schedule；
  第二个任务 `co_await` 同一 schedule 显式失败（抛 `logic_error`，该任务
  终止并记日志，owner 不受影响），不许偷拍/串话。顺序复用给别的任务前
  先调 `sched.start(now)` 重置网格与 claim（stats 保留）。
- `periodic_tick` 恒挂起到下一 executor tick（网格点已到期也一样，
  CatchUp 一 tick 补一拍，不在单 tick 内 burst）；首次调用自动以当前
  时刻为网格原点。`sleep_until` 只保留作一次性绝对等待。

### 延迟测量与干净机器长跑（环境账）

`rt_jitter.h` 对调用方记录的时长做 p50/p99/max/mean/stddev + 直方图；
`JitterRecorder` 是长跑形状（固定容量、全程精确聚合、百分位为均匀
reservoir 估计，`dropped > 0` 时引用百分位须明说估计）。灯笼测试带
**执行率下限**（median 执行率默认 ≥65%/严格 ≥90%，aggregate 默认 ≥40%/
严格 ≥85%）：只看 p50/late 上限时执行率腰斩照样绿，已修。median 口径
使环境 stall 不假红，aggregate 口径防总时长翻倍漏网。

```bash
ctest --test-dir build -R test_rt_latency --output-on-failure
FLOWCORO_RT_SLO_STRICT=1 ctest --test-dir build -R test_rt_latency --output-on-failure
```

干净机器长跑补跑（共享/抢 CPU 机器上的数字不作硬实时证据，须注明负载）：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j2 --target test_rt_cycle_jitter test_rt_latency rt_control_loop_demo
# Kun 负载形状长跑: 20Hz 控制 + 60Hz flowsim, hint<=200us 轮询
FLOWCORO_RT_LONG_RUN=1 FLOWCORO_RT_LONG_SECONDS=60 \
  taskset -c 2 ./build/tests/test_rt_cycle_jitter
FLOWCORO_RT_SLO_STRICT=1 taskset -c 2 ./build/tests/test_rt_latency
# 闸门真红证明: 中途注入 500ms 宿主 stall, 本用例必须红
FLOWCORO_RT_LONG_RUN=1 FLOWCORO_RT_LONG_SECONDS=3 FLOWCORO_RT_LONG_STALL_MS=500 \
  ./build/tests/test_rt_cycle_jitter; echo "exit=$? (expect nonzero)"
```

判读标准：长跑两路 executed ratio 均 ≥90%、misses ≤ nominal/10+2、
`dropped == 0`；严格延迟 p99 tardiness ≤3ms、max ≤15ms、执行率 ≥90%。
任一不满足即不算干净通过；机器负载（load/nproc、是否绑核）随数字一起报。

控制回路示例：`examples/autonomous_driving/rt_control_loop_demo.cpp`（无 DDS）。
`ad_pipeline_demo.cpp` 走的是 `Task<>` + DDS，不在 `RtExecutor` 上跑。

```cpp
#include <flowcoro/rt_executor.h>
using namespace flowcoro::rt;

RtTask control(PeriodicSchedule& sched) {
    while (!co_await stop_requested()) {
        const auto info = co_await periodic_tick(sched);  // 绝对网格
        if (info.index == 0) break;                       // stop 取消
        // do_work();  // 只在 executor 线程; info 报 miss/跳过/真 stall
    }
}

int main() {
    PeriodicSchedule sched{std::chrono::milliseconds(10), MissPolicy::Skip};
    RtExecutor ex{{ .pin_cpu = -1, .idle_sleep_us = 1000 }};
    ex.spawn(control(sched), "control");
    ex.run_blocking();  // 或自己 loop run() + idle_wait_hint(200us)
}
```

主要接口:

```cpp
void spawn(RtTask task, std::string_view name);  // 空抛 invalid_argument; stop 后抛 logic_error
uint64_t rejected_spawns() const noexcept;
void run();
void run_blocking();  // 空闲等待可被 request_stop/post_ready 立刻唤醒
bool apply_affinity();
std::optional<std::chrono::steady_clock::time_point> next_timer_deadline() const noexcept;
bool has_local_work() const noexcept;
std::chrono::microseconds idle_wait_hint(std::chrono::microseconds max_sleep) const noexcept;
TimerStats timer_stats() const noexcept;  // fired/late(门槛)/cancelled/max/total lateness
void request_stop() noexcept;
void shutdown();
void post_ready(Handle h) noexcept;
bool is_finished() const noexcept;
bool stop_requested() const noexcept;
StopToken stop_token() const noexcept;
```

awaitable：`rt::periodic_tick(sched)`（周期网格，见上）、`rt::sleep_for(d)`、
`rt::sleep_until(tp)`（一次性绝对等待）、`rt::yield()`、`rt::stop_requested()`。

---

## 10. 有界 MPMC 无锁通道 (BoundedChannel)

`channel.h` 里的 `Channel<T>` 是**协程间**通信（基于 mutex + 协程句柄等待队列，唤醒走 `CoroutineManager`）：
`send/recv` 满/空时挂起协程，另有任意线程可调的非阻塞 `try_send/try_recv`。需要在**多线程之间**
做有界、无锁、非阻塞搬运（且不需要协程挂起语义）时用 `bounded_channel.h`：

```cpp
#include <flowcoro/bounded_channel.h>

flowcoro::BoundedChannel<std::string> ch(10240);   // 容量向上取 2 的幂
```

### 接口

```cpp
explicit BoundedChannel(size_t capacity);  // capacity >= 1，向上取到 2 的幂（最小 2）
bool try_push(T value);   // 非阻塞；满或已 close 返回 false 并计数。
                          // 按值传参：拒绝时 value 随形参析构、不可回收
bool try_push_recoverable(T& value);
                          // 同上，但拒绝时入参原样保留、成功才 move 出
bool try_pop(T& out);     // 非阻塞；空返回 false 且不修改 out
size_t size() const;      // 近似元素数，恒 <= capacity()
size_t capacity() const;
bool empty() const;
bool close();             // 幂等，返回是否本次完成关闭；之后开始的
                          // try_push 一律拒绝计数，已入队元素仍可取完
bool is_closed() const;
bool drained() const;     // 已关闭且环内无元素（生产者静默后结论稳定）
Stats stats() const;      // pushed/popped/rejected_full/rejected_closed/
                          // high_watermark（仅 TrackWatermark=true 时有效）
// 不可拷贝、不可移动；析构先 close 再析构残留元素。
// 共享/转移所有权用 std::shared_ptr<BoundedChannel> 包裹。
```

### 算法

Vyukov 逐 slot sequence 的有界 MPMC 环：无内存分配、无 hazard pointer SMR、
push/pop 都非阻塞。每个 slot 自带 `sequence`，同时表达「本轮是否轮到我」和
「空/满」，所以满容量 N 个元素全部可用。

**类型要求**：`T` 需 nothrow 可移动构造/赋值且可析构（位置一旦 CAS 占用就无法
回滚，移动构造抛异常会让队列状态与 sequence 不一致）。`std::string` / `std::vector` /
`std::shared_ptr` 均满足。

### 为什么不用现成的两个容器

- `lockfree::RingBuffer<T, Size>` 是 **SPSC**：`pop()` 里 `head` 走非 CAS 的
  load→check→store，多消费者会重复投递同一元素，且 `head` 回退会让元素永久滞留。
  它的 `Size` 还是编译期模板参数。
- `lockfree::Queue<T>` 是正确的 Michael-Scott MPMC，但**无界**，且每条消息要
  `pool_malloc` 一个节点、`dequeue` 占 2 个 hazard slot、`retire()` 走自旋锁，
  而 hazard 线程表上限 128。高频路径上是全局争用点。

### 与 Channel<T> 的分工

| | `Channel<T>` (channel.h) | `BoundedChannel<T>` (bounded_channel.h) |
|---|---|---|
| 使用者 | 协程（`co_await send/recv`）；`try_send/try_recv` 任意线程 | 裸线程 / 异种运行时（如 Python 绑定） |
| 阻塞语义 | 满/空则挂起协程（FIFO 排队）；`try_*` 立即返回 | 满/空立即返回 false 并计数 |
| 依赖 | `CoroutineManager` | 无 |
| 容量 | `capacity==0` 表示**无界** | 必须有界且运行时可定（向上取 2 的幂） |
| 拷贝/移动 | 拷贝共享同一通道；移动后源为已关闭空通道；最后句柄析构自动 close | 不可拷贝、不可移动（用 `shared_ptr` 包裹共享） |

---

## 11. CPU 亲和性 (cpu_affinity)

```cpp
#include <flowcoro/cpu_affinity.h>

bool ok = flowcoro::pin_current_thread_to_cpu(3);  // Linux sched_setaffinity；
                                                   // 其它平台返回 false 且不报错
std::vector<int> cores = flowcoro::physical_core_cpus();
size_t n = flowcoro::physical_core_count();
```

`physical_core_cpus()` 读 `/sys/devices/system/cpu/cpu*/topology/thread_siblings_list`
按 SMT 兄弟组去重、每组取一个代表 CPU（失败回退 `0..hardware_concurrency()-1`）。
**必须用它而不是逻辑核数**做并发上限：把两个 worker 派到同一物理核的两个 SMT 线程
等于没有并行。该口径与 IMFL 测试平台 `scripts/deploy/cpu_topology.sh` 一致
（Intel 12 物理核 ×2 线程 → `0,12 / 1,13 / ... / 11,23`）。

测试注入：环境变量 `FLOWCORO_SYSFS_CPU` 可覆盖 sysfs 根目录（对应 shell 侧的 `IMFL_SYSFS_CPU`）。

### 给线程池绑核

`lockfree::ThreadPool` 的构造函数接受可选绑核列表，第 i 个 worker 绑到
`cpus[i % cpus.size()]`：

```cpp
lockfree::ThreadPool pool(8, flowcoro::physical_core_cpus());  // 8 个 worker 各占一物理核
lockfree::ThreadPool plain(8);                                  // 不绑核（默认，行为不变）
```

`rt::RtExecutor` 与 `CoroutineScheduler` 也复用同一个 helper，不再各自内联一份实现。

---

## Python 绑定 (`flowcoro_py`)

C++ 侧的协程池无法直接被 Python 使用（C++ 协程帧与 Python `async` 是两套调度模型）。
若需要从 Python 做批量任务并发调度、或把同进程 C++ 侧的高频消息搬给 Python 消费，
见 [Python 绑定文档](PYTHON_BINDING.md)（`-DFLOWCORO_BUILD_PYTHON=ON` 后产出
`build/python/flowcoro_py.so`）。

---

## 高级特性

### 性能监控

FlowCoro 内置全局性能监控，统计任务的创建/完成/取消/失败、调度调用和定时器事件：

```cpp
// 方式一：运行时统计（含日志、内存、任务生命周期）
auto rs = flowcoro::get_runtime_stats();
std::cout << "Thread pool size: " << rs.thread_pool_size << std::endl;

// 方式二：性能监控器统计（PerformanceMonitor 单例）
auto stats = flowcoro::PerformanceMonitor::get_instance().get_stats();
std::cout << "Tasks created: " << stats.tasks_created << std::endl;
std::cout << "Tasks completed: " << stats.tasks_completed << std::endl;

// 方式三：打印协程池与全局统计（scheduler_api.h）
flowcoro::print_flowcoro_stats();
```

### 协程池

协程池由 `CoroutineManager` 自动管理（默认 **1 个** CoroutineScheduler + 无锁队列 + 后台 ThreadPool）。可用 `-DFLOWCORO_NUM_SCHEDULERS=N` 做实验性多调度器，无公开运行时配置。底层接口见 `scheduler_api.h`：

```cpp
flowcoro::schedule_coroutine_enhanced(handle);  // 调度一个协程句柄
flowcoro::drive_coroutine_pool();               // 驱动协程池
flowcoro::print_pool_stats();                   // 打印协程池统计
```

### 调试和诊断

```cpp
// 设置全局日志级别（logger.h）
flowcoro::GlobalLogger::get().set_level(flowcoro::LogLevel::TRACE);

Task<void> debug_example() {
    LOG_INFO("Starting operation");   // LOG_TRACE / LOG_DEBUG / LOG_INFO / ...
    
    co_await operation();
    
    LOG_INFO("Operation completed");
}
```

---

这份文档涵盖了FlowCoro的核心概念、API使用和最佳实践。FlowCoro的独特设计使其在高并发、批量处理场景下表现卓越，特别适合现代C++异步编程需求。
