# DPDK 后端（原型）

`DpdkEndpoint`（[include/xport/dpdk.h](../include/xport/dpdk.h)）是 `IoEndpoint` 的又一个实现：
绕过内核，在用户态直接轮询网卡队列收发。协议代码一行没改——`Transport` 只看得见 `IoEndpoint`。

**状态：原型。**功能已验证（数据校验通过、零重传），性能只在虚拟机里的纯软件设备上测过，
那组数字**不能**当性能结论，见文末。

## 为什么要做

回环实测协议本身每包只占 72 / 46 ns（收 / 发），剩下全是 IO 路径；批量收发把 syscall 压到
0.45 次/包。DPDK 把 syscall 整个去掉之后，剩下的才是"协议栈单核天花板"——这是想回答的问题。

## 构建

只支持 Linux，需要 pkg-config 能找到 `libdpdk`。默认关闭，不影响其它平台：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DXPORT_WITH_DPDK=ON
cmake --build build
```

产物：`xport_dpdk` 静态库（单独成库，不开 DPDK 的用户不被它的 `-march`、`-include rte_config.h`
和几十个链接库牵连）、`apps/xport_dpdk_bench`。原型阶段 `dpdk.h` 不安装、`xport_dpdk` 不导出。

以太网 / IPv4 / UDP 的编解码在 [udp_frame.h](../include/xport/udp_frame.h)，与 DPDK 无关，
属于核心库，单测在所有平台的 CI 里跑。

## 运行

需要 hugepage 和 root：

```bash
sudo ./build/apps/xport_dpdk_bench                 # 默认：64 MB × 5 次，报中位数和范围
sudo ./build/apps/xport_dpdk_bench --mb 512 --no-csum
sudo ./build/apps/xport_dpdk_bench --help
```

默认设备不需要网卡：一个进程里放一对背靠背的纯软件端口——`net_vhost0`（vhost-user 后端）和
`net_virtio_user0`（virtio-user 前端），经 unix socket 握手、数据走共享内存里的 virtqueue。
两端各挂一个 `Transport`，结构与 `xport_udp_bench` 的回环模式相同，差别只在 IO 后端。

换真实网卡：先把网卡绑定到 `vfio-pci`，然后用 `--eal` 给 EAL 参数、`--dev-a/--dev-b` 给设备名
（PCI 地址），`--hotplug ""` 关掉热插。

## 设计取舍

| 取舍 | 原因 |
|---|---|
| 零拷贝收发（#28） | `Transport::PollRecv` 走 `RecvEach`，直接从 mbuf 解析；发送用 `AcquireTx` / `CommitTx` 把包直接编进 mbuf。`--copy-rx` / `--copy-tx` 回到拷贝路径做 A/B |
| 单端口单队列 | 与 `UdpSocket` 一致：单流永远在一个核上，多队列帮不上单流 |
| 静态邻居，不做 ARP | 对端 MAC 由调用方给；收到 ARP 按"不是给我们的"计数 |
| UDP 校验和优先 offload（#26） | xport 头里的 CRC 只覆盖头部 18 字节，载荷的完整性只能靠 UDP 校验和，所以不关；设备支持时交给网卡 / virtio，不支持时软件算。`--no-offload`、`--no-csum` 可做 A/B |
| 忙轮询为默认，收包中断可选 | 忙轮询时延最低但空闲也占满一个核；`rx_interrupt` 开了以后由调用方决定何时睡，见下文 |
| tx 队列满就丢、不重试 | 与内核发送缓冲满同语义，交给丢包恢复；重试只会把背压藏起来，拥塞控制看不到 |
| 不支持 VLAN / 分片 | 发送端从不产生；收到就丢弃并计数 |

每一种静默丢弃都有计数器：`tx_nombuf`、`rx_filtered`、`rx_malformed`、`rx_bad_csum`，加上
`IoEndpoint` 通用的 `send_fail`。`*_syscalls()` 在这个后端恒为 0，burst 次数单独报，不冒充 syscall。

## 同一进程背靠背的三个坑

这三条只在"一个进程里同时放 vhost 和 virtio-user"时出现，两个进程分开跑没有：

1. **`--single-file-segments` 必须加。**vhost-user 协议最多 8 个共享内存区域，默认每个 2 MB
   hugepage 一个 fd。不加时 virtio-user 报 `Too many memory regions`、设备起不来，但发包调用照常
   返回，包全记成丢弃。
2. **virtio-user 要在 vhost 端口 configure 之后热插（`rte_dev_probe`）。**vhost PMD 在
   `eth_dev_configure` 里才开始监听（DPDK 26.11 `drivers/net/vhost/rte_eth_vhost.c:1148`），
   而 EAL 探测 vdev 时 virtio-user 就要连。写在同一组 `--vdev` 里：vhost 当服务端则 virtio-user
   连不上；反过来 virtio-user 当服务端（`server=1`）则它在探测阶段同步 `accept()`，主线程永远卡住。
   `DpdkProbe()` 就是为这个加的。
3. **`-m 1024` 预分配堆，否则死锁。**virtio-user 启动时持有 EAL 内存配置读锁去发
   `SET_MEM_TABLE` 并同步等应答（`virtio_user_dev.c:305-309`）；vhost 处理这条消息要 `rte_malloc`，
   堆不够就扩容，扩容要同一把锁的写锁（`malloc_heap.c:502`）。rwlock 是自旋锁：表现为 vhost
   事件线程 100% CPU、主线程卡在 `recvfrom`。

## 虚拟机里的功能验证（不是性能数据）

环境：Apple M5 上的 Lima 虚拟机（Virtualization.framework），Ubuntu 26.04 arm64，内核
7.0.0-34-generic，6 vCPU，GCC 15.2，DPDK 26.11.0，hugepage 2 MB × 1024。单线程忙轮询，CUBIC，
单流，窗口 4 MB，每项 512 MB × 5 次，取中位数。

| 后端 | 中位数 | 范围 | SRTT | syscall/包 |
|---|---|---|---|---|
| 内核 UDP 回环（`xport_udp_bench`，sendmmsg/recvmmsg） | 5065 Mbps | 4501 ~ 5159 | 16 µs | 0.45 |
| DPDK vhost-user ↔ virtio-user，软件 UDP 校验和 | 7061 Mbps | 6932 ~ 7268 | 8 µs | 0 |
| 同上，`--no-csum` | 6946 Mbps | 6498 ~ 7463 | 7 µs | 0 |

全部运行数据校验通过、重传 0。裸端点（不跑协议，1380 B 载荷单向灌）：带校验和 4.32 Mpps、
每包 231 ns（发 + 收同一核）；不带 8.28 Mpps、121 ns——软件校验和每包约 110 ns。
xport 只跑到约 0.66 Mpps，远低于端点上限：**在这个环境里瓶颈已经从 IO 移到了协议循环**，
所以关掉校验和对协议吞吐没有可分辨的影响。

为什么不能当性能结论：虚拟化环境；vhost / virtio-user 两端都是同一进程里的内存拷贝，
没有网卡、没有 DMA、没有 PCIe；内核回环同样跑在这台虚拟机里。真实结论要在真机 + 真网卡上重测。

## 收包中断：空闲时休眠

忙轮询下 `rte_eth_rx_burst` 空转，没有流量也占满一个核。`DpdkConfig::rx_interrupt = true` 之后，
端点交出队列中断的 fd，和 `UdpSocket::native_handle()` 一样注册进 xport 的 `Poller`，与
`Transport::NextWakeup()` 的截止时刻一起等：

```cpp
poller->Add(ep->rx_wakeup_fd());
// 事件循环里，这一轮一个包都没收到时：
if (ep->ArmRxWakeup()) poller->WaitUntil(transport.NextWakeup(), now, spin_us);
ep->DisarmRxWakeup();
```

- `ArmRxWakeup` 开中断后**再收一次**：最后一次轮询到开中断之间到达的包不会触发中断，不补这一次
  就要白等到截止时刻。补收到包就返回 false，包留给下一次 `Recv`，这一轮别睡。
- `DisarmRxWakeup` 关中断并把 eventfd 读空——不读空的话 fd 一直可读，下次一睡就醒。
- 支持收包中断的 PMD（DPDK 26.11 源码里有 `rx_queue_intr_enable`）：vhost、virtio、mlx5、ice、
  i40e、ixgbe、iavf、ena、tap；没有：af_xdp、memif、af_packet、null、ring。

**vhost 的坑**：vhost 驱动给的中断 fd 是一个代理 epoll，里面挂着对端的 kick eventfd，而 vhost
库和驱动都不读它（EAL 也因为 `efd_counter_size = 0` 不读）。对端 kick 过一次之后它就永远可读：
实测空闲 3 秒"被包叫醒"386 万次、CPU 仍是 100%。端点在 `DisarmRxWakeup` 里通过
`rte_eth_vhost_get_vid_from_port_id` + `rte_vhost_get_vhost_vring` 拿到 kickfd 自己读空。这个函数在
驱动库 `librte_net_vhost` 里，`libdpdk.pc` 不带驱动库，CMake 用 `find_library` 单独找；找不到时
vhost 端口的 `rx_wakeup_fd()` 返回 -1（不提供中断），其它设备不受影响。

`xport_dpdk_bench --wait sleep` 用的就是这套机制；`--idle S`、`--rpc N`、`--pingpong N`
分别量空闲 CPU、同线程小消息、两线程乒乓（每个线程管一端，服务端线程用 `--server-cpu` 绑核）。

虚拟机里的结果（环境同上一节；**唤醒时延在真机上会不同**）：

| 场景 | 忙轮询 | 收包中断休眠 |
|---|---|---|
| 空闲 3 秒 | CPU 100% | CPU 0.2 ms / 3 s ≈ 0%（睡 2 次） |
| 乒乓 256 B，间隔 1 ms，2000 次 | 往返 p50 1 µs / p99 7 µs，两线程各 100% | 4 次：往返 p50 59 ~ 85 µs、p99 163 ~ 347 µs；CPU 4 ~ 5% / 3 ~ 4% |
| 乒乓 256 B，间隔 100 µs，2000 次 | 往返 p50 1 µs / p99 3 µs，两线程各 100% | 4 次：往返 p50 29 ~ 31 µs、p99 39 ~ 77 µs；CPU 11 ~ 15% / 8 ~ 10% |
| 大块 512 MB × 5，`--noverify`，两轮 | 42988 / 41414 Mbps | 42005 / 42546 Mbps |

- 乒乓里服务端 3000 次睡眠有 2999 次是被包叫醒的：唤醒路径确实在起作用。1 ms 间隔这一档在
  虚拟机里波动大，100 µs 那档稳定；最大值两种模式都偶有 1 ~ 2 ms 的离群点（虚拟机调度）。
- 往返时延里有两次唤醒（服务端被请求叫醒、客户端被回复叫醒）；空闲越久唤醒越慢（1 ms 间隔比
  100 µs 慢），推测是虚拟机里 vCPU 空闲时被宿主机挂起、再调度的代价，真机未测。
- 大块传输时每一轮都有包，根本不会去睡，吞吐不受影响。
- 小消息场景要时延还是要 CPU，是调用方的选择；进一步可以做"最后一个包之后先自旋一小段再睡"
  的自适应策略，还没做。

## 巨帧（可配置 MTU）

`TransportConfig::mtu`、`DpdkConfig::mtu`、`UdpConfig::max_datagram` 都是"xport 报文长度"（UDP 载荷），
默认 1400，范围 [512, 8972]——8972 = IP MTU 9000 − IPv4 20 − UDP 8。三处要设成同一个值，两端也要一致：
没有路径 MTU 探测，路径装不下时 DPDK 后端（不分片）会静默丢包。

- MSS 跟着 MTU 走：`mss = mtu − 32`；`initial_cwnd`（RFC 9002：min(10 × MSS, max(2 × MSS, 14720))）、
  `min_cwnd`、`hystart_min_cwnd`、`drr_quantum` 若仍是默认值就按新 MSS 换算，显式改过的不动
  （`Transport::NormalizeConfig`）。默认 MTU 下原样返回，仿真矩阵逐字节不变。
- DPDK：mbuf 数据区 = 帧 + 64 字节余量（virtio 按"以太网头 14 + VLAN 4 + virtio-net 头 12 + MTU"校验，
  只按 42 字节帧头算会少 16 字节、rx 队列建不起来）；报文 + 28 超过 1500 时才设端口 MTU，超过设备
  `max_mtu` 时 Open 失败。
- `xport_dpdk_bench --mtu` / `xport_udp_bench --mtu`。

虚拟机里的结果（环境同上；512 MB × 5 次中位数，两轮）：

| 后端 | MTU 1400 | MTU 8972 |
|---|---|---|
| DPDK，`--noverify` | 35061 / 39367 Mbps | 82415 / 90905 Mbps（约 2.3 倍） |
| DPDK，带校验哈希 | 21267 / 21389 Mbps | 30471 / 30886 Mbps（约 1.45 倍） |
| DPDK 裸端点（单向，同核收发） | 7.15 Mpps，79 Gbps 载荷，每包 140 ns | 1.73 Mpps，124 Gbps 载荷，每包 577 ns |
| 内核 UDP 回环，VM（5 次） | 8183（7983 ~ 8296） | 18089（15033 ~ 18874） |
| 内核 UDP 回环，M5 原生 macOS（5 次） | 4387（3899 ~ 4500） | 14346（13831 ~ 15361） |

带校验哈希时提升小：哈希按字节算，包变大省不掉，现在它是循环里的大头。内核路径提升最大，因为它每包的
固定成本（syscall）最重。

## 下一步

- 真机 + 真网卡（mlx5 / ice / ENA）重测，并与内核 UDP 同机对比。
- 收包中断在真网卡上的唤醒时延（VFIO + MSI-X）；"先自旋一小段再睡"的自适应策略。
- bench 的校验哈希现在是循环里的大头（带 / 不带校验约 21.7 / 41 Gbps），换更快的校验方式。
- ARP、多队列 / RSS、VLAN、巨帧；CI 里加一个编译 DPDK 后端的任务。

已完成：校验和 offload（#26）、环形接收位图（#27）、零拷贝收发（#28）。
