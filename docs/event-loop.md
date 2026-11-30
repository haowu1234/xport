# 事件循环：空闲时睡下去

> 结论先行：**空闲时 CPU 从 100% 降到 2–3%，吞吐不变（差异在 ±10% 噪声以内），小消息每轮的墙钟时间也没有变化。** 做法是给 `Transport` 加一个 `NextWakeup()`，再用一个零依赖的 `Poller`（epoll / kqueue / WSAPoll / poll）按截止时刻睡下去。
> 不引入 libevent：xport 只需要"带超时的可读等待"这一个原语，定时器由协议自己给出，回调分发由调用方的循环决定。

## 1. 问题：没有截止时刻，只能忙轮询

改动之前，所有真实 socket 的驱动都是这样的循环：

```cpp
for (;;) { tx.Tick(now); rx.Tick(now); Recv...; }
```

做基准测试时这样是对的：测的就是协议栈自身的成本，不能掺进唤醒延迟。但它也意味着：

- 一条**空闲**连接照样把一个核跑满 100%；
- 一个线程没法挂多条连接——每轮要对每个 socket 各调一次 `Recv`，绝大多数是空的。

根因是 `Transport` 不告诉调用方"下一次什么时候必须 Tick"。`Pto()` 返回的是一段时长，不是一个时刻；pacing、ACK 合并窗口、流控探测的到期时刻都藏在内部。没有这个时刻，任何事件循环（自己写的、libevent、asio、libuv）都不知道能睡多久。

## 2. `Transport::NextWakeup()`

返回下一次**必须**调用 `Tick` 的绝对时刻（与传给 `Tick` 的 `now` 同一时基）：`<= now` 表示现在就有事，`kNever` 表示只有收到包或 `Write` 才会产生新工作。它取下面四项的最小值，每一项都与 `Tick` / `SendData` 里的放行条件一一对应：

| 分量 | 条件 | 截止时刻 |
|---|---|---|
| PTO | 有在途包 | `last_send_t_ + PtoBackoff()` |
| ACK 合并窗口 | 有待回的 ACK | `ack_due_` |
| 流控探测 | 被流控挡住且没有在途包 | `flow_blocked_since_ + PtoBackoff()` |
| 发送 | cwnd 和在途包表都放行、且有能发的数据 | 令牌够 → 现在；不够 → 攒够"下一段"令牌的时刻 |

几个刻意的取舍：

- **时间阈值判丢不单独唤醒**。`DetectLoss` 只在处理 ACK 时运行，不由 `Tick` 驱动；没有 ACK 时由 PTO 兜底。为它单独设唤醒，醒来 `Tick` 也什么都不会做。
- **被 cwnd 挡住时不唤醒**。能解开 cwnd 的只有 ACK，ACK 到达本身就会唤醒循环。
- **pacing 只等"下一段"的令牌，不是一个满包**。下一段由 DRR 从当前游标起找到的第一个能发的流决定，和 `SendData` 的选择完全一致。用"满包"会在小消息、低速率下晚醒一整个包的时间；用"最小的那段"会提前醒来却发不出去。
- **只会偏早，不会偏晚**。早醒一次的代价是一次空 `Tick`，晚醒的代价是定时器失效。比如 `flow_blocked_` 只在 `SendData` 里更新，MAX_DATA 刚到时它可能已经过时——但 `Tick` 照样会按它发探测，所以这里也照算。

## 3. `Poller`

```cpp
auto poller = Poller::Create(&err);
poller->Add(sock->native_handle(), &err);
...
const Time deadline = std::min(conn.NextWakeup(), app_deadline);
poller->WaitUntil(deadline, MonotonicUs(), /*spin_us=*/50);
```

| 平台 | 后端 | 超时精度 |
|---|---|---|
| Linux | epoll；超时优先走 `epoll_pwait2`（5.11+，纳秒 timespec），内核太老时运行时回退 `epoll_wait` | ns / ms |
| macOS / BSD | kqueue；macOS 上挂一次性 `EVFILT_TIMER` + `NOTE_CRITICAL` | ns |
| Windows | WSAPoll | ms |
| 其它 POSIX | poll | ms |

毫秒级后端的超时一律**向上取整**：300 µs 截成 0 ms 的话，调用方以为睡过了，其实在空转。

`WaitUntil` 是混合等待：截止时刻近于 `spin_us` 时不进内核，直接返回让调用方自旋；否则睡到 `deadline - spin_us`，最后一小段留给调用方对准。内核超时只保证"不早于"，常常晚几十微秒，提前醒正是为了让定时器按时触发。

### 3.1 macOS 的定时器合并

第一版 kqueue 后端直接把超时传给 `kevent`，结果小消息基准每轮多出约 0.45 ms。单独测 `Wait` 的晚醒量：

| 超时 | 直接传 timespec，晚醒 p50 | `EVFILT_TIMER` + `NOTE_CRITICAL`，晚醒 p50 |
|---:|---:|---:|
| 100 µs | 17 µs | 14 µs |
| 500 µs | 68 µs | 19 µs |
| 1 ms | 132 µs | 19 µs |
| 2 ms | 260 µs | 20 µs |
| 5 ms | 636 µs | 22 µs |
| 20 ms | 1 012 µs | 31 µs |

左列是 macOS 的定时器合并：leeway 约为超时的 12.5%，上限约 1 ms。改成一次性 `EVFILT_TIMER` 并带 `NOTE_CRITICAL` 退出合并，注册和等待在同一次 `kevent` 调用里完成，不多一次 syscall。被包提前叫醒时定时器还挂着，下一次"一直等"之前必须摘掉，否则它会在之后某次 `Wait` 里误触发（`PollerStaleTimerDoesNotEndLaterWait` 守这一条）。timespec 仍然带上、放宽 2 ms，作为定时器注册失败时的兜底。

## 4. 实测

环境：Apple M5 · macOS Darwin 25.5 · Apple clang 21 · `-O2` · 127.0.0.1 · 单线程。每组 5 次。
`--wait spin` 是原来的忙轮询（仍是默认），`--wait sleep` 是空闲时按 `NextWakeup` 睡下去。

### 4.1 空闲占比高的小消息（1 KB × 200 轮，轮间 5 ms）

```bash
./build/xport_udp_bench --wait spin  --msg 1024 --rounds 200 --gap 5000
./build/xport_udp_bench --wait sleep --msg 1024 --rounds 200 --gap 5000
```

| | CPU 占用 | 墙钟 | 每次运行进内核睡眠 |
|---|---:|---:|---:|
| spin | 100%（997–999 ms / 1 000 ms） | 1 000.0–1 000.3 ms | — |
| sleep | **2–3%**（19.5–29.5 ms / 1 000 ms） | 1 000.5–1 001.0 ms | 约 795 次（一半被包叫醒，一半睡到超时） |

墙钟只多 0.05%：每轮的定时器都按时触发了。

### 4.2 帧聚合场景（200 B × 8 流 × 200 轮，轮间 500 µs）

```bash
./build/xport_udp_bench --wait sleep --msg 200 --streams 8 --rounds 200 --gap 500
```

| | CPU 占用 | 墙钟 |
|---|---:|---:|
| spin | 100%（100.9–101.1 ms） | 101.0–101.3 ms |
| sleep | **14%**（13.8–14.1 ms） | 101.2–101.4 ms |

空档只有 500 µs，睡一次的固定成本（两次上下文切换）占比更高，所以是 14% 而不是 2%。

### 4.3 满载吞吐（不应变化）

满载时几乎每一轮都收到包，收到包就不睡（批量收发一次最多取 32 个，收到了说明后面很可能还有），所以 sleep 模式应当和忙轮询一样快。5 次中位数（括号里是范围）：

| 场景 | spin（Mbps） | sleep（Mbps） |
|---|---:|---:|
| 单流 64 MB `--noverify` | 4 772（4 431–4 829） | 4 741（4 721–4 807） |
| 4 流 16 MB `--noverify` | 4 935（4 876–4 972） | 4 881（4 525–4 930） |
| 代理注入 1% 丢包，4 MB | 1 307（1 293–1 482） | 1 384（1 339–1 593） |

差异都在回环基准 ±10% 的噪声以内（见 CONTRIBUTING）。单流 64 MB 那次 sleep 模式全程只真正睡了 1 次。

### 4.4 协议行为不变

`NextWakeup` 是 const 方法，`Transport` 没有新增数据成员（对象布局不变，`xport_cpubench` 的热路径不受影响）。仿真矩阵 `./build/xport_bench` 与 `main` 逐行一致（91 行）。

## 5. 测试怎么守住它

`tests/test_wakeup.cpp` 里最强的检验是**事件驱动仿真**：时间只跳到"某端的 `NextWakeup`、下一个包到达、或应用读数据"的时刻，中间一律不 `Tick`；而且每端只在**自己的**截止时刻到了或收到包时才 `Tick`——两端在真实网络里是两台机器，一端醒来不会顺带推动另一端。任何一个定时器漏算，传输都会卡死或明显变慢（与 20 µs 固定步长对照，完成时间不得慢 10% 以上）；截止时刻系统性偏早，则会被"醒来次数"和"白醒比例"的断言抓住。

为了确认这些用例真的守得住，对 `NextWakeup` 做了变异测试：逐项去掉或改错一个分量，看有没有用例失败。

| 变异 | 抓住它的用例 |
|---|---|
| 去掉 pacing 分量 | `PacingDeadlineReleasesData`、`EventDrivenSparseAcksNeedPacingTimer` |
| pacing 晚醒 4 倍 | `PacingDeadlineReleasesData` |
| 去掉流控探测 | `EventDrivenSlowReaderNeedsFlowProbe` |
| 去掉 ACK 合并窗口 | `AckDelayDeadlineIsExact`、`EventDrivenSparseAcksNeedPacingTimer` |
| 去掉 PTO | `PtoDeadlineIsExact`、`EventDrivenTailLossNeedsPto` 等 4 个 |
| 令牌按满包算 | `PacingWaitsOnlyForTheNextSegment` |
| 忽略 cwnd | 6 个事件驱动用例 |
| 忽略重传队列 | `EventDrivenSparseAcksNeedPacingTimer` |
| 永远返回"现在"（退化成忙轮询） | 全部 11 个 |

唯一没被抓住的是"忽略 PTO 探测包额度"：PTO 触发时 `Tick` 会在同一次调用里把探测包发掉，额度大于 0 的状态从公开接口上观察不到。保留这个分支是为了与 `SendData` 的放行条件保持对称。

## 6. 这份数据的局限

1. **只在 macOS 上测了数字**。Linux 后端（epoll + `epoll_pwait2`）在 Docker Desktop 的 arm64 虚拟机里跑过全部用例并确认走了纳秒超时路径（200 µs 的 `Wait` 晚醒 p50 123 µs，毫秒回退路径做不到），但虚拟机里 5 ms 超时晚醒约 1.1 ms，这反映的是宿主机对虚拟机的调度，不代表裸机。裸机 Linux 的精度和 CPU 数字还没测。
2. **Windows 后端只保证编译**（CI 的 MSVC 任务会编译并运行用例），WSAPoll 只有毫秒精度，没有测过数字。
3. **回环上测不出"多连接一个线程"的收益**。这里只验证了单连接空闲时不再占核；一个线程挂几千条连接的扩展性要另做实验。
4. **唤醒延迟对 RTT 的影响没有单独量化**。小消息场景墙钟没有变化，说明按截止时刻的唤醒是准时的；但被包叫醒那一侧（`io_wakeups`）会多一次调度延迟，回环 RTT 本身只有几十微秒，这部分要用专门的 ping-pong 基准测。
