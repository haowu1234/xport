// 零拷贝收发（IoEndpoint::RecvEach / AcquireTx / CommitTx）与 Transport 的配合：
// 走零拷贝路径必须与拷贝路径逐事件等价，且 Transport 从不违反借用契约。
#include <array>
#include <tuple>
#include <vector>

#include "test_framework.h"
#include "xport/sim.h"
#include "xport/transport.h"

using namespace xport;

namespace {

std::vector<u8> MakeData(std::size_t n, u32 seed) {
  std::vector<u8> v(n);
  u32 s = seed * 2654435761u + 1;
  for (auto& b : v) {
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    b = u8(s);
  }
  return v;
}

}  // namespace

TEST(PollRecvEquivalentToManualRecv) {
  // Transport::PollRecv 走 IoEndpoint::RecvEach（SimEndpoint 用默认实现）。
  // 和"自己 Recv 再逐个 OnPacket"必须逐事件等价：同样的种子、同样的丢包，结果逐字节一致。
  LinkParams p;
  p.bandwidth_mbps = 200;
  p.delay_us = 2000;
  p.loss_pct = 1.0;
  const auto data = MakeData(2u << 20, 21);
  const auto run = [&](bool poll) {
    SimLink link(p);
    SimEndpoint ea(link, 1, 2), eb(link, 2, 1);
    Transport a(ea, TransportConfig{});
    Transport b(eb, TransportConfig{});
    const u32 sid = a.OpenStream();
    a.Write(sid, Bytes(data));
    std::vector<u8> got;
    Batch batch;
    Time now = 0;
    for (; now < 5'000'000 && !a.SendComplete(); now += 50) {
      a.Tick(now);
      b.Tick(now);
      if (poll) {
        a.PollRecv(now);
        b.PollRecv(now);
      } else {
        for (std::size_t i = 0, n = ea.Recv(&batch, now); i < n; ++i) {
          a.OnPacket(Bytes(batch[i].data), now);
        }
        for (std::size_t i = 0, n = eb.Recv(&batch, now); i < n; ++i) {
          b.OnPacket(Bytes(batch[i].data), now);
        }
      }
      for (Bytes v = b.Peek(sid); !v.empty(); v = b.Peek(sid)) {
        got.insert(got.end(), v.begin(), v.end());
        b.Consume(sid, v.size());
      }
    }
    return std::make_tuple(now, got, a.stats().retransmits, a.stats().pkts_sent);
  };
  const auto manual = run(false);
  const auto polled = run(true);
  CHECK(std::get<1>(manual) == data);
  CHECK(manual == polled);
}

namespace {

// 支持零拷贝发送的测试端点：包一层 SimEndpoint，自己出借缓冲，并检查 IoEndpoint 的借用契约
// （同一时刻只借一块；借出期间不能再 Send* / FlushSend）。refuse_every > 0 时每 N 次拒借
// 一次，逼 Transport 在借用与本地缓冲之间来回切换。
class BorrowingEndpoint final : public IoEndpoint {
 public:
  BorrowingEndpoint(SimLink& link, u32 self, u32 peer, int refuse_every)
      : inner_(link, self, peer), refuse_every_(refuse_every) {}

  MutBytes AcquireTx(std::size_t max_len) override {
    if (lent_) ++violations;
    if (refuse_every_ > 0 && ++acquires_ % refuse_every_ == 0) return {};
    if (max_len > buf_.size()) return {};
    lent_ = true;
    ++borrowed;
    return MutBytes(buf_.data(), max_len);
  }
  bool CommitTx(std::size_t len, Time now) override {
    if (!lent_) ++violations;
    lent_ = false;
    if (len == 0) return true;
    return inner_.SendQueued(Bytes(buf_.data(), len), now);
  }
  bool Send(Bytes pkt, Time now) override {
    if (lent_) ++violations;
    return inner_.Send(pkt, now);
  }
  bool SendQueued(Bytes pkt, Time now) override {
    if (lent_) ++violations;
    return inner_.SendQueued(pkt, now);
  }
  bool FlushSend(Time now) override {
    if (lent_) ++violations;
    return inner_.FlushSend(now);
  }
  std::size_t Recv(Batch* out, Time now) override { return inner_.Recv(out, now); }
  Time Now() override { return inner_.Now(); }
  bool ok() const override { return true; }

  int violations = 0;
  u64 borrowed = 0;

 private:
  SimEndpoint inner_;
  int refuse_every_;
  u64 acquires_ = 0;
  bool lent_ = false;
  std::array<u8, kMtu> buf_{};
};

}  // namespace

TEST(ZeroCopySendEquivalentAndKeepsContract) {
  // Transport 借端点的缓冲直接编包（零拷贝发送）必须与走本地缓冲 + SendQueued 逐事件等价：
  // 1% 丢包、有重传、有 ACK，同样的结束时刻、交付字节、重传数、发包数；且从不违反借用契约。
  LinkParams p;
  p.bandwidth_mbps = 200;
  p.delay_us = 2000;
  p.loss_pct = 1.0;
  const auto data = MakeData(2u << 20, 23);
  const auto run = [&](int mode, int* violations, u64* borrowed) {
    // mode: 0 = 不借（SimEndpoint），1 = 总是借，2 = 每 3 次拒借一次
    SimLink link(p);
    SimEndpoint sa(link, 1, 2), sb(link, 2, 1);
    BorrowingEndpoint ba(link, 1, 2, mode == 2 ? 3 : 0), bb(link, 2, 1, mode == 2 ? 3 : 0);
    IoEndpoint& ea = mode == 0 ? static_cast<IoEndpoint&>(sa) : ba;
    IoEndpoint& eb = mode == 0 ? static_cast<IoEndpoint&>(sb) : bb;
    Transport a(ea, TransportConfig{});
    Transport b(eb, TransportConfig{});
    const u32 sid = a.OpenStream();
    a.Write(sid, Bytes(data));
    std::vector<u8> got;
    Time now = 0;
    for (; now < 5'000'000 && !a.SendComplete(); now += 50) {
      a.Tick(now);
      b.Tick(now);
      a.PollRecv(now);
      b.PollRecv(now);
      for (Bytes v = b.Peek(sid); !v.empty(); v = b.Peek(sid)) {
        got.insert(got.end(), v.begin(), v.end());
        b.Consume(sid, v.size());
      }
    }
    *violations = ba.violations + bb.violations;
    *borrowed = ba.borrowed + bb.borrowed;
    return std::make_tuple(now, got, a.stats().retransmits, a.stats().pkts_sent);
  };
  int v0 = 0, v1 = 0, v2 = 0;
  u64 b0 = 0, b1 = 0, b2 = 0;
  const auto plain = run(0, &v0, &b0);
  const auto always = run(1, &v1, &b1);
  const auto mixed = run(2, &v2, &b2);
  CHECK(std::get<1>(plain) == data);
  CHECK(std::get<2>(plain) > 0);  // 场景里确实有重传
  CHECK(plain == always);
  CHECK(plain == mixed);
  CHECK_EQ(v1, 0);
  CHECK_EQ(v2, 0);
  CHECK(b1 > 1000);  // 确实走了借用路径
  CHECK(b2 > 500);
}
