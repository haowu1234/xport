#pragma once
// 基础类型与常量。全部使用定宽整数，避免不同平台上协议布局漂移。
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace xport {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

using Bytes = std::span<const u8>;
using MutBytes = std::span<u8>;

// 虚拟微秒时钟。仿真器与实机共用同一类型，切换时只替换时钟源。
using Time = std::uint64_t;
constexpr Time kNever = ~Time{0};

// xport 报文长度（即 UDP 载荷）。kMtu 是默认值：1400 + IPv4 20 + UDP 8 落在 1500 的以太网 MTU 里，
// 还留了余量给隧道 / VLAN。每条连接可以用 TransportConfig::mtu 改，范围 [kMinMtu, kMaxMtu]。
constexpr std::size_t kMtu = 1400;
// 巨帧：IP MTU 9000 减去 IPv4 20 + UDP 8。栈上的报文缓冲按它分配。
constexpr std::size_t kMaxMtu = 8972;
// 下限要装得下最大的 ACK 包：16 段区间的 ACK 帧约 262 字节 + MAX_DATA + 20 字节头部
constexpr std::size_t kMinMtu = 512;
constexpr std::size_t kHeaderSize = 20;
constexpr std::size_t kMaxPayload = kMtu - kHeaderSize;  // 默认 MTU 下的载荷上限

// 32 位短连接 ID。面向数据中心内网，不做 QUIC 那种 8~20 字节可变长。
constexpr u32 kDefaultCid = 0x58504F52;  // "XPOR"

struct Stats {
  u64 pkts_sent = 0;
  u64 pkts_recv = 0;
  u64 bytes_sent = 0;
  u64 bytes_recv = 0;
  u64 retransmits = 0;
  u64 spurious = 0;
  u64 lost = 0;
  u64 ack_sent = 0;
  u64 dropped_by_link = 0;
  u64 flow_blocked = 0;   // 因流控窗口被挡住的次数（每次进入阻塞记一次）
  u64 flow_probes = 0;    // 流控探测包数量（防 MAX_DATA 丢失导致双向等待）
  u64 ack_overflow = 0;   // 确认区间表溢出、改走重传的次数
  u64 rx_overflow = 0;    // 收到的数据越过接收窗口（对端越界，包被丢弃）
  u64 rx_range_full = 0;  // 接收端区间表满、数据没能登记：该包不 ACK，等对端重传
  u64 stream_limit = 0;   // 收到 sid 超出 max_streams 的帧（对端越界，帧被丢弃）
  u64 pto_fires = 0;      // PTO 超时次数（只发探测包，不判丢、不降窗）
  u64 persistent_congestion = 0;  // 持续拥塞次数（窗口回到最小值）
  u64 send_fail = 0;      // 本地 socket 发送失败（缓冲满/无路由），等价于链路丢包
  double srtt_ms = 0.0;
  double cwnd_kb = 0.0;
  double ssthresh_kb = 0.0;
  double pto_ms = 0.0;    // 当前生效的 PTO（含退避）
  double pacing_mbps = 0.0;
};

}  // namespace xport
