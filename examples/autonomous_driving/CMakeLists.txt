add_executable(ad_pipeline_demo ad_pipeline_demo.cpp)
target_link_libraries(ad_pipeline_demo PRIVATE flowcoro_net)
target_include_directories(ad_pipeline_demo PRIVATE
    ${CMAKE_SOURCE_DIR}/include
)

# RtExecutor control-loop companion: no DDS, measures tick jitter.
add_executable(rt_control_loop_demo rt_control_loop_demo.cpp)
target_link_libraries(rt_control_loop_demo PRIVATE flowcoro_net)
target_include_directories(rt_control_loop_demo PRIVATE
    ${CMAKE_SOURCE_DIR}/include
)

# rt x CUDA fixed-beat pipeline demo.
# 真 GPU 路径需要 CUDA toolkit 头 (<cuda.h>) + driver 库 (libcuda) 两者
# 齐备: 此前 examples 未接 include/driver lib, 有 toolkit 的机器上 demo
# 真路径构建走不通 (找不到 cuda.h 或链接 cuLaunchHostFunc 失败)。
# 探测口径与 tests/CMakeLists.txt 一致 (CUDA_HOME/CUDA_PATH 环境变量、
# /usr/local/cuda), 另支持 -DCUDA_HOME=... 缓存变量与 lib64/stubs 链接桩。
# 缺任一则显式打印并按 mock-only 构建 (demo 运行时明确标注 MOCK),
# 不静默假装真路径可用; 头在默认搜索路径却无 driver 库时无法"跳过"
# 真路径 (编译器仍会找到 cuda.h), 显式 FATAL_ERROR 说明原因。
add_executable(rt_cuda_pipeline_demo rt_cuda_pipeline_demo.cpp)
target_link_libraries(rt_cuda_pipeline_demo PRIVATE flowcoro_net)
target_include_directories(rt_cuda_pipeline_demo PRIVATE
    ${CMAKE_SOURCE_DIR}/include
)

set(_rt_cuda_home "")
foreach(_candidate "${CUDA_HOME}" "$ENV{CUDA_HOME}" "${CUDA_PATH}"
                   "$ENV{CUDA_PATH}" "/usr/local/cuda")
    if(_candidate AND EXISTS "${_candidate}/include/cuda.h")
        set(_rt_cuda_home "${_candidate}")
        break()
    endif()
endforeach()
if(_rt_cuda_home)
    set(_rt_cuda_include "${_rt_cuda_home}/include")
else()
    find_path(_rt_cuda_include cuda.h)
endif()
find_library(_rt_cuda_driver_lib NAMES cuda
    PATHS "${_rt_cuda_home}/lib64/stubs" "${_rt_cuda_home}/lib64"
          "${_rt_cuda_home}/lib/x64" "${_rt_cuda_home}/lib"
          /usr/lib/wsl/lib /usr/lib/x86_64-linux-gnu)
if(_rt_cuda_include AND _rt_cuda_driver_lib)
    message(STATUS "rt_cuda_pipeline_demo: CUDA headers at "
                   "${_rt_cuda_include}, driver lib ${_rt_cuda_driver_lib} "
                   "-- real GPU path enabled")
    target_include_directories(rt_cuda_pipeline_demo PRIVATE
        "${_rt_cuda_include}")
    target_link_libraries(rt_cuda_pipeline_demo PRIVATE
        "${_rt_cuda_driver_lib}")
elseif(_rt_cuda_include)
    message(FATAL_ERROR
        "rt_cuda_pipeline_demo: found CUDA headers at ${_rt_cuda_include} "
        "but no driver library (libcuda). The demo would compile the real "
        "GPU path and fail to link cuLaunchHostFunc. Install the CUDA "
        "driver library or point CUDA_HOME at a full toolkit.")
else()
    message(STATUS "rt_cuda_pipeline_demo: no CUDA toolkit headers found "
                   "-- building mock-only (real GPU path skipped; demo "
                   "prints MOCK at runtime)")
endif()
