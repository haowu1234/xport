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
| 收发各拷贝一次 | `Datagram` 自己持有 vector、`Send` 收 span，零拷贝要改 `IoEndpoint` 接口。先测出拷贝占多少再决定 |
| 单端口单队列 | 与 `UdpSocket` 一致：单流永远在一个核上，多队列帮不上单流 |
| 静态邻居，不做 ARP | 对端 MAC 由调用方给；收到 ARP 按"不是给我们的"计数 |
| UDP 校验和默认软件计算 | xport 头里的 CRC 只覆盖头部 18 字节，载荷的完整性只能靠 UDP 校验和。`--no-csum` 可做 A/B |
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

## 下一步

- 真机 + 真网卡（mlx5 / ice / ENA）重测，并与内核 UDP 同机对比。
- 校验和 offload（`RTE_ETH_TX_OFFLOAD_UDP_CKSUM` / rx 校验结果），省掉每包约 110 ns。
- 测清两次拷贝的占比，再决定是否把 `IoEndpoint` 改成借出 mbuf 的零拷贝接口。
- 协议循环成了瓶颈：用 perf 看 0.66 Mpps 时每包时间花在哪里。
