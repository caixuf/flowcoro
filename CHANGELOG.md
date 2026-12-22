# Changelog

All notable changes to FlowCoro are documented here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and versions follow
[Semantic Versioning](https://semver.org/). The version in `CMakeLists.txt`
(`project(FlowCoro VERSION ...)`) is the source of truth; tags match it.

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
