#pragma once
// 取消异常单一真相源（集成对账）：核心路径抛 TaskCancelledException，
// 结构化并发的 CancellationTokenException 继承它，TaskGroup::child_done
// 只需认基类即可区分「本组取消」与子任务真失败。此前两类型互不相认，
// 组取消引起的 sleep 取消被误记为首个子任务异常，join 重抛穿透。
#include <stdexcept>

namespace flowcoro {

// Task 被取消 / 帧被销毁且未产出结果时抛出。与超时、无结果可区分。
class TaskCancelledException : public std::runtime_error {
public:
    TaskCancelledException() : std::runtime_error("task was cancelled") {}
    explicit TaskCancelledException(const char* msg)
        : std::runtime_error(msg) {}
};

}  // namespace flowcoro
