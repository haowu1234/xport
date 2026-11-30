// Transport::NextWakeup() 的用例。
//
// 它要守住两件事，方向相反：
//   * 不能晚：截止时刻晚于真正的定时器，事件循环就会睡过头，传输停住；
//   * 不能一直早：截止时刻总是"现在"，事件循环就退化成忙轮询，等于没做。
// 最强的检验是 EventDriven*：时间只跳到"某端的 NextWakeup 或下一个包到达"，
// 中间一律不 Tick。任何一个定时器漏算，传输都会在那里卡死。
#include <algorithm>
#include <functional>
#include <vector>

#include "test_framework.h"
#include "xport/sim.h"
#include "xport/transport.h"

using namespace xport;

namespace {

std::vector<u8> Data(std::size_t n, u32 seed) {
  std::vector<u8> v(n);
  u32 x = seed * 2654435761u + 7u;
  for (auto& b : v) {
    x = x * 1103515245u + 12345u;
    b = u8(x >> 16);
  }
  return v;
}

struct EventRig {
  SimLink link;
  Transport a;
  Transport b;
  std::vector<std::vector<u8>> got;
  u64 iterations = 0;  // 事件循环醒来的次数
  u64 idle = 0;        // 其中两端都没收发任何包的次数（白醒）
  // 应用读数据的周期。0 = 每次醒来都读；非 0 = 慢读者，按这个周期才取走数据。
  // 慢读者是流控探测唯一不可替代的场景：读走之后接收端没有待回的 ACK，
  // MAX_DATA 发不出去，发送端又没有在途包——只有发送端自己的流控探测能把对方敲醒。
  Time read_every_us = 0;
  Time next_read = 0;

  EventRig(const LinkParams& p, const TransportConfig& cfg)
      : link(p), a(link, 1, 2, cfg), b(link, 2, 1, cfg) {}

  void Drain() {
    for (u32 sid = 0; sid < 8; ++sid) {
      for (;;) {
        Bytes v = b.Peek(sid);
        if (v.empty()) break;
        if (got.size() <= sid) got.resize(sid + 1);
        got[sid].insert(got[sid].end(), v.begin(), v.end());
        b.Consume(sid, v.size());
      }
    }
  }

  u64 Activity() const {
    // 收发包、ACK、流控探测、应用读走数据，都算"这次醒来有事做"
    const auto side = [](const Stats& st) {
      return st.pkts_sent + st.pkts_recv + st.ack_sent + st.flow_probes;
    };
    return side(a.stats()) + side(b.stats()) + b.DeliveredBytes();
  }

  // gated = false：每一步两端都 Tick（固定步长对照组，与现有测试相同）。
  // gated = true：每端只在自己的截止时刻已到、或刚收到包时才 Tick。两端在真实网络里
  // 是两台机器，一端醒来不会顺带推动另一端；不这样隔离，一端的事件（比如接收端应用
  // 读数据）会顺手替另一端跑掉漏算的定时器，测试就看不出来。
  void Step(Time now, bool gated) {
    std::vector<u8>& pkt = scratch_;
    if (!gated) {
      a.Tick(now);
      b.Tick(now);
    }
    const bool due_a = gated && a.NextWakeup() <= now;
    const bool due_b = gated && b.NextWakeup() <= now;
    bool got_a = false, got_b = false;
    while (link.Poll(1, &pkt, now)) {
      a.OnPacket(Bytes(pkt), now);
      got_a = true;
    }
    while (link.Poll(2, &pkt, now)) {
      b.OnPacket(Bytes(pkt), now);
      got_b = true;
    }
    if (read_every_us == 0 || (now >= next_read && HasUnread())) {
      Drain();
      if (read_every_us) next_read = now + read_every_us;
    }
    if (due_a || got_a) a.Tick(now);
    if (due_b || got_b) b.Tick(now);
  }

  // 事件驱动：时间只跳到某端的截止时刻、下一个包到达或应用读数据的时刻。
  // 返回完成时刻；0 表示超时或停住（没有任何一端会再醒来）
  Time Run(Time limit, const std::function<bool()>& done) {
    Time now = 0;
    while (now < limit) {
      ++iterations;
      const u64 before = Activity();
      Step(now, true);
      if (Activity() == before) ++idle;
      if (done()) return now;

      Time next = std::min({a.NextWakeup(), b.NextWakeup(), link.NextArrival(1),
                            link.NextArrival(2)});
      // 慢读者手里还有没读的数据时，读数据本身也是一个事件
      if (read_every_us && HasUnread()) next = std::min(next, next_read);
      if (next == kNever) return 0;  // 停住了：两端都说没事，链路上也没包
      // 已到期的事件在同一时刻再处理一轮会原地打转，至少推进 1 µs
      now = std::max(now + 1, next);
    }
    return 0;
  }

  // 对照组：按固定步长推进（现有测试的驱动方式）
  Time RunFixed(Time limit, Time step, const std::function<bool()>& done) {
    for (Time now = 0; now < limit; now += step) {
      Step(now, false);
      if (done()) return now;
    }
    return 0;
  }

  bool HasUnread() const {
    for (u32 sid = 0; sid < 8; ++sid) {
      if (b.ReadableBytes(sid) > 0) return true;
    }
    return false;
  }

  std::vector<u8> scratch_;
};

struct Scenario {
  CcAlgo algo = CcAlgo::kCubic;
  std::size_t bytes = 256 * 1024;
  int streams = 1;
  u64 max_data = 0;        // 0 = 默认流控窗口
  u32 ack_every_n = 0;     // 0 = 默认
  u32 ack_delay_us = 0;    // 0 = 默认
  Time read_every_us = 0;  // 0 = 每次醒来都读
};

void CheckEventDriven(const LinkParams& p, const Scenario& sc) {
  TransportConfig cfg;
  cfg.cc.algo = sc.algo;
  if (sc.max_data) cfg.initial_max_data = sc.max_data;
  if (sc.ack_every_n) cfg.ack_every_n = sc.ack_every_n;
  if (sc.ack_delay_us) cfg.ack_delay_us = sc.ack_delay_us;

  std::vector<std::vector<u8>> sent;
  for (int k = 0; k < sc.streams; ++k) sent.push_back(Data(sc.bytes, u32(k + 1)));

  const auto setup = [&](EventRig& r) {
    r.read_every_us = sc.read_every_us;
    for (int k = 0; k < sc.streams; ++k) r.a.Write(r.a.OpenStream(), Bytes(sent[std::size_t(k)]));
  };
  const auto finished = [&](EventRig& r) {
    if (!r.a.SendComplete()) return false;
    for (int k = 0; k < sc.streams; ++k) {
      if (r.got.size() <= std::size_t(k) || r.got[std::size_t(k)].size() < sc.bytes) return false;
    }
    return true;
  };

  EventRig r(p, cfg);
  setup(r);
  const Time done = r.Run(30'000'000, [&] { return finished(r); });
  CHECK(done > 0);
  for (int k = 0; k < sc.streams && done > 0; ++k) {
    CHECK(r.got[std::size_t(k)] == sent[std::size_t(k)]);
  }

  // 对照：同一条链路、同一种子，按 20 µs 固定步长推进。事件驱动只跳过"什么都不会发生"
  // 的时刻，完成时间应当和它基本一致——某个定时器算晚了，这里就会明显变慢
  EventRig f(p, cfg);
  setup(f);
  const Time fixed = f.RunFixed(30'000'000, 20, [&] { return finished(f); });
  CHECK(fixed > 0);
  CHECK(done <= fixed + fixed / 10 + 2000);

  // 不能退化成忙轮询：按 100 µs 固定步长要醒 done/100 次，事件驱动应当明显更少，
  // 而且大部分醒来都要有收发——白醒多说明截止时刻系统性偏早
  CHECK(r.iterations < done / 100 + 1);
  CHECK(r.idle * 4 < r.iterations);
}

}  // namespace

TEST(WakeupIdleTransportHasNoDeadline) {
  LinkParams p;
  SimLink link(p);
  Transport a(link, 1, 2);
  CHECK(a.NextWakeup() == kNever);  // 没数据、没在途、没待回 ACK：只有外部事件能唤醒

  const auto d = Data(1000, 1);
  const u32 sid = a.OpenStream();
  a.Write(sid, Bytes(d));
  CHECK(a.NextWakeup() == 0);  // Write 之后立刻有事可做

  a.Tick(0);
  // 数据全发出去了，剩下的只有 PTO
  CHECK(a.NextWakeup() > 0);
  CHECK(a.NextWakeup() != kNever);
}

TEST(WakeupPtoDeadlineIsExact) {
  LinkParams p;
  p.loss_pct = 100.0;  // 一个 ACK 都回不来，只剩 PTO
  SimLink link(p);
  Transport a(link, 1, 2);
  const auto d = Data(1000, 2);
  a.Write(a.OpenStream(), Bytes(d));
  a.Tick(0);

  const Time w = a.NextWakeup();
  CHECK(w > 0 && w != kNever);
  a.Tick(w - 1);
  CHECK_EQ(a.stats().pto_fires, 0);  // 早 1 µs 不触发
  a.Tick(w);
  CHECK_EQ(a.stats().pto_fires, 1);  // 到点正好触发

  // 退避后截止时刻要跟着后移，而不是停在已经过去的时刻（那会变成忙轮询）
  const Time w2 = a.NextWakeup();
  CHECK(w2 > w);
}

TEST(WakeupAckDelayDeadlineIsExact) {
  LinkParams p;
  p.delay_us = 300;
  SimLink link(p);
  TransportConfig cfg;
  cfg.ack_every_n = 2;  // 只收一个包：不会立即回，只能等合并窗口到期
  Transport a(link, 1, 2, cfg);
  Transport b(link, 2, 1, cfg);
  const auto d = Data(500, 3);
  a.Write(a.OpenStream(), Bytes(d));
  a.Tick(0);

  const Time arrive = link.NextArrival(2);
  CHECK(arrive != kNever);
  std::vector<u8> pkt;
  while (link.Poll(2, &pkt, arrive)) b.OnPacket(Bytes(pkt), arrive);

  const Time w = b.NextWakeup();
  CHECK_EQ(w, arrive + cfg.ack_delay_us);
  b.Tick(w - 1);
  CHECK_EQ(b.stats().ack_sent, 0);
  b.Tick(w);
  CHECK_EQ(b.stats().ack_sent, 1);
  CHECK(b.NextWakeup() == kNever);  // ACK 发完，接收端再没有定时器
}

TEST(WakeupPacingDeadlineReleasesData) {
  LinkParams p;
  SimLink link(p);
  Transport a(link, 1, 2);
  const auto d = Data(4 << 20, 4);
  a.Write(a.OpenStream(), Bytes(d));
  a.Tick(0);  // 冷启动突发额度用完

  const Time w = a.NextWakeup();
  CHECK(w > 2 && w != kNever);  // 被令牌挡住，而不是"现在"或"永远"
  const u64 before = a.stats().pkts_sent;
  // 截止时刻 = 攒够下一段令牌的时刻向上取整再 +1 µs，所以早 2 µs 一定还不够
  a.Tick(w - 2);
  CHECK_EQ(a.stats().pkts_sent, before);
  a.Tick(w);
  CHECK(a.stats().pkts_sent > before);  // 醒来的那一刻令牌正好够发
}

TEST(WakeupPacingWaitsOnlyForTheNextSegment) {
  // 令牌只需攒够"下一段"，不是一个满包：小消息、低速率下按满包算会晚醒一整个包的时间。
  // 两个完全相同的发送端，只差在 DRR 轮到的下一条流是 50 B 还是满包。
  LinkParams p;
  const auto big = Data(4 << 20, 5);
  const auto small = Data(50, 6);
  Time w_small = 0, w_full = 0;
  for (int with_small = 0; with_small < 2; ++with_small) {
    SimLink link(p);
    Transport a(link, 1, 2);
    const u32 s0 = a.OpenStream();
    const u32 s1 = a.OpenStream();
    a.Write(s0, Bytes(big));
    a.Tick(0);  // s1 是空的，令牌全花在 s0 上；DRR 游标停在 s1
    if (with_small) a.Write(s1, Bytes(small));
    (with_small ? w_small : w_full) = a.NextWakeup();
  }
  CHECK(w_full > 0 && w_full != kNever);  // 满包确实要等令牌
  CHECK(w_small < w_full);
}

TEST(WakeupEventDrivenCubicWithLoss) {
  LinkParams p;
  p.loss_pct = 2.0;
  p.delay_us = 1000;
  p.bandwidth_mbps = 50;
  p.seed = 11;
  Scenario sc;
  sc.bytes = 512 * 1024;
  CheckEventDriven(p, sc);
}

TEST(WakeupEventDrivenTailLossNeedsPto) {
  // 路径中途断 20 ms：恢复后只有 PTO 探测包能重新拉起 ACK
  LinkParams p;
  p.delay_us = 1000;
  p.bandwidth_mbps = 20;
  p.loss_from_us = 50'000;
  p.loss_to_us = 70'000;
  CheckEventDriven(p, Scenario{});
}

TEST(WakeupEventDrivenFlowControlProbe) {
  // 窗口很小 + 丢包：会反复被流控挡住，靠 MAX_DATA 和流控探测前进
  LinkParams p;
  p.loss_pct = 5.0;
  p.delay_us = 500;
  p.bandwidth_mbps = 20;
  p.seed = 5;
  Scenario sc;
  sc.streams = 2;
  sc.max_data = 16 * 1024;
  CheckEventDriven(p, sc);
}

TEST(WakeupEventDrivenAllAlgos) {
  // 各算法的 pacing 速率与突发额度来源不同（cwnd/SRTT、BtlBw、Copa 的目标速率）
  LinkParams p;
  p.loss_pct = 1.0;
  p.delay_us = 2000;
  p.bandwidth_mbps = 30;
  p.seed = 3;
  for (CcAlgo algo : {CcAlgo::kReno, CcAlgo::kBbr, CcAlgo::kBbr2, CcAlgo::kBbr3, CcAlgo::kCopa}) {
    Scenario sc;
    sc.algo = algo;
    sc.streams = 3;
    CheckEventDriven(p, sc);
  }
}

TEST(WakeupEventDrivenSparseAcksNeedPacingTimer) {
  // ACK 很稀疏：每 64 个包才回一次、合并窗口 20 ms。两次 ACK 之间发送端只能靠
  // pacing 定时器自己醒来发包——漏掉它，发送就变成"每个 ACK 一阵突发"，明显变慢
  LinkParams p;
  p.delay_us = 2000;
  p.bandwidth_mbps = 40;
  Scenario sc;
  sc.bytes = 1 << 20;
  sc.ack_every_n = 64;
  sc.ack_delay_us = 20'000;
  CheckEventDriven(p, sc);
}

TEST(WakeupEventDrivenSlowReaderNeedsFlowProbe) {
  // 应用每 30 ms 才读一次，流控窗口只有 16 KB：发送端很快被流控挡住且没有在途包。
  // 读走之后接收端没有待回的 ACK，新的 MAX_DATA 发不出去；能打破僵局的只有
  // 发送端的流控探测。漏算这个截止时刻，两端都返回 kNever，传输永久停住
  LinkParams p;
  p.delay_us = 500;
  Scenario sc;
  sc.bytes = 128 * 1024;
  sc.max_data = 16 * 1024;
  sc.read_every_us = 30'000;
  CheckEventDriven(p, sc);
}
