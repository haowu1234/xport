#include "xport/dpdk.h"

#include <rte_eal.h>
#include <rte_dev.h>
#include <rte_errno.h>
#include <rte_ethdev.h>
#include <rte_lcore.h>
#include <rte_mbuf.h>
#include <rte_mempool.h>
#ifdef XPORT_DPDK_NET_VHOST
#include <rte_eth_vhost.h>
#include <rte_vhost.h>
#endif

#include <cstdio>
#include <algorithm>
#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <unistd.h>

namespace xport {

namespace {

// EAL 状态是进程级的。失败后 DPDK 不允许同一进程再 init，所以把第一次的结果记下来。
bool g_eal_tried = false;
bool g_eal_ok = false;
std::string g_eal_err;

std::string RteErr(int rc) { return rte_strerror(rc < 0 ? -rc : rc); }

}  // namespace

bool DpdkInit(const std::vector<std::string>& eal_args, std::string* err) {
  if (g_eal_tried) {
    if (!g_eal_ok && err) *err = g_eal_err;
    return g_eal_ok;
  }
  g_eal_tried = true;

  // rte_eal_init 会重排 argv、并可能在进程生命周期内持有其中的指针，存储必须常驻
  static std::vector<std::string> store;
  static std::vector<char*> argv;
  store.clear();
  store.emplace_back("xport");
  store.insert(store.end(), eal_args.begin(), eal_args.end());
  argv.clear();
  for (auto& s : store) argv.push_back(s.data());
  argv.push_back(nullptr);

  if (rte_eal_init(int(store.size()), argv.data()) < 0) {
    g_eal_err = "rte_eal_init 失败: " + RteErr(rte_errno) +
                "（常见原因：没有 hugepage、不是 root、--file-prefix 与其它 DPDK 进程冲突）";
    if (err) *err = g_eal_err;
    return false;
  }
  g_eal_ok = true;
  return true;
}

bool DpdkProbe(const std::string& devargs, std::string* err) {
  if (!g_eal_ok) {
    if (err) *err = "EAL 未初始化：先调用 DpdkInit";
    return false;
  }
  const int rc = rte_dev_probe(devargs.c_str());
  if (rc != 0) {
    if (err) *err = "rte_dev_probe(" + devargs + ") 失败: " + RteErr(rc);
    return false;
  }
  return true;
}

void DpdkCleanup() {
  if (g_eal_ok) rte_eal_cleanup();
  g_eal_ok = false;
}

DpdkEndpoint::~DpdkEndpoint() {
  if (pending_tx_) rte_pktmbuf_free(pending_tx_);
  if (rxv_pending_ > 0) rte_pktmbuf_free_bulk(rxv_.data(), unsigned(rxv_pending_));
  if (rx_armed_) rte_eth_dev_rx_intr_disable(port_, 0);
  if (qcount_ > 0) rte_pktmbuf_free_bulk(txq_.data(), unsigned(qcount_));
  if (started_) rte_eth_dev_stop(port_);
  if (configured_) rte_eth_dev_close(port_);
  // 池要在端口关掉之后才能释放：rx 描述符里还挂着池里的 mbuf
  if (pool_) rte_mempool_free(pool_);
}

std::unique_ptr<DpdkEndpoint> DpdkEndpoint::Open(const DpdkConfig& cfg, std::string* err) {
  const auto fail = [err](const std::string& m) {
    if (err) *err = m;
    return std::unique_ptr<DpdkEndpoint>();
  };
  if (!g_eal_ok) return fail("EAL 未初始化：先调用 DpdkInit");
  if (cfg.burst == 0 || cfg.burst > 512) return fail("burst 必须在 1..512");

  auto self = std::unique_ptr<DpdkEndpoint>(new DpdkEndpoint());
  self->burst_ = cfg.burst;
  self->udp_checksum_ = cfg.udp_checksum;
  self->zero_copy_tx_ = cfg.zero_copy_tx;
  self->rx_intr_ = cfg.rx_interrupt;
  self->mtu_ = std::clamp<std::size_t>(cfg.mtu, kMinMtu, kMaxMtu);

  if (!frame::ParseIpv4(cfg.local_ip.c_str(), &self->addr_.src_ip)) {
    return fail("local_ip 非法: " + cfg.local_ip);
  }
  if (!frame::ParseIpv4(cfg.peer_ip.c_str(), &self->addr_.dst_ip)) {
    return fail("peer_ip 非法: " + cfg.peer_ip);
  }
  self->addr_.src_port = cfg.local_port;
  self->addr_.dst_port = cfg.peer_port;
  self->addr_.dst_mac = cfg.peer_mac;

  u16 port = 0;
  if (rte_eth_dev_get_port_by_name(cfg.device.c_str(), &port) != 0) {
    return fail("找不到 ethdev: " + cfg.device +
                "（vdev 要写进 EAL 参数 --vdev；PCI 网卡要先绑定到 vfio-pci）");
  }
  self->port_ = port;

  rte_eth_dev_info info;
  int rc = rte_eth_dev_info_get(port, &info);
  if (rc != 0) return fail("读设备信息失败: " + RteErr(rc));
  self->is_vhost_ = info.driver_name != nullptr && std::strcmp(info.driver_name, "net_vhost") == 0;

  // 不开 RSS（单队列）。只按设备能力开 UDP 校验和 offload；IPv4 头校验和只有 20 字节，
  // 软件算几纳秒，vhost / virtio 也都不提供，不值得多一条分支。
  rte_eth_conf conf;
  std::memset(&conf, 0, sizeof conf);
  if (cfg.udp_checksum && cfg.checksum_offload) {
    if (info.tx_offload_capa & RTE_ETH_TX_OFFLOAD_UDP_CKSUM) {
      conf.txmode.offloads |= RTE_ETH_TX_OFFLOAD_UDP_CKSUM;
      self->tx_csum_offload_ = true;
    }
    if (info.rx_offload_capa & RTE_ETH_RX_OFFLOAD_UDP_CKSUM) {
      conf.rxmode.offloads |= RTE_ETH_RX_OFFLOAD_UDP_CKSUM;
      self->rx_csum_offload_ = true;
    }
  }
  // 端口 MTU 是 IP 层的（不含以太网头）：报文 + IPv4 20 + UDP 8。只在超过以太网默认的 1500
  // 时才设——设得比 1500 小会把这个端口上别的流量也挡掉，没必要
  const u32 ip_mtu = u32(self->mtu_ + frame::kIpv4Len + frame::kUdpLen);
  if (ip_mtu > RTE_ETHER_MTU) {
    if (ip_mtu > info.max_mtu) {
      return fail("设备最大 MTU " + std::to_string(info.max_mtu) + " 装不下 " +
                  std::to_string(ip_mtu) + "（xport 报文 " + std::to_string(self->mtu_) + " B）");
    }
    conf.rxmode.mtu = ip_mtu;
  }
  // 收包中断要在 configure 时声明；不支持的 PMD 会在 configure / start 时报错
  if (cfg.rx_interrupt) conf.intr_conf.rxq = 1;
  rc = rte_eth_dev_configure(port, 1, 1, &conf);
  if (rc != 0) return fail("rte_eth_dev_configure 失败: " + RteErr(rc));
  self->configured_ = true;

  u16 nrx = cfg.rx_desc, ntx = cfg.tx_desc;
  rc = rte_eth_dev_adjust_nb_rx_tx_desc(port, &nrx, &ntx);
  if (rc != 0) return fail("调整描述符数失败: " + RteErr(rc));

  // vdev 没有 NUMA 归属（返回 SOCKET_ID_ANY），按当前核所在的节点分配
  int socket = rte_eth_dev_socket_id(port);
  if (socket < 0) socket = int(rte_socket_id());

  char name[RTE_MEMPOOL_NAMESIZE];
  std::snprintf(name, sizeof name, "xport_p%u", unsigned(port));
  // 数据区装得下一整帧（单段 mbuf，收发都不用拼链），再留 64 字节给驱动自己的前缀：virtio 按
  // "以太网头 14 + VLAN 4 + virtio-net 头 12 + MTU"校验（virtio_ethdev.c:2258），只按 42 字节
  // 帧头算会少 16 字节，rx 队列建不起来。默认 MTU 下就是 DPDK 的默认值
  const std::size_t room = std::max<std::size_t>(RTE_MBUF_DEFAULT_DATAROOM,
                                                 frame::kHeaderLen + self->mtu_ + 64);
  self->pool_ = rte_pktmbuf_pool_create(name, cfg.mbufs, /*cache=*/256, /*priv=*/0,
                                        u16(RTE_PKTMBUF_HEADROOM + room), socket);
  if (!self->pool_) return fail("mbuf 池创建失败: " + RteErr(rte_errno) + "（hugepage 够不够？）");

  rc = rte_eth_rx_queue_setup(port, 0, nrx, unsigned(socket), nullptr, self->pool_);
  if (rc != 0) return fail("rx 队列创建失败: " + RteErr(rc));
  rc = rte_eth_tx_queue_setup(port, 0, ntx, unsigned(socket), nullptr);
  if (rc != 0) return fail("tx 队列创建失败: " + RteErr(rc));

  rc = rte_eth_dev_start(port);
  if (rc != 0) return fail("端口启动失败: " + RteErr(rc));
  self->started_ = true;

  rte_ether_addr mac;
  rc = rte_eth_macaddr_get(port, &mac);
  if (rc != 0) return fail("读 MAC 失败: " + RteErr(rc));
  std::memcpy(self->addr_.src_mac.b, mac.addr_bytes, 6);

  self->txq_.assign(self->burst_, nullptr);
  self->rxv_.assign(self->burst_, nullptr);
  // 多段 mbuf（巨帧、或某些 PMD 的 scatter rx）要先线性化。9 KB 覆盖巨帧，
  // 更大的按畸形包丢弃并计数，不静默截断。
  self->scratch_.resize(std::max<std::size_t>(9216, frame::kHeaderLen + self->mtu_));
  return self;
}

bool DpdkEndpoint::LinkUp() const {
  rte_eth_link link;
  std::memset(&link, 0, sizeof link);
  return rte_eth_link_get_nowait(port_, &link) == 0 && link.link_status == RTE_ETH_LINK_UP;
}

// 补 Eth / IPv4 / UDP 头和 offload 标志，挂进 tx 队列。载荷已经在 mbuf 的 kHeaderLen 处，
// mbuf 的数据长度正好是整帧。失败时释放 mbuf 并计数。
bool DpdkEndpoint::FinishFrame(rte_mbuf* m, std::size_t payload_len) {
  const frame::UdpCsum mode = !udp_checksum_     ? frame::UdpCsum::kNone
                              : tx_csum_offload_ ? frame::UdpCsum::kPseudoHeader
                                                 : frame::UdpCsum::kFull;
  const std::size_t need = frame::kHeaderLen + payload_len;
  const std::size_t n = frame::EncodeInPlace(addr_, payload_len, ip_id_++, mode,
                                             MutBytes(rte_pktmbuf_mtod(m, u8*), need));
  if (n != need) {  // 只可能是长度越界，调用方已经挡住；兜底防静默发出半帧
    rte_pktmbuf_free(m);
    ++send_fail_;
    std::snprintf(err_, sizeof err_, "帧编码失败（%zu B）", payload_len);
    return false;
  }
  if (mode == frame::UdpCsum::kPseudoHeader) {
    // 网卡要靠 l2_len / l3_len 找到 UDP 头。RTE_MBUF_F_TX_IPV4 必须带上（UDP offload 的前提），
    // 但不带 RTE_MBUF_F_TX_IP_CKSUM：IP 头校验和已经软件算好
    m->l2_len = frame::kEthLen;
    m->l3_len = frame::kIpv4Len;
    m->ol_flags |= RTE_MBUF_F_TX_IPV4 | RTE_MBUF_F_TX_UDP_CKSUM;
  }
  txq_[qcount_++] = m;
  return true;
}

bool DpdkEndpoint::Enqueue(Bytes pkt) {
  rte_mbuf* m = rte_pktmbuf_alloc(pool_);
  if (m == nullptr) {
    // 池耗尽：通常意味着对端不收、tx 描述符全被占着。和发送缓冲满同性质
    ++tx_nombuf_;
    ++send_fail_;
    return false;
  }
  const std::size_t need = frame::kHeaderLen + pkt.size();
  char* p = need <= 0xFFFF ? rte_pktmbuf_append(m, u16(need)) : nullptr;
  if (p == nullptr) {
    rte_pktmbuf_free(m);
    ++send_fail_;
    std::snprintf(err_, sizeof err_, "报文 %zu B 超出 mbuf 容量", pkt.size());
    return false;
  }
  // 拷贝路径：报文从调用方的缓冲拷进 mbuf。零拷贝路径（AcquireTx）没有这一步
  if (!pkt.empty()) std::memcpy(p + frame::kHeaderLen, pkt.data(), pkt.size());
  return FinishFrame(m, pkt.size());
}

MutBytes DpdkEndpoint::AcquireTx(std::size_t max_len) {
  if (!zero_copy_tx_ || pending_tx_ != nullptr) return {};  // 契约：同一时刻只借一块
  rte_mbuf* m = rte_pktmbuf_alloc(pool_);
  if (m == nullptr) return {};  // 调用方会改走 SendQueued，池耗尽在那里计数
  // 先按上限把整帧空间 append 出来，CommitTx 时再截到实际长度
  const std::size_t need = frame::kHeaderLen + max_len;
  char* p = need <= 0xFFFF ? rte_pktmbuf_append(m, u16(need)) : nullptr;
  if (p == nullptr) {
    rte_pktmbuf_free(m);
    return {};
  }
  pending_tx_ = m;
  return MutBytes(reinterpret_cast<u8*>(p) + frame::kHeaderLen, max_len);
}

bool DpdkEndpoint::CommitTx(std::size_t len, Time now) {
  rte_mbuf* m = pending_tx_;
  pending_tx_ = nullptr;
  if (m == nullptr) return false;
  if (len == 0) {  // 放弃：归还
    rte_pktmbuf_free(m);
    return true;
  }
  const std::size_t room = std::size_t(m->data_len) - frame::kHeaderLen;
  if (len > room) {  // 调用方写超了借出的长度：不发半帧
    rte_pktmbuf_free(m);
    ++send_fail_;
    std::snprintf(err_, sizeof err_, "CommitTx 长度 %zu 超过借出的 %zu", len, room);
    return false;
  }
  if (len < room) rte_pktmbuf_trim(m, u16(room - len));
  if (!FinishFrame(m, len)) return false;
  if (qcount_ >= burst_) return FlushSend(now);
  return true;
}

bool DpdkEndpoint::SendQueued(Bytes pkt, Time now) {
  if (!Enqueue(pkt)) return false;
  if (qcount_ >= burst_) return FlushSend(now);
  return true;
}

bool DpdkEndpoint::Send(Bytes pkt, Time now) {
  // 立即发：连同队列里已排着的一起发出去，保持报文顺序
  if (!Enqueue(pkt)) return false;
  return FlushSend(now);
}

bool DpdkEndpoint::FlushSend(Time /*now*/) {
  if (qcount_ == 0) return true;
  ++tx_bursts_;
  const u16 done = rte_eth_tx_burst(port_, 0, txq_.data(), u16(qcount_));
  sent_ += done;
  if (done < qcount_) {
    // 没被收下的由我们负责释放——tx_burst 只接管它返回的那几个。
    // 漏掉这一步的表现是 mbuf 池慢慢耗尽，最后 tx_nombuf 暴涨、吞吐归零。
    const unsigned left = unsigned(qcount_ - done);
    rte_pktmbuf_free_bulk(txq_.data() + done, left);
    send_fail_ += left;
  }
  const bool all = done == qcount_;
  qcount_ = 0;
  return all;
}

// Recv 与 RecvEach 共用的收包循环：过滤、校验、计数都在这里，只有"怎么交付"不同。
// deliver 拿到的载荷视图指向 mbuf（多段时指向 scratch_），在 mbuf 释放之前有效。
template <class Deliver>
std::size_t DpdkEndpoint::RecvImpl(Deliver&& deliver) {
  ++poll_calls_;
  u16 got = 0;
  if (rxv_pending_ > 0) {  // ArmRxWakeup 补收到的包已经在 rxv_ 里
    got = u16(rxv_pending_);
    rxv_pending_ = 0;
  } else {
    ++rx_bursts_;
    got = rte_eth_rx_burst(port_, 0, rxv_.data(), u16(burst_));
  }
  if (got == 0) {
    ++empty_polls_;
    return 0;
  }

  std::size_t n = 0;
  for (u16 i = 0; i < got; ++i) {
    rte_mbuf* m = rxv_[i];
    Bytes f;
    if (m->nb_segs == 1) {
      f = Bytes(rte_pktmbuf_mtod(m, const u8*), m->data_len);
    } else {
      if (m->pkt_len > scratch_.size()) {
        ++rx_malformed_;
        continue;
      }
      // 单段时 rte_pktmbuf_read 直接返回 mbuf 内指针；多段时才真的拷进 scratch_
      const void* d = rte_pktmbuf_read(m, 0, m->pkt_len, scratch_.data());
      if (d == nullptr) {
        ++rx_malformed_;
        continue;
      }
      f = Bytes(static_cast<const u8*>(d), m->pkt_len);
    }

    // 开了 rx offload 时看网卡的结论：GOOD = 已验过；NONE = 校验和字段没算完，但数据完整性
    // 已由对端保证（virtio 的 NEEDS_CSUM，此时字段里只是伪头部分和，软件验反而会误判）；
    // BAD 直接丢；UNKNOWN 才自己验。
    bool verify = udp_checksum_;
    if (rx_csum_offload_) {
      const u64 l4 = m->ol_flags & RTE_MBUF_F_RX_L4_CKSUM_MASK;
      if (l4 == RTE_MBUF_F_RX_L4_CKSUM_BAD) {
        ++rx_bad_csum_;
        continue;
      }
      if (l4 == RTE_MBUF_F_RX_L4_CKSUM_GOOD || l4 == RTE_MBUF_F_RX_L4_CKSUM_NONE) {
        verify = false;
        ++rx_csum_trusted_;
      }
    }
    Bytes payload;
    const frame::Verdict v = frame::Decode(f, addr_.src_ip, addr_.src_port, verify, &payload);
    switch (v) {
      case frame::Verdict::kOk:
        break;
      case frame::Verdict::kNotIpv4:
      case frame::Verdict::kNotUdp:
      case frame::Verdict::kNotForUs:
      case frame::Verdict::kFragment:
        ++rx_filtered_;
        continue;
      case frame::Verdict::kBadUdpChecksum:
        ++rx_bad_csum_;
        continue;
      default:
        ++rx_malformed_;
        continue;
    }
    if (payload.empty()) continue;  // 0 长度报文对协议无意义，与 UdpSocket 一致

    deliver(n, payload);
    ++n;
    ++recv_;
  }
  rte_pktmbuf_free_bulk(rxv_.data(), got);
  if (n == 0) ++empty_polls_;
  return n;
}

std::size_t DpdkEndpoint::Recv(Batch* out, Time now) {
  return RecvImpl(
      [out, now](std::size_t n, Bytes payload) {
        if (out->size() < n + 1) out->emplace_back();
        // 拷贝路径：mbuf → vector。容量够时 assign 不重新分配
        (*out)[n].data.assign(payload.begin(), payload.end());
        (*out)[n].at = now;
      });
}

std::size_t DpdkEndpoint::RecvEach(RxSink sink, Time now) {
  // 零拷贝路径：直接把 mbuf 里的载荷交给回调（Transport::OnPacket），回调返回后才释放 mbuf
  return RecvImpl([sink, now](std::size_t, Bytes payload) { sink.fn(sink.ctx, payload, now); });
}

long long DpdkEndpoint::rx_wakeup_fd() {
  if (!rx_intr_) return -1;
#ifndef XPORT_DPDK_NET_VHOST
  // 读不空 kickfd 的话 vhost 的中断 fd 一直可读，"睡"等于空转：如实报告不支持
  if (is_vhost_) return -1;
#endif
  if (wake_fd_ < 0) {
    const int fd = rte_eth_dev_rx_intr_ctl_q_get_fd(port_, 0);
    if (fd < 0) return -1;
    // 自己读空 eventfd 时不能阻塞
    const int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    wake_fd_ = fd;
  }
  return wake_fd_;
}

bool DpdkEndpoint::ArmRxWakeup() {
  if (!rx_intr_ || rx_armed_ || rxv_pending_ > 0) return false;
  if (rte_eth_dev_rx_intr_enable(port_, 0) != 0) return false;
  ++rx_bursts_;
  const u16 got = rte_eth_rx_burst(port_, 0, rxv_.data(), u16(burst_));
  if (got > 0) {
    rxv_pending_ = got;
    rte_eth_dev_rx_intr_disable(port_, 0);
    ++rx_arm_aborts_;
    return false;
  }
  rx_armed_ = true;
  ++rx_arms_;
  return true;
}

void DpdkEndpoint::DisarmRxWakeup() {
  if (!rx_armed_) return;
  rx_armed_ = false;
  rte_eth_dev_rx_intr_disable(port_, 0);
  if (is_vhost_) {
    DrainVhostKick();
  } else if (wake_fd_ >= 0) {
    u64 v;
    // eventfd：读一次就清零（virtio-user 给的是 callfd，真网卡给的是 VFIO 的 eventfd）
    while (::read(int(wake_fd_), &v, sizeof v) == ssize_t(sizeof v)) {
    }
  }
}

// vhost 驱动的队列中断 fd 是一个代理 epoll，里面挂着对端（virtio）的 kick eventfd。
// DPDK 26.11 的 vhost 库和驱动都不读这个 eventfd，EAL 也因为 efd_counter_size = 0 不读，
// 于是对端 kick 过一次之后它就永远可读，"睡"会立刻醒——实测空闲时 3 秒被"叫醒" 386 万次、
// CPU 仍是 100%。这里自己把它读空。本端 rxq 0 对应对端 txq 0，即 vring 1
// （与驱动 eth_rxq_intr_enable 里的 (qid << 1) + 1 一致）。
void DpdkEndpoint::DrainVhostKick() {
#ifdef XPORT_DPDK_NET_VHOST
  const int vid = rte_eth_vhost_get_vid_from_port_id(port_);
  if (vid < 0) return;
  rte_vhost_vring vr;
  if (rte_vhost_get_vhost_vring(vid, 1, &vr) != 0 || vr.kickfd < 0) return;
  if (vr.kickfd != vhost_kickfd_) {  // 对端重连会换 fd：重新设非阻塞
    const int fl = fcntl(vr.kickfd, F_GETFL, 0);
    if (fl >= 0) fcntl(vr.kickfd, F_SETFL, fl | O_NONBLOCK);
    vhost_kickfd_ = vr.kickfd;
  }
  u64 v;
  while (::read(vr.kickfd, &v, sizeof v) == ssize_t(sizeof v)) {
  }
#endif
}

void DpdkEndpoint::ResetCounters() {
  IoEndpoint::ResetCounters();
  rx_bursts_ = tx_bursts_ = tx_nombuf_ = 0;
  rx_filtered_ = rx_malformed_ = rx_bad_csum_ = rx_csum_trusted_ = 0;
  rx_arms_ = rx_arm_aborts_ = 0;
}

}  // namespace xport
