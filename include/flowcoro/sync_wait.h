#pragma once
#include "task.h"

namespace flowcoro {

// 同步等待协程完成。Task::get() 失败时恒抛（TaskTimeoutException /
// TaskCancelledException / 协程内异常原样重抛），不返回默认值。
template<typename T>
T sync_wait(Task<T>&& task) {
    return task.get();
}

inline void sync_wait(Task<void>&& task) {
    task.get();
}

// 重载版本 - 接受lambda并返回Task
template<typename Func>
auto sync_wait(Func&& func) {
    auto task = func();
    return sync_wait(std::move(task));
}

} // namespace flowcoro
