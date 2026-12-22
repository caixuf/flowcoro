/**
 * @file net.h
 * @brief FlowCoro 网络IO层 - 异步网络编程支持
 * @author FlowCoro Team
 * @version 4.0.0
 * @date 2026-06-14
 *
 * 提供基于epoll/kqueue的高性能异步网络IO能力:
 * - 事件驱动的异步IO
 * - TCP客户端和服务器
 * - HTTP协议支持
 * - WebSocket升级支持
 */

#pragma once

// ============================================================================
// 平台适配层 - Linux 使用 epoll/eventfd/POSIX socket，Windows 使用 winsock2/WSAPoll
// ============================================================================
#ifdef _WIN32
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    // WSAPoll/WSAPOLLFD 需要 Windows Vista+ (_WIN32_WINNT >= 0x0600)
    #ifndef _WIN32_WINNT
        #define _WIN32_WINNT 0x0601
    #endif
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <basetsd.h>
    #ifdef _MSC_VER
        #pragma comment(lib, "ws2_32.lib")
    #endif
#else
    #include <sys/epoll.h>
    #include <sys/socket.h>
    #include <sys/eventfd.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <fcntl.h>
    #include <unistd.h>
#endif

#include <cstring>
#include <string>
#include <vector>
#include <unordered_map>
#include <memory>
#include <functional>
#include <chrono>
#include <queue>
#include <deque>
#include <mutex>
#include <atomic>
#include <cstdint>
#include <optional>

#include "core.h"
#include "lockfree.h"

namespace flowcoro::net {

// 平台无关的套接字句柄类型与常量
#ifdef _WIN32
using socket_t = SOCKET;
using ssize_t = SSIZE_T;
inline constexpr socket_t INVALID_SOCKET_HANDLE = INVALID_SOCKET;
#else
using socket_t = int;
using ssize_t = ::ssize_t;
inline constexpr socket_t INVALID_SOCKET_HANDLE = -1;
#endif

// 前向声明
class EventLoop;
class Socket;
class TcpServer;
class TcpConnection;

// Windows 头文件会把 ERROR 定义成宏，需临时取消定义以声明 IoEvent::ERROR
#ifdef ERROR
    #pragma push_macro("ERROR")
    #undef ERROR
    #define FLOWCORO_RESTORE_WINDOWS_ERROR_MACRO 1
#endif

// IO事件类型（平台无关的位标志，由 EventLoop 内部翻译成 epoll/WSAPoll 事件）
enum class IoEvent : uint32_t {
    READ = 0x01,
    WRITE = 0x02,
    ERROR = 0x04,
    HANGUP = 0x08,
    EDGE_TRIGGERED = 0x10
};

// 供实现层在 Windows ERROR 宏恢复后继续安全引用“错误事件”
inline constexpr IoEvent IO_EVENT_ERROR = IoEvent::ERROR;

#ifdef FLOWCORO_RESTORE_WINDOWS_ERROR_MACRO
    #pragma pop_macro("ERROR")
    #undef FLOWCORO_RESTORE_WINDOWS_ERROR_MACRO
#endif

// IO事件回调
struct IoEventHandler {
    std::function<void()> on_read;
    std::function<void()> on_write;
    std::function<void()> on_error;
    socket_t fd{INVALID_SOCKET_HANDLE};
    uint32_t events{0};
    // Waiter generation: a stale callback (copied before remove/overlay)
    // must not complete_io() a newer waiter that reused the same fd.
    uint64_t generation{0};
};

/**
 * @brief 高性能事件循环
 * 基于Linux epoll实现的异步IO事件循环
 */
class EventLoop {
private:
#ifdef _WIN32
    // Windows 使用 WSAPoll，无需 epoll fd；用一对自连接套接字充当唤醒管道
    socket_t wakeup_recv_{INVALID_SOCKET_HANDLE};
    socket_t wakeup_send_{INVALID_SOCKET_HANDLE};
#else
    int epoll_fd_{-1};
    int wakeup_fd_{-1};
#endif
    std::atomic<bool> running_{false};
    std::unordered_map<socket_t, std::unique_ptr<IoEventHandler>> handlers_;
    // 保护 handlers_ 并串行化回调分发：handle_io_event 持锁调用回调，
    // remove_fd/add_fd 必须等在飞回调结束，避免回调访问已销毁的等待帧。
    // 回调内 complete_io() 同线程重入，故用 recursive_mutex。
    std::recursive_mutex handlers_mutex_;
    uint64_t next_generation_{0};
    lockfree::Queue<std::function<void()>> pending_tasks_;

    // 定时器支持
    struct TimerEvent {
        std::chrono::steady_clock::time_point when;
        std::function<void()> callback;
        bool operator<(const TimerEvent& other) const {
            return when > other.when; // 最小堆
        }
    };
    std::priority_queue<TimerEvent> timer_queue_;
    std::mutex timer_mutex_;

    // 事件循环线程
    std::thread event_thread_;
    
    // 真正的事件循环执行函数
    void run_loop();

public:
    EventLoop();
    ~EventLoop();

    // 禁止拷贝
    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;

    /**
     * @brief 启动事件循环（在独立线程中）
     */
    void start();

    /**
     * @brief 停止事件循环
     */
    void stop();
    
    /**
     * @brief 等待事件循环停止
     */
    void wait_for_stop();

    /**
     * @brief 注册或重武装 fd 的等待回调。
     *
     * 首次调用 EPOLL_CTL_ADD（Windows：写入 handlers_）；之后只 MOD/更新回调，
     * 不 DEL。Linux 侧带 EPOLLONESHOT，因此每次等待仍需调用一次以重新使能。
     * 已存在的 handler 就地更新，避免替换 unique_ptr。
     */
    // generation != 0 时写入 handler，供 complete_io(fd, generation) 校验；
    // 返回实际生效的 generation（传入 0 时由 EventLoop 分配）。
    uint64_t add_fd(socket_t fd, uint32_t events, std::unique_ptr<IoEventHandler> handler,
                    uint64_t generation = 0);

    /**
     * @brief 修改文件描述符的事件
     * @param fd 文件描述符
     * @param events 新的事件类型
     */
    void modify_fd(socket_t fd, uint32_t events);

    /**
     * @brief 结束一次 IO 等待：清掉 waiter 回调并去掉兴趣位，但保持 fd 注册。
     *
     * 必须在 set_value/set_exception 之前调用（#22）：worker 可能在回调返回前
     * 就 resume 并再次 add_fd。此处不得 EPOLL_CTL_DEL / erase，否则会干掉新 waiter。
     */
    // generation != 0 且与当前 handler 不符时 no-op（陈旧回调不得清新 waiter）。
    void complete_io(socket_t fd, uint64_t generation = 0);

    /**
     * @brief 从事件循环中移除文件描述符（关闭路径：DEL + erase）
     *
     * 若仍有未完成 waiter，摘除后调用其 on_error 唤醒（set_exception），
     * 避免等待协程永久挂起。on_error 在锁外调用。
     * @param fd 文件描述符
     */
    void remove_fd(socket_t fd);

    /**
     * @brief 在事件循环中执行任务
     * @param task 要执行的任务
     */
    void post_task(std::function<void()> task);

    /**
     * @brief 定时执行任务
     * @param delay 延迟时间
     * @param callback 回调函数
     */
    void schedule_timer(std::chrono::milliseconds delay, std::function<void()> callback);

    /**
     * @brief 检查是否在运行
     * @return 是否运行中
     */
    bool is_running() const { return running_.load(std::memory_order_acquire); }

private:
    void process_pending_tasks();
    void process_timers();
    int get_next_timeout();
    // 唤醒事件循环线程（跨平台）
    void wakeup();
    // 分发某个 fd 上就绪的 IO 事件（平台无关的 IoEvent 位标志）
    void handle_io_event(socket_t fd, uint32_t ready_events);
};

/**
 * @brief 异步Socket封装
 * 提供非阻塞Socket操作的协程接口
 */
class Socket {
private:
    // 回调可能在 Socket 对象销毁后仍在飞（事件线程已复制回调），故回调
    // 捕获 shared State + fd/loop 值，不捕获 this。
    struct State {
        std::atomic<bool> connected{false};
        // accept() 在一次可读事件里排空 listen 队列，后续 co_await accept() 直接取。
        std::mutex accept_mu;
        std::deque<socket_t> pending_accepts;
    };
    socket_t fd_{INVALID_SOCKET_HANDLE};
    EventLoop* loop_{nullptr};
    std::shared_ptr<State> state_{std::make_shared<State>()};

public:
    explicit Socket(EventLoop* loop);
    Socket(socket_t fd, EventLoop* loop);
    ~Socket();

    // 禁止拷贝，允许移动
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&& other) noexcept;
    Socket& operator=(Socket&& other) noexcept;

    /**
     * @brief 连接到远程地址
     * @param host 主机地址
     * @param port 端口号
     * @return 协程任务
     */
    Task<void> connect(const std::string& host, uint16_t port);

    /**
     * @brief 绑定到本地地址
     * @param host 本地地址
     * @param port 端口号
     * @return 是否成功
     */
    bool bind(const std::string& host, uint16_t port);

    /**
     * @brief 开始监听连接
     * @param backlog 连接队列大小
     * @return 是否成功
     */
    bool listen(int backlog = SOMAXCONN);

    /**
     * @brief 接受新连接
     * @return 新连接的Socket
     */
    Task<std::unique_ptr<Socket>> accept();

    /**
     * @brief 异步读取数据
     * @param buffer 缓冲区
     * @param size 最大读取字节数
     * @return 实际读取的字节数
     */
    Task<ssize_t> read(char* buffer, size_t size);

    /**
     * @brief 异步写入数据
     * @param data 要写入的数据
     * @param size 数据大小
     * @return 实际写入的字节数
     */
    Task<ssize_t> write(const char* data, size_t size);

    /**
     * @brief 读取一行数据（以\n结尾）
     * @return 读取的字符串
     */
    Task<std::string> read_line();

    /**
     * @brief 读取指定长度的数据
     * @param size 要读取的字节数
     * @return 读取的数据
     */
    Task<std::string> read_exactly(size_t size);

    /**
     * @brief 写入字符串
     * @param data 要写入的字符串
     * @return 写入的字节数
     */
    Task<size_t> write_string(const std::string& data);

    /**
     * @brief 关闭Socket（唤醒未完成 waiter 并以异常完成）
     */
    void close();

    /**
     * @brief shutdown 读写两端但不关闭 fd：唤醒阻塞的 accept/read/write，
     *        供 TcpServer::stop 在 close 前先让 accept_loop 退出，避免
     *        close 与 worker 线程 add_fd 竞态及 fd 复用误伤。
     */
    void shutdown();

    /**
     * @brief 获取文件描述符
     * @return 文件描述符
     */
    socket_t fd() const { return fd_; }

    /**
     * @brief 检查是否已连接
     * @return 是否已连接
     */
    bool is_connected() const { return state_->connected.load(std::memory_order_acquire); }

    /**
     * @brief 设置Socket选项
     * @param option 选项名
     * @param value 选项值
     */
    void set_option(int option, int value);

private:
    void make_non_blocking();
    sockaddr_in create_address(const std::string& host, uint16_t port);
    static void drain_accepts(const std::shared_ptr<State>& state, socket_t listen_fd);
    static socket_t pop_pending_accept(const std::shared_ptr<State>& state);
    static void close_pending_accepts(const std::shared_ptr<State>& state);
    static uint64_t next_waiter_generation();
};

/**
 * @brief TCP服务器
 * 高性能异步TCP服务器实现
 */
class TcpServer {
private:
    EventLoop* loop_;
    std::unique_ptr<Socket> listen_socket_;
    std::function<Task<void>(std::unique_ptr<Socket>)> connection_handler_;
    std::atomic<bool> running_{false};
    // 保持accept_loop任务的生命周期，防止listen返回后任务被析构
    std::optional<Task<void>> accept_task_;
    // 持有每个连接处理任务，避免其在返回后立刻析构
    struct ActiveTask {
        std::shared_ptr<Task<void>> task;
        socket_t fd{INVALID_SOCKET_HANDLE};
    };
    std::mutex active_tasks_mutex_;
    std::vector<ActiveTask> active_tasks_;
    // 串行化 stop()，避免并发 stop 双重等待/释放
    std::mutex stop_mutex_;

public:
    explicit TcpServer(EventLoop* loop);
    ~TcpServer();

    /**
     * @brief 设置连接处理器
     * @param handler 连接处理函数
     */
    template<typename Handler>
    void set_connection_handler(Handler&& handler) {
        connection_handler_ = std::forward<Handler>(handler);
    }

    /**
     * @brief 开始监听
     * @param host 监听地址
     * @param port 监听端口
     * @return 协程任务
     */
    Task<void> listen(const std::string& host, uint16_t port);

    /**
     * @brief 停止服务器并静默（quiesce）accept_loop 与连接任务后才返回。
     *
     * 先 shutdown listen fd 唤醒 accept、等 accept_loop 退出，再等连接
     * 任务 settled，最后才 close listen fd 并释放任务。旧实现直接 close
     * + 清任务，worker 线程随后 resume accept_loop 访问已销毁的
     * TcpServer（TSan heap-use-after-free，Release 约 8% 崩溃）。
     * 不得从连接处理任务或 accept_loop 自身调用（会等自己，超时后
     * detach 泄漏任务保命并打日志）。幂等。
     */
    void stop();

    /**
     * @brief 检查是否在运行
     * @return 是否运行中
     */
    bool is_running() const { return running_.load(std::memory_order_acquire); }

    /**
     * @brief Bound listen port (useful after listen(..., 0)).
     */
    uint16_t local_port() const;

private:
    Task<void> accept_loop();
};

/**
 * @brief TCP连接
 * TCP连接的高级封装，提供缓冲读写
 */
class TcpConnection {
private:
    std::unique_ptr<Socket> socket_;
    std::string read_buffer_;
    std::string write_buffer_;
    bool closed_{false};

public:
    explicit TcpConnection(std::unique_ptr<Socket> socket);
    ~TcpConnection();

    /**
     * @brief 读取一行
     * @return 读取的字符串
     */
    Task<std::string> read_line();

    /**
     * @brief 读取指定长度数据
     * @param size 要读取的字节数
     * @return 读取的数据
     */
    Task<std::string> read(size_t size);

    /**
     * @brief 写入数据
     * @param data 要写入的数据
     * @return 协程任务
     */
    Task<void> write(const std::string& data);

    /**
     * @brief 刷新写缓冲区
     * @return 协程任务
     */
    Task<void> flush();

    /**
     * @brief 关闭连接
     */
    void close();

    /**
     * @brief 检查连接是否关闭
     * @return 是否已关闭
     */
    bool is_closed() const { return closed_; }

    /**
     * @brief 获取底层Socket
     * @return Socket指针
     */
    Socket* socket() { return socket_.get(); }
};

// 全局事件循环实例
class GlobalEventLoop {
private:
    static std::unique_ptr<EventLoop> instance_;
    static std::once_flag init_flag_;

public:
    static void initialize() {
        std::call_once(init_flag_, []() {
            instance_ = std::make_unique<EventLoop>();
            instance_->start(); // 自动启动事件循环线程
        });
    }

    static EventLoop& get() {
        initialize();
        return *instance_;
    }
    
    static void shutdown() {
        if (instance_) {
            instance_->stop();
            instance_->wait_for_stop();
            instance_.reset();
        }
    }
};

} // namespace flowcoro::net
