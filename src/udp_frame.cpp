#include "xport/udp_frame.h"

#include <bit>
#include <cstdio>
#include <cstring>

#include "xport/bytes.h"

namespace xport {
namespace frame {

namespace {

constexpr u16 kEtherIpv4 = 0x0800;
constexpr u8 kProtoUdp = 17;

// 反码和按本机字节序累加，最后统一换序。
//
// RFC 1071 §2(B)：反码和与字节序无关——按小端读出来求和，结果正好是大端和的字节交换。
// 所以可以一次读 4 字节累加进 64 位，比逐个 16 位大端字快得多：1.4 KB 载荷上
// 逐字节拼 16 位要几百 ns，和整个收包路径同量级，那样测出来的就不是协议成本了。
// 前提是每一段的起点在整个求和流里的偏移是偶数（这里伪头 12 字节、IP 头 20 字节，都满足）。
u64 SumNative(const u8* p, std::size_t n, u64 acc) {
  while (n >= 4) {
    u32 w;
    std::memcpy(&w, p, 4);  // memcpy 而不是指针强转：帧里的头不保证 4 字节对齐
    acc += w;
    p += 4;
    n -= 4;
  }
  if (n > 0) {
    // 尾部不足 4 字节：补零到 4 字节再加，等价于 RFC 里"奇数字节右侧补零"
    u8 tail[4] = {};
    std::memcpy(tail, p, n);
    u32 w;
    std::memcpy(&w, tail, 4);
    acc += w;
  }
  return acc;
}

// 折叠成 16 位并换回主机序；invert=false 时不取反（伪头部分和）
u16 Fold(u64 acc, bool invert) {
  while (acc >> 16) acc = (acc & 0xFFFF) + (acc >> 16);
  u16 v = u16((invert ? ~acc : acc) & 0xFFFF);
  if constexpr (std::endian::native == std::endian::little) v = u16((v << 8) | (v >> 8));
  return v;
}

u16 Finish(u64 acc) { return Fold(acc, true); }

// UDP 伪头：源 IP、目的 IP、0、协议号、UDP 长度。不在线上传输，但参与校验和。
u64 PseudoHeaderSum(u32 src_ip, u32 dst_ip, u16 udp_len) {
  u8 ph[12];
  WriteBE32(ph, src_ip);
  WriteBE32(ph + 4, dst_ip);
  ph[8] = 0;
  ph[9] = kProtoUdp;
  WriteBE16(ph + 10, udp_len);
  return SumNative(ph, sizeof ph, 0);
}

}  // namespace

u16 InetChecksum(Bytes data) { return Finish(SumNative(data.data(), data.size(), 0)); }

std::size_t Encode(const Addr& a, Bytes payload, u16 ip_id, UdpCsum csum, MutBytes out) {
  const std::size_t total = kHeaderLen + payload.size();
  if (payload.size() > 0xFFFF || out.size() < total) return 0;
  if (!payload.empty()) std::memcpy(out.data() + kHeaderLen, payload.data(), payload.size());
  return EncodeInPlace(a, payload.size(), ip_id, csum, out);
}

std::size_t EncodeInPlace(const Addr& a, std::size_t payload_len, u16 ip_id, UdpCsum csum,
                          MutBytes out) {
  const std::size_t udp_len = kUdpLen + payload_len;
  const std::size_t ip_len = kIpv4Len + udp_len;
  if (ip_len > 0xFFFF) return 0;
  const std::size_t total = kEthLen + ip_len;
  if (out.size() < total) return 0;

  u8* p = out.data();
  std::memcpy(p, a.dst_mac.b, 6);
  std::memcpy(p + 6, a.src_mac.b, 6);
  WriteBE16(p + 12, kEtherIpv4);

  u8* ip = p + kEthLen;
  ip[0] = 0x45;  // 版本 4，IHL 5（20 字节，无选项）
  ip[1] = 0;     // DSCP/ECN
  WriteBE16(ip + 2, u16(ip_len));
  WriteBE16(ip + 4, ip_id);
  // DF 置位：我们从不分片，也不希望路径上的路由器替我们分片——
  // 超过 MTU 就该丢，让上层知道（xport 报文长度固定在 kMtu 以内，正常不会触发）
  WriteBE16(ip + 6, 0x4000);
  ip[8] = 64;  // TTL
  ip[9] = kProtoUdp;
  WriteBE16(ip + 10, 0);
  WriteBE32(ip + 12, a.src_ip);
  WriteBE32(ip + 16, a.dst_ip);
  WriteBE16(ip + 10, InetChecksum(Bytes(ip, kIpv4Len)));

  u8* udp = ip + kIpv4Len;
  WriteBE16(udp, a.src_port);
  WriteBE16(udp + 2, a.dst_port);
  WriteBE16(udp + 4, u16(udp_len));
  WriteBE16(udp + 6, 0);

  if (csum == UdpCsum::kFull) {
    u64 acc = PseudoHeaderSum(a.src_ip, a.dst_ip, u16(udp_len));
    acc = SumNative(udp, udp_len, acc);
    u16 c = Finish(acc);
    // 算出来恰好是 0 时要发 0xFFFF（反码里的另一个零）：0 在 UDP 里表示"没算校验和"
    if (c == 0) c = 0xFFFF;
    WriteBE16(udp + 6, c);
  } else if (csum == UdpCsum::kPseudoHeader) {
    // 网卡从 UDP 头开始把整段（含这个字段）求反码和再取反，正好等于完整校验和
    WriteBE16(udp + 6, Fold(PseudoHeaderSum(a.src_ip, a.dst_ip, u16(udp_len)), false));
  }
  return total;
}

Verdict Decode(Bytes frame, u32 want_dst_ip, u16 want_dst_port, bool verify_udp, Bytes* payload,
               Addr* from) {
  const u8* p = frame.data();
  const std::size_t n = frame.size();
  if (n < kEthLen) return Verdict::kTooShort;
  if (ReadBE16(p + 12) != kEtherIpv4) return Verdict::kNotIpv4;

  const u8* ip = p + kEthLen;
  const std::size_t avail = n - kEthLen;
  if (avail < kIpv4Len) return Verdict::kTooShort;
  if ((ip[0] >> 4) != 4) return Verdict::kBadIpHeader;
  const std::size_t ihl = std::size_t(ip[0] & 0x0F) * 4;
  if (ihl < kIpv4Len) return Verdict::kBadIpHeader;
  if (ihl > avail) return Verdict::kTooShort;
  const std::size_t ip_len = ReadBE16(ip + 2);
  // 帧可以比 IP 总长长（最短帧补零），反过来不行
  if (ip_len < ihl || ip_len > avail) return Verdict::kBadLength;
  if (InetChecksum(Bytes(ip, ihl)) != 0) return Verdict::kBadIpChecksum;
  if ((ReadBE16(ip + 6) & 0x3FFF) != 0) return Verdict::kFragment;  // MF 位或片偏移
  if (ip[9] != kProtoUdp) return Verdict::kNotUdp;

  const u32 src_ip = ReadBE32(ip + 12);
  const u32 dst_ip = ReadBE32(ip + 16);
  const u8* udp = ip + ihl;
  const std::size_t udp_room = ip_len - ihl;
  if (udp_room < kUdpLen) return Verdict::kBadLength;
  const std::size_t udp_len = ReadBE16(udp + 4);
  if (udp_len < kUdpLen || udp_len > udp_room) return Verdict::kBadLength;
  const u16 dst_port = ReadBE16(udp + 2);

  // 过滤放在 UDP 校验和之前：不是给我们的包没必要花几百 ns 去验
  if (want_dst_ip != 0 && dst_ip != want_dst_ip) return Verdict::kNotForUs;
  if (want_dst_port != 0 && dst_port != want_dst_port) return Verdict::kNotForUs;

  if (verify_udp && ReadBE16(udp + 6) != 0) {
    u64 acc = PseudoHeaderSum(src_ip, dst_ip, u16(udp_len));
    acc = SumNative(udp, udp_len, acc);
    if (Finish(acc) != 0) return Verdict::kBadUdpChecksum;
  }

  if (from) {
    std::memcpy(from->dst_mac.b, p, 6);
    std::memcpy(from->src_mac.b, p + 6, 6);
    from->src_ip = src_ip;
    from->dst_ip = dst_ip;
    from->src_port = ReadBE16(udp);
    from->dst_port = dst_port;
  }
  *payload = Bytes(udp + kUdpLen, udp_len - kUdpLen);
  return Verdict::kOk;
}

const char* VerdictName(Verdict v) {
  switch (v) {
    case Verdict::kOk: return "ok";
    case Verdict::kTooShort: return "too_short";
    case Verdict::kNotIpv4: return "not_ipv4";
    case Verdict::kBadIpHeader: return "bad_ip_header";
    case Verdict::kBadIpChecksum: return "bad_ip_checksum";
    case Verdict::kFragment: return "fragment";
    case Verdict::kNotUdp: return "not_udp";
    case Verdict::kBadLength: return "bad_length";
    case Verdict::kNotForUs: return "not_for_us";
    case Verdict::kBadUdpChecksum: return "bad_udp_checksum";
  }
  return "?";
}

bool ParseIpv4(const char* s, u32* out) {
  unsigned a, b, c, d;
  char extra;
  if (std::sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra) != 4) return false;
  if (a > 255 || b > 255 || c > 255 || d > 255) return false;
  *out = (u32(a) << 24) | (u32(b) << 16) | (u32(c) << 8) | u32(d);
  return true;
}

bool ParseMac(const char* s, Mac* out) {
  unsigned v[6];
  char extra;
  if (std::sscanf(s, "%x:%x:%x:%x:%x:%x%c", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &extra) !=
      6) {
    return false;
  }
  for (int i = 0; i < 6; ++i) {
    if (v[i] > 0xFF) return false;
    out->b[i] = u8(v[i]);
  }
  return true;
}

}  // namespace frame
}  // namespace xport
