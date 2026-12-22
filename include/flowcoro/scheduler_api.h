#pragma once
#include <cstddef>
#include <functional>
#include <coroutine>
#include "performance_monitor.h"

namespace flowcoro {

// 调度器 API。返回 false = 未被调度（空句柄/帧已完成或已销毁/
// 池已 shutdown），调用方须显式处理，不得静默丢弃导致等待者挂死。
bool schedule_coroutine_enhanced(std::coroutine_handle<> handle);
bool schedule_task_enhanced(std::function<void()> task);
void drive_coroutine_pool();
// 合作式 pump：当前线程是 scheduler worker 且须阻塞等待某个
// 协程 settle 时调用，执行本队列至多 max_entries 个条目并返回
// 实际执行数（非 worker 线程 / pool 已停返回 0）。单 scheduler
// 下不 pump 即自饿死：等待对象的 resume 就排在自己队列里。
size_t pump_coroutine_pool(size_t max_entries = 64);
void print_pool_stats();
size_t coroutine_pool_num_schedulers();

// 有序 teardown（幂等、线程安全）：
//   1. pool 停收新调度（之后 schedule 恒显式失败，绝不复活新池），
//      join scheduler/thread-pool worker，队列帧移交 manager 认领；
//   2. manager 停 timer，认领全部已注册帧（等待者收到取消通知），
//      drain 销毁队列。
// 进程退出时 atexit 自动调用。shutdown_coroutine_pool 为兼容名，
// 语义同 shutdown_flowcoro（全量有序 teardown）。
// 从 pool/manager worker 线程内调用时转为异步 teardown 后返回
// （避免自 join 死锁），完成状态以 schedule 持续失败为准。
void shutdown_flowcoro();
void shutdown_coroutine_pool();

// shutdown 后显式重启 manager + pool。已在运行返回 true。
bool restart_coroutine_pool();

// 性能监控接口
void print_flowcoro_stats();
SystemStats get_flowcoro_stats();

namespace debug {
    void print_system_status();
    void check_memory_usage();
    bool validate_coroutine_state();
    void run_performance_benchmark(size_t task_count = 1000);
}

} // namespace flowcoro
