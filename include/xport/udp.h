#pragma once
// 真实 UDP socket 后端（Winsock / BSD socket 双平台）。
//
// 这里有意只做**单个 socket、单个线程、非阻塞轮询**：
//   * 单流永远落在一个核上（SO_REUSEPORT 按四元组哈希），多线程帮不上单流；
//   * 轮询（而不是阻塞/中断）才能测出协议栈本身的成本，不被唤醒延迟污染。
//
// 平台差异都收在本文件里，上层只看到 IoEndpoint：
//   * Windows 必须关掉 SIO_UDP_CONNRESET，否则 ICMP 端口不可达会变成
//     WSAECONNRESET，而 UDP 本应无连接状态；
//   * Windows 的 SO_RCVBUF 会被静默截断，必须回读实际值并如实报告；
//   * Linux 的 SO_RCVBUF 内核会翻倍（一份用于簿记），回读值才是真实可用量。
#include <memory>
#include <string>

#include "xport/io.h"

namespace xport {

struct UdpConfig {
  std::string bind_addr = "127.0.0.1";  // 只绑回环：不触发防火墙，也不过网卡
  u16 bind_port = 0;                    // 0 = 让系统分配
  std::string peer_addr = "127.0.0.1";
  u16 peer_port = 0;
  int rcvbuf_bytes = 4 << 20;
  int sndbuf_bytes = 4 << 20;
  std::size_t batch = 32;  // 一次批量收发最多多少个报文；上限 64（单次批量 syscall 的上限）
  // 单个报文的最大长度：批量收发缓冲按它切槽位。用巨帧（TransportConfig::mtu > kMtu）时
  // 设成同样的值；比它大的报文在批量收包路径上会被截断、随后被协议层当成坏包丢掉。
  std::size_t max_datagram = kMtu;
  // 批量收发（Linux sendmmsg / macOS sendmsg_x）。平台不支持或运行时探测失败会自动
  // 回退到逐包路径，所以打开它是安全的。设 false 可做 A/B 对照。
  bool use_batch = true;
};

class UdpSocket final : public IoEndpoint {
 public:
  ~UdpSocket() override;

  // 只 bind（peer_port 为 0 时不 connect）。回环测试需要先拿到两端的实际端口。
  static std::unique_ptr<UdpSocket> Open(const UdpConfig& cfg, std::string* err);
  // 绑定对端地址。UDP 的 connect 只是给内核记住五元组，不做握手、不产生报文，
  // 但能省掉每次 sendto 的地址解析，也顺带过滤掉其它来源的包。
  bool Connect(const std::string& addr, u16 port, std::string* err);

  bool Send(Bytes pkt, Time now) override;
  bool Send(Bytes pkt) { return Send(pkt, MonotonicUs()); }  // 便利重载
  std::size_t Recv(Batch* out, Time now) override;
  std::size_t RecvEach(RxSink sink, Time now) override;  // 零拷贝：视图指向批量落地缓冲

  // 把报文排进发送队列，攒满一批再发。队列满时自动 Flush。
  // 批量不可用时退化为直接 Send，语义与 Send 完全一致。
  bool SendQueued(Bytes pkt, Time now) override;
  // 把队列里剩下的报文发出去。Tick 末尾或一轮发送结束时必须调用，
  // 否则尾部报文会一直压在队列里——这是批量化最容易踩的坑。
  // 返回后队列一定为空：内核没收下的（发送缓冲满）就地丢弃、每包记一次 send_fail，
  // 和 Send 一样当作链路丢包，不重试。返回 false 表示这一批有报文被丢弃。
  bool Flush(Time now);
  bool FlushSend(Time now) override { return Flush(now); }
  // 零拷贝发送：借出批量发送缓冲里的下一个槽位，调用方直接把报文写进去。
  // 批量不可用或队列已满时借不到（返回空），调用方走 SendQueued。
  MutBytes AcquireTx(std::size_t max_len) override;
  bool CommitTx(std::size_t len, Time now) override;
  std::size_t queued() const { return qcount_; }

  // 实际生效的批量后端名（"sendmsg_x" / "recvmmsg" / "single"），用于如实报告
  const char* batch_backend() const;
  bool batch_enabled() const;
  Time Now() override { return MonotonicUs(); }
  bool ok() const override { return fd_ >= 0; }
  const char* last_error() const override { return err_; }

  u16 bound_port() const { return bound_port_; }
  // 底层 socket 句柄（POSIX fd / Windows SOCKET），用于注册进 Poller 或外部事件循环
  // （libevent、asio、libuv……）。只用来等可读事件；读写仍然走 Recv / Send。
  long long native_handle() const { return fd_; }
  // 内核实际给到的缓冲（回读值），用于如实报告——申请值经常被截断
  int actual_rcvbuf() const { return actual_rcvbuf_; }
  int actual_sndbuf() const { return actual_sndbuf_; }

 private:
  UdpSocket() = default;
  template <class Deliver>
  std::size_t RecvImpl(Deliver&& deliver);

  long long fd_ = -1;
  u16 bound_port_ = 0;
  int actual_rcvbuf_ = 0;
  int actual_sndbuf_ = 0;
  std::size_t batch_ = 32;
  std::size_t slot_ = kMtu;  // 批量缓冲每个槽位的字节数（= max_datagram，钳在 [kMinMtu, kMaxMtu]）
  bool want_batch_ = true;
  std::vector<u8> rxbuf_;  // 复用的单包接收缓冲

  // 批量收发用的常驻缓冲：一次性按 batch × slot_ 分配，收发热路径零 malloc。
  std::vector<u8> txpool_;   // 发送队列的报文内容，按 slot_ 跨步切片
  std::vector<u8> rxpool_;   // 接收批量的落地缓冲，同样按 slot_ 切片
  std::vector<std::size_t> txlen_;  // 队列中各报文的长度
  std::size_t qcount_ = 0;          // 当前排队的报文数
  bool tx_lent_ = false;            // AcquireTx 借出了槽位 qcount_，还没 CommitTx
  char err_[128] = {};
};

}  // namespace xport
