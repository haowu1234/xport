#include <cstring>
#include <vector>

#include "test_framework.h"
#include "xport/bytes.h"
#include "xport/udp_frame.h"

using namespace xport;
using namespace xport::frame;

namespace {

// 照 RFC 1071 字面写的参考实现：逐个 16 位大端字累加。慢，但一眼能看对。
// 被测实现按本机序 4 字节一读，靠的是反码和与字节序无关这条性质——用参考实现对拍。
u16 RefChecksum(const u8* p, std::size_t n) {
  u32 sum = 0;
  for (std::size_t i = 0; i + 1 < n; i += 2) sum += u32(p[i]) << 8 | p[i + 1];
  if (n & 1) sum += u32(p[n - 1]) << 8;
  while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
  return u16(~sum & 0xFFFF);
}

std::vector<u8> Pattern(std::size_t n, u32 seed) {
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

Addr TestAddr() {
  Addr a;
  ParseMac("02:00:00:00:00:01", &a.src_mac);
  ParseMac("02:00:00:00:00:02", &a.dst_mac);
  ParseIpv4("10.0.0.1", &a.src_ip);
  ParseIpv4("10.0.0.2", &a.dst_ip);
  a.src_port = 4433;
  a.dst_port = 4434;
  return a;
}

std::vector<u8> EncodeVec(const Addr& a, const std::vector<u8>& payload, bool csum = true) {
  std::vector<u8> out(kHeaderLen + payload.size());
  const std::size_t n =
      Encode(a, Bytes(payload), 7, csum ? UdpCsum::kFull : UdpCsum::kNone, MutBytes(out));
  out.resize(n);
  return out;
}

// 改了 IP 头之后重算 IP 校验和，让"别的字段"成为唯一的失败原因
void FixIpChecksum(std::vector<u8>& f) {
  u8* ip = f.data() + kEthLen;
  const std::size_t ihl = std::size_t(ip[0] & 0x0F) * 4;
  WriteBE16(ip + 10, 0);
  WriteBE16(ip + 10, InetChecksum(Bytes(ip, ihl)));
}

}  // namespace

TEST(InetChecksumRfc1071Example) {
  // RFC 1071 §3 的数值例子：和为 0xddf2，校验和是它的反码
  const u8 d[] = {0x00, 0x01, 0xf2, 0x03, 0xf4, 0xf5, 0xf6, 0xf7};
  CHECK_EQ(InetChecksum(Bytes(d, sizeof d)), u16(0x220d));
}

TEST(InetChecksumKnownIpv4Header) {
  // 常见教材例子：192.168.0.1 → 192.168.0.199，UDP，总长 0x73，校验和 0xb861
  u8 h[] = {0x45, 0x00, 0x00, 0x73, 0x00, 0x00, 0x40, 0x00, 0x40, 0x11,
            0x00, 0x00, 0xc0, 0xa8, 0x00, 0x01, 0xc0, 0xa8, 0x00, 0xc7};
  CHECK_EQ(InetChecksum(Bytes(h, sizeof h)), u16(0xb861));
  WriteBE16(h + 10, 0xb861);
  CHECK_EQ(InetChecksum(Bytes(h, sizeof h)), u16(0));  // 带上校验和再算一遍得 0
}

TEST(InetChecksumMatchesReferenceAllLengths) {
  // 覆盖所有尾部情形（n % 4 = 0..3）和奇数长度
  const std::vector<u8> buf = Pattern(1500, 3);
  for (std::size_t n = 0; n <= buf.size(); ++n) {
    if (InetChecksum(Bytes(buf.data(), n)) != RefChecksum(buf.data(), n)) {
      std::printf("    len=%zu\n", n);
      CHECK(false);
      break;
    }
  }
}

TEST(FrameRoundTrip) {
  const Addr a = TestAddr();
  for (std::size_t len : {std::size_t(0), std::size_t(1), std::size_t(3), std::size_t(1380),
                          kMtu}) {
    const std::vector<u8> payload = Pattern(len, u32(len) + 1);
    const std::vector<u8> f = EncodeVec(a, payload);
    CHECK_EQ(f.size(), kHeaderLen + len);

    Bytes got;
    Addr from;
    CHECK(Decode(Bytes(f), a.dst_ip, a.dst_port, true, &got, &from) == Verdict::kOk);
    CHECK_EQ(got.size(), len);
    CHECK(len == 0 || std::memcmp(got.data(), payload.data(), len) == 0);
    CHECK(from.src_mac == a.src_mac);
    CHECK(from.dst_mac == a.dst_mac);
    CHECK_EQ(from.src_ip, a.src_ip);
    CHECK_EQ(from.src_port, a.src_port);
  }
}

TEST(FrameUdpChecksumMatchesReference) {
  const Addr a = TestAddr();
  const std::vector<u8> payload = Pattern(333, 9);  // 奇数长度
  const std::vector<u8> f = EncodeVec(a, payload);

  // 参考：伪头 + UDP 头（校验和字段置 0）+ 载荷，按 RFC 768 拼起来逐字算
  const u8* udp = f.data() + kEthLen + kIpv4Len;
  const std::size_t udp_len = kUdpLen + payload.size();
  std::vector<u8> buf(12 + udp_len);
  WriteBE32(buf.data(), a.src_ip);
  WriteBE32(buf.data() + 4, a.dst_ip);
  buf[8] = 0;
  buf[9] = 17;
  WriteBE16(buf.data() + 10, u16(udp_len));
  std::memcpy(buf.data() + 12, udp, udp_len);
  WriteBE16(buf.data() + 12 + 6, 0);
  CHECK_EQ(ReadBE16(udp + 6), RefChecksum(buf.data(), buf.size()));
}

TEST(FrameUdpChecksumNeverZero) {
  // 校验和算出来恰好为 0 时必须发 0xFFFF，否则对端会当成"没算"而跳过校验。
  // 2 字节载荷扫一遍全部取值，必然有一个落在 0 上。
  const Addr a = TestAddr();
  std::vector<u8> payload(2);
  int hit_ffff = 0;
  for (u32 v = 0; v <= 0xFFFF; ++v) {
    WriteBE16(payload.data(), u16(v));
    const std::vector<u8> f = EncodeVec(a, payload);
    const u16 c = ReadBE16(f.data() + kEthLen + kIpv4Len + 6);
    if (c == 0) {
      CHECK(false);
      break;
    }
    if (c == 0xFFFF) ++hit_ffff;
    Bytes got;
    if (Decode(Bytes(f), 0, 0, true, &got) != Verdict::kOk) {
      CHECK(false);
      break;
    }
  }
  CHECK(hit_ffff >= 1);
}

TEST(FrameDetectsPayloadCorruption) {
  const Addr a = TestAddr();
  std::vector<u8> f = EncodeVec(a, Pattern(1000, 5));
  f[kHeaderLen + 500] ^= 0x01;
  Bytes got;
  CHECK(Decode(Bytes(f), 0, 0, true, &got) == Verdict::kBadUdpChecksum);
  // 关掉校验时照收——这是 A/B 对照用的开关，不是默认行为
  CHECK(Decode(Bytes(f), 0, 0, false, &got) == Verdict::kOk);
}

TEST(FrameZeroUdpChecksumMeansUnchecked) {
  const Addr a = TestAddr();
  std::vector<u8> f = EncodeVec(a, Pattern(100, 6), /*csum=*/false);
  CHECK_EQ(ReadBE16(f.data() + kEthLen + kIpv4Len + 6), u16(0));
  f[kHeaderLen + 10] ^= 0xFF;  // 对端没算，损坏也查不出来——这正是默认开校验的原因
  Bytes got;
  CHECK(Decode(Bytes(f), 0, 0, true, &got) == Verdict::kOk);
}

TEST(FrameRejectsBadIpChecksum) {
  std::vector<u8> f = EncodeVec(TestAddr(), Pattern(64, 1));
  f[kEthLen + 8] = 1;  // 改 TTL 不重算
  Bytes got;
  CHECK(Decode(Bytes(f), 0, 0, true, &got) == Verdict::kBadIpChecksum);
}

TEST(FrameFiltersByDestination) {
  const Addr a = TestAddr();
  const std::vector<u8> f = EncodeVec(a, Pattern(64, 1));
  Bytes got;
  CHECK(Decode(Bytes(f), a.dst_ip + 1, 0, true, &got) == Verdict::kNotForUs);
  CHECK(Decode(Bytes(f), 0, u16(a.dst_port + 1), true, &got) == Verdict::kNotForUs);
  CHECK(Decode(Bytes(f), a.dst_ip, a.dst_port, true, &got) == Verdict::kOk);
}

TEST(FrameDropsFragments) {
  for (u16 frag : {u16(0x2000), u16(0x0001), u16(0x2010)}) {  // MF、偏移、两者都有
    std::vector<u8> f = EncodeVec(TestAddr(), Pattern(64, 1));
    WriteBE16(f.data() + kEthLen + 6, frag);
    FixIpChecksum(f);
    Bytes got;
    CHECK(Decode(Bytes(f), 0, 0, true, &got) == Verdict::kFragment);
  }
}

TEST(FrameRejectsNonIpv4AndNonUdp) {
  std::vector<u8> f = EncodeVec(TestAddr(), Pattern(64, 1));
  Bytes got;
  WriteBE16(f.data() + 12, 0x0806);  // ARP
  CHECK(Decode(Bytes(f), 0, 0, true, &got) == Verdict::kNotIpv4);
  WriteBE16(f.data() + 12, 0x8100);  // VLAN 标签：原型不支持
  CHECK(Decode(Bytes(f), 0, 0, true, &got) == Verdict::kNotIpv4);

  f = EncodeVec(TestAddr(), Pattern(64, 1));
  f[kEthLen + 9] = 6;  // TCP
  FixIpChecksum(f);
  CHECK(Decode(Bytes(f), 0, 0, true, &got) == Verdict::kNotUdp);

  f = EncodeVec(TestAddr(), Pattern(64, 1));
  f[kEthLen] = 0x65;  // 版本 6
  CHECK(Decode(Bytes(f), 0, 0, true, &got) == Verdict::kBadIpHeader);
  f[kEthLen] = 0x44;  // IHL 4 < 5
  CHECK(Decode(Bytes(f), 0, 0, true, &got) == Verdict::kBadIpHeader);
}

TEST(FrameIgnoresEthernetPadding) {
  // 4 字节载荷的帧只有 46 字节，线上会被补到 60：长度必须按 UDP 头算，不能按帧长
  const std::vector<u8> payload = {1, 2, 3, 4};
  std::vector<u8> f = EncodeVec(TestAddr(), payload);
  CHECK_EQ(f.size(), std::size_t(46));
  f.resize(60, 0);
  Bytes got;
  CHECK(Decode(Bytes(f), 0, 0, true, &got) == Verdict::kOk);
  CHECK_EQ(got.size(), std::size_t(4));
  CHECK(std::memcmp(got.data(), payload.data(), 4) == 0);
}

TEST(FrameSkipsIpOptions) {
  // 手工插 4 字节 IP 选项（IHL=6）。我们不发，但收到了要能正确找到 UDP 头
  const std::vector<u8> payload = Pattern(200, 4);
  const std::vector<u8> plain = EncodeVec(TestAddr(), payload);
  std::vector<u8> f(plain.begin(), plain.begin() + kEthLen + kIpv4Len);
  f.insert(f.end(), {0x01, 0x01, 0x01, 0x00});  // NOP NOP NOP EOL
  f.insert(f.end(), plain.begin() + kEthLen + kIpv4Len, plain.end());
  f[kEthLen] = 0x46;
  WriteBE16(f.data() + kEthLen + 2, u16(ReadBE16(f.data() + kEthLen + 2) + 4));
  FixIpChecksum(f);
  Bytes got;
  CHECK(Decode(Bytes(f), 0, 0, true, &got) == Verdict::kOk);
  CHECK_EQ(got.size(), payload.size());
  CHECK(std::memcmp(got.data(), payload.data(), payload.size()) == 0);
}

TEST(FrameTruncationNeverAccepted) {
  // 每一个截断长度都必须被拒绝且不越界读（越界由 CI 的 ASan 任务兜底）
  const std::vector<u8> f = EncodeVec(TestAddr(), Pattern(300, 2));
  for (std::size_t n = 0; n < f.size(); ++n) {
    std::vector<u8> cut(f.begin(), f.begin() + std::ptrdiff_t(n));  // 独立分配，ASan 才看得见越界
    Bytes got;
    if (Decode(Bytes(cut), 0, 0, true, &got) == Verdict::kOk) {
      std::printf("    accepted truncated len=%zu\n", n);
      CHECK(false);
      break;
    }
  }
}

TEST(FrameRejectsInconsistentLengths) {
  Bytes got;
  std::vector<u8> f = EncodeVec(TestAddr(), Pattern(100, 8));
  WriteBE16(f.data() + kEthLen + kIpv4Len + 4, 200);  // UDP 长度超出 IP 载荷
  CHECK(Decode(Bytes(f), 0, 0, false, &got) == Verdict::kBadLength);
  WriteBE16(f.data() + kEthLen + kIpv4Len + 4, 7);  // 小于 UDP 头
  CHECK(Decode(Bytes(f), 0, 0, false, &got) == Verdict::kBadLength);

  f = EncodeVec(TestAddr(), Pattern(100, 8));
  WriteBE16(f.data() + kEthLen + 2, 2000);  // IP 总长超出帧
  FixIpChecksum(f);
  CHECK(Decode(Bytes(f), 0, 0, false, &got) == Verdict::kBadLength);
}

TEST(FrameEncodeRejectsSmallBuffer) {
  const std::vector<u8> payload = Pattern(100, 1);
  std::vector<u8> out(kHeaderLen + payload.size() - 1);
  CHECK_EQ(Encode(TestAddr(), Bytes(payload), 0, UdpCsum::kFull, MutBytes(out)), std::size_t(0));
}

TEST(FrameParseAddresses) {
  u32 ip = 0;
  CHECK(ParseIpv4("192.168.1.200", &ip));
  CHECK_EQ(ip, u32(0xC0A801C8));
  CHECK(!ParseIpv4("192.168.1.256", &ip));
  CHECK(!ParseIpv4("192.168.1", &ip));
  CHECK(!ParseIpv4("1.2.3.4x", &ip));

  Mac m;
  CHECK(ParseMac("de:ad:BE:ef:00:01", &m));
  CHECK_EQ(m.b[2], u8(0xBE));
  CHECK_EQ(m.b[5], u8(1));
  CHECK(!ParseMac("de:ad:be:ef:00", &m));
  CHECK(!ParseMac("de:ad:be:ef:00:100", &m));
}

TEST(FramePseudoHeaderChecksumCompletesToFull) {
  // offload 约定：字段里只放伪头部分和，网卡对 UDP 段（含该字段）求反码和再取反。
  // 用软件模拟网卡这一步，结果必须等于软件直接算的完整校验和。
  const Addr a = TestAddr();
  for (std::size_t len : {std::size_t(0), std::size_t(1), std::size_t(333), kMtu}) {
    const std::vector<u8> payload = Pattern(len, u32(len) + 5);
    std::vector<u8> partial(kHeaderLen + len), full(kHeaderLen + len);
    CHECK_EQ(Encode(a, Bytes(payload), 7, UdpCsum::kPseudoHeader, MutBytes(partial)),
             kHeaderLen + len);
    CHECK_EQ(Encode(a, Bytes(payload), 7, UdpCsum::kFull, MutBytes(full)), kHeaderLen + len);

    const std::size_t udp_off = kEthLen + kIpv4Len;
    u16 hw = InetChecksum(Bytes(partial).subspan(udp_off));  // "网卡"补全
    if (hw == 0) hw = 0xFFFF;
    CHECK_EQ(hw, ReadBE16(full.data() + udp_off + 6));
    // 除校验和字段外两帧逐字节相同
    CHECK(std::memcmp(partial.data(), full.data(), udp_off + 6) == 0);
    CHECK(std::memcmp(partial.data() + udp_off + 8, full.data() + udp_off + 8, len) == 0);
  }
}

TEST(FrameEncodeInPlaceMatchesEncode) {
  // 零拷贝发送：载荷先写在帧里，再补头。结果必须与先有载荷再整体编码逐字节相同
  const Addr a = TestAddr();
  for (UdpCsum mode : {UdpCsum::kNone, UdpCsum::kFull, UdpCsum::kPseudoHeader}) {
    for (std::size_t len : {std::size_t(0), std::size_t(7), kMtu}) {
      const std::vector<u8> payload = Pattern(len, u32(len) + 9);
      std::vector<u8> copy(kHeaderLen + len), inplace(kHeaderLen + len, 0xEE);
      CHECK_EQ(Encode(a, Bytes(payload), 3, mode, MutBytes(copy)), kHeaderLen + len);
      if (len) std::memcpy(inplace.data() + kHeaderLen, payload.data(), len);
      CHECK_EQ(EncodeInPlace(a, len, 3, mode, MutBytes(inplace)), kHeaderLen + len);
      CHECK(copy == inplace);
    }
  }
}
