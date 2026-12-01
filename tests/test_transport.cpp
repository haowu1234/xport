#include <algorithm>
#include <cstring>
#include <functional>
#include <vector>

#include "test_framework.h"
#include "xport/packet.h"
#include "xport/sim.h"
#include "xport/transport.h"

using namespace xport;

namespace {

struct Rig {
  SimLink link;
  Transport a;
  Transport b;

  // 协议不再保存全量数据（消费式生命周期），所以由测试侧负责取走并累积，
  // 最后做逐字节比对——验证强度和以前完全一样，只是"保存"的责任转移到了调用方。
  std::vector<std::vector<u8>> got;

  explicit Rig(const LinkParams& p, const TransportConfig& cfg = TransportConfig{})
      : link(p), a(link, 1, 2, cfg), b(link, 2, 1, cfg) {}

  void Drain() {
    for (u32 sid = 0; sid < 32; ++sid) {
      for (;;) {
        Bytes v = b.Peek(sid);
        if (v.empty()) break;
        if (got.size() <= sid) got.resize(sid + 1);
        got[sid].insert(got[sid].end(), v.begin(), v.end());
        b.Consume(sid, v.size());
      }
    }
  }

  const std::vector<u8>& Got(u32 sid) const {
    static const std::vector<u8> kEmpty;
    return sid < got.size() ? got[sid] : kEmpty;
  }

  bool Run(Time limit_us, const std::function<bool()>& done, Time step_us = 100) {
    std::vector<u8> pkt;
    for (Time now = 0; now < limit_us; now += step_us) {
      a.Tick(now);
      b.Tick(now);
      while (link.Poll(1, &pkt, now)) a.OnPacket(Bytes(pkt), now);
      while (link.Poll(2, &pkt, now)) b.OnPacket(Bytes(pkt), now);
      Drain();  // 每个 tick 都消费：模拟"应用持续取走数据"
      if (done()) return true;
    }
    Drain();
    return done();
  }
};

std::vector<u8> MakeData(std::size_t n, u32 seed) {
  std::vector<u8> v(n);
  u32 x = seed * 2654435761u + 1u;
  for (auto& b : v) {
    x = x * 1103515245u + 12345u;
    b = u8(x >> 16);
  }
  return v;
}

}  // namespace

TEST(TransferExactNoLoss) {
  LinkParams p;
  p.delay_us = 200;
  Rig r(p);

  auto data = MakeData(256 * 1024, 1);
  const u32 sid = r.a.OpenStream();
  r.a.Write(sid, Bytes(data));

  CHECK(r.Run(5'000'000, [&] { return r.a.SendComplete(); }));
  CHECK_EQ(r.Got(sid).size(), data.size());
  CHECK(std::equal(data.begin(), data.end(), r.Got(sid).begin()));
  CHECK_EQ(r.a.stats().retransmits, 0);
  CHECK_EQ(r.b.stats().bytes_recv, data.size());
}

TEST(TransferSurvivesOnePercentLoss) {
  LinkParams p;
  p.loss_pct = 1.0;
  p.delay_us = 1000;
  p.bandwidth_mbps = 100;
  p.seed = 7;
  Rig r(p);

  auto data = MakeData(512 * 1024, 2);
  const u32 sid = r.a.OpenStream();
  r.a.Write(sid, Bytes(data));

  CHECK(r.Run(30'000'000, [&] { return r.a.SendComplete(); }));
  CHECK_EQ(r.Got(sid).size(), data.size());
  CHECK(std::equal(data.begin(), data.end(), r.Got(sid).begin()));
  CHECK(r.a.stats().retransmits > 0);      // 确实发生了重传
  CHECK(r.a.stats().retransmits < 200);    // 但不是重传风暴
  CHECK_EQ(r.b.stats().bytes_recv, data.size());  // 重复包不得重复计数
}

TEST(MultiStreamInterleaved) {
  LinkParams p;
  p.loss_pct = 0.5;
  p.delay_us = 500;
  p.bandwidth_mbps = 200;
  p.seed = 11;
  Rig r(p);

  std::vector<std::vector<u8>> datas;
  std::vector<u32> sids;
  for (int i = 0; i < 4; ++i) {
    datas.push_back(MakeData(128 * 1024, u32(i + 10)));
    sids.push_back(r.a.OpenStream());
    r.a.Write(sids.back(), Bytes(datas.back()));
  }

  CHECK(r.Run(30'000'000, [&] { return r.a.SendComplete(); }));
  for (std::size_t i = 0; i < sids.size(); ++i) {
    const auto& got = r.Got(sids[i]);
    CHECK_EQ(got.size(), datas[i].size());
    CHECK(std::equal(datas[i].begin(), datas[i].end(), got.begin()));
  }
}

TEST(DuplicatePacketsDoNotDuplicateData) {
  LinkParams p;
  p.dup_pct = 20.0;
  p.delay_us = 300;
  p.seed = 3;
  Rig r(p);

  auto data = MakeData(64 * 1024, 5);
  const u32 sid = r.a.OpenStream();
  r.a.Write(sid, Bytes(data));

  CHECK(r.Run(5'000'000, [&] { return r.a.SendComplete(); }));
  CHECK_EQ(r.b.stats().bytes_recv, data.size());  // 幂等
  CHECK(std::equal(data.begin(), data.end(), r.Got(sid).begin()));
}

TEST(RecoversFromTenPercentLoss) {
  LinkParams p;
  p.loss_pct = 10.0;
  p.delay_us = 2000;
  p.bandwidth_mbps = 50;
  p.seed = 21;
  Rig r(p);

  auto data = MakeData(128 * 1024, 9);
  const u32 sid = r.a.OpenStream();
  r.a.Write(sid, Bytes(data));

  CHECK(r.Run(60'000'000, [&] { return r.a.SendComplete(); }));
  CHECK_EQ(r.Got(sid).size(), data.size());
  CHECK(std::equal(data.begin(), data.end(), r.Got(sid).begin()));
}

TEST(SameSeedIsDeterministic) {
  const auto run_once = [] {
    LinkParams p;
    p.loss_pct = 2.0;
    p.delay_us = 800;
    p.bandwidth_mbps = 80;
    p.seed = 99;
    Rig r(p);
    auto data = MakeData(64 * 1024, 4);
    const u32 sid = r.a.OpenStream();
    r.a.Write(sid, Bytes(data));
    r.Run(20'000'000, [&] { return r.a.SendComplete(); });
    return r.a.stats().retransmits;
  };

  CHECK_EQ(run_once(), run_once());  // 固定种子必须完全复现
}

// ---- M3 新增：流控、DRR、CUBIC 闭环行为 ----

TEST(FlowControlGatesThenResumes) {
  LinkParams p;
  p.delay_us = 1000;
  p.bandwidth_mbps = 100;
  p.queue_us = 20'000;

  TransportConfig cfg;
  // 窗口必须小于 BDP 才会真的挡住发送端：本链路 BDP ≈ 25 KB，
  // 取 64 KB 时发送端永远追不上流控额度（MAX_DATA 随每个 ACK 增长），
  // 测出来的是"没挡住"，什么也证明不了。取 16 KB 才是有效用例。
  cfg.initial_max_data = 16 * 1024;
  Rig r(p, cfg);

  auto data = MakeData(1024 * 1024, 21);
  const u32 sid = r.a.OpenStream();
  r.a.Write(sid, Bytes(data));

  CHECK(r.Run(20'000'000, [&] { return r.a.SendComplete(); }));
  CHECK(std::equal(data.begin(), data.end(), r.Got(sid).begin()));
  CHECK(r.a.stats().flow_blocked > 0);  // 确实被窗口挡住过
  // 挡住之后必须靠 MAX_DATA 恢复，不能靠流控探测兜底（探测是防死锁的最后手段）
  CHECK(r.a.stats().flow_probes < 3);
}

TEST(FlowControlSurvivesHeavyLoss) {
  LinkParams p;
  p.loss_pct = 3.0;  // MAX_DATA 随 ACK 捎带，这么高的丢包下必然有更新丢失
  p.delay_us = 2000;
  p.bandwidth_mbps = 20;
  p.queue_us = 50'000;
  p.seed = 17;

  TransportConfig cfg;
  cfg.initial_max_data = 32 * 1024;
  Rig r(p, cfg);

  auto data = MakeData(512 * 1024, 22);
  const u32 sid = r.a.OpenStream();
  r.a.Write(sid, Bytes(data));

  // 关键在于"能跑完"：如果窗口更新丢失后没人重发，两端会永久互等
  CHECK(r.Run(60'000'000, [&] { return r.a.SendComplete(); }));
  CHECK(std::equal(data.begin(), data.end(), r.Got(sid).begin()));
}

TEST(DrrDoesNotStarveSmallStreams) {
  LinkParams p;
  p.delay_us = 1000;
  p.bandwidth_mbps = 50;
  p.queue_us = 20'000;
  Rig r(p);

  std::vector<std::vector<u8>> datas;
  std::vector<u32> sids;
  // 一大两小：FIFO 调度会让小流排在大流后面，DRR 应该让它们先完成
  const std::size_t sizes[] = {4u << 20, 256u << 10, 256u << 10};
  for (std::size_t i = 0; i < 3; ++i) {
    datas.push_back(MakeData(sizes[i], u32(30 + i)));
    sids.push_back(r.a.OpenStream());
    r.a.Write(sids.back(), Bytes(datas.back()));
  }

  // 只等到总量 25%，此时两个小流应当已经发完（占总量的 12.5%）
  const std::size_t mark = std::size_t(4.5 * 1024 * 1024 * 0.25);
  CHECK(r.Run(30'000'000, [&] { return r.b.DeliveredBytes() >= mark; }));

  CHECK_EQ(r.Got(sids[1]).size(), datas[1].size());
  CHECK_EQ(r.Got(sids[2]).size(), datas[2].size());

  CHECK(r.Run(30'000'000, [&] { return r.a.SendComplete(); }));
  for (std::size_t i = 0; i < 3; ++i) {
    CHECK(std::equal(datas[i].begin(), datas[i].end(), r.Got(sids[i]).begin()));
  }
}

TEST(CubicDropsToBetaOnLossEvent) {
  LinkParams p;
  p.delay_us = 10'000;  // RTT 20ms
  p.bandwidth_mbps = 20;
  p.queue_us = 30'000;
  p.loss_from_us = 2'000'000;  // 2s 处整段丢弃 20ms
  p.loss_to_us = 2'020'000;
  Rig r(p);

  auto data = MakeData(12 * 1024 * 1024, 41);
  const u32 sid = r.a.OpenStream();
  r.a.Write(sid, Bytes(data));

  u64 cwnd_before = 0;
  u64 cwnd_after = 0;
  u64 events_before = 0;

  std::vector<u8> pkt;
  for (Time now = 0; now < 12'000'000; now += 20) {
    r.a.Tick(now);
    r.b.Tick(now);
    while (r.link.Poll(1, &pkt, now)) r.a.OnPacket(Bytes(pkt), now);
    while (r.link.Poll(2, &pkt, now)) r.b.OnPacket(Bytes(pkt), now);
    r.Drain();  // 消费式生命周期：不消费会被流控挡住，链路提前停住

    if (now >= 1'980'000 && cwnd_before == 0) {
      cwnd_before = r.a.Cwnd();
      events_before = r.a.cc().CongestionEvents();
    }
    if (events_before > 0 && r.a.cc().CongestionEvents() > events_before) {
      cwnd_after = r.a.Cwnd();
      break;
    }
  }

  CHECK(cwnd_before > 0);
  CHECK(cwnd_after > 0);
  // 乘性降窗比例必须落在 beta 附近（允许一个 RTT 内的窗口增长误差）
  const double ratio = double(cwnd_after) / double(cwnd_before);
  CHECK(ratio > 0.66 && ratio < 0.74);
}

// ---- 对端可控输入的边界 ----

TEST(StreamIdBeyondLimitIsDropped) {
  // sid 来自线上：一个 sid 很大的包不能让接收端 resize 出巨大的流表
  LinkParams p;
  SimLink link(p);
  TransportConfig cfg;
  cfg.max_streams = 8;
  Transport t(link, 2, 1, cfg);

  const auto deliver = [&](u32 sid, u64 pn) {
    const u8 body[16] = {7};
    u8 payload[kMaxPayload];
    StreamFrame f;
    f.sid = sid;
    f.data = Bytes(body, sizeof body);
    const std::size_t n = EncodeStream(MutBytes(payload, sizeof payload), f);
    Header h;
    h.pkt_num = pn;
    h.payload_len = u16(n);
    u8 pkt[kMtu];
    const std::size_t hn = EncodeHeader(h, MutBytes(pkt, sizeof pkt));
    std::memcpy(pkt + hn, payload, n);
    t.OnPacket(Bytes(pkt, hn + n), Time(pn));
  };

  deliver(1'000'000, 1);
  CHECK_EQ(t.stats().stream_limit, 1);
  CHECK_EQ(t.RecvBufferSize(1'000'000), 0);
  CHECK_EQ(t.ReadableBytes(1'000'000), 0);

  deliver(7, 2);  // 上限内的最后一个 sid 正常收
  CHECK_EQ(t.stats().stream_limit, 1);
  CHECK_EQ(t.ReadableBytes(7), 16);
}

TEST(AppLimitedSenderKeepsCwndBounded) {
  // 应用写入速率远低于链路：cwnd 不能随 ACK 无限上涨（RFC 7661）。
  // 修复前同一场景 cwnd 涨到约 6.8 MB，实际在途只有 4 KB。
  LinkParams p;
  p.bandwidth_mbps = 1000;
  p.delay_us = 1000;
  p.queue_us = 5000;
  Rig r(p);
  const u32 sid = r.a.OpenStream();
  const auto chunk = MakeData(1400, 3);
  const u64 initial = r.a.Cwnd();

  u64 max_inflight = 0;
  std::vector<u8> pkt;
  for (Time now = 0; now < 2'000'000; now += 100) {
    if (now % 1000 == 0 && now < 1'900'000) r.a.Write(sid, Bytes(chunk));  // 留 100 ms 收尾
    r.a.Tick(now);
    r.b.Tick(now);
    while (r.link.Poll(1, &pkt, now)) r.a.OnPacket(Bytes(pkt), now);
    while (r.link.Poll(2, &pkt, now)) r.b.OnPacket(Bytes(pkt), now);
    r.Drain();
    max_inflight = std::max<u64>(max_inflight, r.a.InFlight());
  }
  CHECK(max_inflight < initial);       // 场景确实是应用受限
  CHECK(r.a.Cwnd() <= 2 * initial);    // 窗口没有被未经验证的 ACK 撑大
  CHECK_EQ(r.Got(sid).size(), 1900u * 1400u);  // 数据照常送达
}

TEST(MicrosecondRttIsNotPacingLocked) {
  // 10 µs RTT、10 Gbps：pacing 若按 100 µs 的 SRTT 下限算速率，在途只有窗口的两成，
  // 慢启动的"用了一半以上"判据永远不成立，cwnd 停在初始值附近不涨，吞吐被锁在
  // cwnd / 100 µs × 2。修复前同一场景 goodput 2.9 Gbps、cwnd 停在 19 KB；
  // 修复后 9.2 Gbps（链路的 92%）。
  // 带宽取 10 Gbps 而不是更高：SimLink 的串行化时间按整微秒取整（sim.cpp），
  // 1400 B 包在 40 Gbps 下 0.28 µs 会舍成 0，链路等于不限速。
  LinkParams p;
  p.delay_us = 5;
  p.bandwidth_mbps = 10'000;
  TransportConfig cfg;
  cfg.initial_max_data = 64ull << 20;
  cfg.recv_window_bytes = 64ull << 20;
  Rig r(p, cfg);
  const u32 sid = r.a.OpenStream();
  const auto data = MakeData(16u << 20, 11);
  r.a.Write(sid, Bytes(data));

  std::vector<u8> pkt;
  Time now = 0;
  for (; now < 200'000 && !r.a.SendComplete(); ++now) {
    r.a.Tick(now);
    r.b.Tick(now);
    while (r.link.Poll(1, &pkt, now)) r.a.OnPacket(Bytes(pkt), now);
    while (r.link.Poll(2, &pkt, now)) r.b.OnPacket(Bytes(pkt), now);
    r.Drain();
  }
  CHECK(r.a.SendComplete());
  CHECK(r.got.size() == 1 && r.got[0] == data);
  const double gbps = double(data.size()) * 8.0 / double(now) / 1000.0;
  std::printf("    goodput %.1f Gbps, cwnd %.0f KB, %llu us\n", gbps,
              double(r.a.Cwnd()) / 1024.0, (unsigned long long)now);
  CHECK(gbps > 6.0);
}

// ---- PTO（RFC 9002 §6.2）----

namespace {
// 连续驱动两端，每个 tick 回调一次 probe(now)；probe 返回 true 时停止
Time Drive(Rig& r, Time limit, const std::function<bool(Time)>& probe) {
  std::vector<u8> pkt;
  for (Time now = 0; now < limit; now += 100) {
    r.a.Tick(now);
    r.b.Tick(now);
    while (r.link.Poll(1, &pkt, now)) r.a.OnPacket(Bytes(pkt), now);
    while (r.link.Poll(2, &pkt, now)) r.b.OnPacket(Bytes(pkt), now);
    r.Drain();
    if (probe(now)) return now;
  }
  return 0;
}
}  // namespace

TEST(PtoRecoversTailLossFasterThanOldRto) {
  // 尾部丢包：最后一批数据包丢了，后面没有新包能触发包阈值，只能靠定时器。
  // 旧实现要等 200 ms 下限的 RTO；PTO ≈ SRTT + 4·RTTVAR + ack_delay，RTT 2 ms 时约 5 ms。
  LinkParams p;
  p.bandwidth_mbps = 100;
  p.delay_us = 1000;
  const auto data = MakeData(256 * 1024, 5);

  // 第一遍（无丢包）：记下最后一个新字节发出的时刻
  Time last_new = 0;
  {
    Rig r(p);
    const u32 sid = r.a.OpenStream();
    r.a.Write(sid, Bytes(data));
    Drive(r, 2'000'000, [&](Time now) {
      if (r.a.stats().bytes_sent >= data.size()) {
        last_new = now;
        return true;
      }
      return false;
    });
  }
  CHECK(last_new > 2000);

  // 第二遍：同一种子、同一时序，从最后一个新字节发出前 1 ms 起丢 6 ms。
  // 窗口要盖住时间阈值判丢后的那轮重传，否则时间阈值就能自己补回来，测不到 PTO。
  // 丢包窗口结束后路径恢复，PTO 探测包是唯一能触发新 ACK 的东西。
  LinkParams q = p;
  q.loss_from_us = last_new - 1000;
  q.loss_to_us = last_new + 5000;
  Rig r(q);
  const u32 sid = r.a.OpenStream();
  r.a.Write(sid, Bytes(data));
  const Time done = Drive(r, 2'000'000, [&](Time) {
    return r.a.SendComplete() && r.Got(sid).size() == data.size();
  });
  CHECK(done > 0);
  CHECK(r.Got(sid) == data);
  CHECK(r.link.dropped() > 0);       // 确实制造了尾部丢包
  CHECK(r.a.stats().pto_fires >= 1);  // 并且是 PTO 补回来的
  CHECK(done - last_new < 50'000);   // 远小于旧的 200 ms RTO 下限
}

TEST(PtoBacksOffExponentiallyOnBlackhole) {
  // 路径完全不通：PTO 必须指数退避，不能按固定周期持续重发
  LinkParams p;
  p.bandwidth_mbps = 100;   // 4 MB 需要约 340 ms，黑洞开始时一定还在传
  p.delay_us = 1000;
  p.loss_from_us = 50'000;  // 50 ms 后两个方向都进入黑洞，持续 2 s
  p.loss_to_us = 2'050'000;
  Rig r(p);
  const auto data = MakeData(4 << 20, 6);
  const u32 sid = r.a.OpenStream();
  r.a.Write(sid, Bytes(data));

  u64 ptos_in_hole = 0;
  double pto_ms_at_end = 0;
  bool checked = false;
  const Time done = Drive(r, 30'000'000, [&](Time now) {
    if (!checked && now >= 2'049'900) {
      ptos_in_hole = r.a.stats().pto_fires;
      pto_ms_at_end = r.a.stats().pto_ms;
      checked = true;
    }
    return r.a.SendComplete();
  });
  // 2 s 黑洞、基础 PTO 约 5 ms：不退避会触发约 400 次，退避后约 log2(2000/5) ≈ 9 次
  CHECK(ptos_in_hole >= 5);
  CHECK(ptos_in_hole <= 12);
  CHECK(pto_ms_at_end > 200.0);
  // 路径恢复后能继续传完，并且退避已清零
  CHECK(done > 0);
  CHECK(r.Got(sid) == data);
  CHECK(r.a.stats().pto_ms < 50.0);
}

TEST(PersistentCongestionCollapsesCwnd) {
  // 黑洞横跨多个 PTO：判丢时应识别为持续拥塞，窗口回到最小值，而不是只降一次 β
  LinkParams p;
  p.bandwidth_mbps = 100;
  p.delay_us = 1000;
  p.loss_from_us = 100'000;
  p.loss_to_us = 400'000;
  Rig r(p);
  const auto data = MakeData(8 << 20, 7);
  const u32 sid = r.a.OpenStream();
  r.a.Write(sid, Bytes(data));

  u64 cwnd_before = 0;
  u64 cwnd_min_after = ~0ull;
  const Time done = Drive(r, 30'000'000, [&](Time now) {
    if (now < 100'000) cwnd_before = r.a.Cwnd();
    if (now > 400'000 && now < 500'000) cwnd_min_after = std::min<u64>(cwnd_min_after, r.a.Cwnd());
    return r.a.SendComplete();
  });
  CHECK(cwnd_before > 20 * 1368);  // 先涨起来，后面的回落才有意义
  CHECK(r.a.stats().persistent_congestion >= 1);
  CHECK(cwnd_min_after <= 4 * 1368);  // 回到最小窗口附近，而不是 0.7 × cwnd_before
  CHECK(done > 0);
  CHECK(r.Got(sid) == data);
}

// 发送缓冲按确认释放。旧实现 Write 只往一个 vector 追加、从不截断，长连接写了多少就占多少内存。
// 这里边发边写 64 MB（发送端只领先 1 MB），结束时占用的应当只有在途 + 未发的那一点，
// 而且逐字节交付不受影响——释放错了块，重传会读到别的数据，比对必然失败。
TEST(SendBufferReleasedAsDataIsAcked) {
  LinkParams p;
  p.bandwidth_mbps = 400.0;
  p.delay_us = 2'000;
  p.loss_pct = 0.5;  // 有重传：确认前缀会出现空洞，释放必须等空洞补上
  p.seed = 5;
  TransportConfig cfg;
  cfg.initial_max_data = 8ull << 20;
  cfg.recv_window_bytes = 8ull << 20;
  Rig r(p, cfg);
  const u32 sid = r.a.OpenStream();
  const std::size_t kTotal = 64u << 20, kStep = 1u << 20;
  std::vector<u8> chunk(kStep);
  u64 written = 0, x = 12345;
  std::size_t peak = 0;
  std::vector<u8> expect_tail;  // 只保留最后一块的期望内容，其余用滚动哈希比
  u64 want_hash = 1469598103934665603ull, got_hash = 1469598103934665603ull;
  std::size_t got_len = 0;
  std::vector<u8> pkt;
  bool done = false;
  for (Time now = 0; now < 30'000'000 && !done; now += 50) {
    if (written < kTotal && written - r.a.StreamSentBytes(sid) < kStep) {
      for (auto& b : chunk) {
        x = x * 6364136223846793005ull + 1442695040888963407ull;
        b = u8(x >> 56);
        want_hash = (want_hash ^ b) * 1099511628211ull;
      }
      r.a.Write(sid, Bytes(chunk));
      written += kStep;
    }
    r.a.Tick(now);
    r.b.Tick(now);
    while (r.link.Poll(1, &pkt, now)) r.a.OnPacket(Bytes(pkt), now);
    while (r.link.Poll(2, &pkt, now)) r.b.OnPacket(Bytes(pkt), now);
    for (Bytes v = r.b.Peek(sid); !v.empty(); v = r.b.Peek(sid)) {
      for (u8 b : v) got_hash = (got_hash ^ b) * 1099511628211ull;
      got_len += v.size();
      r.b.Consume(sid, v.size());
    }
    peak = std::max(peak, r.a.SendBufferBytes());
    done = written == kTotal && r.a.SendComplete() && got_len == kTotal;
  }
  std::printf("    wrote %zu MB, send buffer peak %.2f MB, final %.2f MB\n", kTotal >> 20,
              double(peak) / 1048576.0, double(r.a.SendBufferBytes()) / 1048576.0);
  CHECK(done);
  CHECK(got_hash == want_hash);
  CHECK(peak < (8u << 20));                     // 远小于 64 MB：受流控窗口 + 1 MB 领先量约束
  CHECK(r.a.SendBufferBytes() <= (128u << 10));  // 全部确认后最多剩两块（当前写入块 + 对齐余量）
}

// 1 Gbps × 100 ms 的 BDP 是 12.5 MB（约 9100 包）。旧实现的在途包表固定 8192 槽、
// 默认 max_cwnd 8 MB，在途被卡在 8 MB 左右，吞吐上不去（约 8 MB / 100 ms ≈ 670 Mbps）。
TEST(LargeBdpPathNotCappedByInflightTable) {
  LinkParams p;
  p.bandwidth_mbps = 1000.0;
  p.delay_us = 50'000;
  p.queue_us = 100'000;  // 1 BDP
  TransportConfig cfg;
  cfg.cc.algo = CcAlgo::kBbr;  // Startup 几个 RTT 就能把在途推到 2 × BDP，测得快
  cfg.initial_max_data = 256ull << 20;
  cfg.recv_window_bytes = 64ull << 20;
  Rig r(p, cfg);
  const u32 sid = r.a.OpenStream();
  std::vector<u8> chunk(4u << 20, 0x6b);
  u64 written = 0, max_inflight = 0, at_2s = 0;
  std::vector<u8> pkt;
  for (Time now = 0; now < 4'000'000; now += 10) {
    if (written - r.a.StreamSentBytes(sid) < chunk.size()) {
      r.a.Write(sid, Bytes(chunk));
      written += chunk.size();
    }
    r.a.Tick(now);
    r.b.Tick(now);
    while (r.link.Poll(1, &pkt, now)) r.a.OnPacket(Bytes(pkt), now);
    while (r.link.Poll(2, &pkt, now)) r.b.OnPacket(Bytes(pkt), now);
    for (Bytes v = r.b.Peek(sid); !v.empty(); v = r.b.Peek(sid)) r.b.Consume(sid, v.size());
    max_inflight = std::max<u64>(max_inflight, r.a.InFlight());
    if (now == 2'000'000) at_2s = r.b.DeliveredBytes();
  }
  const double mbps = double(r.b.DeliveredBytes() - at_2s) * 8.0 / 2e6;
  std::printf("    max inflight %.1f MB, goodput 2-4 s %.0f Mbps\n",
              double(max_inflight) / 1048576.0, mbps);
  CHECK(max_inflight > (12u << 20));
  CHECK(mbps > 900.0);
}

// ---- ACK 区间生成：跳字扫描必须与逐位扫描逐段一致 ----

namespace {

// 逐位扫描的参考实现：给定接收到的包号集合和位图下界，按降序列出最多 16 段连续区间
std::vector<std::pair<u64, u64>> RefAckRanges(const std::vector<bool>& got, u64 base, u64 hi) {
  std::vector<std::pair<u64, u64>> out;
  long long p = static_cast<long long>(hi);
  while (p >= static_cast<long long>(base) && out.size() < kMaxAckRanges) {
    while (p >= static_cast<long long>(base) && !got[std::size_t(p)]) --p;
    if (p < static_cast<long long>(base)) break;
    const u64 top = u64(p);
    while (p - 1 >= static_cast<long long>(base) && got[std::size_t(p - 1)]) --p;
    out.push_back({u64(p), top});
    --p;
  }
  return out;
}

// 按 got 的模式把包号依次喂给接收端，强制发出一个 ACK，返回它携带的区间
std::vector<std::pair<u64, u64>> AckRangesFor(const std::vector<bool>& got) {
  LinkParams p;
  SimLink link(p);
  Transport t(link, 2, 1, TransportConfig{});
  const u8 body[8] = {1};
  Time now = 0;
  for (std::size_t pn = 0; pn < got.size(); ++pn) {
    if (!got[pn]) continue;
    u8 payload[64];
    StreamFrame f;
    f.sid = 0;
    f.data = Bytes(body, sizeof body);  // 同一 offset 反复送：接收端按 offset 幂等去重
    const std::size_t n = EncodeStream(MutBytes(payload, sizeof payload), f);
    Header h;
    h.pkt_num = pn;
    h.payload_len = u16(n);
    u8 pkt[kMtu];
    const std::size_t hn = EncodeHeader(h, MutBytes(pkt, sizeof pkt));
    std::memcpy(pkt + hn, payload, n);
    t.OnPacket(Bytes(pkt, hn + n), ++now);
  }
  t.Tick(now + 1'000'000);  // 越过 ACK 合并窗口，把挂起的 ACK 发出去

  std::vector<std::pair<u64, u64>> last;
  std::vector<u8> pkt;
  while (link.Poll(1, &pkt, now + 10'000'000)) {
    Header h;
    Decoded d;
    if (!DecodeHeader(Bytes(pkt), &h)) continue;
    if (!DecodeFrames(Bytes(pkt).subspan(kHeaderSize, h.payload_len), &d) || !d.has_ack) continue;
    last.clear();
    for (u8 i = 0; i < d.ack.count; ++i) last.push_back({d.ack.lo[i], d.ack.hi[i]});
  }
  return last;
}

void CheckAckRanges(const std::vector<bool>& got) {
  u64 hi = 0;
  for (std::size_t i = 0; i < got.size(); ++i) {
    if (got[i]) hi = i;
  }
  const u64 base = hi > 16383 ? hi - 16383 : 0;  // 接收位图 16384 位，跟着最高包号滑动
  const auto want = RefAckRanges(got, base, hi);
  const auto have = AckRangesFor(got);
  CHECK_EQ(have.size(), want.size());
  for (std::size_t i = 0; i < std::min(have.size(), want.size()); ++i) {
    if (have[i] != want[i]) {
      std::printf("    段 %zu: 得到 [%llu, %llu]，应为 [%llu, %llu]\n", i,
                  (unsigned long long)have[i].first, (unsigned long long)have[i].second,
                  (unsigned long long)want[i].first, (unsigned long long)want[i].second);
      CHECK(false);
      break;
    }
  }
}

}  // namespace

TEST(AckRangesHolesOnWordBoundaries) {
  // 空洞落在 64 位字的首尾两侧：跳字扫描最容易差一位的地方
  std::vector<bool> got(700, true);
  for (std::size_t pn : {0, 1, 63, 64, 127, 191, 192, 255, 256, 257, 383, 448, 511, 640, 699}) {
    got[pn] = false;
  }
  CheckAckRanges(got);
}

TEST(AckRangesFullSlidingBitmap) {
  // 不丢包、包号超过位图宽度：整张位图是一段连续 1，区间下界是滑动后的位图下界
  CheckAckRanges(std::vector<bool>(40'000, true));
  std::vector<bool> got(40'000, true);
  got[40'000 - 16384 + 5] = false;  // 位图底部附近的一个洞
  CheckAckRanges(got);
}

TEST(AckRangesRandomLoss) {
  Rng rng(42);
  for (int round = 0; round < 4; ++round) {
    std::vector<bool> got(40'000);
    for (std::size_t i = 0; i < got.size(); ++i) got[i] = rng.NextUnit() > 0.01;
    got.back() = true;
    CheckAckRanges(got);
  }
}

TEST(MicrosecondRttRecoversFromRandomLossAtRenoSpeed) {
  // 10 µs RTT、10 Gbps、0.3% 随机丢包：每次丢包降窗后，CUBIC 的回涨全靠 Reno 友好项
  // （三次项在微秒级 RTT 下几毫秒内几乎为 0）。该项的 RTT 曾被下限钳在 100 µs，回涨比
  // Reno 慢 10 倍，窗口在丢包间隔里长不回来：修复前 goodput 5.75 Gbps；
  // 修复后 9.18 Gbps（SimLink 串行化按整微秒取整，1400 B 包在此带宽下实际可用约 10.9 Gbps）。
  LinkParams p;
  p.delay_us = 5;
  p.bandwidth_mbps = 10'000;
  p.loss_pct = 0.3;
  p.seed = 1;
  TransportConfig cfg;
  cfg.initial_max_data = 64ull << 20;
  cfg.recv_window_bytes = 64ull << 20;
  Rig r(p, cfg);
  const u32 sid = r.a.OpenStream();
  const auto data = MakeData(16u << 20, 13);
  r.a.Write(sid, Bytes(data));

  std::vector<u8> pkt;
  Time now = 0;
  for (; now < 500'000 && !(r.a.SendComplete() && r.Got(sid).size() == data.size()); ++now) {
    r.a.Tick(now);
    r.b.Tick(now);
    while (r.link.Poll(1, &pkt, now)) r.a.OnPacket(Bytes(pkt), now);
    while (r.link.Poll(2, &pkt, now)) r.b.OnPacket(Bytes(pkt), now);
    r.Drain();
  }
  CHECK(r.Got(sid) == data);
  const double gbps = double(data.size()) * 8.0 / double(now) / 1000.0;
  std::printf("    goodput %.2f Gbps, %llu us\n", gbps, (unsigned long long)now);
  CHECK(gbps > 8.5);
}

TEST(AckRangesUnalignedBase) {
  // 环形位图里 64 位字按包号对齐。recv_base_ 不在字边界上时，它所在的字里低于它的那些位
  // 属于窗口顶端的包号（满窗口时都是 1）——扫描到这个字必须把它们屏蔽掉，否则最后一段会
  // 越过下界。之前的用例下界恰好都是 64 的倍数，测不到这里。
  for (std::size_t extra : {std::size_t(1), std::size_t(10), std::size_t(63), std::size_t(64),
                            std::size_t(65), std::size_t(100), std::size_t(127)}) {
    const std::size_t n = 40'000 + extra;
    const std::size_t hi = n - 1;
    const std::size_t base = hi - 16383;
    CheckAckRanges(std::vector<bool>(n, true));  // 整窗口一段，下界必须正好是 base

    std::vector<bool> got(n, true);
    got[base] = false;      // 下界本身是洞
    got[base + 2] = false;  // 下界上方紧挨着的洞
    got[hi - 1] = false;    // 窗口顶端（与下界同一个物理字的那一圈）
    CheckAckRanges(got);

    // 下界以上全收到、下界所在字里低于它的槽（= 窗口顶端的包号）有一个洞：
    // 不屏蔽的话，连续 1 的起点会被定到这个洞的上一位，越过下界
    std::vector<bool> wrap(n, true);
    wrap[hi - 2] = false;  // 槽号 = (base - 3) mod 16384，与下界同字（base % 64 ≥ 3 时）
    CheckAckRanges(wrap);

    std::vector<bool> top(n, true);
    for (std::size_t i = 0; i < 64; ++i) top[base - 64 + i] = (i % 3 != 0);  // 下界以下的旧包
    top[base + 63] = false;
    CheckAckRanges(top);
  }
}
