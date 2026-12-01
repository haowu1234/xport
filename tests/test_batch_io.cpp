#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

#include "test_framework.h"
#include "xport/batch_io.h"
#include "xport/udp.h"

using namespace xport;

namespace {

// 建一对已互相 connect 的回环 socket
struct Pair {
  std::unique_ptr<UdpSocket> a, b;
  bool ok = false;

  explicit Pair(bool use_batch) {
    UdpConfig ca;
    ca.use_batch = use_batch;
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
