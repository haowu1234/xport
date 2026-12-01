#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

#include "test_framework.h"
#include "xport/batch_io.h"
#include "xport/udp.h"

#ifndef _WIN32
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#endif

using namespace xport;

namespace {

// 建一对已互相 connect 的回环 socket
struct Pair {
  std::unique_ptr<UdpSocket> a, b;
  bool ok = false;

  explicit Pair(bool use_batch, std::size_t batch = 32) {
    UdpConfig ca;
    ca.use_batch = use_batch;
    ca.batch = batch;
    UdpConfig cb = ca;
    std::string err;
    a = UdpSocket::Open(ca, &err);
    b = UdpSocket::Open(cb, &err);
    if (!a || !b) return;
    ok = a->Connect("127.0.0.1", b->bound_port(), &err) &&
         b->Connect("127.0.0.1", a->bound_port(), &err);
  }
};

// 轮询直到收满 want 个，或等待时间用尽。
// 以前是"连续 200 次非阻塞 Recv、中间不停顿"：负载高的 CI 机器上 200 次空轮询
// 几微秒就跑完了，内核还没把包送到，测试就以 0/10 失败（macOS CI 上出现过）。
// 现在按墙钟预算等，空轮询之间睡 100 µs。
std::size_t DrainUntil(UdpSocket& s, Batch* out, std::size_t want, int wait_ms = 2000) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
  std::size_t total = 0;
  Batch tmp;
  while (total < want) {
    const std::size_t n = s.Recv(&tmp, s.Now());
    for (std::size_t i = 0; i < n; ++i) out->push_back(tmp[i]);
    total += n;
    if (n == 0) {
      if (std::chrono::steady_clock::now() >= deadline) break;
      std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
  }
  return total;
}

#ifndef _WIN32
// 发送缓冲满（EAGAIN）在 UDP 回环上造不出来：Linux 的 loopback_xmit 会立刻 skb_orphan
// 归还发送配额，macOS 的 UDP 根本不在发送缓冲里排队。所以把 UdpSocket 底下的 fd 换成
// 一个 AF_UNIX 数据报 socket，并让对端一个都不读：它的配额要等对端 recv 才归还，
// 塞满之后再发就必然失败（Linux 为 EAGAIN，macOS 为 ENOBUFS），腾出 k 个就只收下约 k 个。
// 走的仍是真实的 sendmmsg / sendmsg_x，不需要在库里留测试钩子。
constexpr std::size_t kStuffLen = 100;  // 填充报文和测试报文同长，腾出的配额才按个数对得上

struct StuffedSocket {
  std::unique_ptr<UdpSocket> s;
  int peer = -1;           // 不读的那一端
  std::size_t filler = 0;  // 塞满时一共进去了多少个填充报文
  bool ok = false;

  explicit StuffedSocket(std::size_t batch) {
    UdpConfig c;
    c.batch = batch;
    std::string err;
    s = UdpSocket::Open(c, &err);
    if (!s || !s->batch_enabled()) return;
    int sv[2];
    if (::socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) return;
    peer = sv[1];
    ::fcntl(sv[0], F_SETFL, ::fcntl(sv[0], F_GETFL, 0) | O_NONBLOCK);
    int small = 4096;  // 缩小缓冲，几个报文就满
    ::setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof small);
    ::setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &small, sizeof small);
    u8 junk[kStuffLen] = {};
    while (filler < 100000 && ::send(sv[0], junk, sizeof junk, 0) > 0) ++filler;
    const int e = errno;
    const bool full = filler > 0 && (e == EAGAIN || e == EWOULDBLOCK || e == ENOBUFS);
    // dup2 原子地关掉原来的 UDP socket，让同一个 fd 号指向 sv[0]；O_NONBLOCK 随文件描述跟过去
    ok = full && ::dup2(sv[0], int(s->native_handle())) >= 0;
    ::close(sv[0]);
  }
  ~StuffedSocket() {
    if (peer >= 0) ::close(peer);
  }

  // 让对端收走最多 k 个报文，返回实际收走的个数
  std::size_t Drain(std::size_t k = ~std::size_t(0)) {
    u8 buf[kMtu];
    std::size_t n = 0;
    while (n < k && ::recv(peer, buf, sizeof buf, MSG_DONTWAIT) > 0) ++n;
    return n;
  }
};
#endif

}  // namespace

TEST(BatchProbeIsConsistent) {
  // 探测结果必须稳定：多次调用同一答案，且后端名和能力位一致
  const batch::Caps& c1 = batch::Probe();
  const batch::Caps& c2 = batch::Probe();
  CHECK_EQ(c1.send, c2.send);
  CHECK_EQ(c1.recv, c2.recv);
  CHECK(c1.backend != nullptr);
  CHECK(std::strlen(c1.backend) > 0);
  // 不支持时后端名必须是 "single"，不能留下误导性的名字
  if (!c1.send) CHECK(std::strcmp(c1.backend, "single") == 0);
}

TEST(BatchSendQueuedDeliversAllPackets) {
  Pair p(/*use_batch=*/true);
  if (!p.ok) return;  // CI 沙箱里可能禁网，跳过而不是失败

  // 刻意用非对齐的个数：37 不是 batch(32) 的整数倍，能测出"尾部留在队列里"的 bug
  const int kCount = 37;
  std::vector<std::vector<u8>> sent;
  for (int i = 0; i < kCount; ++i) {
    std::vector<u8> pkt(64 + std::size_t(i), u8(i));
    pkt[0] = u8(i);  // 标记序号，用于校验内容
    sent.push_back(pkt);
    CHECK(p.a->SendQueued(Bytes(pkt), p.a->Now()));
  }
  CHECK(p.a->Flush(p.a->Now()));
  CHECK_EQ(p.a->queued(), 0u);  // Flush 之后队列必须空

  Batch got;
  const std::size_t n = DrainUntil(*p.b, &got, kCount);
  CHECK_EQ(n, std::size_t(kCount));
  // UDP 回环不保证顺序，按首字节标记核对内容
  for (std::size_t i = 0; i < got.size(); ++i) {
    const u8 idx = got[i].data[0];
    CHECK(idx < kCount);
    CHECK_EQ(got[i].data.size(), sent[idx].size());
    CHECK(std::memcmp(got[i].data.data(), sent[idx].data(), sent[idx].size()) == 0);
  }
}

TEST(BatchFlushIsRequiredForTail) {
  Pair p(/*use_batch=*/true);
  if (!p.ok || !p.a->batch_enabled()) return;

  // 只排 3 个（远小于 batch 32）：不 Flush 就不该有任何报文出去
  for (int i = 0; i < 3; ++i) {
    std::vector<u8> pkt(32, u8(i));
    CHECK(p.a->SendQueued(Bytes(pkt), p.a->Now()));
  }
  CHECK_EQ(p.a->queued(), 3u);

  Batch early;
  DrainUntil(*p.b, &early, 1, /*wait_ms=*/5);  // 等 5 ms：真漏发了，回环上这点时间足够收到
  CHECK_EQ(early.size(), 0u);  // 还压在队列里

  CHECK(p.a->Flush(p.a->Now()));
  Batch late;
  CHECK_EQ(DrainUntil(*p.b, &late, 3), 3u);
}

TEST(BatchAndSinglePathAgree) {
  // 关掉批量后行为必须一致：同样的数据、同样的条数都能收到
  for (bool use_batch : {true, false}) {
    Pair p(use_batch);
    if (!p.ok) return;
    const int kCount = 10;
    for (int i = 0; i < kCount; ++i) {
      std::vector<u8> pkt(100, u8(i + 1));
      CHECK(p.a->SendQueued(Bytes(pkt), p.a->Now()));
    }
    CHECK(p.a->Flush(p.a->Now()));
    Batch got;
    CHECK_EQ(DrainUntil(*p.b, &got, kCount), std::size_t(kCount));
    for (const auto& d : got) CHECK_EQ(d.data.size(), 100u);
  }
}

TEST(BatchSendRespectsOversizedPacket) {
  Pair p(/*use_batch=*/true);
  if (!p.ok) return;
  // 超过 MTU 的报文不能进批量池（会越界写），必须走单包路径
  std::vector<u8> big(kMtu + 100, 0x5A);
  // 不断言成功：内核可能因为超过 MTU 直接拒绝。只要不崩、不破坏队列状态即可。
  (void)p.a->SendQueued(Bytes(big), p.a->Now());
  CHECK_EQ(p.a->queued(), 0u);  // 没有被塞进批量队列
}

TEST(RecvEachMatchesRecvBothPaths) {
  // 零拷贝接收（视图指向批量落地缓冲 / 单包缓冲）交付的内容必须与 Recv 拷贝出来的一致，
  // 而且报文边界、顺序都不能变。批量和逐包两条路径都要覆盖。
  for (bool use_batch : {true, false}) {
    Pair p(use_batch);
    CHECK(p.ok);
    if (!p.ok) continue;
    std::vector<std::vector<u8>> sent;
    for (int i = 0; i < 50; ++i) {
      std::vector<u8> pkt(std::size_t(1 + (i * 37) % 1300));  // 长度各不相同
      for (std::size_t k = 0; k < pkt.size(); ++k) pkt[k] = u8(i * 31 + int(k));
      CHECK(p.a->Send(Bytes(pkt)));
      sent.push_back(pkt);
    }

    std::vector<std::vector<u8>> got;
    const RxSink sink{&got, [](void* ctx, Bytes pkt, Time) {
                        static_cast<std::vector<std::vector<u8>>*>(ctx)->emplace_back(pkt.begin(),
                                                                                      pkt.end());
                      }};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (got.size() < sent.size() && std::chrono::steady_clock::now() < deadline) {
      if (p.b->RecvEach(sink, p.b->Now()) == 0) {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
      }
    }
    CHECK_EQ(got.size(), sent.size());
    CHECK(got == sent);  // 回环上 UDP 不乱序
  }
}

TEST(UdpAcquireCommitSendsInPlace) {
  Pair p(true);
  CHECK(p.ok);
  if (!p.ok || !p.a->batch_enabled()) return;  // 平台不支持批量时 AcquireTx 本来就借不到

  MutBytes b1 = p.a->AcquireTx(100);
  CHECK_EQ(b1.size(), std::size_t(100));
  CHECK(p.a->AcquireTx(100).empty());  // 同一时刻只借一块
  for (std::size_t i = 0; i < 100; ++i) b1[i] = u8(i);
  CHECK(p.a->CommitTx(100, p.a->Now()));

  MutBytes b2 = p.a->AcquireTx(50);
  CHECK(!b2.empty());
  CHECK(p.a->CommitTx(0, p.a->Now()));  // 放弃：什么都不发
  CHECK(p.a->AcquireTx(kMtu + 1).empty());

  MutBytes b3 = p.a->AcquireTx(3);
  CHECK(!b3.empty());
  b3[0] = 7, b3[1] = 8, b3[2] = 9;
  CHECK(p.a->CommitTx(3, p.a->Now()));
  CHECK(p.a->FlushSend(p.a->Now()));

  Batch got;
  CHECK_EQ(DrainUntil(*p.b, &got, 2), std::size_t(2));
  if (got.size() == 2) {
    CHECK_EQ(got[0].data.size(), std::size_t(100));
    CHECK_EQ(got[0].data[99], u8(99));
    CHECK(got[1].data == std::vector<u8>({7, 8, 9}));
  }
}

TEST(BatchFlushWouldBlockLeavesQueueEmpty) {
#ifndef _WIN32
  const std::size_t kBatch = 8;
  StuffedSocket t(kBatch);
  if (!t.ok) return;  // 平台不支持批量，或造不出缓冲满：跳过
  const std::vector<u8> pkt(kStuffLen, 0xAB);

  // 第 kBatch 个触发 Flush，而对端一个也收不下：
  //   Linux 上 sendmmsg 报 EAGAIN，batch::Send 归一化成 0；
  //   macOS 上 sendmsg_x 报 ENOBUFS，走逐包兜底。
  for (std::size_t i = 0; i + 1 < kBatch; ++i) CHECK(t.s->SendQueued(Bytes(pkt), t.s->Now()));
  CHECK(!t.s->SendQueued(Bytes(pkt), t.s->Now()));  // 这个包没发出去，必须如实报告

  // 以前返回 0 时整批留在队列里，queued() == kBatch：下一次 SendQueued 写到
  // txpool_ / txlen_ 末尾之外（堆越界）。没发出去的报文必须当场按本地丢包处理。
  CHECK_EQ(t.s->queued(), 0u);
  if (t.s->queued() >= kBatch) return;  // 旧实现再排一个就是越界写，到此为止

  CHECK(t.s->SendQueued(Bytes(pkt), t.s->Now()));
  CHECK(!t.s->Flush(t.s->Now()));
  CHECK_EQ(t.s->queued(), 0u);
  // 每个报文恰好记一次：要么 sent，要么 send_fail。以前批量失败本身还会额外记一次 send_fail
  CHECK_EQ(t.s->sent(), 0u);
  CHECK_EQ(t.s->send_fail(), kBatch + 1);
  CHECK_EQ(t.Drain(), t.filler);  // 对端只有填充报文
#endif
}

TEST(BatchFlushShortWriteCountsEachPacketOnce) {
#ifndef _WIN32
  StuffedSocket t(/*batch=*/32);
  if (!t.ok) return;
  const std::size_t kFreed = t.Drain(2);  // 只腾出约 2 个位置：下一次批量发送只能收下一部分
  CHECK_EQ(kFreed, 2u);

  const std::size_t kCount = 6;  // 少于 batch，不会自动 Flush
  for (std::size_t i = 0; i < kCount; ++i) {
    std::vector<u8> pkt(kStuffLen, u8(0xC0 + i));
    CHECK(t.s->SendQueued(Bytes(pkt), t.s->Now()));
  }
  CHECK(!t.s->Flush(t.s->Now()));  // 有报文没发出去
  CHECK(t.s->sent() < kCount);
  // 内核没收下的不留在队列里等重试：以前留着，同时又记了 send_fail
  CHECK_EQ(t.s->queued(), 0u);
  CHECK_EQ(t.s->sent() + t.s->send_fail(), kCount);
  CHECK_EQ(t.Drain(), t.filler - kFreed + t.s->sent());

  // 对端已经清空。再 Flush 不能把记过丢的报文补发出去——以前会，于是同一个包既记丢又记发
  CHECK(t.s->Flush(t.s->Now()));
  CHECK_EQ(t.s->sent() + t.s->send_fail(), kCount);
  CHECK_EQ(t.Drain(), 0u);
#endif
}

TEST(BatchLargerThanSyscallLimitDeliversAll) {
  // 一次批量 syscall 最多 64 个，UdpConfig::batch 却没有上限。以前 batch > 64 时
  // Flush 只发前 64 个，其余被直接清出队列：没发出去，也没记 send_fail。
  const std::size_t kCount = 100;
  Pair p(/*use_batch=*/true, /*batch=*/kCount);
  if (!p.ok || !p.a->batch_enabled()) return;
  for (std::size_t i = 0; i < kCount; ++i) {
    std::vector<u8> pkt(64, u8(i));
    CHECK(p.a->SendQueued(Bytes(pkt), p.a->Now()));
  }
  CHECK(p.a->Flush(p.a->Now()));
  CHECK_EQ(p.a->sent(), kCount);
  CHECK_EQ(p.a->send_fail(), 0u);
  Batch got;
  CHECK_EQ(DrainUntil(*p.b, &got, kCount), kCount);
}
