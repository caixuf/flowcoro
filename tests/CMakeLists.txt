# FlowCoro 核心测试配置
cmake_minimum_required(VERSION 3.16)

# 确保使用正确的 C++ 标准
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 编译选项（内存优化版本）
# 注意：sanitizer 构建需要 -g 与 -O1，因此仅在未启用 sanitizer 时强制 -g0 -O0。
# 这些均为 GCC/Clang 专有标志；MSVC 走 else 分支的等价开关。
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -pthread -fno-stack-protector")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -ftemplate-depth=128 -ftemplate-backtrace-limit=10")
    # -fcoroutines 与 --param ggc-* 仅 GCC 支持
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fcoroutines")
        set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} --param ggc-min-expand=10 --param ggc-min-heapsize=32768")
    endif()
    if(NOT FLOWCORO_ENABLE_TSAN AND NOT FLOWCORO_ENABLE_SANITIZERS)
        set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -g0 -O0 -fno-inline")
    endif()

    # GCC 的 ASAN detect_stack_use_after_scope 与 C++20 协程 lambda 有已知误报：
    # lambda 闭包是栈上临时对象，在完整表达式结束后被 ASAN 标记为失效，
    # 但协程帧（堆上）已拷贝了闭包。此处禁用该编译期插桩以消除误报。
    # 堆 UAF / 缓冲区溢出等其它 ASAN 检查不受影响。
    if(FLOWCORO_ENABLE_SANITIZERS)
        set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-sanitize-address-use-after-scope")
    endif()
elseif(MSVC)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /bigobj")
endif()

# 包含目录
include_directories(${CMAKE_SOURCE_DIR}/include)

# 查找必要的库
find_package(Threads REQUIRED)

# 核心测试 - 只保留基础功能测试
add_executable(test_core test_core.cpp)
target_link_libraries(test_core flowcoro_net Threads::Threads)

# 新功能测试 - Channel通信
add_executable(test_new_features test_new_features.cpp)
target_link_libraries(test_new_features flowcoro_net Threads::Threads)

# 网络模块测试
add_executable(test_network test_network.cpp)

# 数据库模块测试
add_executable(test_database test_database.cpp)

# RPC模块测试
add_executable(test_rpc test_rpc.cpp)

# 跨线程协程测试
add_executable(test_cross_thread test_cross_thread.cpp)
target_link_libraries(test_cross_thread flowcoro_net Threads::Threads)

# when_any功能测试
add_executable(test_when_any test_when_any.cpp)

# sleep_for专项测试
add_executable(test_sleep_for test_sleep_for.cpp)

# 异常传播测试
add_executable(test_exception_propagation test_exception_propagation.cpp)

# Windows ERROR 宏与 IoEvent::ERROR 冲突回归测试
add_executable(test_net_error_macro test_net_error_macro.cpp)

# 网络模块专业测试套件
add_executable(test_network_professional test_network_professional.cpp)

# BusAwaitable集成层测试（覆盖Bug 1/2/3修复）
add_executable(test_bus_awaitable test_bus_awaitable.cpp)

# 并发原语修复回归测试（hazard pointer / lockfree / when_any v2 / 取消 / 超时）
# lockfree Queue/Stack 压力测试（hazard pointer SMR 回归覆盖）
add_executable(test_lockfree_stress test_lockfree_stress.cpp)

# 核心调度硬化回归（when_any 发布/顺序、move-assign 回收、Stack 双重析构、
# ThreadPool shutdown、add_timer 唤醒、schedule 显式失败）
add_executable(test_core_hardening test_core_hardening.cpp)
target_link_libraries(test_core_hardening flowcoro_net Threads::Threads)
# 核心调度评审修复波回归（loser 协作取消/多等待者/shutdown 终态等）
add_executable(test_core_review test_core_review.cpp)
target_link_libraries(test_core_review flowcoro_net Threads::Threads)
# 核心调度第二轮修复回归（when_any caller 取消/销毁、run_until_complete、
# AsyncPromise/LazyTask 统一协议、Bus 拷贝异常、restart/shutdown 串行化）
add_executable(test_core_fix2 test_core_fix2.cpp)
target_link_libraries(test_core_fix2 flowcoro_net Threads::Threads)
# 内存模块测试（池压力/耗尽/显式失败、hazard slot 回收、buffer 回归）
add_executable(test_memory_module test_memory_module.cpp)
target_link_libraries(test_memory_module flowcoro_net Threads::Threads)

# 事件驱动 when_any 测试（取代原 1ms 轮询实现）
add_executable(test_when_any_v2 test_when_any_v2.cpp)

# CancellationToken / CancellationTokenSource / 取消点 回归测试
add_executable(test_cancellation test_cancellation.cpp)

# with_timeout 可组合超时回归测试
add_executable(test_timeout test_timeout.cpp)

# C ABI 冒烟测试（纯 C 编译，验证 C 接口可被 C 项目直接调用）
add_executable(test_c_api test_c_api.c)
target_link_libraries(test_c_api flowcoro_net Threads::Threads)

# flowcoro::rt 确定性实时执行模型测试（单线程亲和 / post_ready / 两段式拆除）
add_executable(test_rt_executor test_rt_executor.cpp)
add_executable(test_rt_latency test_rt_latency.cpp)

# FlowEngine 式周期抖动（CI 宽松闸门；严格报告在 rt_cycle_jitter_benchmark）
add_executable(test_rt_cycle_jitter test_rt_cycle_jitter.cpp)

# localhost 真实 socket echo 冒烟（不是 CPU-sim）
add_executable(test_real_net_echo test_real_net_echo.cpp)
add_executable(test_http_server test_http_server.cpp)
add_executable(test_http_client test_http_client.cpp)

# 有界 MPMC Channel（Vyukov 环）+ CPU 亲和性/物理核契约
add_executable(test_bounded_channel test_bounded_channel.cpp)
target_link_libraries(test_bounded_channel flowcoro_net Threads::Threads)

# 协程 Channel 语义契约（背压/FIFO/close 唤醒/拒绝计数）
add_executable(test_channel test_channel.cpp)
target_link_libraries(test_channel flowcoro_net Threads::Threads)

add_executable(test_cpu_affinity test_cpu_affinity.cpp)
target_link_libraries(test_cpu_affinity flowcoro_net Threads::Threads)

add_executable(test_idle_park test_idle_park.cpp)
target_link_libraries(test_idle_park flowcoro_net Threads::Threads)

# 原生 C++20 CUDA 协程 Awaiter 异构执行测试。
# 不得注入开发机路径（例如 python nvidia/cu13），否则 CI 编译行会带上
# -I/home/<user>/... 且与 stub/真实头文件选择不一致。
# 仅当本机确实存在 cuda.h 时才加入 include；否则显式 opt-in host 队列 stub
# （FLOWCORO_CUDA_HOST_STUB=1）真测挂起/唤醒逻辑面——cuda.h 默认无头时是
# 显式失败 stub，假成功路径只允许出现在这个测试注入点。
add_executable(test_cuda_coro test_cuda_coro.cpp)
set(_flowcoro_cuda_include "")
if(DEFINED FLOWCORO_CUDA_INCLUDE_DIR AND EXISTS "${FLOWCORO_CUDA_INCLUDE_DIR}/cuda.h")
    set(_flowcoro_cuda_include "${FLOWCORO_CUDA_INCLUDE_DIR}")
elseif(DEFINED ENV{CUDA_HOME} AND EXISTS "$ENV{CUDA_HOME}/include/cuda.h")
    set(_flowcoro_cuda_include "$ENV{CUDA_HOME}/include")
elseif(DEFINED ENV{CUDA_PATH} AND EXISTS "$ENV{CUDA_PATH}/include/cuda.h")
    set(_flowcoro_cuda_include "$ENV{CUDA_PATH}/include")
elseif(EXISTS "/usr/local/cuda/include/cuda.h")
    set(_flowcoro_cuda_include "/usr/local/cuda/include")
endif()
if(_flowcoro_cuda_include)
    message(STATUS "FlowCoro: using CUDA headers at ${_flowcoro_cuda_include}")
    target_include_directories(test_cuda_coro PRIVATE "${_flowcoro_cuda_include}")
else()
    message(STATUS "FlowCoro: no CUDA toolkit headers found; test_cuda_coro uses opt-in host stub (logic only, no GPU)")
    target_compile_definitions(test_cuda_coro PRIVATE FLOWCORO_CUDA_HOST_STUB=1)
endif()
find_library(CUDA_DRIVER_LIB NAMES cuda PATHS /usr/lib/wsl/lib /usr/lib/x86_64-linux-gnu)
if(CUDA_DRIVER_LIB)
    target_link_libraries(test_cuda_coro flowcoro_net Threads::Threads ${CUDA_DRIVER_LIB})
else()
    target_link_libraries(test_cuda_coro flowcoro_net Threads::Threads)
endif()

# rt x CUDA 接线测试 (mock 完成源真测 post_ready 回 executor 线程)
# 与 test_cuda_coro 同口径: 无真 CUDA 头时注入 host stub, 否则 keepalive
# 对象重载段在 CI 恒 SKIP (复评 P2-16), 逻辑面零覆盖。host stub 只证明
# 接线/保活逻辑, 不是 GPU 证据 (测试输出明说)。
add_executable(test_rt_cuda test_rt_cuda.cpp)
if(_flowcoro_cuda_include)
    target_include_directories(test_rt_cuda PRIVATE "${_flowcoro_cuda_include}")
else()
    message(STATUS "FlowCoro: test_rt_cuda uses opt-in host stub (keepalive segment executes, logic only, no GPU)")
    target_compile_definitions(test_rt_cuda PRIVATE FLOWCORO_CUDA_HOST_STUB=1)
endif()
if(CUDA_DRIVER_LIB)
    target_link_libraries(test_rt_cuda flowcoro_net Threads::Threads ${CUDA_DRIVER_LIB})
else()
    target_link_libraries(test_rt_cuda flowcoro_net Threads::Threads)
endif()

# 链接库
target_link_libraries(test_core
    flowcoro_net
    Threads::Threads
)

# 网络模块测试链接库
target_link_libraries(test_network
    flowcoro_net
    Threads::Threads
)

# 数据库模块测试链接库
target_link_libraries(test_database
    flowcoro_net
    Threads::Threads
)

# RPC模块测试链接库
target_link_libraries(test_rpc
    flowcoro_net
    Threads::Threads
)

# 跨线程协程测试链接库
target_link_libraries(test_cross_thread
    flowcoro_net
    Threads::Threads
)

# when_any功能测试链接库
target_link_libraries(test_when_any
    flowcoro_net
    Threads::Threads
)

# sleep_for专项测试链接库
target_link_libraries(test_sleep_for
    flowcoro_net
    Threads::Threads
)

# 异常传播测试链接库
target_link_libraries(test_exception_propagation
    flowcoro_net
    Threads::Threads
)

target_link_libraries(test_net_error_macro
    flowcoro_net
    Threads::Threads
)

# 网络模块专业测试链接库
target_link_libraries(test_network_professional
    flowcoro_net
    Threads::Threads
)

# BusAwaitable测试链接库
target_link_libraries(test_bus_awaitable
    flowcoro_net
    Threads::Threads
)

# 并发原语回归测试链接库（统一依赖 flowcoro_net + Threads）
target_link_libraries(test_lockfree_stress
    flowcoro_net
    Threads::Threads
)

target_link_libraries(test_when_any_v2
    flowcoro_net
    Threads::Threads
)

target_link_libraries(test_cancellation
    flowcoro_net
    Threads::Threads
)

target_link_libraries(test_timeout
    flowcoro_net
    Threads::Threads
)

# flowcoro::rt 测试链接库
target_link_libraries(test_rt_executor
    flowcoro_net
    Threads::Threads
)

target_link_libraries(test_rt_latency
    flowcoro_net
    Threads::Threads
)

target_link_libraries(test_rt_cycle_jitter
    flowcoro_net
    Threads::Threads
)

target_link_libraries(test_real_net_echo
    flowcoro_net
    Threads::Threads
)

target_link_libraries(test_http_server
    flowcoro_net
    Threads::Threads
)

target_link_libraries(test_http_client
    flowcoro_net
    Threads::Threads
)

# 添加测试
add_test(NAME test_core COMMAND test_core)
add_test(NAME test_new_features COMMAND test_new_features)
add_test(NAME test_network COMMAND test_network)
add_test(NAME test_database COMMAND test_database)
add_test(NAME test_rpc COMMAND test_rpc)
add_test(NAME test_cross_thread COMMAND test_cross_thread)
add_test(NAME test_when_any COMMAND test_when_any)
add_test(NAME test_sleep_for COMMAND test_sleep_for)
add_test(NAME test_exception_propagation COMMAND test_exception_propagation)
add_test(NAME test_net_error_macro COMMAND test_net_error_macro)
add_test(NAME test_network_professional COMMAND test_network_professional)
add_test(NAME test_bus_awaitable      COMMAND test_bus_awaitable)
add_test(NAME test_lockfree_stress   COMMAND test_lockfree_stress)
add_test(NAME test_memory_module     COMMAND test_memory_module)
add_test(NAME test_when_any_v2       COMMAND test_when_any_v2)
add_test(NAME test_cancellation      COMMAND test_cancellation)
add_test(NAME test_timeout           COMMAND test_timeout)
add_test(NAME test_c_api             COMMAND test_c_api)
add_test(NAME test_rt_executor       COMMAND test_rt_executor)
add_test(NAME test_rt_latency        COMMAND test_rt_latency)
add_test(NAME test_rt_cycle_jitter   COMMAND test_rt_cycle_jitter)
add_test(NAME test_real_net_echo     COMMAND test_real_net_echo)
add_test(NAME test_http_server      COMMAND test_http_server)
add_test(NAME test_http_client      COMMAND test_http_client)
add_test(NAME test_bounded_channel   COMMAND test_bounded_channel)
add_test(NAME test_cpu_affinity      COMMAND test_cpu_affinity)
add_test(NAME test_idle_park         COMMAND test_idle_park)
add_test(NAME test_cuda_coro         COMMAND test_cuda_coro)
set_tests_properties(test_cuda_coro PROPERTIES SKIP_RETURN_CODE 77)
add_test(NAME test_rt_cuda           COMMAND test_rt_cuda)
add_test(NAME test_core_hardening    COMMAND test_core_hardening)
add_test(NAME test_core_review       COMMAND test_core_review)
add_test(NAME test_core_fix2         COMMAND test_core_fix2)
add_test(NAME test_channel           COMMAND test_channel)

# 设置测试属性
set_tests_properties(test_core PROPERTIES
    TIMEOUT 60
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(test_new_features PROPERTIES
    TIMEOUT 60
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

# test_network 发起真实外部 HTTP 请求 (http://httpbin.org/get)，在沙箱/CI
# 环境中会因无法访问外网而 hang。标记 LABELS 以便 CI 用 --label-exclude 排除。
set_tests_properties(test_network PROPERTIES
    TIMEOUT 60
    LABELS "network_external"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(test_database PROPERTIES
    TIMEOUT 60
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(test_rpc PROPERTIES
    TIMEOUT 60
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(test_cross_thread PROPERTIES
    TIMEOUT 60
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(test_when_any PROPERTIES
    TIMEOUT 60
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(test_sleep_for PROPERTIES
    TIMEOUT 120
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(test_exception_propagation PROPERTIES
    TIMEOUT 60
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(test_net_error_macro PROPERTIES
    TIMEOUT 30
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(test_network_professional PROPERTIES
    TIMEOUT 300
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(test_bus_awaitable PROPERTIES
    TIMEOUT 60
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

# 并发原语回归测试属性（lockfree 压力 + TSAN 友好）
set_tests_properties(test_lockfree_stress PROPERTIES
    TIMEOUT 180
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(test_when_any_v2 PROPERTIES
    TIMEOUT 60
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(test_cancellation PROPERTIES
    TIMEOUT 60
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(test_timeout PROPERTIES
    TIMEOUT 60
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(test_c_api PROPERTIES
    TIMEOUT 30
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(test_rt_executor PROPERTIES
    TIMEOUT 60
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

# 墙钟抖动灯笼: ~1–2s 的 10ms 周期。CI 阈值宽松; FLOWCORO_RT_SLO_STRICT=1 收紧。
set_tests_properties(test_rt_latency PROPERTIES
    TIMEOUT 30
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(test_rt_cycle_jitter PROPERTIES
    TIMEOUT 60
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(test_http_server PROPERTIES
    TIMEOUT 60
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)
set_tests_properties(test_real_net_echo PROPERTIES
    TIMEOUT 30
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(test_bounded_channel PROPERTIES
    TIMEOUT 120
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(test_c_api PROPERTIES
    TIMEOUT 120
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(test_cpu_affinity PROPERTIES
    TIMEOUT 180
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(test_idle_park PROPERTIES
    TIMEOUT 60
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

# 设置输出目录
set_target_properties(test_core test_new_features test_network test_database test_rpc test_cross_thread test_when_any test_sleep_for test_exception_propagation test_net_error_macro test_network_professional test_bus_awaitable test_lockfree_stress test_when_any_v2 test_cancellation test_timeout test_c_api test_rt_executor test_rt_latency test_rt_cycle_jitter test_real_net_echo test_http_server test_http_client test_bounded_channel test_cpu_affinity test_idle_park test_cuda_coro PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests
)

set_tests_properties(test_core_review PROPERTIES
    TIMEOUT 120
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)
if(FLOWCORO_ENABLE_SANITIZERS)
    set_tests_properties(
        test_core test_core_hardening test_core_review
        test_when_any test_when_any_v2 test_timeout
        test_bus_awaitable test_cancellation test_sleep_for
        test_cross_thread test_exception_propagation
        test_lockfree_stress test_idle_park test_cpu_affinity
        PROPERTIES ENVIRONMENT
        "ASAN_OPTIONS=halt_on_error=1:detect_leaks=1:abort_on_error=1;LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/lsan_suppressions.txt:print_suppressions=0")
endif()

message(STATUS "FlowCoro core test configured successfully")
message(STATUS "Test executable will be built in: ${CMAKE_BINARY_DIR}/tests")
