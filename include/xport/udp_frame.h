#pragma once
// 以太网 / IPv4 / UDP 帧的编解码。
//
// 给内核旁路后端（DPDK，以后可能还有 AF_XDP）用：绕过内核之后，没人替我们封装和校验
// 这三层头了。刻意做成与 DPDK 无关的纯函数——这样能在任何平台上单测，CI 里也跑得到；
// DPDK 后端只负责搬 mbuf。
//
// 只支持本项目需要的最小子集：
//   * IPv4、无 VLAN。带 802.1Q 标签的帧按"不是 IPv4"丢弃并计数。
//   * 不分片。发送端从不产生分片（xport 报文 ≤ kMtu），收到分片直接丢弃并计数——
//     做重组要缓存、要超时、要防耗尽攻击，换来的只是兼容一种我们自己不会发的包。
//   * IP 选项：接收时跳过（IHL > 5 是合法的），发送时不带。
//   * 长度以 IP / UDP 头里声明的为准，不以帧长为准：以太网最短帧 60 字节，
//     短包会被网卡补零，帧长 ≥ 实际内容是正常现象。
#include "xport/types.h"

namespace xport {
namespace frame {

constexpr std::size_t kEthLen = 14;
constexpr std::size_t kIpv4Len = 20;
constexpr std::size_t kUdpLen = 8;
constexpr std::size_t kHeaderLen = kEthLen + kIpv4Len + kUdpLen;  // 42

struct Mac {
  u8 b[6] = {};
  bool operator==(const Mac&) const = default;
};

// 一个方向的二层地址 + 四元组。IP 用主机字节序（便于比较和打印），编码时才转网络序。
struct Addr {
  Mac src_mac;
  Mac dst_mac;
  u32 src_ip = 0;
  u32 dst_ip = 0;
  u16 src_port = 0;
  u16 dst_port = 0;
};

// UDP 校验和字段怎么填。
enum class UdpCsum : u8 {
  kNone,          // 填 0：IPv4 允许，语义是"发送方没算"
  kFull,          // 软件算出完整校验和
  // 只填伪头部的部分和（折叠、不取反），由网卡或 virtio 对端补全。这是 DPDK 校验和 offload
  // 的约定（与 rte_ipv4_phdr_cksum 的结果一致），也是 virtio NEEDS_CSUM 的约定。
  kPseudoHeader,
};

// 编码一帧。返回写入的总长度；out 放不下、或载荷超出 IPv4 / UDP 长度上限时返回 0。
std::size_t Encode(const Addr& a, Bytes payload, u16 ip_id, UdpCsum csum, MutBytes out);
// 载荷已经在 out[kHeaderLen, kHeaderLen + payload_len) 里，只补 Eth / IPv4 / UDP 头
// （零拷贝发送：载荷直接写在 mbuf 里，不再挪动）。返回值同 Encode。
std::size_t EncodeInPlace(const Addr& a, std::size_t payload_len, u16 ip_id, UdpCsum csum,
                          MutBytes out);

enum class Verdict : u8 {
  kOk,
  kTooShort,        // 帧长不够装下声明的头
  kNotIpv4,         // 以太类型不是 0x0800（ARP、IPv6、VLAN……）
  kBadIpHeader,     // 版本不是 4，或 IHL < 5
  kBadIpChecksum,
  kFragment,        // MF 置位或片偏移非 0
  kNotUdp,
  kBadLength,       // IP 总长 / UDP 长度与实际不符
  kNotForUs,        // 目的 IP / 端口不匹配
  kBadUdpChecksum,
};
const char* VerdictName(Verdict v);

// 解码并校验。成功时 *payload 指向 frame 内部的 UDP 载荷（不拷贝）；from 可为空。
// want_dst_ip / want_dst_port 为 0 表示不按该字段过滤。
// verify_udp=false 时跳过 UDP 校验和（对端填 0 时本来就不验）。
Verdict Decode(Bytes frame, u32 want_dst_ip, u16 want_dst_port, bool verify_udp, Bytes* payload,
               Addr* from = nullptr);

// RFC 1071 互联网校验和（16 位反码和取反）。返回值按主机序给出，用 WriteBE16 写回即可。
// 对"已经带校验和字段"的数据再算一遍，结果为 0 表示校验通过。
u16 InetChecksum(Bytes data);

bool ParseIpv4(const char* s, u32* out);  // "10.0.0.1" → 主机序
bool ParseMac(const char* s, Mac* out);   // "02:00:00:00:00:01"

}  // namespace frame
}  // namespace xport
