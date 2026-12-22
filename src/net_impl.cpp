/**
 * @file net_impl.cpp
 * @brief FlowCoro 网络IO层实现（跨平台：Linux epoll / Windows WSAPoll）
 */

#include "flowcoro/net.h"
#include "flowcoro/logger.h"
#include <stdexcept>
#include <algorithm>
#include <cerrno>
#include <thread>

#ifndef _WIN32
#include <sys/eventfd.h>
#endif

namespace flowcoro::net {

// ============================================================================
// 平台适配辅助（socket 错误码、非阻塞标志、收发封装等）
// ============================================================================
namespace {

#ifdef _WIN32

// Winsock 全局初始化（进程级，引用计数安全，可与 http_client 的初始化共存）
struct WsaInitializer {
    WsaInitializer() {
        WSADATA data;
        WSAStartup(MAKEWORD(2, 2), &data);
    }
    ~WsaInitializer() {
        WSACleanup();
    }
};
static WsaInitializer g_wsa_initializer;

inline int last_socket_error() { return WSAGetLastError(); }
inline bool err_would_block(int e) { return e == WSAEWOULDBLOCK; }
inline bool err_in_progress(int e) { return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
inline void close_socket(socket_t s) { ::closesocket(s); }
inline void shutdown_socket(socket_t s) { (void)::shutdown(s, SD_BOTH); }

inline std::string socket_error_string(int e) {
    char* buffer = nullptr;
    DWORD len = FormatMessageA(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
            FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, static_cast<DWORD>(e),
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPSTR>(&buffer), 0, nullptr);
    std::string msg = (len && buffer) ? std::string(buffer, len) : ("error " + std::to_string(e));
    if (buffer) LocalFree(buffer);
    // 去掉尾部换行
    while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r')) msg.pop_back();
    return msg;
}

inline ssize_t sock_recv(socket_t s, char* buf, size_t len) {
    return ::recv(s, buf, static_cast<int>(len), 0);
}
inline ssize_t sock_send(socket_t s, const char* buf, size_t len) {
    return ::send(s, buf, static_cast<int>(len), 0);
}

inline void set_non_blocking(socket_t s) {
    u_long mode = 1;
    if (::ioctlsocket(s, FIONBIO, &mode) != 0) {
        throw std::runtime_error("Set non-blocking failed: " +
                                 socket_error_string(last_socket_error()));
    }
}

#else

inline int last_socket_error() { return errno; }
inline bool err_would_block(int e) { return e == EAGAIN || e == EWOULDBLOCK; }
inline bool err_in_progress(int e) { return e == EINPROGRESS; }
inline void close_socket(socket_t s) { ::close(s); }
inline void shutdown_socket(socket_t s) { (void)::shutdown(s, SHUT_RDWR); }
inline std::string socket_error_string(int e) { return std::string(std::strerror(e)); }

inline ssize_t sock_recv(socket_t s, char* buf, size_t len) {
    return ::recv(s, buf, len, 0);
}
inline ssize_t sock_send(socket_t s, const char* buf, size_t len) {
    return ::send(s, buf, len, MSG_NOSIGNAL);
}

inline void set_non_blocking(socket_t s) {
    int flags = ::fcntl(s, F_GETFL, 0);
    if (flags == -1) {
        throw std::runtime_error("Get socket flags failed: " +
                                 socket_error_string(last_socket_error()));
    }
    if (::fcntl(s, F_SETFL, flags | O_NONBLOCK) == -1) {
        throw std::runtime_error("Set non-blocking failed: " +
                                 socket_error_string(last_socket_error()));
    }
}

#endif

// 跨平台非阻塞 accept：返回一个已设为非阻塞的已连接套接字，失败返回 INVALID_SOCKET_HANDLE
inline socket_t accept_non_blocking(socket_t listen_fd, sockaddr* addr, socklen_t* addr_len) {
#if defined(__linux__)
    return ::accept4(listen_fd, addr, addr_len, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
    socket_t s = ::accept(listen_fd, addr, addr_len);
    if (s != INVALID_SOCKET_HANDLE) {
        try {
            set_non_blocking(s);
        } catch (...) {
            close_socket(s);
            return INVALID_SOCKET_HANDLE;
        }
    }
    return s;
#endif
}

} // namespace

// 静态成员定义
std::unique_ptr<EventLoop> GlobalEventLoop::instance_;
std::once_flag GlobalEventLoop::init_flag_;

// ============================================================================
// EventLoop 实现
// ============================================================================

#ifdef _WIN32
namespace {
// 在 loopback 上创建一对已连接的套接字，用作事件循环的自唤醒管道。
// 返回 true 表示成功；recv_end 用于被 WSAPoll 监听，send_end 用于写入唤醒字节。
bool make_wakeup_pair(socket_t& recv_end, socket_t& send_end) {
    recv_end = INVALID_SOCKET_HANDLE;
    send_end = INVALID_SOCKET_HANDLE;

    socket_t listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET_HANDLE) return false;

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0; // 让系统分配端口

    int reuse = 1;
    ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR,
                 reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    if (::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listener, 1) != 0) {
        ::closesocket(listener);
        return false;
    }

    int addr_len = sizeof(addr);
    if (::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &addr_len) != 0) {
        ::closesocket(listener);
        return false;
    }

    socket_t client = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (client == INVALID_SOCKET_HANDLE) {
        ::closesocket(listener);
        return false;
    }

    if (::connect(client, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::closesocket(listener);
        ::closesocket(client);
        return false;
    }

    socket_t server = ::accept(listener, nullptr, nullptr);
    ::closesocket(listener);
    if (server == INVALID_SOCKET_HANDLE) {
        ::closesocket(client);
        return false;
    }

    // recv 端设置为非阻塞，便于在唤醒后一次性排空
    u_long mode = 1;
    ::ioctlsocket(server, FIONBIO, &mode);

    recv_end = server;
    send_end = client;
    return true;
}
} // namespace

EventLoop::EventLoop() {
    if (!make_wakeup_pair(wakeup_recv_, wakeup_send_)) {
        throw std::runtime_error("Failed to create wakeup socket pair: " +
                                 socket_error_string(last_socket_error()));
    }
}

EventLoop::~EventLoop() {
    stop();
    wait_for_stop();
    if (wakeup_recv_ != INVALID_SOCKET_HANDLE) {
        close_socket(wakeup_recv_);
    }
    if (wakeup_send_ != INVALID_SOCKET_HANDLE) {
        close_socket(wakeup_send_);
    }
}

void EventLoop::wakeup() {
    if (wakeup_send_ != INVALID_SOCKET_HANDLE) {
        const char byte = 1;
        (void)::send(wakeup_send_, &byte, 1, 0);
    }
}

#else // POSIX / Linux

EventLoop::EventLoop() {
    epoll_fd_ = epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd_ == -1) {
        throw std::runtime_error("Failed to create epoll fd: " + std::string(strerror(errno)));
    }

    // 创建eventfd用于唤醒epoll_wait
    wakeup_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeup_fd_ == -1) {
        throw std::runtime_error("Failed to create eventfd: " + std::string(strerror(errno)));
    }

    // 将wakeup_fd添加到epoll监听
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = wakeup_fd_;
    if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, wakeup_fd_, &ev) == -1) {
        ::close(wakeup_fd_);
        wakeup_fd_ = -1;
        throw std::runtime_error("Failed to add eventfd to epoll: " + std::string(strerror(errno)));
    }
}

EventLoop::~EventLoop() {
    stop();
    wait_for_stop();
    if (epoll_fd_ != -1) {
        ::close(epoll_fd_);
    }
    if (wakeup_fd_ != -1) {
        ::close(wakeup_fd_);
    }
}

void EventLoop::wakeup() {
    if (wakeup_fd_ != -1) {
        eventfd_t inc = 1;
        (void)eventfd_write(wakeup_fd_, inc);
    }
}

#endif

void EventLoop::start() {
    if (running_.load(std::memory_order_acquire)) {
        return; // 已经在运行
    }
    
    running_.store(true, std::memory_order_release);
    event_thread_ = std::thread(&EventLoop::run_loop, this);
}

void EventLoop::stop() {
    running_.store(false, std::memory_order_release);
    // 唤醒事件循环让它立即退出
    wakeup();
}

void EventLoop::wait_for_stop() {
    if (event_thread_.joinable()) {
        event_thread_.join();
    }
}

void EventLoop::handle_io_event(socket_t fd, uint32_t ready_events) {
    std::function<void()> on_read_cb;
    std::function<void()> on_write_cb;
    std::function<void()> on_error_cb;

    // 持锁分发（recursive_mutex）：remove_fd/add_fd 必须等在飞回调结束，
    // 否则回调捕获的等待帧可能已被 stop()/析构销毁（http flaky 根因之一）。
    // 回调内 complete_io() 同线程重入合法；set_value 调度的 worker 若
    // 立即 add_fd/close 会短暂阻塞到本回调返回，不构成死锁。
    std::lock_guard<std::recursive_mutex> dispatch_lock(handlers_mutex_);
    {
        auto handler_it = handlers_.find(fd);
        if (handler_it == handlers_.end()) {
            return; // 处理器已被移除
        }
        // 复制回调，避免回调中修改handlers_引发悬垂
        on_read_cb = handler_it->second->on_read;
        on_write_cb = handler_it->second->on_write;
        on_error_cb = handler_it->second->on_error;
    }

    // 处理错误和挂断事件
    if (ready_events & (static_cast<uint32_t>(IO_EVENT_ERROR) |
                        static_cast<uint32_t>(IoEvent::HANGUP))) {
        if (on_error_cb) {
            on_error_cb();
        }
        return;
    }

    // 处理读事件
    if (ready_events & static_cast<uint32_t>(IoEvent::READ)) {
        if (on_read_cb) {
            on_read_cb();
        }
    }

    // 处理写事件
    if (ready_events & static_cast<uint32_t>(IoEvent::WRITE)) {
        if (on_write_cb) {
            on_write_cb();
        }
    }
}

#ifdef _WIN32

void EventLoop::run_loop() {
    std::vector<WSAPOLLFD> pfds;

    while (running_.load(std::memory_order_acquire)) {
        // 处理定时器和待执行任务
        process_timers();
        process_pending_tasks();

        // 获取下次超时时间
        int timeout = get_next_timeout();

        // 根据当前 handlers_ 重建 WSAPoll 数组（含唤醒套接字）
        pfds.clear();
        {
            std::lock_guard<std::recursive_mutex> lock(handlers_mutex_);
            pfds.reserve(handlers_.size() + 1);

            WSAPOLLFD wake{};
            wake.fd = wakeup_recv_;
            wake.events = POLLRDNORM;
            pfds.push_back(wake);

            for (const auto& [fd, handler] : handlers_) {
                // events==0：已 complete_io，fd 仍注册但不参与本次 poll（ONESHOT 等价）
                if (handler->events == 0) {
                    continue;
                }
                WSAPOLLFD pfd{};
                pfd.fd = fd;
                pfd.events = 0;
                if (handler->events & static_cast<uint32_t>(IoEvent::READ)) {
                    pfd.events |= POLLRDNORM;
                }
                if (handler->events & static_cast<uint32_t>(IoEvent::WRITE)) {
                    pfd.events |= POLLWRNORM;
                }
                pfds.push_back(pfd);
            }
        }

        int event_count = ::WSAPoll(pfds.data(), static_cast<ULONG>(pfds.size()), timeout);

        if (event_count == SOCKET_ERROR) {
            if (!running_.load(std::memory_order_acquire)) {
                break;
            }
            continue; // 忽略瞬时错误，重试
        }

        if (event_count == 0) {
            continue; // 超时，回到循环处理定时器/任务
        }

        for (const auto& pfd : pfds) {
            if (pfd.revents == 0) {
                continue;
            }

            // 处理唤醒事件：排空唤醒套接字
            if (pfd.fd == wakeup_recv_) {
                char buf[64];
                while (::recv(wakeup_recv_, buf, sizeof(buf), 0) > 0) {
                    // 读取直到为空
                }
                continue;
            }

            uint32_t ready = 0;
            if (pfd.revents & (POLLRDNORM | POLLIN)) {
                ready |= static_cast<uint32_t>(IoEvent::READ);
            }
            if (pfd.revents & (POLLWRNORM | POLLOUT)) {
                ready |= static_cast<uint32_t>(IoEvent::WRITE);
            }
            if (pfd.revents & POLLERR) {
                ready |= static_cast<uint32_t>(IO_EVENT_ERROR);
            }
            if (pfd.revents & (POLLHUP | POLLNVAL)) {
                ready |= static_cast<uint32_t>(IoEvent::HANGUP);
            }

            handle_io_event(pfd.fd, ready);
        }
    }
}

#else // POSIX / Linux

void EventLoop::run_loop() {
    const int max_events = 1024;
    epoll_event events[max_events];

    while (running_.load(std::memory_order_acquire)) {
        // 处理定时器和待执行任务
        process_timers();
        process_pending_tasks();

        // 获取下次超时时间
        int timeout = get_next_timeout();

        // 等待IO事件
        int event_count = epoll_wait(epoll_fd_, events, max_events, timeout);

        if (event_count == -1) {
            if (errno == EINTR) {
                continue; // 被信号中断，继续循环
            }
            // 如果不是在运行状态，正常退出
            if (!running_.load(std::memory_order_acquire)) {
                break;
            }
            throw std::runtime_error("epoll_wait failed: " + std::string(strerror(errno)));
        }

        // 处理IO事件
        for (int i = 0; i < event_count; ++i) {
            const auto& event = events[i];
            int fd = event.data.fd;

            // 处理唤醒事件：清空eventfd计数
            if (fd == wakeup_fd_) {
                eventfd_t val;
                while (eventfd_read(wakeup_fd_, &val) == 0) {
                    // 读取直到为空
                }
                continue;
            }

            uint32_t ready = 0;
            if (event.events & EPOLLIN) {
                ready |= static_cast<uint32_t>(IoEvent::READ);
            }
            if (event.events & EPOLLOUT) {
                ready |= static_cast<uint32_t>(IoEvent::WRITE);
            }
            if (event.events & EPOLLERR) {
                ready |= static_cast<uint32_t>(IO_EVENT_ERROR);
            }
            if (event.events & EPOLLHUP) {
                ready |= static_cast<uint32_t>(IoEvent::HANGUP);
            }

            handle_io_event(fd, ready);
        }
    }
}

#endif

namespace {

void overlay_handler(IoEventHandler& dst, std::unique_ptr<IoEventHandler> src,
                     socket_t fd, uint32_t events, uint64_t generation) {
    dst.fd = fd;
    dst.events = events;
    dst.generation = generation;
    dst.on_read = std::move(src->on_read);
    dst.on_write = std::move(src->on_write);
    dst.on_error = std::move(src->on_error);
}

#ifndef _WIN32
epoll_event make_epoll_event(socket_t fd, uint32_t events) {
    epoll_event event{};
    // EPOLLONESHOT：投递一次后内核禁用该 fd，直到下次 MOD。
    // complete_io 因此不必 DEL；无 waiter 时也不会 LT 空转。
    event.events = EPOLLONESHOT;
    if (events & static_cast<uint32_t>(IoEvent::READ)) {
        event.events |= EPOLLIN;
    }
    if (events & static_cast<uint32_t>(IoEvent::WRITE)) {
        event.events |= EPOLLOUT;
    }
    if (events & static_cast<uint32_t>(IoEvent::EDGE_TRIGGERED)) {
        event.events |= EPOLLET;
    }
    event.data.fd = fd;
    return event;
}

void epoll_apply(int epoll_fd, socket_t fd, uint32_t events, bool already_registered) {
    epoll_event event = make_epoll_event(fd, events);
    const int op = already_registered ? EPOLL_CTL_MOD : EPOLL_CTL_ADD;
    if (epoll_ctl(epoll_fd, op, fd, &event) == 0) {
        return;
    }
    // 与 worker 并发时可能 ADD 撞上仍在集内的 fd，或 MOD 撞上已 DEL。
    if (errno == EEXIST) {
        if (epoll_ctl(epoll_fd, EPOLL_CTL_MOD, fd, &event) == -1) {
            throw std::runtime_error("Failed to add fd to epoll: " +
                                     std::string(strerror(errno)));
        }
    } else if (errno == ENOENT) {
        if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &event) == -1) {
            throw std::runtime_error("Failed to add fd to epoll: " +
                                     std::string(strerror(errno)));
        }
    } else {
        throw std::runtime_error("Failed to add fd to epoll: " +
                                 std::string(strerror(errno)));
    }
}
#endif

} // namespace

#ifdef _WIN32

uint64_t EventLoop::add_fd(socket_t fd, uint32_t events,
                           std::unique_ptr<IoEventHandler> handler,
                           uint64_t generation) {
    {
        std::lock_guard<std::recursive_mutex> lock(handlers_mutex_);
        if (generation == 0) generation = ++next_generation_;
        auto it = handlers_.find(fd);
        if (it != handlers_.end()) {
            overlay_handler(*it->second, std::move(handler), fd, events, generation);
        } else {
            handler->fd = fd;
            handler->events = events;
            handler->generation = generation;
            handlers_[fd] = std::move(handler);
        }
    }
    // 唤醒事件循环，使其立即以新的 fd 集合重建 WSAPoll 数组
    wakeup();
    return generation;
}

void EventLoop::modify_fd(socket_t fd, uint32_t events) {
    {
        std::lock_guard<std::recursive_mutex> lock(handlers_mutex_);
        auto handler_it = handlers_.find(fd);
        if (handler_it != handlers_.end()) {
            handler_it->second->events = events;
        }
    }
    wakeup();
}

void EventLoop::complete_io(socket_t fd, uint64_t generation) {
    {
        std::lock_guard<std::recursive_mutex> lock(handlers_mutex_);
        auto it = handlers_.find(fd);
        if (it == handlers_.end()) {
            return;
        }
        if (generation != 0 && it->second->generation != generation) {
            return; // 陈旧回调不得清掉新 waiter
        }
        it->second->on_read = nullptr;
        it->second->on_write = nullptr;
        it->second->on_error = nullptr;
        it->second->events = 0;
    }
    wakeup();
}

void EventLoop::remove_fd(socket_t fd) {
    std::function<void()> on_error;
    {
        std::lock_guard<std::recursive_mutex> lock(handlers_mutex_);
        auto it = handlers_.find(fd);
        if (it != handlers_.end()) {
            on_error = it->second->on_error;
            handlers_.erase(it);
        }
    }
    wakeup();
    // 唤醒未完成 waiter（异常完成），锁外调用避免回调重入死锁。
    if (on_error) on_error();
}

#else // POSIX / Linux

uint64_t EventLoop::add_fd(socket_t fd, uint32_t events,
                           std::unique_ptr<IoEventHandler> handler,
                           uint64_t generation) {
    bool already_registered = false;
    {
        std::lock_guard<std::recursive_mutex> lock(handlers_mutex_);
        if (generation == 0) generation = ++next_generation_;
        auto it = handlers_.find(fd);
        if (it != handlers_.end()) {
            overlay_handler(*it->second, std::move(handler), fd, events, generation);
            already_registered = true;
        } else {
            handler->fd = fd;
            handler->events = events;
            handler->generation = generation;
            handlers_[fd] = std::move(handler);
        }
    }
    // 先写入 handlers_ 再 epoll_ctl，避免 ONESHOT 事件在 handler 就位前丢失。
    try {
        epoll_apply(epoll_fd_, fd, events, already_registered);
    } catch (...) {
        std::lock_guard<std::recursive_mutex> lock(handlers_mutex_);
        auto it = handlers_.find(fd);
        // 只摘自己这一代，避免误删并发新 waiter
        if (it != handlers_.end() && it->second->generation == generation) {
            handlers_.erase(it);
        }
        throw;
    }
    return generation;
}

void EventLoop::modify_fd(socket_t fd, uint32_t events) {
    {
        std::lock_guard<std::recursive_mutex> lock(handlers_mutex_);
        auto handler_it = handlers_.find(fd);
        if (handler_it != handlers_.end()) {
            handler_it->second->events = events;
        }
    }
    epoll_apply(epoll_fd_, fd, events, true);
}

void EventLoop::complete_io(socket_t fd, uint64_t generation) {
    std::lock_guard<std::recursive_mutex> lock(handlers_mutex_);
    auto it = handlers_.find(fd);
    if (it == handlers_.end()) {
        return;
    }
    if (generation != 0 && it->second->generation != generation) {
        return; // 陈旧回调不得清掉新 waiter
    }
    it->second->on_read = nullptr;
    it->second->on_write = nullptr;
    it->second->on_error = nullptr;
    it->second->events = 0;
    // Linux：EPOLLONESHOT 已禁用该 fd，无需 DEL / MOD。
}

void EventLoop::remove_fd(socket_t fd) {
    std::function<void()> on_error;
    {
        // 持锁 DEL+erase 与分发串行化：在飞回调先结束，这里才摘除。
        std::lock_guard<std::recursive_mutex> lock(handlers_mutex_);
        if (epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr) == -1) {
            // 可能 fd 已经关闭，这里不抛异常
        }
        auto it = handlers_.find(fd);
        if (it != handlers_.end()) {
            on_error = it->second->on_error;
            handlers_.erase(it);
        }
    }
    // 唤醒未完成 waiter（异常完成），锁外调用避免回调重入死锁。
    if (on_error) on_error();
}

#endif

void EventLoop::post_task(std::function<void()> task) {
    pending_tasks_.enqueue(std::move(task));
    // 唤醒事件循环
    wakeup();
}

void EventLoop::schedule_timer(std::chrono::milliseconds delay, std::function<void()> callback) {
    auto when = std::chrono::steady_clock::now() + delay;

    {
        std::lock_guard<std::mutex> lock(timer_mutex_);
        timer_queue_.push({when, std::move(callback)});
    }

    // 唤醒事件循环，让它重新计算超时时间
    wakeup();
}

void EventLoop::process_pending_tasks() {
    std::function<void()> task;
    int processed = 0;
    const int max_process = 100; // 避免长时间阻塞

    while (processed < max_process && pending_tasks_.dequeue(task)) {
        try {
            task();
        } catch (const std::exception& e) {
            // 记录异常但不中断事件循环
            LOG_ERROR("EventLoop pending task threw exception: %s", e.what());
        }
        ++processed;
    }
}

void EventLoop::process_timers() {
    auto now = std::chrono::steady_clock::now();

    std::lock_guard<std::mutex> lock(timer_mutex_);
    while (!timer_queue_.empty() && timer_queue_.top().when <= now) {
        auto timer = timer_queue_.top();
        timer_queue_.pop();

        try {
            timer.callback();
        } catch (const std::exception& e) {
            // 记录异常但不中断事件循环
        }
    }
}

int EventLoop::get_next_timeout() {
    std::lock_guard<std::mutex> lock(timer_mutex_);

    if (timer_queue_.empty()) {
    return 10; // 更低的默认超时提升响应性
    }

    auto now = std::chrono::steady_clock::now();
    auto next_timeout = timer_queue_.top().when;

    if (next_timeout <= now) {
        return 0; // 立即超时
    }

    auto timeout_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        next_timeout - now).count();

    return std::min(static_cast<int>(timeout_ms), 10);
}

// ============================================================================
// Socket 实现
// ============================================================================

Socket::Socket(EventLoop* loop) : loop_(loop) {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ == INVALID_SOCKET_HANDLE) {
        throw std::runtime_error("Failed to create socket: " +
                                 socket_error_string(last_socket_error()));
    }
    make_non_blocking();
}

Socket::Socket(socket_t fd, EventLoop* loop) : fd_(fd), loop_(loop) {
    if (fd_ == INVALID_SOCKET_HANDLE) {
        throw std::invalid_argument("Invalid file descriptor");
    }
    state_->connected.store(true, std::memory_order_release);
    make_non_blocking();
}

Socket::~Socket() {
    close();
}

Socket::Socket(Socket&& other) noexcept
    : fd_(other.fd_), loop_(other.loop_), state_(std::move(other.state_)) {
    other.fd_ = INVALID_SOCKET_HANDLE;
    other.loop_ = nullptr;
    other.state_ = std::make_shared<State>();
}

Socket& Socket::operator=(Socket&& other) noexcept {
    if (this != &other) {
        close();
        fd_ = other.fd_;
        loop_ = other.loop_;
        state_ = std::move(other.state_);
        other.fd_ = INVALID_SOCKET_HANDLE;
        other.loop_ = nullptr;
        other.state_ = std::make_shared<State>();
    }
    return *this;
}

uint64_t Socket::next_waiter_generation() {
    static std::atomic<uint64_t> counter{0};
    return ++counter;
}

Task<void> Socket::connect(const std::string& host, uint16_t port) {
    auto addr = create_address(host, port);

    int result = ::connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));

    if (result == 0) {
        state_->connected.store(true, std::memory_order_release);
        co_return;
    }

    if (!err_in_progress(last_socket_error())) {
        throw std::runtime_error("Connect failed: " +
                                 socket_error_string(last_socket_error()));
    }

    // 等待连接完成。fd 持久注册：回调里 complete_io（清 waiter、不 DEL），
    // 再 set_value。worker 可能在回调返回前 resume 并再次 add_fd；若此处 DEL
    // 会抹掉新 handler（#22）。
    AsyncPromise<void> connect_promise;
    // 回调捕获 promise 副本（共享 State）+ fd/loop/state 值，不捕获
    // this/帧内引用：close() 唤醒或帧销毁后回调仍安全。
    const socket_t fd = fd_;
    EventLoop* loop = loop_;
    auto state = state_;
    const uint64_t generation = next_waiter_generation();

    auto handler = std::make_unique<IoEventHandler>();
    handler->on_write = [connect_promise, fd, loop, state, generation]() mutable {
        int error = 0;
        socklen_t len = sizeof(error);
        loop->complete_io(fd, generation);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR,
                         reinterpret_cast<char*>(&error), &len) == 0 && error == 0) {
            state->connected.store(true, std::memory_order_release);
            connect_promise.set_value();
        } else {
            connect_promise.set_exception(
                std::make_exception_ptr(
                    std::runtime_error("Connect failed: " + socket_error_string(error))
                )
            );
        }
    };

    handler->on_error = [connect_promise, fd, loop, generation]() mutable {
        loop->complete_io(fd, generation);
        connect_promise.set_exception(
            std::make_exception_ptr(std::runtime_error("Connect error"))
        );
    };

    loop_->add_fd(fd_, static_cast<uint32_t>(IoEvent::WRITE), std::move(handler),
                  generation);

    co_await connect_promise;
}

bool Socket::bind(const std::string& host, uint16_t port) {
    auto addr = create_address(host, port);

    // 设置地址重用
    set_option(SO_REUSEADDR, 1);

    return ::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
}

bool Socket::listen(int backlog) {
    return ::listen(fd_, backlog) == 0;
}

Task<std::unique_ptr<Socket>> Socket::accept() {
    if (socket_t queued = pop_pending_accept(state_); queued != INVALID_SOCKET_HANDLE) {
        co_return std::make_unique<Socket>(queued, loop_);
    }

    sockaddr_in client_addr{};
    socklen_t addr_len = sizeof(client_addr);

    socket_t client_fd = accept_non_blocking(
        fd_, reinterpret_cast<sockaddr*>(&client_addr), &addr_len);

    if (client_fd != INVALID_SOCKET_HANDLE) {
        drain_accepts(state_, fd_);
        co_return std::make_unique<Socket>(client_fd, loop_);
    }

    if (!err_would_block(last_socket_error())) {
        throw std::runtime_error("Accept failed: " +
                                 socket_error_string(last_socket_error()));
    }

    // 等待新连接。一次可读事件排空 listen backlog，减少 wave 连接的排队。
    AsyncPromise<std::unique_ptr<Socket>> accept_promise;
    const socket_t fd = fd_;
    EventLoop* loop = loop_;
    auto state = state_;
    const uint64_t generation = next_waiter_generation();

    auto handler = std::make_unique<IoEventHandler>();
    handler->on_read = [accept_promise, fd, loop, state, generation]() mutable {
        drain_accepts(state, fd);
        socket_t inner_fd = pop_pending_accept(state);
        loop->complete_io(fd, generation);
        if (inner_fd != INVALID_SOCKET_HANDLE) {
            accept_promise.set_value(std::make_unique<Socket>(inner_fd, loop));
        } else {
            accept_promise.set_exception(
                std::make_exception_ptr(
                    std::runtime_error("Accept failed: " +
                                       socket_error_string(last_socket_error()))
                )
            );
        }
    };

    handler->on_error = [accept_promise, fd, loop, generation]() mutable {
        loop->complete_io(fd, generation);
        accept_promise.set_exception(
            std::make_exception_ptr(std::runtime_error("Accept error"))
        );
    };

    loop_->add_fd(fd_, static_cast<uint32_t>(IoEvent::READ), std::move(handler),
                  generation);

    co_return co_await accept_promise;
}

Task<ssize_t> Socket::read(char* buffer, size_t size) {
    ssize_t result = sock_recv(fd_, buffer, size);

    if (result > 0) {
        co_return result;
    }

    if (result == 0) {
        co_return 0; // EOF
    }

    if (!err_would_block(last_socket_error())) {
        throw std::runtime_error("Read failed: " +
                                 socket_error_string(last_socket_error()));
    }

    // 等待数据可读。complete_io 先于 set_value（#22）；fd 保持注册。
    // 回调写入 shared 缓冲而非调用方 buffer：帧销毁后回调仍安全，
    // 醒来后再 memcpy 到调用方 buffer。
    AsyncPromise<ssize_t> read_promise;
    auto shared_buf = std::make_shared<std::vector<char>>(size);
    const socket_t fd = fd_;
    EventLoop* loop = loop_;
    const uint64_t generation = next_waiter_generation();

    auto handler = std::make_unique<IoEventHandler>();
    handler->on_read = [read_promise, fd, loop, shared_buf, size, generation]() mutable {
        ssize_t total = 0;
        while (true) {
            ssize_t n = sock_recv(fd, shared_buf->data() + total, size - total);
            if (n > 0) {
                total += n;
                if (static_cast<size_t>(total) == size) {
                    break; // 满了
                }
                continue;
            }
            if (n == 0) {
                break; // EOF
            }
            if (err_would_block(last_socket_error())) {
                break;
            }
            loop->complete_io(fd, generation);
            read_promise.set_exception(
                std::make_exception_ptr(
                    std::runtime_error("Read failed: " +
                                       socket_error_string(last_socket_error()))
                )
            );
            return;
        }
        loop->complete_io(fd, generation);
        read_promise.set_value(total);
    };

    handler->on_error = [read_promise, fd, loop, generation]() mutable {
        loop->complete_io(fd, generation);
        read_promise.set_exception(
            std::make_exception_ptr(std::runtime_error("Read error"))
        );
    };

    loop_->add_fd(fd_, static_cast<uint32_t>(IoEvent::READ), std::move(handler),
                  generation);

    ssize_t total = co_await read_promise;
    if (total > 0) {
        std::memcpy(buffer, shared_buf->data(), static_cast<size_t>(total));
    }
    co_return total;
}

Task<ssize_t> Socket::write(const char* data, size_t size) {
    // 使用 send()（POSIX 下设置 MSG_NOSIGNAL 避免 SIGPIPE，Windows 下无此标志）
    ssize_t result = sock_send(fd_, data, size);

    if (result > 0) {
        co_return result;
    }

    if (!err_would_block(last_socket_error())) {
        throw std::runtime_error("Write failed: " +
                                 socket_error_string(last_socket_error()));
    }

    // 等待可写。complete_io 先于 set_value（#22）；fd 保持注册。
    // 回调发送 shared 副本，不引用调用方 data（帧销毁后仍安全）。
    AsyncPromise<ssize_t> write_promise;
    auto shared_data = std::make_shared<std::string>(data, size);
    const socket_t fd = fd_;
    EventLoop* loop = loop_;
    const uint64_t generation = next_waiter_generation();

    auto handler = std::make_unique<IoEventHandler>();
    handler->on_write = [write_promise, fd, loop, shared_data, size, generation]() mutable {
        ssize_t total = 0;
        while (true) {
            ssize_t n = sock_send(fd, shared_data->data() + total, size - total);
            if (n > 0) {
                total += n;
                if (static_cast<size_t>(total) == size) {
                    break; // 全部写完
                }
                continue;
            }
            if (n < 0 && err_would_block(last_socket_error())) {
                break;
            }
            loop->complete_io(fd, generation);
            write_promise.set_exception(
                std::make_exception_ptr(
                    std::runtime_error("Write failed: " +
                                       socket_error_string(last_socket_error()))
                )
            );
            return;
        }
        loop->complete_io(fd, generation);
        write_promise.set_value(total);
    };

    handler->on_error = [write_promise, fd, loop, generation]() mutable {
        loop->complete_io(fd, generation);
        write_promise.set_exception(
            std::make_exception_ptr(std::runtime_error("Write error"))
        );
    };

    loop_->add_fd(fd_, static_cast<uint32_t>(IoEvent::WRITE), std::move(handler),
                  generation);

    co_return co_await write_promise;
}

Task<std::string> Socket::read_line() {
    std::string line;
    char ch;

    while (true) {
        ssize_t n = co_await read(&ch, 1);
        if (n == 0) {
            break; // EOF
        }
        if (n < 0) {
            throw std::runtime_error("Read failed");
        }

        line += ch;
        if (ch == '\n') {
            break;
        }
    }

    co_return line;
}

Task<std::string> Socket::read_exactly(size_t size) {
    std::string data;
    data.reserve(size);

    while (data.size() < size) {
        char buffer[4096];
        size_t to_read = std::min(sizeof(buffer), size - data.size());

        ssize_t n = co_await read(buffer, to_read);
        if (n == 0) {
            break; // EOF
        }
        if (n < 0) {
            throw std::runtime_error("Read failed");
        }

        data.append(buffer, n);
    }

    co_return data;
}

Task<size_t> Socket::write_string(const std::string& data) {
    size_t total_written = 0;

    while (total_written < data.size()) {
        ssize_t n = co_await write(data.data() + total_written,
                                  data.size() - total_written);
        if (n <= 0) {
            throw std::runtime_error("Write failed");
        }
        total_written += n;
    }

    co_return total_written;
}

void Socket::close() {
    if (fd_ != INVALID_SOCKET_HANDLE) {
        const socket_t fd = fd_;
        fd_ = INVALID_SOCKET_HANDLE;
        state_->connected.store(false, std::memory_order_release);
        close_pending_accepts(state_);
        if (loop_) {
            // 摘除 handler 并唤醒未完成 waiter（异常完成）
            loop_->remove_fd(fd);
        }
        close_socket(fd);
    }
}

void Socket::shutdown() {
    if (fd_ != INVALID_SOCKET_HANDLE) {
        shutdown_socket(fd_);
    }
}

void Socket::drain_accepts(const std::shared_ptr<State>& state, socket_t listen_fd) {
    std::lock_guard<std::mutex> lock(state->accept_mu);
    while (true) {
        sockaddr_in addr{};
        socklen_t len = sizeof(addr);
        socket_t client = accept_non_blocking(
            listen_fd, reinterpret_cast<sockaddr*>(&addr), &len);
        if (client == INVALID_SOCKET_HANDLE) {
            break;
        }
        state->pending_accepts.push_back(client);
    }
}

socket_t Socket::pop_pending_accept(const std::shared_ptr<State>& state) {
    std::lock_guard<std::mutex> lock(state->accept_mu);
    if (state->pending_accepts.empty()) {
        return INVALID_SOCKET_HANDLE;
    }
    socket_t fd = state->pending_accepts.front();
    state->pending_accepts.pop_front();
    return fd;
}

void Socket::close_pending_accepts(const std::shared_ptr<State>& state) {
    std::lock_guard<std::mutex> lock(state->accept_mu);
    for (socket_t s : state->pending_accepts) {
        if (s != INVALID_SOCKET_HANDLE) {
            close_socket(s);
        }
    }
    state->pending_accepts.clear();
}

void Socket::set_option(int option, int value) {
    if (::setsockopt(fd_, SOL_SOCKET, option,
                     reinterpret_cast<const char*>(&value), sizeof(value)) != 0) {
        throw std::runtime_error("Set socket option failed: " +
                                 socket_error_string(last_socket_error()));
    }
}

void Socket::make_non_blocking() {
    set_non_blocking(fd_);
}

sockaddr_in Socket::create_address(const std::string& host, uint16_t port) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);

    if (host == "0.0.0.0" || host.empty()) {
        addr.sin_addr.s_addr = INADDR_ANY;
    } else {
        if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
            throw std::invalid_argument("Invalid IP address: " + host);
        }
    }

    return addr;
}

// ============================================================================
// TcpServer 实现
// ============================================================================

TcpServer::TcpServer(EventLoop* loop) : loop_(loop) {}

TcpServer::~TcpServer() {
    stop();
}

Task<void> TcpServer::listen(const std::string& host, uint16_t port) {
    listen_socket_ = std::make_unique<Socket>(loop_);

    if (!listen_socket_->bind(host, port)) {
        throw std::runtime_error("Failed to bind to " + host + ":" + std::to_string(port));
    }

    if (!listen_socket_->listen()) {
        throw std::runtime_error("Failed to listen on " + host + ":" + std::to_string(port));
    }

    running_.store(true, std::memory_order_release);

    // 启动接受连接的协程并持有其生命周期
    // 注意：Task<void> 使用 suspend_never，accept_loop() 调用时已同步运行
    // 直到第一个挂起点（co_await accept()）。无需再 schedule_resume，
    // 否则会提前唤醒仍在等待 epoll 事件的协程，导致 await_resume 拿到空 socket。
    accept_task_ = accept_loop();

    co_return;
}

uint16_t TcpServer::local_port() const {
    if (!listen_socket_ || listen_socket_->fd() == INVALID_SOCKET_HANDLE) {
        return 0;
    }
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    if (::getsockname(listen_socket_->fd(),
                      reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        return 0;
    }
    return ntohs(addr.sin_port);
}

void TcpServer::stop() {
    std::lock_guard<std::mutex> stop_lock(stop_mutex_);
    running_.store(false, std::memory_order_release);

    auto wait_until = [](auto&& pred, std::chrono::milliseconds budget) {
        const auto deadline = std::chrono::steady_clock::now() + budget;
        while (!pred()) {
            if (std::chrono::steady_clock::now() >= deadline) return false;
            // stop() 常在 scheduler worker 线程内被调用（server
            // 跑在协程里）：accept/连接任务的 resume 排在同一
            // 队列，只 sleep 轮询会自饿死 -> 超时 detach ->
            // shutdown 再 resume 已销毁的 TcpServer（ASan UAF
            // 实锤 test_network_professional 10/10）。等待期间
            // 合作式 pump 本队列；非 worker 线程 pump 返回 0，
            // 退化为原轮询。
            if (pump_coroutine_pool() == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        return true;
    };
    auto accept_settled = [this] {
        return !accept_task_.has_value() || accept_task_->is_settled();
    };
    auto prune_active = [this] {
        std::lock_guard<std::mutex> lk(active_tasks_mutex_);
        std::erase_if(active_tasks_, [](const ActiveTask& a) {
            return !a.task || a.task->is_settled();
        });
        return active_tasks_.empty();
    };

    // 1) 先 shutdown listen fd 唤醒 accept（不 close，避免与 worker 的
    //    add_fd 竞态和 fd 复用误伤），等 accept_loop 真正退出。
    //    旧实现直接 close+清任务后返回，调用方随即销毁 TcpServer，
    //    worker 随后 resume accept_loop 访问已释放内存（TSan UAF 实锤，
    //    Release test_http_server 约 8% segfault/堆损坏）。
    if (listen_socket_) {
        listen_socket_->shutdown();
    }
    if (!wait_until(accept_settled, std::chrono::seconds(2))) {
        // shutdown 未唤醒（如部分平台）：close 摘 handler 并唤醒 waiter。
        if (listen_socket_) listen_socket_->close();
        if (!wait_until(accept_settled, std::chrono::seconds(2))) {
            LOG_ERROR("TcpServer::stop: accept_loop did not settle, detaching");
            if (accept_task_.has_value()) {
                accept_task_->detach();
                accept_task_.reset();
            }
        }
    }

    // 2) 等连接任务 settled 后才释放；空闲连接先 shutdown 其 fd 唤醒。
    if (!wait_until(prune_active, std::chrono::seconds(2))) {
        std::vector<socket_t> fds;
        {
            std::lock_guard<std::mutex> lk(active_tasks_mutex_);
            for (const auto& a : active_tasks_) {
                if (a.fd != INVALID_SOCKET_HANDLE) fds.push_back(a.fd);
            }
        }
        for (socket_t fd : fds) shutdown_socket(fd);
        if (!wait_until(prune_active, std::chrono::seconds(2))) {
            // 仍不退出：detach 并故意泄漏 Task 持有者，绝不销毁可能被
            // 调度的帧（销毁即 UAF/堆损坏）。这是病态路径，日志明说。
            LOG_ERROR("TcpServer::stop: connection tasks did not settle, detaching");
            std::lock_guard<std::mutex> lk(active_tasks_mutex_);
            for (auto& a : active_tasks_) {
                if (a.task && !a.task->is_settled()) {
                    a.task->detach();
                    (void)new std::shared_ptr<Task<void>>(a.task);
                }
            }
            active_tasks_.clear();
        }
    }

    // 3) accept_loop 与连接任务均已静默，此时 close listen fd 安全。
    if (listen_socket_) {
        listen_socket_->close();
    }
    {
        std::lock_guard<std::mutex> lk(active_tasks_mutex_);
        active_tasks_.clear();
    }
    accept_task_.reset();
}

Task<void> TcpServer::accept_loop() {
    while (running_.load(std::memory_order_acquire)) {
        try {
            auto client_socket = co_await listen_socket_->accept();

            if (!running_.load(std::memory_order_acquire)) {
                // stop() 期间接受到的连接直接关闭，不再创建处理任务
                if (client_socket) client_socket->close();
                break;
            }

            if (connection_handler_) {
                const socket_t client_fd =
                    client_socket ? client_socket->fd() : INVALID_SOCKET_HANDLE;
                // 创建连接处理任务并保存，防止任务在临时对象析构时被销毁
                // 注意：suspend_never 语义下，connection_handler_() 调用时协程体已
                // 同步运行到第一个真正的挂起点（等待 epoll 事件）。
                // 无需再 schedule_resume——多余的 resume 会在 await_resume() 中
                // 拿到还未就绪的值，导致 socket 为 null 的崩溃。
                auto task = connection_handler_(std::move(client_socket));
                auto task_ptr = std::make_shared<Task<void>>(std::move(task));
                
                {
                    std::lock_guard<std::mutex> lk(active_tasks_mutex_);
                    active_tasks_.push_back(ActiveTask{task_ptr, client_fd});
                }

                // 轻量清理：移除已完成/已取消的任务，避免容器无限增长
                {
                    std::lock_guard<std::mutex> lk(active_tasks_mutex_);
                    std::erase_if(active_tasks_, [](const ActiveTask& a) {
                        return !a.task || a.task->is_settled();
                    });
                }
            }
        } catch (const std::exception& e) {
            if (running_.load(std::memory_order_acquire)) {
                // 记录错误但继续运行
                LOG_ERROR("EventLoop run_loop caught exception: %s", e.what());
            }
        }
    }

    co_return;
}

// ============================================================================
// TcpConnection 实现
// ============================================================================

TcpConnection::TcpConnection(std::unique_ptr<Socket> socket)
    : socket_(std::move(socket)) {}

TcpConnection::~TcpConnection() {
    close();
}

Task<std::string> TcpConnection::read_line() {
    // 先从缓冲区查找
    auto pos = read_buffer_.find('\n');
    if (pos != std::string::npos) {
        std::string line = read_buffer_.substr(0, pos + 1);
        read_buffer_.erase(0, pos + 1);
        co_return line;
    }

    // 需要读取更多数据
    while (true) {
        char buffer[4096];
        ssize_t n = co_await socket_->read(buffer, sizeof(buffer));

        if (n == 0) {
            // EOF，返回剩余数据
            std::string line = std::move(read_buffer_);
            read_buffer_.clear();
            co_return line;
        }

        if (n < 0) {
            throw std::runtime_error("Read failed");
        }

        read_buffer_.append(buffer, n);

        // 查找换行符
        pos = read_buffer_.find('\n');
        if (pos != std::string::npos) {
            std::string line = read_buffer_.substr(0, pos + 1);
            read_buffer_.erase(0, pos + 1);
            co_return line;
        }
    }
}

Task<std::string> TcpConnection::read(size_t size) {
    if (read_buffer_.size() >= size) {
        std::string data = read_buffer_.substr(0, size);
        read_buffer_.erase(0, size);
        co_return data;
    }

    std::string data = std::move(read_buffer_);
    read_buffer_.clear();

    while (data.size() < size) {
        char buffer[4096];
        size_t to_read = std::min(sizeof(buffer), size - data.size());

        ssize_t n = co_await socket_->read(buffer, to_read);
        if (n == 0) {
            break; // EOF
        }
        if (n < 0) {
            throw std::runtime_error("Read failed");
        }

        data.append(buffer, n);
    }

    co_return data;
}

Task<void> TcpConnection::write(const std::string& data) {
    write_buffer_ += data;
    co_return;
}

Task<void> TcpConnection::flush() {
    if (!write_buffer_.empty()) {
        co_await socket_->write_string(write_buffer_);
        write_buffer_.clear();
    }
    co_return;
}

void TcpConnection::close() {
    if (!closed_) {
        closed_ = true;
        if (socket_) {
            socket_->close();
        }
    }
}

} // namespace flowcoro::net
