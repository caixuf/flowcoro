# 通道语义对照表：Channel vs BoundedChannel

两个通道解决不同问题，语义**故意不同**。选型先看「要不要挂起等待」，
再看「close 后 in-flight 元素如何处理」。本文是契约速查，细节以
`include/flowcoro/channel.h` / `bounded_channel.h` 文件头为准。

| 维度 | `Channel<T>`（channel.h） | `BoundedChannel<T>`（bounded_channel.h） |
|---|---|---|
| 定位 | 协程通道：满/空时挂起等待（背压） | 无锁 MPMC 环（Vyukov）：永不阻塞 |
| 实现 | mutex + FIFO 等待队列 + ack 确认挂起 | 逐 slot sequence，无分配、无 SMR |
| 容量 | `capacity==0` 无界；其余有界背压 | 运行时指定，向上取 2 的幂，最小 2（`capacity(1)` 实际为 2）；0 非法抛 `invalid_argument` |
| 发送 | `co_await send(v)`：满时挂起排队；返回 `true` ⇔ 已入队，`false` ⇔ 已关闭（不会因满/竞态虚假失败） | `try_push(v)`：满/关闭立即 `false` 并计数；按值传参，拒绝时载荷随形参析构 |
| 载荷回收 | `try_send` 拒绝不可回收 | `try_push_recoverable(T&)`：拒绝时入参原样保留，成功才 move 出 |
| 接收 | `co_await recv()`：空时挂起排队；有值 ⇔ 取到元素，`nullopt` ⇔ 已关闭**且**缓冲取空（不会虚假 nullopt） | `try_pop(out)`：空立即 `false` 且不改 `out`；关闭后仍可取完已有元素 |
| 非阻塞版 | `try_send` / `try_recv`（任意线程）：满/空/关闭立即返回并计数；有排队等待者时不插队（`try_send` 在有排队发送者时按满拒绝，`try_recv` 在有排队接收者时按空拒绝） | 本身即非阻塞，无挂起版 |
| 公平性 | FIFO：仅队首等待者可消费新空间/新元素，后到者不插队 | 无公平性保证（CAS 认领位置，先到先得仅统计意义） |
| close | 幂等，返回是否本次完成关闭；唤醒全部等待者：等待中 send 返回 `false`，等待中 recv 先 drain 缓冲、空了返回 `nullopt` | 幂等，返回是否本次完成关闭；之后**开始**的 `try_push` 一律拒绝并计 `rejected_closed` |
| close 后 in-flight | 无「落地」问题：入队与 close 同锁串行，close 返回后绝无新元素入队 | 与 close 并发、已过 closed 检查的 `try_push` **可能仍成功入队**（位置 CAS 认领不可回滚）；成功即计 `pushed` 且保证可 `try_pop` 取走，绝不静默丢失。要求「close 后绝无新元素」须先停生产者再 close |
| drain | 关闭后缓冲仍可取完，取完才 `nullopt`；`drained()` = 已关闭且缓冲空 | 关闭后仍可取完（含 in-flight 落地）；`drained()` 仅在生产者静默后结论稳定 |
| 拷贝/移动 | 句柄语义：拷贝**共享**同一底层通道；移动后源为「已关闭空通道」（全部接口有定义）；最后一个句柄析构自动 close 并唤醒等待者 | 不可拷贝、不可移动（环地址即身份）；共享/转移用 `std::shared_ptr<BoundedChannel>` 包裹 |
| 析构 | 最后句柄析构 close 兜底；等待者帧内持有共享状态保活，不悬垂 | 先 close 再析构环中残留元素；前置条件：无并发 `try_push`/`try_pop` |
| 等待者帧被 drop | 节点活在协程帧内，帧销毁时自摘队 + 链式唤醒新队首；唤醒投递遇帧已认领销毁（`FrameGone`）**不 resume**，计 `stats().wake_frame_gone`，被 drop 的 send/recv 绝不复活执行 | 无等待者概念，不适用 |
| schedule 失败 | 唤醒经 `schedule_resume_ex` 分类：`PoolStopped`/`AllocFailed` 计数 `wake_schedule_failures` 并 inline resume 兜底（不静默挂死）；`FrameGone` 单独计数不 resume | 不调度协程，不适用 |
| 拒绝可观测 | `stats()`：sent/received、`send_rejected_closed/full`、`recv_rejected_empty`、高水位、等待者数、唤醒失败/摘队/FrameGone/close 标记计数 | `stats()`：pushed/popped（位置游标导出，静默时精确）、`rejected_full/closed`；高水位需模板参数 `TrackWatermark=true` opt-in |
| size() | 锁内精确值 | 近似值（采样跨两个原子读），但恒 `<= capacity()` |
| 类型要求 | `T` nothrow 可移动构造/赋值且可析构（`static_assert`） | 同左 |
| 典型场景 | 协程间背压管道、生产者/消费者挂起等待 | 多线程高频非阻塞投递、Python 侧调用、硬容量上界 |

## 共同契约（两通道一致）

- **丢弃必须显式**：满/关拒绝一律返回值 + 计数，绝不静默丢消息
  （对齐 Kun message_bus 实战教训）。
- **close 幂等**且返回是否由本次调用完成；close 后已有元素仍可 drain。
- `T` 必须 nothrow 可移动构造/赋值且可析构，`std::string` /
  `std::vector` / `std::shared_ptr` 等均满足。
