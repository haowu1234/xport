// DPDK 后端基准（原型）。
//
// 一个进程、一个线程、两个 DPDK 端口背靠背：默认是 vhost-user 后端 ↔ virtio-user 前端，
// 通过一个 unix socket 互连，数据走共享内存里的 virtqueue。两端各挂一个 Transport，
// 和 xport_udp_bench 的回环模式同构——这样两组数字的差别只来自 IO 后端。
//
// 测两件事：
//   1. 裸端点吞吐：不跑协议，只用 DpdkEndpoint 单向灌满载报文（默认 1380 B，随 --mtu）。
//      这是"IO 路径 + 一次编码 + 两次拷贝 + 校验和"的天花板。
//   2. xport 全协议：大块传输，校验数据，报吞吐、重传和每种丢弃计数。
//
// 默认设备是纯软件的，不需要网卡，虚拟机里就能跑；但虚拟机里的数字**只说明功能通了**，
// 不能当性能结论——要在真机 + 真网卡上重测。需要 root（或 hugepage 权限）。
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>

#include "xport/dpdk.h"
#include "xport/poller.h"
#include "xport/transport.h"

using namespace xport;

namespace {

const char* kDefaultEal =
    "-l 0 --no-pci --file-prefix=xport_bench --log-level=lib.eal:warning "
    // vhost-user 协议最多 8 个共享内存区域；不加这一项时每个 2 MB hugepage 一个 fd，
    // virtio-user 启动会报 "Too many memory regions"，设备起不来、包全被丢
    "--single-file-segments "
    // 预分配 1 GB 堆。同一进程里不加会死锁：virtio-user 启动时持有 EAL 内存配置读锁去发
    // SET_MEM_TABLE 并同步等应答（virtio_user_dev.c:305-309），vhost 处理这条消息要
    // rte_malloc，堆不够就得扩容，扩容要同一把锁的写锁（malloc_heap.c:502）——rwlock 是自旋锁，
    // 表现为 vhost 事件线程 100% CPU、主线程卡在 recvfrom。预分配够了堆就不用扩，也就不取写锁。
    "-m 1024 "
    "--vdev net_vhost0,iface=/tmp/xport-vhost.sock,queues=1";

// virtio-user 不能和 vhost 一起写在 EAL 参数里，要等 vhost 端口 configure 之后再热插。
// vhost PMD 是在 eth_dev_configure 里才调 rte_vhost_driver_start 开始监听的
// （DPDK 26.11 drivers/net/vhost/rte_eth_vhost.c:1148），不是探测时。同一进程里两种主从都会卡住：
//   * vhost 当服务端（默认）：virtio-user 在 rte_eal_init 探测时就去连，socket 还不存在
//     → "connect error, No such file or directory"，设备探测失败。
//   * 反过来 virtio-user 当服务端（server=1）：它在探测阶段同步 accept() 等客户端，而客户端
//     vhost 要等 rte_eal_init 返回、端口 configure 才连 → 主线程永远卡在 accept，CPU 0%。
// 所以顺序是：EAL（只带 vhost）→ Open(vhost，此时开始监听）→ 热插 virtio-user → Open(virtio-user)。
// 握手由 vhost 的控制线程并发处理，virtio-user 的同步请求能拿到应答。
// 两个进程分开跑（各自 rte_eal_init）时没有这个问题。
const char* kDefaultHotplug = "net_virtio_user0,path=/tmp/xport-vhost.sock,queues=1";

// ---- 与 xport_udp_bench 相同的分块不变哈希（见那边的注释） ----
inline u64 MixWord(u64 h, u64 w) {
  h ^= w * 0xff51afd7ed558ccdull;
  h = (h << 27) | (h >> 37);
  return h * 0x9E3779B97F4A7C15ull + 0x165667B19E3779F9ull;
}

struct Hash {
  u64 h = 0x9E3779B97F4A7C15ull;
  u8 tail[8] = {};
  int tail_n = 0;

  void Update(Bytes b) {
    std::size_t i = 0;
    if (tail_n > 0) {
      while (tail_n < 8 && i < b.size()) tail[tail_n++] = b[i++];
      if (tail_n < 8) return;
      u64 w = 0;
      std::memcpy(&w, tail, 8);
      h = MixWord(h, w);
      tail_n = 0;
    }
    for (; i + 8 <= b.size(); i += 8) {
      u64 w = 0;
      std::memcpy(&w, b.data() + i, 8);
      h = MixWord(h, w);
    }
    while (i < b.size()) tail[tail_n++] = b[i++];
  }

  u64 Final() const {
    u64 hh = h;
    if (tail_n > 0) {
      u64 w = 0;
      std::memcpy(&w, tail, std::size_t(tail_n));
      hh = MixWord(hh, w ^ (u64(tail_n) << 56));
    }
    return hh ^ (hh >> 29);
  }
};

std::vector<u8> MakeData(std::size_t n, u32 seed) {
  std::vector<u8> v(n);
  u64 s = u64(seed) * 0x9E3779B97F4A7C15ull + 1;
  for (std::size_t i = 0; i < n; ++i) {
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    v[i] = u8(s);
  }
  return v;
}

std::vector<std::string> Split(const std::string& s) {
  std::istringstream in(s);
  std::vector<std::string> out;
  for (std::string w; in >> w;) out.push_back(w);
  return out;
}

// vhost-user 的服务端遇到残留的 socket 文件会 bind 失败（上次被 kill -9 时就会留下）。
// 只删服务端那一侧的路径：客户端的路径可能属于另一个正在运行的进程。
void RemoveStaleVhostSockets(const std::vector<std::string>& eal) {
  const auto value = [](const std::string& a, const char* key) {
    const auto p = a.find(key);
    if (p == std::string::npos) return std::string();
    const std::size_t from = p + std::strlen(key);
    return a.substr(from, a.find(',', from) - from);
  };
  for (const auto& a : eal) {
    std::string path;
    if (a.rfind("net_vhost", 0) == 0 && a.find("client=1") == std::string::npos) {
      path = value(a, "iface=");
    } else if (a.rfind("net_virtio_user", 0) == 0 && a.find("server=1") != std::string::npos) {
      path = value(a, "path=");
    }
    if (!path.empty()) ::unlink(path.c_str());
  }
}

struct Opts {
  std::string eal = kDefaultEal;
  std::string hotplug = kDefaultHotplug;
  std::string dev_a = "net_vhost0";
  std::string dev_b = "net_virtio_user0";
  double mb = 64;
  int runs = 5;
  int streams = 1;
  u64 window = 4ull << 20;
  CcAlgo algo = CcAlgo::kCubic;
  bool udp_checksum = true;
  bool offload = true;
  bool copy_rx = false;  // true = 走 Recv 拷进 Batch 的旧路径（A/B 对照）
  bool copy_tx = false;  // true = 发包不借 mbuf，拷贝进去（A/B 对照）
  bool verify = true;
  std::size_t burst = 32;
  double raw_s = 2.0;
  double limit_s = 60.0;
  // 等待方式：false = 忙轮询（默认）；true = 这一轮没收到包就开收包中断、
  // 按 Transport::NextWakeup() 睡进 Poller，来包被唤醒
  bool sleep = false;
  u32 spin_us = 50;
  double idle_s = 0;      // > 0：空闲连接跑这么多秒，只量 CPU
  int rpc_rounds = 0;     // > 0：小消息模式
  int pingpong = 0;       // > 0：两个线程各管一端，乒乓 N 次，量往返时延（含被包唤醒）
  int server_cpu = 1;
  std::size_t mtu = kMtu;  // xport 报文长度（两端、端点、Transport 一致）     // 乒乓服务端线程绑的核（主线程被 EAL 绑在 -l 指定的核上）
  std::size_t msg = 256;
  u32 gap_us = 1000;
};

// 已排序的样本取分位数（最近秩，不插值）
double Percentile(const std::vector<double>& sorted, double q) {
  return sorted.empty() ? 0.0 : sorted[std::size_t(q * double(sorted.size() - 1))];
}

double CpuMs() {
  timespec ts;
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
  return double(ts.tv_sec) * 1000.0 + double(ts.tv_nsec) / 1e6;
}

// 没事可做时的等待。sleep 模式：两端都开收包中断（开完各自补收一次，补到包就不睡），
// 睡到截止时刻或被包叫醒，醒来关中断。spin 模式什么都不做，调用方接着轮询。
struct Waiter {
  DpdkEndpoint& a;
  DpdkEndpoint& b;
  Poller* poller = nullptr;  // nullptr = spin 模式
  u32 spin_us = 50;

  void Idle(Time deadline, Time now) {
    if (poller == nullptr) return;
    const bool ok = a.ArmRxWakeup() && b.ArmRxWakeup();
    if (ok) poller->WaitUntil(deadline, now, spin_us);
    a.DisarmRxWakeup();
    b.DisarmRxWakeup();
  }
};

struct EpCounters {
  u64 send_fail = 0, tx_nombuf = 0, rx_filtered = 0, rx_malformed = 0, rx_bad_csum = 0;
  u64 rx_csum_trusted = 0;
  u64 tx_bursts = 0, rx_bursts = 0, empty_polls = 0;
};

EpCounters Snap(const DpdkEndpoint& a, const DpdkEndpoint& b) {
  EpCounters c;
  c.send_fail = a.send_fail() + b.send_fail();
  c.tx_nombuf = a.tx_nombuf() + b.tx_nombuf();
  c.rx_filtered = a.rx_filtered() + b.rx_filtered();
  c.rx_malformed = a.rx_malformed() + b.rx_malformed();
  c.rx_bad_csum = a.rx_bad_csum() + b.rx_bad_csum();
  c.rx_csum_trusted = a.rx_csum_trusted() + b.rx_csum_trusted();
  c.tx_bursts = a.tx_bursts() + b.tx_bursts();
  c.rx_bursts = a.rx_bursts() + b.rx_bursts();
  c.empty_polls = a.empty_polls() + b.empty_polls();
  return c;
}

void PrintCounters(const EpCounters& c) {
  std::printf("   端点: 发送丢弃 %llu（其中 mbuf 耗尽 %llu）| 收到但过滤 %llu、畸形 %llu、"
              "UDP 校验和错 %llu、凭 offload 免验 %llu | "
              "tx burst %llu、rx burst %llu（空 %llu）\n",
              (unsigned long long)c.send_fail, (unsigned long long)c.tx_nombuf,
              (unsigned long long)c.rx_filtered, (unsigned long long)c.rx_malformed,
              (unsigned long long)c.rx_bad_csum, (unsigned long long)c.rx_csum_trusted,
              (unsigned long long)c.tx_bursts,
              (unsigned long long)c.rx_bursts, (unsigned long long)c.empty_polls);
}

// 把两端残留的包收干净：上一轮的 ACK 迟到了会被新一轮的 Transport 当成噪声
void Drain(DpdkEndpoint& a, DpdkEndpoint& b, Batch* scratch) {
  const Time until = MonotonicUs() + 50'000;
  while (MonotonicUs() < until) {
    a.Recv(scratch, 0);
    b.Recv(scratch, 0);
  }
}

// ---- 1. 裸端点：A 单向灌 B，不跑协议 ----
void RunRaw(DpdkEndpoint& a, DpdkEndpoint& b, const Opts& o) {
  const std::vector<u8> pkt = MakeData(o.mtu - kHeaderSize, 99);  // 与 xport 满载报文同尺寸
  Batch rx;
  rx.reserve(64);
  a.ResetCounters();
  b.ResetCounters();

  u64 got = 0, bytes = 0;
  const Time t0 = MonotonicUs();
  const Time end = t0 + Time(o.raw_s * 1e6);
  Time now = t0;
  while (now < end) {
    for (std::size_t i = 0; i < o.burst; ++i) a.SendQueued(Bytes(pkt), now);
    a.FlushSend(now);
    const std::size_t n = b.Recv(&rx, now);
    for (std::size_t i = 0; i < n; ++i) bytes += rx[i].data.size();
    got += n;
    now = MonotonicUs();
  }
  const double s = double(now - t0) / 1e6;
  std::printf("裸端点 A→B，%zu B 载荷，%.1f s：收 %.2f Mpps，%.0f Mbps（载荷），"
              "发 %llu / 收 %llu，每包 %.0f ns（发+收同一核）\n",
              pkt.size(), s, double(got) / s / 1e6, double(bytes) * 8 / s / 1e6,
              (unsigned long long)a.sent(), (unsigned long long)got,
              got ? s * 1e9 / double(got) : 0.0);
  PrintCounters(Snap(a, b));
}

// ---- 2. xport 全协议 ----
struct Result {
  double mbps = 0, wall_ms = 0, srtt_ms = 0;
  u64 pkts = 0, retr = 0, lost = 0, pto = 0;
  bool ok = false, complete = false;
  EpCounters ep;
};

Result RunXport(DpdkEndpoint& a, DpdkEndpoint& b, const Opts& o, Waiter& w) {
  Result r;
  a.ResetCounters();
  b.ResetCounters();

  TransportConfig tc;
  tc.mtu = u32(o.mtu);
  tc.initial_max_data = o.window;
  tc.recv_window_bytes = o.window;
  tc.cc.algo = o.algo;
  Transport tx(a, tc);
  Transport rx(b, tc);

  const std::size_t total = std::size_t(o.mb * 1048576.0);
  const std::size_t share = total / std::size_t(o.streams);
  std::vector<std::vector<u8>> payloads;
  std::vector<u32> sids;
  std::vector<Hash> got_hash, want_hash;
  std::vector<std::size_t> counts;
  for (int k = 0; k < o.streams; ++k) {
    const std::size_t n =
        (k + 1 == o.streams) ? total - share * std::size_t(o.streams - 1) : share;
    payloads.push_back(MakeData(n, u32(k + 1)));
    sids.push_back(tx.OpenStream());
    got_hash.emplace_back();
    want_hash.emplace_back();
    want_hash.back().Update(Bytes(payloads.back()));
    counts.push_back(0);
  }
  for (int k = 0; k < o.streams; ++k) tx.Write(sids[std::size_t(k)], Bytes(payloads[std::size_t(k)]));

  Batch ba, bb;
  ba.reserve(64);
  bb.reserve(64);
  const Time t0 = MonotonicUs();
  const Time limit = Time(o.limit_s * 1e6);
  Time now = 0;
  while (!tx.SendComplete() && now < limit) {
    now = MonotonicUs() - t0;
    tx.Tick(now);
    rx.Tick(now);
    std::size_t got = 0;
    if (o.copy_rx) {
      const std::size_t n1 = a.Recv(&ba, now);
      for (std::size_t i = 0; i < n1; ++i) tx.OnPacket(Bytes(ba[i].data), now);
      const std::size_t n2 = b.Recv(&bb, now);
      for (std::size_t i = 0; i < n2; ++i) rx.OnPacket(Bytes(bb[i].data), now);
      got = n1 + n2;
    } else {
      // 零拷贝：报文直接从 mbuf 解析，回调返回后 mbuf 才释放
      got = tx.PollRecv(now) + rx.PollRecv(now);
    }
    if (got == 0) w.Idle(std::min({tx.NextWakeup(), rx.NextWakeup(), limit}), now);
    for (int k = 0; k < o.streams; ++k) {
      for (;;) {
        Bytes v = rx.Peek(sids[std::size_t(k)]);
        if (v.empty()) break;
        if (o.verify) got_hash[std::size_t(k)].Update(v);
        counts[std::size_t(k)] += v.size();
        rx.Consume(sids[std::size_t(k)], v.size());
      }
    }
  }
  const Time wall = MonotonicUs() - t0;

  std::size_t delivered = 0;
  bool all = true, hash_ok = true;
  for (int k = 0; k < o.streams; ++k) {
    delivered += counts[std::size_t(k)];
    if (counts[std::size_t(k)] != payloads[std::size_t(k)].size()) all = false;
    if (o.verify && got_hash[std::size_t(k)].Final() != want_hash[std::size_t(k)].Final()) {
      hash_ok = false;
    }
  }
  const Stats& st = tx.stats();
  r.wall_ms = double(wall) / 1000.0;
  r.mbps = wall ? double(delivered) * 8.0 / double(wall) : 0.0;
  r.pkts = st.pkts_sent;
  r.retr = st.retransmits;
  r.lost = st.lost;
  r.pto = st.pto_fires;
  r.srtt_ms = double(tx.SrttUs()) / 1000.0;
  r.ok = hash_ok;
  r.complete = all && tx.SendComplete();
  r.ep = Snap(a, b);
  return r;
}

// ---- 3. 小消息：每 gap 发一条 msg 字节的消息，量单向交付时延和 CPU 占用 ----
// 时延 = 发送端 Write 到接收端拿全这条消息（同一进程同一时钟，单向）。消息之间事件循环
// 照常跑（ACK、PTO……）；sleep 模式下空闲时睡，这正是要量的：省下多少 CPU、多了多少时延。
void RunRpc(DpdkEndpoint& a, DpdkEndpoint& b, const Opts& o, Waiter& w) {
  TransportConfig tc;
  tc.mtu = u32(o.mtu);
  tc.initial_max_data = o.window;
  tc.recv_window_bytes = o.window;
  tc.cc.algo = o.algo;
  Transport tx(a, tc);
  Transport rx(b, tc);
  const u32 sid = tx.OpenStream();
  const std::vector<u8> msg = MakeData(o.msg, 5);
  a.ResetCounters();
  b.ResetCounters();
  if (w.poller) w.poller->ResetCounters();

  std::vector<double> lat;
  lat.reserve(std::size_t(o.rpc_rounds));
  const Time t0 = MonotonicUs();
  const double cpu0 = CpuMs();
  const Time limit = Time(o.limit_s * 1e6);
  Time now = 0;
  bool ok = true;
  const auto turn = [&](Time cap) -> std::size_t {  // 返回这一轮交付给应用的字节数
    now = MonotonicUs() - t0;
    tx.Tick(now);
    rx.Tick(now);
    const std::size_t got = tx.PollRecv(now) + rx.PollRecv(now);
    std::size_t bytes = 0;
    for (Bytes v = rx.Peek(sid); !v.empty(); v = rx.Peek(sid)) {
      bytes += v.size();
      rx.Consume(sid, v.size());
    }
    if (got == 0) w.Idle(std::min({tx.NextWakeup(), rx.NextWakeup(), cap}), now);
    return bytes;
  };
  for (int r = 0; r < o.rpc_rounds && now < limit; ++r) {
    const Time start = MonotonicUs() - t0;
    tx.Write(sid, Bytes(msg));
    std::size_t have = 0;
    while (have < msg.size() && now < limit) have += turn(limit);
    if (have != msg.size()) ok = false;
    lat.push_back(double(MonotonicUs() - t0 - start));
    const Time until = start + o.gap_us;
    while (now < until && now < limit) {
      if (turn(until) != 0) ok = false;  // 间隔里不该再有数据
    }
  }
  const double wall_ms = double(MonotonicUs() - t0) / 1000.0;
  const double cpu_ms = CpuMs() - cpu0;
  std::sort(lat.begin(), lat.end());
  const auto pct = [&](double q) { return Percentile(lat, q); };
  std::printf("小消息 %zu B × %zu 条，间隔 %u us（%s）：单向时延 p50 %.0f us、p99 %.0f us、最大 %.0f us；"
              "CPU %.1f ms / 墙钟 %.1f ms = %.0f%%%s\n",
              o.msg, lat.size(), o.gap_us, w.poller ? "sleep" : "spin", pct(0.5), pct(0.99),
              lat.empty() ? 0.0 : lat.back(), cpu_ms, wall_ms, 100.0 * cpu_ms / wall_ms,
              ok ? "" : "  !! 数据不完整");
}

double ThreadCpuMs() {
  timespec ts;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  return double(ts.tv_sec) * 1000.0 + double(ts.tv_nsec) / 1e6;
}

// 单个端点的等待：sleep 模式下开本端中断，睡到截止时刻或被包叫醒
void IdleOne(DpdkEndpoint& e, Poller* poller, Time deadline, Time now, u32 spin_us) {
  if (poller == nullptr) return;
  if (e.ArmRxWakeup()) poller->WaitUntil(deadline, now, spin_us);
  e.DisarmRxWakeup();
}

// ---- 3b. 乒乓：两个线程各管一端 ----
// 小消息模式里收发两端在同一个线程，发的时候线程本来就醒着，量不到"睡着时被包叫醒"。
// 这里 A 端（主线程）发一条消息、等 B 端（另一个线程）原样回、记往返时延，再隔 gap 发下一条；
// 两个线程各自空闲时开中断睡。每个线程只碰自己的端点和 Transport。
void RunPingPong(DpdkEndpoint& a, DpdkEndpoint& b, const Opts& o) {
  std::string err;
  std::unique_ptr<Poller> pa, pb;
  if (o.sleep) {
    pa = Poller::Create(&err);
    pb = Poller::Create(&err);
    if (!pa || !pb || !pa->Add(a.rx_wakeup_fd(), &err) || !pb->Add(b.rx_wakeup_fd(), &err)) {
      std::printf("乒乓：Poller 创建失败：%s\n", err.c_str());
      return;
    }
  }
  TransportConfig tc;
  tc.mtu = u32(o.mtu);
  tc.initial_max_data = o.window;
  tc.recv_window_bytes = o.window;
  tc.cc.algo = o.algo;
  Transport ta(a, tc);
  Transport tb(b, tc);
  const u32 sa = ta.OpenStream();  // A → B
  const u32 sb = tb.OpenStream();  // B → A
  const std::vector<u8> msg = MakeData(o.msg, 7);
  a.ResetCounters();
  b.ResetCounters();

  const Time t0 = MonotonicUs();
  std::atomic<bool> stop{false};
  double cpu_b = 0;
  std::size_t echoed = 0;
  // 服务端：收满一条就原样回。睡眠上限 10 ms，好看到停止标志
  std::thread server([&] {
    const double c0 = ThreadCpuMs();
    std::size_t have = 0;
    while (!stop.load(std::memory_order_relaxed)) {
      const Time now = MonotonicUs() - t0;
      tb.Tick(now);
      const std::size_t got = tb.PollRecv(now);
      for (Bytes v = tb.Peek(sa); !v.empty(); v = tb.Peek(sa)) {
        have += v.size();
        tb.Consume(sa, v.size());
      }
      while (have >= msg.size()) {
        tb.Write(sb, Bytes(msg));
        have -= msg.size();
        ++echoed;
      }
      if (got == 0) {
        IdleOne(b, pb.get(), std::min(tb.NextWakeup(), now + 10'000), now, o.spin_us);
      }
    }
    cpu_b = ThreadCpuMs() - c0;
  });
  // std::thread 继承创建者的亲和性：EAL 把主线程绑在 core 0，不改的话两个忙轮询线程挤在
  // 同一个核上轮流跑，往返时延变成调度时间片（实测 p50 6 ms）
  {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(o.server_cpu, &set);
    const int rc = pthread_setaffinity_np(server.native_handle(), sizeof set, &set);
    if (rc != 0) std::printf("乒乓：服务端线程绑核 %d 失败（%d），结果会受同核调度影响\n", o.server_cpu, rc);
  }

  const double c0 = ThreadCpuMs();
  std::vector<double> rtt;
  const Time limit = Time(o.limit_s * 1e6);
  Time now = 0;
  const auto turn = [&](Time cap) -> std::size_t {
    now = MonotonicUs() - t0;
    ta.Tick(now);
    const std::size_t got = ta.PollRecv(now);
    std::size_t bytes = 0;
    for (Bytes v = ta.Peek(sb); !v.empty(); v = ta.Peek(sb)) {
      bytes += v.size();
      ta.Consume(sb, v.size());
    }
    if (got == 0) IdleOne(a, pa.get(), std::min(ta.NextWakeup(), cap), now, o.spin_us);
    return bytes;
  };
  for (int r = 0; r < o.pingpong && now < limit; ++r) {
    const Time start = MonotonicUs() - t0;
    ta.Write(sa, Bytes(msg));
    std::size_t have = 0;
    while (have < msg.size() && now < limit) have += turn(limit);
    rtt.push_back(double(MonotonicUs() - t0 - start));
    const Time until = start + o.gap_us;
    while (now < until && now < limit) turn(until);
  }
  const double cpu_a = ThreadCpuMs() - c0;
  const double wall_ms = double(MonotonicUs() - t0) / 1000.0;
  stop.store(true);
  server.join();

  std::sort(rtt.begin(), rtt.end());
  const auto pct = [&](double q) { return Percentile(rtt, q); };
  std::printf("乒乓 %zu B × %zu 次，间隔 %u us（%s）：往返 p50 %.0f us、p99 %.0f us、最大 %.0f us；"
              "CPU 客户端 %.0f%%、服务端 %.0f%%（墙钟 %.0f ms）；回显 %zu 条\n",
              o.msg, rtt.size(), o.gap_us, o.sleep ? "sleep" : "spin", pct(0.5), pct(0.99),
              rtt.empty() ? 0.0 : rtt.back(), 100.0 * cpu_a / wall_ms, 100.0 * cpu_b / wall_ms,
              wall_ms, echoed);
  if (pa) {
    std::printf("   客户端：睡 %llu 次（被包叫醒 %llu、超时 %llu）；服务端：睡 %llu 次（被包叫醒 %llu、超时 %llu）"
                "；开完补收到包放弃睡眠 A %llu / B %llu\n",
                (unsigned long long)pa->waits(), (unsigned long long)pa->io_wakeups(),
                (unsigned long long)pa->timeouts(), (unsigned long long)pb->waits(),
                (unsigned long long)pb->io_wakeups(), (unsigned long long)pb->timeouts(),
                (unsigned long long)a.rx_arm_aborts(), (unsigned long long)b.rx_arm_aborts());
  }
}

// ---- 4. 空闲连接：不发数据，只跑事件循环，量 CPU ----
void RunIdle(DpdkEndpoint& a, DpdkEndpoint& b, const Opts& o, Waiter& w) {
  TransportConfig tc;
  tc.mtu = u32(o.mtu);
  Transport tx(a, tc);
  Transport rx(b, tc);
  a.ResetCounters();
  b.ResetCounters();
  if (w.poller) w.poller->ResetCounters();
  const Time t0 = MonotonicUs();
  const double cpu0 = CpuMs();
  const Time end = Time(o.idle_s * 1e6);
  u64 loops = 0;
  for (Time now = 0; now < end; now = MonotonicUs() - t0) {
    tx.Tick(now);
    rx.Tick(now);
    const std::size_t got = tx.PollRecv(now) + rx.PollRecv(now);
    if (got == 0) w.Idle(std::min({tx.NextWakeup(), rx.NextWakeup(), end}), now);
    ++loops;
  }
  const double wall_ms = double(MonotonicUs() - t0) / 1000.0;
  const double cpu_ms = CpuMs() - cpu0;
  std::printf("空闲 %.1f s（%s）：CPU %.1f ms / 墙钟 %.1f ms = %.1f%%，事件循环 %llu 轮\n",
              o.idle_s, w.poller ? "sleep" : "spin", cpu_ms, wall_ms, 100.0 * cpu_ms / wall_ms,
              (unsigned long long)loops);
}

void PrintWaitStats(const Waiter& w) {
  if (w.poller == nullptr) return;
  std::printf("   等待: 睡 %llu 次（被包叫醒 %llu、超时 %llu），截止时刻太近而自旋 %llu 次 | "
              "开中断 A %llu / B %llu，开完补收到包放弃睡眠 A %llu / B %llu\n",
              (unsigned long long)w.poller->waits(), (unsigned long long)w.poller->io_wakeups(),
              (unsigned long long)w.poller->timeouts(), (unsigned long long)w.poller->spins(),
              (unsigned long long)w.a.rx_arms(), (unsigned long long)w.b.rx_arms(),
              (unsigned long long)w.a.rx_arm_aborts(), (unsigned long long)w.b.rx_arm_aborts());
}

int Usage() {
  std::printf(
      "用法: sudo xport_dpdk_bench [选项]\n"
      "  --eal \"ARGS\"     EAL 参数（整串，空格分隔）。默认：\n"
      "                   %s\n"
      "  --hotplug ARGS   EAL 起来之后再热插的设备（空串 = 不插）。默认：\n"
      "                   %s\n"
      "  --dev-a NAME     发送端设备，默认 net_vhost0\n"
      "  --dev-b NAME     接收端设备，默认 net_virtio_user0\n"
      "  --mb N           每次传输数据量（MB），默认 64\n"
      "  --runs R         重复次数，报中位数和范围，默认 5\n"
      "  --streams K      并发流数，默认 1\n"
      "  --window MB      流控/接收窗口，默认 4\n"
      "  --cc ALGO        cubic|reno|bbr|bbr2|bbr3|copa，默认 cubic\n"
      "  --no-csum        不算 UDP 校验和（A/B 对照，测校验和成本）\n"
      "  --no-offload     设备支持也不用校验和 offload，一律软件算（A/B 对照）\n"
      "  --copy-rx        收包先拷进 Batch 再交给协议（旧路径，A/B 对照零拷贝）\n"
      "  --copy-tx        发包不借 mbuf，先编在本地缓冲再拷进去（A/B 对照零拷贝）\n"
      "  --wait MODE      spin = 忙轮询（默认）；sleep = 空闲时开收包中断、按 NextWakeup 睡\n"
      "  --spin-us US     sleep 模式下截止时刻不到这么近就自旋不睡，默认 50\n"
      "  --idle S         空闲连接跑 S 秒，只量 CPU 占用（不跑吞吐）\n"
      "  --rpc N          小消息模式：发 N 条，量单向交付时延和 CPU（不跑吞吐）\n"
      "  --pingpong N     两个线程各管一端，乒乓 N 次，量往返时延（sleep 下含被包唤醒）\n"
      "  --server-cpu C   乒乓服务端线程绑的核，默认 1（不能与 EAL -l 的核相同）\n"
      "  --msg B          小消息长度，默认 256\n"
      "  --gap US         小消息间隔，默认 1000\n"
      "  --noverify       不做数据校验哈希（测纯协议吞吐）\n"
      "  --burst N        rx/tx burst 大小，默认 32\n"
      "  --mtu B          xport 报文长度（UDP 载荷），默认 1400，巨帧 8972\n"
      "  --raw S          裸端点基准时长（秒），0 = 跳过，默认 2\n"
      "  --limit S        单次超时（秒），默认 60\n",
      kDefaultEal, kDefaultHotplug);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  // 行缓冲：输出常被重定向到文件，被 timeout / Ctrl-C 打断时全缓冲会一行都留不下
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  Opts o;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    const bool has = i + 1 < argc;
    if (a == "--eal" && has) o.eal = argv[++i];
    else if (a == "--hotplug" && has) o.hotplug = argv[++i];
    else if (a == "--dev-a" && has) o.dev_a = argv[++i];
    else if (a == "--dev-b" && has) o.dev_b = argv[++i];
    else if (a == "--mb" && has) o.mb = std::atof(argv[++i]);
    else if (a == "--runs" && has) o.runs = std::max(1, std::atoi(argv[++i]));
    else if (a == "--streams" && has) o.streams = std::max(1, std::atoi(argv[++i]));
    else if (a == "--window" && has) o.window = u64(std::atof(argv[++i]) * 1048576.0);
    else if (a == "--no-csum") o.udp_checksum = false;
    else if (a == "--no-offload") o.offload = false;
    else if (a == "--copy-rx") o.copy_rx = true;
    else if (a == "--copy-tx") o.copy_tx = true;
    else if (a == "--wait" && has) {
      const std::string m = argv[++i];
      if (m != "spin" && m != "sleep") {
        std::printf("--wait 只能是 spin 或 sleep\n");
        return 2;
      }
      o.sleep = m == "sleep";
    }
    else if (a == "--spin-us" && has) o.spin_us = u32(std::atoi(argv[++i]));
    else if (a == "--idle" && has) o.idle_s = std::atof(argv[++i]);
    else if (a == "--rpc" && has) o.rpc_rounds = std::atoi(argv[++i]);
    else if (a == "--pingpong" && has) o.pingpong = std::atoi(argv[++i]);
    else if (a == "--server-cpu" && has) o.server_cpu = std::atoi(argv[++i]);
    else if (a == "--mtu" && has) o.mtu = std::size_t(std::atoi(argv[++i]));
    else if (a == "--msg" && has) o.msg = std::size_t(std::atoi(argv[++i]));
    else if (a == "--gap" && has) o.gap_us = u32(std::atoi(argv[++i]));
    else if (a == "--noverify") o.verify = false;
    else if (a == "--burst" && has) o.burst = std::size_t(std::atoi(argv[++i]));
    else if (a == "--raw" && has) o.raw_s = std::atof(argv[++i]);
    else if (a == "--limit" && has) o.limit_s = std::atof(argv[++i]);
    else if (a == "--cc" && has) {
      const std::string n = argv[++i];
      bool found = false;
      for (CcAlgo c : {CcAlgo::kCubic, CcAlgo::kReno, CcAlgo::kBbr, CcAlgo::kBbr2, CcAlgo::kBbr3,
                       CcAlgo::kCopa}) {
        if (n == CcAlgoName(c)) {
          o.algo = c;
          found = true;
        }
      }
      if (!found) {
        std::printf("未知算法: %s\n", n.c_str());
        return 2;
      }
    } else if (a == "--help" || a == "-h") {
      return Usage();
    } else {
      std::printf("未知参数: %s（--help 看用法）\n", a.c_str());
      return 2;
    }
  }

  const std::vector<std::string> eal = Split(o.eal);
  RemoveStaleVhostSockets(eal);
  std::string err;
  if (!DpdkInit(eal, &err)) {
    std::printf("%s\n", err.c_str());
    return 1;
  }

  int rc = 0;
  {
    // 两端互为对端：A 10.0.0.1:4433 ↔ B 10.0.0.2:4434。MAC 要两端都起来之后才知道
    DpdkConfig ca;
    ca.device = o.dev_a;
    ca.burst = o.burst;
    ca.mtu = o.mtu;
    ca.udp_checksum = o.udp_checksum;
    ca.checksum_offload = o.offload;
    ca.zero_copy_tx = !o.copy_tx;
    ca.rx_interrupt = o.sleep;
    DpdkConfig cb = ca;
    cb.device = o.dev_b;
    cb.local_ip = ca.peer_ip;
    cb.peer_ip = ca.local_ip;
    cb.local_port = ca.peer_port;
    cb.peer_port = ca.local_port;

    auto a = DpdkEndpoint::Open(ca, &err);
    if (!a) {
      std::printf("打开 %s 失败: %s\n", o.dev_a.c_str(), err.c_str());
      return 1;
    }
    // A 是 vhost 时，Open 里的 configure 才让它开始监听，热插 virtio-user 必须排在这之后
    if (!o.hotplug.empty() && !DpdkProbe(o.hotplug, &err)) {
      std::printf("%s\n", err.c_str());
      return 1;
    }
    auto b = DpdkEndpoint::Open(cb, &err);
    if (!b) {
      std::printf("打开 %s 失败: %s\n", o.dev_b.c_str(), err.c_str());
      return 1;
    }
    a->SetPeerMac(b->local_mac());
    b->SetPeerMac(a->local_mac());

    // vhost 端口要等 virtio 前端完成 vhost-user 握手才 link up；down 的时候发包全丢
    const Time wait_until = MonotonicUs() + 5'000'000;
    while (!(a->LinkUp() && b->LinkUp()) && MonotonicUs() < wait_until) ::usleep(10'000);
    if (!(a->LinkUp() && b->LinkUp())) {
      std::printf("链路 5 秒内没起来：A %s，B %s\n", a->LinkUp() ? "up" : "down",
                  b->LinkUp() ? "up" : "down");
      return 1;
    }

    const auto mac = [](const frame::Mac& m) {
      char s[18];
      std::snprintf(s, sizeof s, "%02x:%02x:%02x:%02x:%02x:%02x", m.b[0], m.b[1], m.b[2], m.b[3],
                    m.b[4], m.b[5]);
      return std::string(s);
    };
    // 实际生效的校验和方式如实报告：要求 offload 但设备不支持时会退回软件
    const auto csum = [&o](const DpdkEndpoint& e) {
      if (!o.udp_checksum) return std::string("关闭");
      return std::string("发") + (e.tx_csum_offload() ? "offload" : "软件") + "/收" +
             (e.rx_csum_offload() ? "offload" : "软件");
    };
    std::printf("=== xport DPDK 基准（单线程，%s，burst %zu）===\n",
                o.sleep ? "空闲时收包中断休眠" : "忙轮询", o.burst);
    std::printf("UDP 校验和：A %s，B %s\n", csum(*a).c_str(), csum(*b).c_str());
    std::printf("A %s port %u %s  ↔  B %s port %u %s\n\n", o.dev_a.c_str(),
                unsigned(a->port_id()), mac(a->local_mac()).c_str(), o.dev_b.c_str(),
                unsigned(b->port_id()), mac(b->local_mac()).c_str());

    // sleep 模式：两端的队列中断 fd 都注册进 Poller。vhost 要等对端连上才有 fd，所以放在链路起来之后
    std::unique_ptr<Poller> poller;
    if (o.sleep) {
      poller = Poller::Create(&err);
      const long long fa = a->rx_wakeup_fd(), fb = b->rx_wakeup_fd();
      if (!poller || fa < 0 || fb < 0 || !poller->Add(fa, &err) || !poller->Add(fb, &err)) {
        std::printf("收包中断不可用（A fd %lld，B fd %lld）：%s\n", fa, fb, err.c_str());
        return 1;
      }
      std::printf("收包中断：A fd %lld，B fd %lld，Poller 后端 %s\n\n", fa, fb, poller->backend());
    }
    Waiter waiter{*a, *b, poller.get(), o.spin_us};

    if (o.idle_s > 0 || o.rpc_rounds > 0 || o.pingpong > 0) {
      if (o.pingpong > 0) {
        if (poller) poller.reset();  // 乒乓每个线程用自己的 Poller
        RunPingPong(*a, *b, o);
        PrintCounters(Snap(*a, *b));
      }
      if (o.idle_s > 0) {
        RunIdle(*a, *b, o, waiter);
        PrintWaitStats(waiter);
      }
      if (o.rpc_rounds > 0) {
        RunRpc(*a, *b, o, waiter);
        PrintWaitStats(waiter);
        PrintCounters(Snap(*a, *b));
      }
      a.reset();
      b.reset();
      DpdkCleanup();
      return rc;
    }

    Batch scratch;
    if (o.raw_s > 0) {
      RunRaw(*a, *b, o);
      Drain(*a, *b, &scratch);
      std::printf("\n");
    }

    std::printf("xport %s，%.0f MB × %d 流，窗口 %.0f MB，%d 次：\n", CcAlgoName(o.algo), o.mb,
                o.streams, double(o.window) / 1048576.0, o.runs);
    std::vector<Result> rs;
    for (int i = 0; i < o.runs; ++i) {
      if (poller) poller->ResetCounters();
      Result r = RunXport(*a, *b, o, waiter);
      std::printf("  #%d %8.1f Mbps  %8.1f ms  发 %llu 包  重传 %llu  判丢 %llu  PTO %llu  "
                  "SRTT %.3f ms  校验 %s%s\n",
                  i + 1, r.mbps, r.wall_ms, (unsigned long long)r.pkts,
                  (unsigned long long)r.retr, (unsigned long long)r.lost,
                  (unsigned long long)r.pto, r.srtt_ms, r.ok ? "OK" : "FAIL",
                  r.complete ? "" : "  未跑完");
      PrintCounters(r.ep);
      PrintWaitStats(waiter);
      if (!r.ok || !r.complete) rc = 1;
      rs.push_back(r);
      Drain(*a, *b, &scratch);
    }
    std::sort(rs.begin(), rs.end(), [](const Result& x, const Result& y) { return x.mbps < y.mbps; });
    std::printf("\n中位数 %.1f Mbps（范围 %.1f ~ %.1f）\n", rs[rs.size() / 2].mbps,
                rs.front().mbps, rs.back().mbps);
  }  // 端点必须先于 EAL 释放
  DpdkCleanup();
  return rc;
}
