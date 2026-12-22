/**
 * @file flowcoro.hpp
 * @brief FlowCoro - 现代C++20协程库主头文件
 * @author FlowCoro Team
 * @version 4.0.0
 * @date 2026-06-14
 *
 * FlowCoro是一个基于C++20协程的现代异步编程库，提供：
 * - 高性能无锁协程调度
 * - 完善的Task生命周期管理（原子状态 + 互斥锁保护）
 * - JavaScript Promise风格API
 * - 异步网络IO（epoll/kqueue事件驱动）
 * - HTTP客户端与服务端支持
 * - 高性能异步日志系统
 * - 内存池与对象池
 * - 线程安全Channel通信
 * - 默认单协程调度器（ThreadPool 负责 CPU/阻塞工作）
 * - 数据库连接池（MySQL/Redis）
 */

#pragma once

// 版本信息
#define FLOWCORO_VERSION_MAJOR 4
#define FLOWCORO_VERSION_MINOR 0
#define FLOWCORO_VERSION_PATCH 0
#define FLOWCORO_VERSION "4.0.0"
#define FLOWCORO_VERSION_STRING "4.0.0"

// 核心组件
#include "flowcoro/core.h"
#include "flowcoro/lockfree.h"
#include "flowcoro/thread_pool.h"
#include "flowcoro/logger.h"
#include "flowcoro/buffer.h"
#include "flowcoro/object_pool.h"
#include "flowcoro/safe_handle.h"
#include "flowcoro/memory.h"
#include "flowcoro/network.h"
#include "flowcoro/net.h"
#include "flowcoro/http_client.h"
#include "flowcoro/http_server.h"
#include "flowcoro/app.hpp"
#include "flowcoro/simple_db.h"
#include "flowcoro/rpc.h"
#include "flowcoro/channel.h"
#include "flowcoro/dds.h"
#include "flowcoro/yield.h"
#include "flowcoro/task_allocator.h"
#include "flowcoro/coroutine_task.h"

// 并发原语：取消/超时/可组合 awaitable
#include "flowcoro/hazard_pointer.h"
#include "flowcoro/cancellation.h"
#include "flowcoro/timeout.h"
#include "flowcoro/when_any.h"

// 无锁容器与 CPU 亲和性
#include "flowcoro/bounded_channel.h"
#include "flowcoro/cpu_affinity.h"

// 确定性实时执行模型：单线程亲和、协作式停止、两段式拆除
#include "flowcoro/rt_executor.h"

/**
 * @namespace flowcoro
 * @brief FlowCoro库的主命名空间
 */
namespace flowcoro {

/**
 * @brief 获取FlowCoro版本信息
 * @return 版本字符串
 */
inline const char* version() {
    return FLOWCORO_VERSION;
}

/**
 * @brief 初始化FlowCoro库
 * @param thread_count 线程池大小，默认为硬件并发数
 * @param log_level 日志级别，默认为INFO
 * @param log_file 日志文件路径，空字符串表示输出到控制台
 * @return 是否成功初始化
 */
bool initialize(
    size_t thread_count = 0,
    LogLevel log_level = LogLevel::LOG_INFO,
    const std::string& log_file = ""
);

/**
 * @brief 关闭FlowCoro库并清理资源
 */
void shutdown();

/**
 * @brief 获取运行时统计信息
 */
struct RuntimeStats {
    size_t active_coroutines;
    size_t thread_pool_size;
    size_t total_tasks_processed;
    double cpu_utilization;
    struct {
        size_t total_logs;
        size_t dropped_logs;
        double throughput_per_sec;
    } logging;
    struct {
        size_t allocated_objects;
        size_t pool_hit_rate;
        size_t memory_usage_bytes;
    } memory;
    struct {
        size_t total_tasks;
        size_t cancelled_tasks;
        size_t destroyed_tasks;
        double avg_lifetime_ms;
    } task_lifecycle;
};

/**
 * @brief 获取运行时统计信息
 * @return RuntimeStats结构体
 */
RuntimeStats get_runtime_stats();

} // namespace flowcoro
