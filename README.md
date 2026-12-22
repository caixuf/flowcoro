# FlowCoro

**One C++20 coroutine library, two execution models: a lock-free high-throughput
scheduler for batch work, and a deterministic single-thread real-time executor
(`flowcoro::rt`) for control loops — plus CUDA stream awaiters so GPU work can
be `co_await`ed from the same task graph.**

[![CI](https://github.com/caixuf/flowcoro/actions/workflows/ci.yml/badge.svg)](https://github.com/caixuf/flowcoro/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/caixuf/flowcoro)](https://github.com/caixuf/flowcoro/releases)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
![C++20](https://img.shields.io/badge/C%2B%2B-20-blue.svg)

English | [中文](README_zh.md) · [Quick Start](#quick-start) ·
[API Reference](docs/API_REFERENCE.md) · [Performance data](docs/PERFORMANCE_DATA.md) ·
[Changelog](CHANGELOG.md)

Most coroutine libraries pick one world: throughput *or* determinism.
FlowCoro keeps both behind one `Task<T>` vocabulary:

| | Throughput path | Real-time path (`flowcoro::rt`) |
|---|---|---|
| Executor | Single coroutine scheduler + thread pool for blocking/CPU work | `RtExecutor`: every `resume`/`destroy` on one pinned thread |
| Queues | Lock-free queues, hazard-pointer reclamation | Cross-thread events only `post_ready(handle)` back — never inline `resume` |
| Timing | `sleep_for`, timeouts, `when_any` / `when_all` | Periodic ticks, `rt::sleep_until` aligned to absolute deadlines, measured jitter |
| Built for | Batch jobs, producer–consumer pipelines, tool fan-out | Robotics / autonomous-driving control loops, embedded periodic tasks |

The core is used inside [KunAutoDrive](https://github.com/caixuf/kunautodrive)
(a C++ autonomous-driving simulation stack), which pins a FlowCoro revision in
its build. The periphery (HTTP, RPC, database helpers) is demo-grade — see
[Scope and honest limits](#scope-and-honest-limits).

## Quick Start

Requirements: a C++20 compiler (CI builds with GCC 13; Windows is built with
MinGW-w64 GCC), CMake 3.16+. Linux and Windows are CI-verified; macOS is not
currently in CI.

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

The two `-D...=OFF` flags keep the first build to the core library, tests, and
examples: benchmarks and the optional database helpers pull in extra
dependencies (Google Benchmark / MySQL / hiredis / jsoncpp) that you do not
need to evaluate the library.

Expected: all tests pass (26/26 on the author's machine, 2026-12-22), then
`hello_world` contrasts coroutine waits against a blocking thread pool, and
the rt demo prints its measured tick jitter, e.g. at 50 Hz:

```text
ticks=100  camera=60  lidar=20  finished=yes
    interval  n=99  p50=19.998ms  p99=20.232ms  max=21.545ms  mean=20.000ms
```

(One run on an i5-12600KF under WSL2, no CPU pinning — a wall-clock jitter
sample, not a hard-real-time certificate.)

### Use it in your project

Vendor it with `add_subdirectory` and link `flowcoro_net` (this exact shape is
build-verified):

```cmake
set(FLOWCORO_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(FLOWCORO_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(FLOWCORO_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(FLOWCORO_ENABLE_DATABASE OFF CACHE BOOL "" FORCE)
add_subdirectory(flowcoro)
add_executable(app main.cpp)
target_link_libraries(app PRIVATE flowcoro_net)
```

### First program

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

Output (after a one-line pool banner):

```text
Results: 20, 40, 60
Consumed: 0
Consumed: 1
Consumed: 2
Consumed: 3
Consumed: 4
```

## What's inside

**Core scheduling**
- `Task<T>` with eager start (`suspend_never`): a task runs synchronously until
  its first suspension point, then the scheduler owns it.
- `when_any` / `when_all`, timeouts, cancellation tokens, structured
  concurrency (`TaskGroup::spawn` + `join`, `CoroutineScope` register/join).
  Losers of `when_any` / `with_timeout` are cooperatively cancelled: cancel is
  requested, exit is awaited, and only after a 100 ms grace period is a
  non-cooperating loser detached — counted by
  `flowcoro::when_any_detached_loser_count()`, never silently leaked.
- Lock-free queues/stack with hazard-pointer reclamation; TSan and ASan+UBSan
  jobs run in CI on every push.
- `Channel<T>` for producer–consumer pipelines, plus `BoundedChannel<T>`
  (Vyukov MPMC ring: no allocation, immediate fail when full/empty).
- Memory pool, CPU-affinity helpers (physical-core enumeration that dedups SMT
  siblings), optional PGO build.

**Deterministic real-time (`flowcoro::rt`)**
- Single-thread-affine `RtExecutor`: periodic `run()` ticks, `rt::sleep_until`
  deadline alignment, optional CPU pinning of the executor thread (Linux),
  two-phase cooperative shutdown.
- Jitter is measured, not asserted: `tests/test_rt_latency.cpp` and the
  [rt control-loop demo](examples/autonomous_driving/rt_control_loop_demo.cpp)
  print p50/p99/max tick intervals.

```cpp
#include <flowcoro/rt_executor.h>

flowcoro::rt::RtExecutor ex{{ .pin_cpu = 2 }};
ex.spawn(periodic_control_task(), "control");
ex.run_blocking();   // periodic ticks until all tasks finish
```

**CUDA awaiters**
- `co_await flowcoro::cuda::await_stream(stream)` suspends the CPU coroutine
  and resumes it from the CUDA host callback (`cuLaunchHostFunc`) — no thread
  blocked polling the GPU. RAII stream/event handles, pinned host buffers
  (with a reusable pool), `await_event(event[, stream])`, and explicit error
  propagation: construction/launch failures throw with the `CUresult` code
  instead of silently degrading to empty handles.
- Inside an `RtTask`, `co_await flowcoro::rt_cuda::await_stream(stream)` /
  `await_event(event, stream)` wire GPU completion back into the
  `RtExecutor` via `post_ready`, so the frame resumes on the executor thread
  at the next tick — see
  [the rt+CUDA pipeline demo](examples/autonomous_driving/rt_cuda_pipeline_demo.cpp)
  (`--mock` runs the wiring with an injected completion source, no GPU).
- Requires CUDA headers on the include path to do GPU work. Without them the
  header still compiles, but every stub call fails explicitly
  (`NOT_INITIALIZED`): `cuda_available()` is false and constructing a
  `CudaStream` throws — no silent fake success. A host-queue stub exists only
  as an opt-in test injection (`FLOWCORO_CUDA_HOST_STUB=1`, used by
  `test_cuda_coro` to exercise suspend/resume logic without a GPU).
  Background: [docs/LEARN_CUDA.md](docs/LEARN_CUDA.md).

**Python bindings (optional)**
- `-DFLOWCORO_BUILD_PYTHON=ON` builds `flowcoro_py`: `CoroutineThreadPool`
  with core pinning, order-preserving `when_all`, `wait_any`, bounded
  lock-free `Channel`, and an agent tool-fan-out scheduler with cooperative
  cancellation. Read [docs/PYTHON_BINDING.md](docs/PYTHON_BINDING.md) first:
  only GIL-releasing work (subprocess / IO) parallelizes; on micro-tasks it is
  a wash against `concurrent.futures.ThreadPoolExecutor`, and the docs say so.

**Demo-grade periphery**
- HTTP server/client, RPC, database helpers, and app-facing scaffolds exist
  as runnable demos ([examples/](examples/),
  [docs/APP_FACING.md](docs/APP_FACING.md),
  [docs/AGENT_SCHED.md](docs/AGENT_SCHED.md)). Treat them as starting points,
  not production frameworks.

## Performance

Full methodology and raw data: [docs/PERFORMANCE_DATA.md](docs/PERFORMANCE_DATA.md).
The table below is one Release run of `professional_flowcoro_benchmark` on
2026-09-15 (Intel Core i7-14650HX 6C/12T, Ubuntu 24.04.4 LTS WSL2, g++ 13.3.0,
FlowCoro 4.0.0, `thread_count=12`). Micro-benchmarks, not a production-scale
claim; some rows in the full report (HTTP, Echo) are CPU-side simulations,
not real sockets, and cross-language comparisons there use different
methodology — read the data file before quoting a number.

| Benchmark | Mean | Throughput |
|-----------|------|------------|
| Simple Computation | 14 ns | 69.0M ops/s |
| Coroutine Create & Execute | 132 ns | 7.60M ops/s |
| WhenAny (2 tasks) | 630 ns | 1.59M ops/s |
| LockFree Queue (enq+deq) | 132 ns | 7.56M ops/s |
| Memory Allocation (1KB) | 24 ns | 41.3M ops/s |

Reproduce:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DFLOWCORO_BUILD_BENCHMARKS=ON
cmake --build build --target professional_flowcoro_benchmark --parallel
./build/benchmarks/professional_flowcoro_benchmark
```

## Scope and honest limits

- **Not** an io_uring / TLS / full-HTTP framework, and not a
  `std::execution` (sender/receiver) implementation. If you need those, use
  Asio, libcoro, or stdexec — FlowCoro's bet is the throughput + deterministic
  real-time combination in one small library.
- Structured concurrency is real but cooperative: `TaskGroup::spawn` +
  `join()` (and `CoroutineScope::join()`) wait for every tracked child, a
  child exception cancels siblings and `join` rethrows it once — but a child
  that never reaches a cancellation point cannot be force-killed; join waits
  for it. Cancellation surfaces as `TaskCancelledException` at the next
  await point (breaking change, see CHANGELOG).
- Pool lifecycle is explicit: after `shutdown()` the coroutine pool does
  **not** silently resurrect on the next schedule; call
  `restart_coroutine_pool()` (breaking change, see CHANGELOG).
- The checked memory pool validates every free against a sharded live-block
  registry (double-free / foreign / cross-pool / corrupted-header detection
  without reading freed memory). That safety is not free: `deallocate()`
  pays one shard spinlock + hash probe, and allocation registers the block.
  The old fabricated `GlobalMemoryManager` stats were renamed to measured
  fields (`pool_os_bytes_held`, `shared_cache_idle_ratio`; breaking change).
- Idle memory surface is supported opt-in: `buffer.h`, `memory.h`
  (`GlobalMemoryManager`), `object_pool.h`, `safe_handle.h` and
  `task_allocator.h` have no in-repo consumer outside tests. They are
  tested and supported, but `core.h` no longer drags them in — include
  them explicitly (the full umbrella `flowcoro.hpp` still does).
- The rt long-run jitter gate is honest now (executed-ratio + miss-density,
  untruncated `stall_lateness`, reservoir percentiles), but a long-run
  true-green run on an unthrottled machine is still owed; numbers from
  throttled CI/VM runs are not claimed as long-run evidence.
- The rt executor gives you determinism of *scheduling* (one thread, aligned
  ticks, measured jitter), not hard-real-time guarantees from the OS.
- CUDA awaiters need real CUDA headers to do GPU work (see above). The
  rt + CUDA wiring (`flowcoro::rt_cuda`) is in place and tested with an
  injected completion source, but it has **not yet been verified on a real
  GPU** — driver callback threading and pinned-DMA behavior on hardware are
  still unproven, and no GPU jitter numbers are claimed.
- Environment debts, stated plainly: real-GPU verification (above), a
  clean long-run rt jitter green on an unthrottled machine, and the
  downstream KunAutoDrive pin-bump regression are still owed — none of
  them is claimed done. `RtExecutor::post_ready` still returns `void`
  (a full ready queue cannot report back to the poster); that residual
  is registered, not silently fixed.

## Documentation

- [Quick Start Guide](docs/QUICK_START.md) · [API Reference](docs/API_REFERENCE.md)
- [Architecture](docs/ARCHITECTURE.md) · [Performance Data](docs/PERFORMANCE_DATA.md)
- [Python Bindings](docs/PYTHON_BINDING.md) · [CUDA awaiters](docs/LEARN_CUDA.md)
- [App-facing map](docs/APP_FACING.md) · [Agent scheduler](docs/AGENT_SCHED.md)
- [PGO Guide](docs/PGO_GUIDE.md) · [Introduction （中文）](docs/INTRODUCTION.md)

## Contributing

Issues and pull requests are welcome — see [CONTRIBUTING.md](CONTRIBUTING.md)
for the build/test commands CI runs. Changes to scheduling, channels, or the
rt executor should come with a test; performance claims need the machine,
compiler, and date attached.

## License

MIT — see [LICENSE](LICENSE).
