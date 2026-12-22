#pragma once
#include <cstddef>
#include <functional>
#include <coroutine>
#include "performance_monitor.h"

namespace flowcoro {

// 调度器API接口 - 对外暴露的核心接口
// 返回 false = 未被调度（空句柄/已完成/池已停止），调用方须显式处理，
// 不再静默丢弃。忽略返回值的旧调用方源兼容。
bool schedule_coroutine_enhanced(std::coroutine_handle<> handle);
bool schedule_task_enhanced(std::function<void()> task);
void drive_coroutine_pool();
void print_pool_stats();
void shutdown_coroutine_pool();
size_t coroutine_pool_num_schedulers();

// 性能监控接口
void print_flowcoro_stats();
SystemStats get_flowcoro_stats();

// 调试和诊断工具
namespace debug {
    // 打印系统状态
    void print_system_status();
    
    // 检查内存使用情况
    void check_memory_usage();
    
    // 验证协程状态一致性
    bool validate_coroutine_state();
    
    // 性能基准测试
    void run_performance_benchmark(size_t task_count = 1000);
}

} // namespace flowcoro
