#pragma once
// DPDK 后端：绕过内核，用户态直接轮询网卡队列收发。（原型）
//
// 只在 -DXPORT_WITH_DPDK=ON（Linux + libdpdk）时编译进 xport_dpdk 库。本头文件不包含任何
// DPDK 头，只前向声明两个结构体：下游不需要 DPDK 的 include 路径和编译选项也能看懂接口。
//
// 为什么值得做：回环实测协议本身每包只占 72 / 46 ns（收 / 发），剩下全是 IO 路径；
// 批量收发把 syscall 压到 0.45 次/包，吞吐 3.46 → 4.36 Gbps。DPDK 把 syscall 整个去掉，
// 剩下的才是"协议栈单核天花板"。
//
// 原型阶段的取舍（都会影响结论，必须写清楚）：
//   * **收发各拷贝一次**。IoEndpoint 的 Datagram 自己持有 vector，Send 收的是 span，
//     所以收包从 mbuf 拷进 vector、发包从 span 拷进 mbuf。零拷贝要改 IoEndpoint 接口
//     （借出 mbuf 背书的缓冲），先测出拷贝占多少再决定值不值得改。
//   * **单端口单队列**。和 UdpSocket 一样：单流永远在一个核上，多队列帮不上单流。
//   * **静态邻居，不做 ARP**。对端 MAC 由调用方给。收到 ARP 请求不回，按"不是给我们的"计数。
//   * **UDP 校验和优先交给网卡 offload**，不支持时软件计算。xport 头里的 CRC 只覆盖
//     头部 18 字节，不覆盖载荷，载荷的端到端完整性只能靠 UDP 校验和，所以默认不关。
//   * **发送队列满就丢**。tx_burst 没收下的 mbuf 直接释放并记 send_fail，交给 xport 的
//     丢包恢复——与内核发送缓冲满返回 ENOBUFS 的语义一致。不重试：重试只会把背压
//     藏起来，拥塞控制看不到。
#include <memory>
#include <string>
#include <vector>

#include "xport/io.h"
#include "xport/udp_frame.h"

struct rte_mempool;
struct rte_mbuf;

namespace xport {

// EAL 是进程级的：只能初始化一次，之后所有端口共享。重复调用直接返回第一次的结果。
// eal_args 不含 argv[0]，例如 {"-l", "0", "--no-pci", "--vdev", "net_vhost0,iface=/tmp/s"}。
// 注意 rte_eal_init 失败后进程内不能再试（DPDK 的限制），所以失败要直接退出。
bool DpdkInit(const std::vector<std::string>& eal_args, std::string* err);
// EAL 初始化之后再热插一个设备（rte_dev_probe），参数和 --vdev 后面那串一样，
// 例如 "net_virtio_user0,path=/tmp/s,queues=1"。
// 用途：同一进程里 vhost-user 与 virtio-user 背靠背时，virtio-user 必须等 vhost 已经在
// 监听才能探测——而 EAL 探测 vdev 的顺序不由命令行决定。
bool DpdkProbe(const std::string& devargs, std::string* err);

// 进程退出前调用：释放 hugepage 和 vdev 资源（vhost 的 unix socket 等）。
// 调用前必须先销毁所有 DpdkEndpoint。
void DpdkCleanup();

struct DpdkConfig {
  std::string device;           // ethdev 名：vdev 名（"net_vhost0"）或 PCI 地址
  frame::Mac peer_mac;          // 静态邻居：原型不做 ARP
  std::string local_ip = "10.0.0.1";
  std::string peer_ip = "10.0.0.2";
  u16 local_port = 4433;
  u16 peer_port = 4434;
  u16 rx_desc = 1024;           // 会按网卡能力调整（rte_eth_dev_adjust_nb_rx_tx_desc）
  u16 tx_desc = 1024;
  // mbuf 池大小。至少要盖住 rx 描述符 + tx 描述符 + 两个批量 + 每核缓存，否则 rx 队列
  // 填不满、表现为莫名其妙的收包丢失。2^n − 1 时 rte_mempool 内存最省。
  u32 mbufs = 8191;
  std::size_t burst = 32;       // 一次 rx/tx burst 的最大包数，与 UdpConfig::batch 同义
  bool udp_checksum = true;     // UDP 校验和：发送时填、接收时验（false = 填 0、不验）
  // 网卡（或 virtio 对端）支持 UDP 校验和 offload 时交给它做，不支持就退回软件计算。
  // 发送只填伪头部分和；接收信任 RX_L4_CKSUM_GOOD / NONE，BAD 丢弃计数，UNKNOWN 才软件验。
  bool checksum_offload = true;
  // 零拷贝发送：Transport 直接把报文编进 mbuf（AcquireTx / CommitTx）。false = 一律拷贝，
  // 只用于 A/B 对照
  bool zero_copy_tx = true;
  // 收包中断：空闲时线程可以真正睡下去，来包时被唤醒（不是忙轮询空转一个核）。
  // 需要 PMD 支持（vhost、virtio、mlx5、ice、i40e、ixgbe、iavf、ena、tap 等有；
  // af_xdp、memif、af_packet、null、ring 没有）。默认关：开了以后由调用方决定何时睡，
  // 见 DpdkEndpoint::ArmRxWakeup。
  bool rx_interrupt = false;
  // 报文长度上限（UDP 载荷），与 TransportConfig::mtu 一致，范围 [kMinMtu, kMaxMtu]。
  // 决定 mbuf 数据区大小（巨帧时每个约 9.2 KB）和端口 MTU（报文 + IPv4 20 + UDP 8，
  // 超过 1500 时才去设）。设备的 max_mtu 装不下时 Open 失败。
  std::size_t mtu = kMtu;
};

class DpdkEndpoint final : public IoEndpoint {
 public:
  ~DpdkEndpoint() override;

  // 配置并启动端口。调用前必须先 DpdkInit。
  static std::unique_ptr<DpdkEndpoint> Open(const DpdkConfig& cfg, std::string* err);

  bool Send(Bytes pkt, Time now) override;
  // 攒进 tx 队列，满 burst 自动发；一轮结束必须 FlushSend，否则尾包压在队列里。
  bool SendQueued(Bytes pkt, Time now) override;
  bool FlushSend(Time now) override;
  // 零拷贝发送：借出一个 mbuf 的载荷区（帧头之后），CommitTx 时补帧头、挂进 tx 队列
  MutBytes AcquireTx(std::size_t max_len) override;
  bool CommitTx(std::size_t len, Time now) override;
  std::size_t Recv(Batch* out, Time now) override;
  // 零拷贝：载荷视图直接指向 mbuf，回调返回后才释放
  std::size_t RecvEach(RxSink sink, Time now) override;

  Time Now() override { return MonotonicUs(); }
  bool ok() const override { return started_; }
  const char* last_error() const override { return err_; }

  // 端口链路状态（不阻塞）。vhost 在 virtio 前端连上之前是 down，down 时发出去的包全丢。
  bool LinkUp() const;
  u16 port_id() const { return port_; }
  const frame::Mac& local_mac() const { return addr_.src_mac; }
  // 同进程里两个端口互连时，要两端都 Open 之后才知道对方的 MAC
  void SetPeerMac(const frame::Mac& m) { addr_.dst_mac = m; }

  // DPDK 后端特有的计数。IoEndpoint 里的 *_syscalls() 在这里恒为 0——这正是要测的东西，
  // 不把 burst 次数冒充成 syscall 次数。
  u64 rx_bursts() const { return rx_bursts_; }
  u64 tx_bursts() const { return tx_bursts_; }
  u64 tx_nombuf() const { return tx_nombuf_; }      // mbuf 池耗尽，发送端本地丢弃
  u64 rx_filtered() const { return rx_filtered_; }  // 不是给我们的（ARP、别的端口、分片……）
  u64 rx_malformed() const { return rx_malformed_; }
  u64 rx_bad_csum() const { return rx_bad_csum_; }
  // 实际生效的 offload（配置要求 + 设备能力都满足才为 true），用于如实报告
  bool tx_csum_offload() const { return tx_csum_offload_; }
  bool rx_csum_offload() const { return rx_csum_offload_; }
  u64 rx_csum_trusted() const { return rx_csum_trusted_; }  // 凭 offload 标志免于软件校验的包

  // ---- 收包中断（DpdkConfig::rx_interrupt）----
  // 与 xport 的 Poller 配合使用，和 UdpSocket::native_handle() 的地位相同：
  //   poller->Add(ep->rx_wakeup_fd());
  //   没事可做时：if (ep->ArmRxWakeup()) poller->WaitUntil(截止时刻, now, spin_us);
  //              ep->DisarmRxWakeup();
  // 中断只用来"叫醒"，收包仍然走 Recv / RecvEach。
  //
  // 队列中断 fd；-1 表示没开或设备不支持。第一次调用时才取（vhost 要等对端连上才有）。
  long long rx_wakeup_fd();
  // 睡前调用：开中断。开完会再收一次——最后一次轮询到开中断之间到达的包不会触发中断，
  // 不补这一次就要白等到截止时刻。补收到包时返回 false（包留给下一次 Recv，这轮别睡）。
  bool ArmRxWakeup();
  // 醒后调用：关中断、把 eventfd 读空（不读空的话 fd 一直可读，下次一睡就醒）。
  void DisarmRxWakeup();
  u64 rx_arms() const { return rx_arms_; }              // 成功开中断准备睡的次数
  u64 rx_arm_aborts() const { return rx_arm_aborts_; }  // 开中断后补收到包、放弃睡眠的次数
  void ResetCounters() override;

 private:
  DpdkEndpoint() = default;
  // 申请 mbuf、编码一帧、挂进 tx 队列。失败已计数。
  bool Enqueue(Bytes pkt);
  bool FinishFrame(rte_mbuf* m, std::size_t payload_len);
  template <class Deliver>
  std::size_t RecvImpl(Deliver&& deliver);

  u16 port_ = 0;
  bool configured_ = false;  // 析构时据此决定要不要 close：失败路径上可能只走到一半
  bool started_ = false;
  rte_mempool* pool_ = nullptr;
  frame::Addr addr_;          // 发送方向的地址（src = 本端，dst = 对端）
  bool udp_checksum_ = true;
  bool tx_csum_offload_ = false;
  bool rx_csum_offload_ = false;
  std::size_t burst_ = 32;
  std::size_t mtu_ = kMtu;
  u16 ip_id_ = 0;

  std::vector<rte_mbuf*> txq_;  // 待发队列，容量 = burst_
  rte_mbuf* pending_tx_ = nullptr;  // AcquireTx 借出、还没 CommitTx 的那个
  bool zero_copy_tx_ = true;
  void DrainVhostKick();
  bool rx_intr_ = false;       // 配置要求开收包中断
  bool is_vhost_ = false;      // net_vhost 驱动：中断 fd 是代理 epoll，要另外读空对端的 kickfd
  int vhost_kickfd_ = -1;      // 已设成非阻塞的那个 kickfd（对端重连会换）
  bool rx_armed_ = false;      // 当前中断已开（ArmRxWakeup 成功、还没 Disarm）
  long long wake_fd_ = -1;
  std::size_t rxv_pending_ = 0;  // ArmRxWakeup 补收到、还没交付的包（在 rxv_ 前部）
  std::size_t qcount_ = 0;
  std::vector<rte_mbuf*> rxv_;  // rx_burst 的落地数组
  std::vector<u8> scratch_;     // 多段 mbuf 线性化用（单段时不用）

  u64 rx_bursts_ = 0;
  u64 tx_bursts_ = 0;
  u64 tx_nombuf_ = 0;
  u64 rx_filtered_ = 0;
  u64 rx_malformed_ = 0;
  u64 rx_bad_csum_ = 0;
  u64 rx_csum_trusted_ = 0;
  u64 rx_arms_ = 0;
  u64 rx_arm_aborts_ = 0;
  char err_[160] = {};
};

}  // namespace xport
