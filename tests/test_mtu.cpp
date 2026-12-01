// 可配置 MTU（巨帧）：默认 MTU 下配置与行为一字不变；巨帧下 MSS 相关参数按 RFC 9002 换算，
// 传输逐字节正确且真的用上了大包；UdpSocket 的批量缓冲装得下巨帧。
#include <chrono>
#include <thread>
#include <tuple>
#include <vector>

#include "test_framework.h"
#include "xport/sim.h"
#include "xport/transport.h"
#include "xport/udp.h"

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

// 包一层 SimEndpoint，记下发出去的最大报文
class RecordingEndpoint final : public IoEndpoint {
 public:
  RecordingEndpoint(SimLink& link, u32 self, u32 peer) : inner_(link, self, peer) {}
  bool Send(Bytes pkt, Time now) override {
    max_sent = std::max(max_sent, pkt.size());
    return inner_.Send(pkt, now);
  }
  bool SendQueued(Bytes pkt, Time now) override {
    max_sent = std::max(max_sent, pkt.size());
    return inner_.SendQueued(pkt, now);
  }
  bool FlushSend(Time now) override { return inner_.FlushSend(now); }
  std::size_t Recv(Batch* out, Time now) override { return inner_.Recv(out, now); }
  Time Now() override { return inner_.Now(); }
  bool ok() const override { return true; }
  std::size_t max_sent = 0;

 private:
  SimEndpoint inner_;
};

// 1% 丢包链路上传 data，返回 (是否逐字节一致, 发包数, 最大报文)
std::tuple<bool, u64, std::size_t> Transfer(u32 mtu, const std::vector<u8>& data) {
  LinkParams p;
  p.bandwidth_mbps = 2000;
  p.delay_us = 500;
  p.loss_pct = 1.0;
  SimLink link(p);
  RecordingEndpoint ea(link, 1, 2), eb(link, 2, 1);
  TransportConfig cfg;
  cfg.mtu = mtu;
  cfg.initial_max_data = 16u << 20;
  cfg.recv_window_bytes = 16u << 20;
  Transport a(ea, cfg), b(eb, cfg);
  const u32 sid = a.OpenStream();
  a.Write(sid, Bytes(data));
  std::vector<u8> got;
  for (Time now = 0; now < 10'000'000 && !a.SendComplete(); now += 20) {
    a.Tick(now);
    b.Tick(now);
    a.PollRecv(now);
    b.PollRecv(now);
    for (Bytes v = b.Peek(sid); !v.empty(); v = b.Peek(sid)) {
      got.insert(got.end(), v.begin(), v.end());
      b.Consume(sid, v.size());
    }
  }
  return {got == data, a.stats().pkts_sent, std::max(ea.max_sent, eb.max_sent)};
}

}  // namespace

TEST(MtuDefaultConfigUnchanged) {
  // 默认 MTU 下规范化必须原样返回：这是"默认行为逐位不变"的前提（仿真矩阵 CSV 也逐字节相同）
  const TransportConfig in;
  const TransportConfig c = Transport::NormalizeConfig(in);
  CHECK_EQ(c.mtu, u32(kMtu));
  CHECK_EQ(c.cc.mss, u64(1368));
  CHECK_EQ(c.cc.initial_cwnd, u64(10 * 1368));
  CHECK_EQ(c.cc.min_cwnd, u64(2 * 1368));
  CHECK_EQ(c.cc.hystart_min_cwnd, u64(16 * 1368));
  CHECK_EQ(c.drr_quantum, u64(4 * 1368));
}

TEST(MtuJumboDerivesMssParameters) {
  TransportConfig in;
  in.mtu = u32(kMaxMtu);
  const TransportConfig c = Transport::NormalizeConfig(in);
  const u64 mss = kMaxMtu - 32;  // 8940
  CHECK_EQ(c.cc.mss, mss);
  // RFC 9002 §7.2：min(10 × MSS, max(2 × MSS, 14720))。10 个巨帧 = 89 KB，被收到 2 个包
  CHECK_EQ(c.cc.initial_cwnd, std::min<u64>(10 * mss, std::max<u64>(2 * mss, 14720)));
  CHECK_EQ(c.cc.initial_cwnd, 2 * mss);
  CHECK_EQ(c.cc.min_cwnd, 2 * mss);  // 不再小于一个包
  CHECK_EQ(c.cc.hystart_min_cwnd, 16 * mss);
  CHECK_EQ(c.drr_quantum, 4 * mss);
}

TEST(MtuKeepsExplicitOverridesAndClamps) {
  TransportConfig in;
  in.mtu = 4000;
  in.cc.initial_cwnd = 1u << 20;  // 调用方显式设的：不动
  in.drr_quantum = 12345;
  const TransportConfig c = Transport::NormalizeConfig(in);
  CHECK_EQ(c.cc.initial_cwnd, u64(1u << 20));
  CHECK_EQ(c.drr_quantum, u64(12345));
  CHECK_EQ(c.cc.mss, u64(4000 - 32));
  CHECK_EQ(c.cc.min_cwnd, u64(2 * (4000 - 32)));  // 没显式设的照样换算

  in = TransportConfig{};
  in.mtu = 100;
  CHECK_EQ(Transport::NormalizeConfig(in).mtu, u32(kMinMtu));
  in.mtu = 20000;
  CHECK_EQ(Transport::NormalizeConfig(in).mtu, u32(kMaxMtu));
}

TEST(MtuJumboTransferExactWithBigPackets) {
  // 1% 丢包、有重传：巨帧传输逐字节正确，报文从不超过 MTU，发包数约为默认 MTU 的 1/6.6
  const auto data = MakeData(8u << 20, 31);
  const auto [ok_small, pkts_small, max_small] = Transfer(u32(kMtu), data);
  const auto [ok_jumbo, pkts_jumbo, max_jumbo] = Transfer(u32(kMaxMtu), data);
  CHECK(ok_small);
  CHECK(ok_jumbo);
  CHECK(max_small <= kMtu);
  CHECK(max_jumbo <= kMaxMtu);
  CHECK(max_jumbo > 8000);  // 确实发了巨帧
  CHECK(pkts_jumbo * 5 < pkts_small);
  std::printf("    默认 MTU 发 %llu 包，巨帧发 %llu 包\n", (unsigned long long)pkts_small,
              (unsigned long long)pkts_jumbo);
}

TEST(UdpSocketCarriesJumboDatagrams) {
  // 回环上的巨帧：批量发送（SendQueued 与零拷贝 AcquireTx 两条路）、零拷贝接收都要完整
  UdpConfig cfg;
  cfg.max_datagram = kMaxMtu;
  std::string err;
  auto a = UdpSocket::Open(cfg, &err);
  auto b = UdpSocket::Open(cfg, &err);
  CHECK(a && b);
  if (!a || !b) return;
  CHECK(a->Connect("127.0.0.1", b->bound_port(), &err));
  CHECK(b->Connect("127.0.0.1", a->bound_port(), &err));

  std::vector<std::vector<u8>> sent;
  for (int i = 0; i < 6; ++i) {
    std::vector<u8> pkt = MakeData(kMaxMtu - std::size_t(i) * 7, u32(i) + 1);
    if (i % 2 == 0) {
      CHECK(a->SendQueued(Bytes(pkt), a->Now()));
    } else {
      MutBytes buf = a->AcquireTx(pkt.size());
      if (buf.size() >= pkt.size()) {  // 批量不可用的平台借不到，改走 SendQueued
        std::copy(pkt.begin(), pkt.end(), buf.begin());
        CHECK(a->CommitTx(pkt.size(), a->Now()));
      } else {
        CHECK(a->SendQueued(Bytes(pkt), a->Now()));
      }
    }
    sent.push_back(pkt);
  }
  CHECK(a->FlushSend(a->Now()));

  std::vector<std::vector<u8>> got;
  const RxSink sink{&got, [](void* ctx, Bytes pkt, Time) {
                      static_cast<std::vector<std::vector<u8>>*>(ctx)->emplace_back(pkt.begin(),
                                                                                    pkt.end());
                    }};
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (got.size() < sent.size() && std::chrono::steady_clock::now() < deadline) {
    if (b->RecvEach(sink, b->Now()) == 0) {
      std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
  }
  CHECK_EQ(got.size(), sent.size());
  CHECK(got == sent);
}
