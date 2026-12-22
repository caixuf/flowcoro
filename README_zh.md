# FlowCoro

**一个 C++20 协程库，两种执行模型：面向批量任务的无锁高吞吐调度器，和面向
控制回路的确定性单线程实时执行器（`flowcoro::rt`）——外加 CUDA stream
awaitable，GPU 工作也能在同一张任务图里 `co_await`。**

[![CI](https://github.com/caixuf/flowcoro/actions/workflows/ci.yml/badge.svg)](https://github.com/caixuf/flowcoro/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/caixuf/flowcoro)](https://github.com/caixuf/flowcoro/releases)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
![C++20](https://img.shields.io/badge/C%2B%2B-20-blue.svg)

[English](README.md) | 中文 · [快速开始](#快速开始) ·
[API 参考](docs/API_REFERENCE.md) · [性能数据](docs/PERFORMANCE_DATA.md) ·
[更新日志](CHANGELOG.md)

多数协程库只选一个世界：吞吐*或*确定性。FlowCoro 把两者放在同一套
`Task<T>` 词汇之下：

| | 高吞吐路径 | 实时路径（`flowcoro::rt`） |
|---|---|---|
| 执行器 | 单个协程调度器 + 线程池（阻塞/CPU 工作） | `RtExecutor`：所有 `resume`/`destroy` 在一条绑核线程上 |
| 队列 | 无锁队列，hazard-pointer 回收 | 跨线程事件只 `post_ready(handle)` 递回，绝不 inline `resume` |
| 时序 | `sleep_for`、超时、`when_any` / `when_all` | 周期 tick、`rt::sleep_until` 对齐绝对周期、抖动可测 |
| 适合 | 批量任务、生产者–消费者管道、工具扇出 | 机器人/自动驾驶控制回路、嵌入式周期任务 |

核心已在 [KunAutoDrive](https://github.com/caixuf/kunautodrive)（C++ 自动
驾驶仿真栈）里实际使用，其构建固定引用某个 FlowCoro 版本。外围模块
（HTTP、RPC、数据库辅助）是演示级，见[范围与诚实边界](#范围与诚实边界)。

## 快速开始

环境要求：C++20 编译器（CI 用 GCC 13；Windows 用 MinGW-w64 GCC）、
CMake 3.16+。Linux 与 Windows 有 CI 验证；macOS 目前不在 CI 里。

```bash
git clone https://github.com/caixuf/flowcoro.git
cd flowcoro
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
      -DFLOWCORO_BUILD_BENCHMARKS=OFF -DFLOWCORO_ENABLE_DATABASE=OFF
cmake --build build --parallel
ctest --test-dir build --output-on-failure --label-exclude network_external
./build/examples/hello_world 10000
./build/examples/autonomous_driving/rt_control_loop_demo 2
```

两个 `-D...=OFF` 是把第一次构建收在核心库+测试+示例：基准与可选数据库
辅助会拉额外依赖（Google Benchmark / MySQL / hiredis / jsoncpp），评估
本库不需要它们。

预期：测试全过（作者机器 2026-12-22 为 26/26），`hello_world` 对比协程
等待与阻塞线程池，rt 示例打印实测 tick 抖动，例如 50 Hz 下：

```text
ticks=100  camera=60  lidar=20  finished=yes
    interval  n=99  p50=19.998ms  p99=20.232ms  max=21.545ms  mean=20.000ms
```

（i5-12600KF、WSL2、未绑核的一次跑——墙钟抖动样本，不是硬实时证书。）

### 接入你的项目

用 `add_subdirectory` vendoring 并链接 `flowcoro_net`（此形态已真构建验证）：

```cmake
set(FLOWCORO_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(FLOWCORO_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(FLOWCORO_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(FLOWCORO_ENABLE_DATABASE OFF CACHE BOOL "" FORCE)
add_subdirectory(flowcoro)
add_executable(app main.cpp)
target_link_libraries(app PRIVATE flowcoro_net)
```

### 第一个程序

```cpp
#include <flowcoro.hpp>
using namespace flowcoro;

Task<int> compute(int value) {
    co_await sleep_for(std::chrono::milliseconds(10));
    co_return value * 2;
}

Task<void> example() {
    auto task1 = compute(10);
    auto task2 = compute(20);
    auto task3 = compute(30);
    std::cout << "Results: " << co_await task1 << ", "
              << co_await task2 << ", " << co_await task3 << std::endl;
}

Task<void> channel_example() {
    auto channel = make_channel<int>(10);
    auto producer = [channel]() -> Task<void> {
        for (int i = 0; i < 5; ++i) co_await channel->send(i);
        channel->close();
    };
    auto consumer = [channel]() -> Task<void> {
        while (auto value = co_await channel->recv())
            std::cout << "Consumed: " << *value << std::endl;
    };
    auto prod_task = producer();
    auto cons_task = consumer();
    co_await prod_task;
    co_await cons_task;
}

int main() {
    sync_wait(example());
    sync_wait(channel_example());
}
```

输出（一行池横幅之后）：

```text
Results: 20, 40, 60
Consumed: 0
Consumed: 1
Consumed: 2
Consumed: 3
Consumed: 4
```

## 里面有什么

**核心调度**
- `Task<T>` 急切启动（`suspend_never`）：任务同步跑到第一个挂起点，之后归调度器。
- `when_any` / `when_all`、超时、取消令牌、结构化并发
  （`TaskGroup::spawn` + `join`、`CoroutineScope` register/join）。
  `when_any` / `with_timeout` 的 loser 走协作取消：先请求取消、等其退出，
  100 ms 宽限后仍不配合才 detach，并由
  `flowcoro::when_any_detached_loser_count()` 计数，绝不静默泄漏。
- 无锁队列/栈 + hazard-pointer 回收；每次 push CI 跑 TSan 与 ASan+UBSan。
- `Channel<T>` 生产者–消费者管道；`BoundedChannel<T>`（Vyukov MPMC 环：
  无分配，满/空立即返回）。
- 内存池、CPU 亲和辅助（物理核枚举，SMT 兄弟去重）、可选 PGO 构建。

**确定性实时（`flowcoro::rt`）**
- 单线程亲和 `RtExecutor`：周期 `run()` tick、`rt::sleep_until` 周期对齐、
  可选绑核（Linux）、两段式协作关停。
- 抖动是测出来的不是喊出来的：`tests/test_rt_latency.cpp` 与
  [rt 控制回路示例](examples/autonomous_driving/rt_control_loop_demo.cpp)
  打印 p50/p99/max tick 间隔。

```cpp
#include <flowcoro/rt_executor.h>

flowcoro::rt::RtExecutor ex{{ .pin_cpu = 2 }};
ex.spawn(periodic_control_task(), "control");
ex.run_blocking();   // 周期 tick 直到所有任务结束
```

**CUDA awaitable**
- `co_await flowcoro::cuda::await_stream(stream)` 挂起 CPU 协程，由 CUDA
  host 回调（`cuLaunchHostFunc`）唤醒——没有线程阻塞轮询 GPU。RAII
  stream/event 句柄、pinned host buffer（含可复用池）、
  `await_event(event[, stream])`，错误显式传播：构造/launch 失败抛带
  `CUresult` 码的异常，不再静默降级成空句柄。
- 在 `RtTask` 内，`co_await flowcoro::rt_cuda::await_stream(stream)` /
  `await_event(event, stream)` 把 GPU 完成经 `post_ready` 接回
  `RtExecutor`，帧在下一 tick 于 executor 线程恢复——见
  [rt+CUDA 管线示例](examples/autonomous_driving/rt_cuda_pipeline_demo.cpp)
  （`--mock` 用注入完成源跑接线，无需 GPU）。
- 做 GPU 工作需要 include 路径上有真实 CUDA 头文件。没有时头文件仍能
  编译，但所有 stub 调用显式失败（`NOT_INITIALIZED`）：
  `cuda_available()` 为 false、构造 `CudaStream` 抛错——不静默假成功。
  host 队列 stub 只作为显式 opt-in 的测试注入
  （`FLOWCORO_CUDA_HOST_STUB=1`，`test_cuda_coro` 用它在无 GPU 时真测
  挂起/唤醒逻辑）。背景见 [docs/LEARN_CUDA.md](docs/LEARN_CUDA.md)。

**Python 绑定（可选）**
- `-DFLOWCORO_BUILD_PYTHON=ON` 产出 `flowcoro_py`：可绑核的
  `CoroutineThreadPool`、保序 `when_all`、`wait_any`、有界无锁
  `Channel`，以及带协作取消的 agent 工具扇出调度器。先读
  [docs/PYTHON_BINDING.md](docs/PYTHON_BINDING.md)：只有释放 GIL 的工作
  （子进程/IO）能并行；微任务上与 `concurrent.futures.ThreadPoolExecutor`
  打平，文档里明说了。

**演示级外围**
- HTTP server/client、RPC、数据库辅助、app-facing 脚手架是可跑的示例
  （[examples/](examples/)、[docs/APP_FACING.md](docs/APP_FACING.md)、
  [docs/AGENT_SCHED.md](docs/AGENT_SCHED.md)），当起点用，别当生产框架。

## 性能

完整方法与原始数据：[docs/PERFORMANCE_DATA.md](docs/PERFORMANCE_DATA.md)。
下表是 2026-09-15 的一次 Release 跑（`professional_flowcoro_benchmark`：
i7-14650HX 6C/12T，Ubuntu 24.04.4 LTS WSL2，g++ 13.3.0，FlowCoro 4.0.0，
`thread_count=12`）。微基准，不是生产规模声明；完整报告里部分行
（HTTP、Echo）是 CPU 侧模拟不是真实套接字，跨语言对比方法不完全相同——
引用数字前先看数据文件。

| Benchmark | Mean | Throughput |
|-----------|------|------------|
| Simple Computation | 14 ns | 69.0M ops/s |
| Coroutine Create & Execute | 132 ns | 7.60M ops/s |
| WhenAny (2 tasks) | 630 ns | 1.59M ops/s |
| LockFree Queue (enq+deq) | 132 ns | 7.56M ops/s |
| Memory Allocation (1KB) | 24 ns | 41.3M ops/s |

复现：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DFLOWCORO_BUILD_BENCHMARKS=ON
cmake --build build --target professional_flowcoro_benchmark --parallel
./build/benchmarks/professional_flowcoro_benchmark
```

## 范围与诚实边界

- **不是** io_uring / TLS / 完整 HTTP 框架，也不是 `std::execution`
  （sender/receiver）实现。需要那些请用 Asio、libcoro 或 stdexec——
  FlowCoro 押的是「高吞吐 + 确定性实时」在一个小库里共存。
- 结构化并发已做实但是协作式：`TaskGroup::spawn` + `join()`
  （及 `CoroutineScope::join()`）等齐所有登记子任务，子任务异常会取消
  兄弟任务且 `join` 只重抛一次——但永不到达取消点的子任务无法强杀，
  join 会一直等。取消在下一个 await 点以 `TaskCancelledException`
  抛出（breaking change，见 CHANGELOG）。
- 池生命周期显式化：`shutdown()` 后协程池**不会**在下一次 schedule 时
  静默复活，必须显式 `restart_coroutine_pool()`（breaking change，
  见 CHANGELOG）。
- checked 内存池每次 free 都查分片 live-block 注册表（double-free /
  外来指针 / 跨池 / 头部损坏都能检出，且检测路径不读已释放内存）。
  安全不是免费的：`deallocate()` 要付一次分片自旋锁 + 哈希探查，
  分配时也要登记。旧的捏造统计字段已改名为实测字段
  （`pool_os_bytes_held`、`shared_cache_idle_ratio`；breaking change）。
- 闲置内存文件是受支持的 opt-in：`buffer.h`、`memory.h`
  （`GlobalMemoryManager`）、`object_pool.h`、`safe_handle.h`、
  `task_allocator.h` 在仓内除测试外无消费者。保持可编译可测且受支持，
  但 `core.h` 不再拖入它们——需要时显式 include（全量伞头
  `flowcoro.hpp` 仍包含）。
- rt 长跑抖动门禁已改诚实（executed-ratio + miss-density、未截断的
  `stall_lateness`、水库采样分位数），但无节流机器上的长跑真绿仍欠；
  节流 CI/VM 的数字不冒充长跑证据。
- rt 执行器给的是*调度*确定性（单线程、周期对齐、抖动可测），不是
  操作系统层面的硬实时保证。
- CUDA awaitable 需要真实 CUDA 头文件才做 GPU 工作（见上）。rt + CUDA
  接线（`flowcoro::rt_cuda`）已落地并用注入完成源测过，但**尚未在真
  GPU 上验证**——驱动回调线程语义与 pinned DMA 的硬件行为仍未证明，
  也不宣称任何 GPU 抖动数字。
- 环境账明说：真 GPU 验证（上）、无节流机器上的 rt 长跑抖动真绿、
  下游 KunAutoDrive pin-bump 回归都还欠着——一项都没宣称完成。
  `RtExecutor::post_ready` 仍返回 `void`（ready 队列满时无法回报投递
  方）；该残差已登记，不假装修掉。

## 文档

- [快速开始指南](docs/QUICK_START.md) · [API 参考](docs/API_REFERENCE.md)
- [架构设计](docs/ARCHITECTURE.md) · [性能数据](docs/PERFORMANCE_DATA.md)
- [Python 绑定](docs/PYTHON_BINDING.md) · [CUDA awaitable](docs/LEARN_CUDA.md)
- [App-facing 映射](docs/APP_FACING.md) · [Agent 调度器](docs/AGENT_SCHED.md)
- [PGO 指南](docs/PGO_GUIDE.md) · [中文介绍](docs/INTRODUCTION.md)

## 贡献

欢迎 issue 与 PR——CI 跑的构建/测试命令见 [CONTRIBUTING.md](CONTRIBUTING.md)。
改调度、channel 或 rt 执行器请带测试；性能宣称请附机器、编译器与日期。

## 许可证

MIT——见 [LICENSE](LICENSE)。
