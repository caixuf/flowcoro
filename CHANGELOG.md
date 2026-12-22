# Changelog

All notable changes to FlowCoro are documented here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and versions follow
[Semantic Versioning](https://semver.org/). The version in `CMakeLists.txt`
(`project(FlowCoro VERSION ...)`) is the source of truth; tags match it.

## [Unreleased]

Module-by-module hardening wave (core scheduling, structured concurrency,
channels, memory, rt, CUDA, rt×CUDA wiring), each module checked against
real downstream usage before changing it.

### Fixed

- Core: `when_any` loser frames no longer detach-leak and winner publication
  is ordered; `Task` move-assign reclaims completed frames; lockfree stack
  double-destroy removed; `ThreadPool` shutdown joins instead of detaching
  (UAF); `schedule_*` report failure instead of silently dropping work.
- Structured concurrency: `TaskGroup::cancel_all` actually cancels child
  tokens (was a no-op flag); cancellation callback unregister-vs-fire UAF
  window closed; scope destroys frames outside its lock and no longer
  silently drops handles registered after cancel.
- Channels: `BoundedChannel` capacity-1 corruption fixed (minimum actual
  capacity 2), rejections counted, residual elements destroyed; coroutine
  `Channel` close/backpressure semantics made explicit with FIFO waiter
  fairness (no more silent message loss or hung senders).
- Memory: pool hot path moved to a per-thread cache, removing the Treiber
  freelist ABA/double-free window; double-free/foreign-pointer detection;
  hazard-pointer thread slots recycled instead of silently shared past 128
  lifetime threads; allocation failures counted, not silent.
- CUDA: construction/launch/query errors propagate with `CUresult` codes
  instead of silently degrading to null handles; suspend/resume handshake
  race fixed; promised `await_event` implemented; without CUDA headers every
  stub call now fails explicitly (`NOT_INITIALIZED`) — the functional host
  queue stub is opt-in only (`FLOWCORO_CUDA_HOST_STUB=1`, test injection).

### Added

- `flowcoro::rt_cuda`: `await_stream` / `await_event` for `RtTask`, wiring
  GPU completion back into `RtExecutor` via `post_ready` (frame resumes on
  the executor thread), with an injectable completion source for GPU-less
  testing and a fixed-beat pipeline demo. **Not yet verified on a real GPU.**
- rt: `PeriodicSchedule` absolute-grid ticks with deadline-miss policies
  (Skip / bounded CatchUp / Report) and explicit miss counters;
  `RtExecutor::timer_stats()` and `idle_wait_hint()` (sleep to next timer
  deadline instead of fixed polling); jitter p95/p999/histogram and a bounded
  long-run `JitterRecorder`.
- `PinnedHostBufferPool` (best-fit reuse, cached-bytes cap, hit/miss stats);
  channel/memory/rt statistics surfaces with counted rejections and misses.
- Regression suites: `test_core_hardening`, `test_channel`,
  `test_memory_module`, `test_rt_cuda` (all registered in ctest).

### Fixed (build)

- `benchmarks/` no longer breaks the default configure when Google Benchmark
  is installed but the `full_benchmarks` sources are absent: it skips that
  target with an explicit warning and builds the professional benchmark.

## [4.0.0] - 2026-12-22

First tagged release. The 4.0.0 version number already existed in the build
system and benchmark reports; this release gives it a tag, release notes, and
a README whose commands and numbers are build-verified.

### Included

- Core scheduling: `Task<T>` (eager start), single coroutine scheduler plus
  thread pool, `when_any` / `when_all`, timeouts, cancellation tokens,
  coroutine scope.
- Lock-free queues/stack with hazard-pointer reclamation; `Channel<T>` and
  bounded lock-free MPMC `BoundedChannel<T>` (Vyukov ring).
- Deterministic real-time path `flowcoro::rt`: single-thread-affine
  `RtExecutor`, periodic ticks, `rt::sleep_until` deadline alignment, CPU
  pinning (Linux), measured jitter tests and demo.
- CUDA stream/event awaiters (`co_await` a stream via `cuLaunchHostFunc`),
  RAII stream/event handles, pinned host buffers. Requires real CUDA headers;
  without them the header compiles against no-op stubs and does no GPU work.
- Optional Python bindings (`flowcoro_py`): core-pinned
  `CoroutineThreadPool`, order-preserving `when_all`, `wait_any`, bounded
  channel, agent tool-fan-out scheduler with cooperative cancellation.
- CPU-affinity helpers (physical-core enumeration), memory pool, optional
  PGO build, C API.
- CI on every push: GCC build+test (Ubuntu), ThreadSanitizer,
  ASan+UBSan, Python bindings, Windows MinGW-w64 build+portable tests.

### Known limits

- HTTP/RPC/database helpers are demo-grade starting points, not production
  frameworks. No io_uring, TLS, or `std::execution` sender/receiver support.
- Structured concurrency is partial: no nursery-style join guarantee.
- rt + CUDA are not yet wired into one executor; macOS is not in CI.
- A default configure with benchmarks enabled fails on machines where Google
  Benchmark is installed (its source files are not in the repo). Configure
  with `-DFLOWCORO_BUILD_BENCHMARKS=OFF` for the core library, as the README
  quick start does.

[4.0.0]: https://github.com/caixuf/flowcoro/releases/tag/v4.0.0
