#pragma once
// IO 端点抽象。
//
// 设计上刻意按「**完成批量**」定义接口，而不是按 recvmmsg 的 syscall 语义：
//   * Linux 的 recvmmsg 一次 syscall 收 N 个报文；
//   * Windows 的 GetQueuedCompletionStatusEx 一次调用取 N 个完成，
//     但每个报文背后仍然各自一次 WSARecvMsg（IOCP 预投模型）。
// 如果按"一次调用 = 一次 syscall"来设计，两个平台的语义就对不上，
// 移植时上层必须重写——所以这里只承诺"一次调用拿回一批已到达的报文"。
//
// 另一个约束：Send 必须允许失败。真实 socket 会因发送缓冲满、路由缺失而失败，
// 这不是异常而是正常的丢包源，上层应当把它当作"链路上丢了"交给丢包恢复（PTO / 重传）处理。
#include <vector>

#include "xport/types.h"

namespace xport {

// 零拷贝接收的回调。pkt 指向后端内部缓冲（DPDK 的 mbuf、批量收包的落地缓冲），只在回调
// 期间有效——要留着就自己拷。用函数指针而不是 std::function：每包一次调用，不能有分配。
struct RxSink {
  void* ctx = nullptr;
  void (*fn)(void* ctx, Bytes pkt, Time at) = nullptr;
};

struct Datagram {
  std::vector<u8> data;
  Time at = 0;  // 到达时刻（微秒，单调时钟）；批量收包时同一批可共享同一时刻
};

// 复用的接收缓冲：避免每个报文一次分配。
using Batch = std::vector<Datagram>;

class IoEndpoint {
 public:
  virtual ~IoEndpoint() = default;

  // 发送一个已编码好的报文。返回 false 表示本地丢弃。
  // now 必须由调用方显式传入，不能让端点自己"记住当前时间"——
  // 仿真里时间是虚拟的、由驱动方推进，端点缓存一份就必然与协议看到的时间不一致
  // （这个错误的表现是所有包的时间戳都停在 0，超时定时器立刻成批触发）。
  virtual bool Send(Bytes pkt, Time now) = 0;

  // 排队发送：允许后端把多个报文攒成一批、用一次 syscall 发出去。
  // 默认实现直接转发给 Send——不支持批量的后端（仿真器、Windows）什么都不用改。
  // 调用方发完一轮后**必须** FlushSend()，否则尾部报文会一直压在队列里。
  virtual bool SendQueued(Bytes pkt, Time now) { return Send(pkt, now); }
  // 把排队的报文发出去。没有队列的后端是空操作。
  virtual bool FlushSend(Time /*now*/) { return true; }

  // 零拷贝发送：借一块至少 max_len 字节的可写缓冲，调用方把整个报文直接写进去，
  // 再 CommitTx(len) 发出（等价于对这份报文调 SendQueued；len = 0 表示放弃、归还缓冲）。
  // 返回空 span 表示借不到（不支持、池耗尽、队列满），调用方自己准备缓冲走 SendQueued。
  // 同一时刻最多借出一块：CommitTx 之前不能再 AcquireTx，也不能调 Send* / FlushSend。
  // 默认实现返回空——不支持零拷贝的后端（仿真器）什么都不用改。
  virtual MutBytes AcquireTx(std::size_t /*max_len*/) { return {}; }
  virtual bool CommitTx(std::size_t /*len*/, Time /*now*/) { return false; }

  // 收取一批已到达的报文，返回条数；无数据时返回 0（**非阻塞**）。
  // out 会被复用：调用方通常预分配好容量，实现只覆盖 data 的内容。
  virtual std::size_t Recv(Batch* out, Time now) = 0;

  // 零拷贝接收：收一批报文，逐个交给 sink，返回条数（语义同 Recv：非阻塞，0 = 暂无数据）。
  // 默认实现走 Recv，多一次拷贝；能借出内部缓冲的后端（DPDK、批量 UDP）覆盖它省掉这次拷贝。
  // Transport::PollRecv 用的就是它。
  virtual std::size_t RecvEach(RxSink sink, Time now) {
    const std::size_t n = Recv(&rx_scratch_, now);
    for (std::size_t i = 0; i < n; ++i) {
      sink.fn(sink.ctx, Bytes(rx_scratch_[i].data), rx_scratch_[i].at);
    }
    return n;
  }

  // 单调时钟（微秒）。仿真后端返回虚拟时间，真实后端返回硬件时钟。
  virtual Time Now() = 0;

  virtual bool ok() const = 0;
  virtual const char* last_error() const { return ""; }

  u64 sent() const { return sent_; }
  u64 recv() const { return recv_; }
  u64 send_fail() const { return send_fail_; }
  u64 recv_dropped() const { return recv_dropped_; }
  // 系统调用次数。这是真实后端最值钱的指标：每包成本几乎完全由它决定，
  // 而它又直接对应"单核能跑多少 pps"。批量收发的收益必须在这里体现。
  u64 send_syscalls() const { return send_syscalls_; }
  u64 recv_syscalls() const { return recv_syscalls_; }
  u64 poll_calls() const { return poll_calls_; }      // Recv 被调用的次数
  u64 empty_polls() const { return empty_polls_; }    // 其中一次都没收到的次数（空转）

  virtual void ResetCounters() {
    sent_ = recv_ = send_fail_ = recv_dropped_ = 0;
    send_syscalls_ = recv_syscalls_ = poll_calls_ = empty_polls_ = 0;
  }

 protected:
  Batch rx_scratch_;  // RecvEach 默认实现的落地缓冲（复用，稳态不分配）
  u64 sent_ = 0;
  u64 recv_ = 0;
  u64 send_fail_ = 0;     // 本地发送失败（缓冲满/无路由），等价于链路丢包
  u64 recv_dropped_ = 0;  // 收到但没装进批量（缓冲区耗尽等）
  u64 send_syscalls_ = 0;
  u64 recv_syscalls_ = 0;
  u64 poll_calls_ = 0;
  u64 empty_polls_ = 0;
};

// 进程级单调时钟，微秒。Windows 用 QPC，POSIX 用 CLOCK_MONOTONIC。
Time MonotonicUs();

}  // namespace xport
