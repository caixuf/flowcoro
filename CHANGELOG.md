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

### Breaking changes (review-fix wave)

- **Cancellation throws**: a cancelled task now exits by throwing
  `TaskCancelledException` at its next await point (attached token /
  `when_any` / `with_timeout` loser). Code that expected a cancelled task
  to run to a token check and return a sentinel value must catch it.
  Loser semantics are cooperative by design: request cancel, wait for
  exit, detach only after a 100 ms grace period, counted via
  `flowcoro::when_any_detached_loser_count()`.
- **Pool shutdown is terminal**: after `shutdown()` the coroutine pool no
  longer silently resurrects on the next schedule; call
  `restart_coroutine_pool()` explicitly. Scheduling into a shut-down pool
  reports failure instead of dropping work silently.
- **`GlobalMemoryManager` stats renamed**: fabricated
  `total_allocated_bytes` / `fragmentation_ratio` are gone, replaced by
  measured `pool_os_bytes_held` / `shared_cache_idle_ratio`.
- Channel: `Channel<T>` copy shares state (documented), last-handle
  destructor closes; moved-from is a defined closed empty channel.
  `BoundedChannel` destructor closes and is explicitly
  non-copyable/non-movable. `safe_coroutine_handle::invalidate()` is
  deprecated and destroys the frame.
- CUDA error table: no-headers / stub failures report
  `FLOWCORO_CUDA_STUB_ERROR == CUDA_ERROR_NOT_INITIALIZED (3)` in all
  three header branches (real driver / host stub / explicit-failure
  stub), exported as `flowcoro::cuda::kStubError`; `rt_cuda`'s
  `kNoCudaHeaders` uses it (was a self-invented -1 in earlier wiring).

### Fixed (review-fix wave, per module)

- Core scheduling: unified frame-ownership destroy claim with
  pin/executing happens-before reclamation (exit-crash class closed),
  multi-waiter continuation CAS, schedule/stop serialization, ordered
  atexit teardown; ASan core set runs with leak detection on.
- Structured concurrency: callback-node recycling (bounded retention),
  destroy-in-callback UAF closed, `TaskGroup::spawn`/`join`/`join_async`
  and `CoroutineScope` register/join made real; child exception cancels
  siblings, `join` rethrows once.
- Channels: waiter phase state machine with suspension ack (no
  resume-before-suspend), schedule-failure inline fallback counted in
  stats, RAII detach on cancel/frame destroy with chain-wake.
- Memory: registry-validated checked allocator (double-free / foreign /
  cross-pool / corrupted-header detection without reading freed memory;
  `deallocate()` pays a shard spinlock + hash probe), OOM-safe pool
  expansion, honest measured stats. Idle headers (`buffer.h`,
  `memory.h`, `object_pool.h`, `safe_handle.h`, `task_allocator.h`)
  marked EXPERIMENTAL at the time (promoted to supported opt-in in
  the second wave below).
- rt: untruncated `TickInfo::stall_lateness`, reservoir-sampling
  `JitterRecorder` (no prefix bias), long-run gate on executed ratio +
  miss density. A long-run true-green on an unthrottled machine is
  still owed.
- CUDA / rt×CUDA: completion CAS arbitration, schedule-failure fallback
  counted, legacy-stream and moved-from contracts explicit, host-stub
  `cuStreamWaitEvent` is a real wait point, pinned-pool deferred
  recycle, keepalive + context binding on the executor thread,
  executable `rt_cuda::shutdown()`. **Still not verified on a real GPU.**

### Fixed (second review-fix wave)

- Core: `when_any` caller-frame node protocol with parent-cancel
  propagation; `AsyncPromise` / `LazyTask` on the unified multi-waiter
  protocol (no fabricated completion); Bus `on_message` copy exceptions
  contained and counted, rethrown at `await_resume`; pool
  restart/shutdown serialized.
- Structured concurrency: `join_async` claims children one by one
  (no double-claim), `joined_flag` reset so re-join is sound,
  `register_task` contract + OOM rollback.
- Channels: a dropped (FrameGone) waiter is never resumed back to life
  (was 200/200 resurrections, now 0), counted in
  `stats().wake_frame_gone`; `close()` generation sweep; semantics
  table in `docs/CHANNEL_SEMANTICS.md`.
- Memory: registry records exact usable size for every block (large
  included) — shrunk/grown header size is detected corruption and
  accounting never trusts the user-writable header; singletons are
  intentionally leaked (no destroyed-static resurrection); pool leak
  ledger `stats().live_blocks`; CI TSan gate no longer hollow
  (`exitcode=0` removed, races exit 66).
- rt: CatchUp miss dedup by episode; `run_blocking` idle wait wakes
  immediately on `request_stop`/`post_ready` (was up to the full idle
  cap, measured 2897 ms); latency gate is median + aggregate-rate
  floor; `periodic_tick` documented as the grid API.
- CUDA / rt×CUDA: `Lease` object overloads keep the stream alive until
  the deferred return completes; host-stub event generations;
  `noexcept` boundaries contain exceptions as explicit failure;
  rt×CUDA `inflight` decrements only after `post_ready` lands, so
  `inflight == 0` is a sound precondition for destroying the executor;
  per-executor inflight accounting. **Still not verified on a real
  GPU** (environment debt, with the clean rt long-run and the
  KunAutoDrive pin-bump regression).
- Net: `TcpServer::stop` quiesces accept/connection tasks before
  releasing state (heap-UAF on stop closed; HTTP server was
  segfaulting ~5/60 runs after responses completed). Integration
  also closed the self-starvation twin: `stop()` called from a
  scheduler worker now cooperatively pumps its own queue while
  waiting (`pump_coroutine_pool()`), instead of sleep-polling for
  a resume queued behind itself (ASan UAF 10/10 before).

### Breaking changes (second review-fix wave)

- **`run_until_complete` ABI**: moved into `task.h` as an inline
  true-wait; the old out-of-line symbol is gone. Source-compatible,
  but anything linking against the old symbol must rebuild.
- **`LazyTask::resume()` returns `bool`** (was `void`): false means the
  frame was not started by this call (already started / settled).
- **`AsyncPromise` manual awaiter surface removed**: hand-driving its
  awaiter internals is no longer supported; `co_await` it.
- **rt spawn contracts tightened**: spawning an empty/moved-from task
  throws `std::invalid_argument` (was a segfault); spawn after
  stop/shutdown throws `std::logic_error` and is counted in
  `rejected_spawns()`; a second task on one `PeriodicSchedule` throws
  instead of stealing ticks.
- **CUDA handle conversions are `explicit`**: `CudaStream` /
  `CudaEvent` / `DeviceBuffer` no longer implicitly decay to raw /
  legacy / null handles (moved-from objects included).
- **Scheduling an unregistered frame fails explicitly**:
  `schedule_resume_ex` returns `ScheduleResult::Unregistered` without
  dereferencing the handle; waiter wake paths inline-resume, direct
  callers must handle the result.
- **Idle memory headers leave the `core.h` umbrella**: `buffer.h`,
  `memory.h`, `object_pool.h`, `safe_handle.h`, `task_allocator.h`
  are supported opt-in headers — include them explicitly (or use the
  full umbrella `flowcoro.hpp`). They are no longer marked
  experimental / slated for deprecation.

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
