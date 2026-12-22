# Contributing to FlowCoro

Thanks for looking. This file gives you the exact commands CI runs, so a
green local run means a green pull request.

## Build and test (core library)

Requirements: C++20 compiler (CI uses GCC 13), CMake 3.16+.

```bash
git clone https://github.com/caixuf/flowcoro.git
cd flowcoro
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
      -DFLOWCORO_BUILD_BENCHMARKS=OFF -DFLOWCORO_ENABLE_DATABASE=OFF
cmake --build build --parallel
ctest --test-dir build --output-on-failure --label-exclude network_external
```

The two `-D...=OFF` flags skip optional parts that need extra dependencies
(Google Benchmark; MySQL/hiredis/jsoncpp for the database helpers). Turn them
on only when you are working on those parts.

## What CI checks

Every push and pull request runs (`.github/workflows/ci.yml`):

- **GCC build + test** (Ubuntu, database helpers on)
- **ThreadSanitizer** over the concurrency tests, then the rest of the suite
- **ASan + UBSan** over the full suite
- **Python bindings** (`-DFLOWCORO_BUILD_PYTHON=ON`, pybind11 + pytest)
- **Windows** MinGW-w64 build + portable test subset

If your change touches scheduling, channels, cancellation, or the rt
executor, expect the sanitizer jobs to be the ones that judge it.

## Ground rules

- **Tests travel with the change.** New behavior needs a test in `tests/`;
  bug fixes need a regression test that fails before the fix.
- **Performance claims carry their context.** Any number in a PR, README, or
  docs states machine, compiler, build type, and date. No context, no number.
- **Docs match code.** If you change an API, update `docs/API_REFERENCE.md`
  and the README example in the same PR. Examples in the README must compile
  and run as written.
- **Honest scope.** Demo-grade periphery (HTTP/RPC/database) is labeled as
  such; do not upgrade its claims without the tests to back them.
- Keep commits focused; one logical change per PR.

## Where things live

- `include/flowcoro/` — public headers (`rt_executor.h`, `channel.h`,
  `bounded_channel.h`, `cuda.h`, `cpu_affinity.h`, ...)
- `src/` — the compiled part (`flowcoro_net`): network impl, globals,
  coroutine pool, C API
- `tests/` — ctest suite; `examples/` — runnable demos, including
  `examples/autonomous_driving/rt_control_loop_demo.cpp`
- `benchmarks/` — micro-benchmarks; methodology in `docs/PERFORMANCE_DATA.md`
- `python/` — pybind11 bindings; contract in `docs/PYTHON_BINDING.md`

## License

By contributing you agree your contributions are licensed under the MIT
License (see [LICENSE](LICENSE)).
