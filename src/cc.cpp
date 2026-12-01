#include "xport/cc.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace xport {

const char* CcPhaseName(CcPhase p) {
  switch (p) {
    case CcPhase::kSlowStart:
      return "slow-start";
    case CcPhase::kConsSlowStart:
      return "hystart-css";
    case CcPhase::kCongAvoid:
      return "cong-avoid";
  }
  return "?";
}

const char* CcAlgoName(CcAlgo a) {
  switch (a) {
    case CcAlgo::kCubic:
      return "cubic";
    case CcAlgo::kReno:
      return "reno";
    case CcAlgo::kBbr:
      return "bbr";
    case CcAlgo::kBbr2:
      return "bbr2";
    case CcAlgo::kBbr3:
      return "bbr3";
    case CcAlgo::kCopa:
      return "copa";
  }
  return "?";
}

CubicCc::CubicCc(const CcConfig& cfg) : cfg_(cfg) {
  cwnd_ = double(cfg_.initial_cwnd);
  ssthresh_ = double(cfg_.max_cwnd);
  w_max_seg_ = CwndSeg();
}

u64 CubicCc::PacingRateBps(u64 srtt_us) const {
  // 下限只为防除零，取 1 µs（时钟粒度）。曾经是 100 µs：RTT 低于它时 pacing 速率被压在
  // cwnd / 100 µs，在途只剩窗口的零头，IsCwndLimited 判"没用满"不增窗，速率又跟着窗口
  // 不涨——互相锁死（10 µs RTT 的回环上 cwnd 停在约 46 KB、在途约 10 KB）。
  // RFC 9002 §7.8：受 pacing 拖慢的发送方不该把自己当成应用受限。
  const double srtt_s = std::max(double(srtt_us) / 1e6, 1e-6);
  const double gain =
      phase_ == CcPhase::kSlowStart ? cfg_.pacing_gain_ss : cfg_.pacing_gain_ca;
  return u64(cwnd_ / srtt_s * gain);
}

double CubicCc::CubicCurveBytes(Time now) const {
  const double t = double(now - epoch_start_) / 1e6;
  const double seg = cfg_.cubic_c * std::pow(t - k_s_, 3.0) + w_max_seg_;
  return seg * double(cfg_.mss);
}

double CubicCc::RenoFriendlyBytes(Time now, u64 srtt_us) const {
  // 下限只为防除零，取 1 µs（时钟粒度），与 PacingRateBps 一致。曾经是 100 µs：微秒级 RTT 下
  // 三次项几毫秒内几乎为 0，拥塞避免期的增长全靠这一项，钳住后回涨比 Reno 慢 RTT/100 µs 倍
  // （10 µs RTT、0.3% 随机丢包的仿真里 goodput 5.75 → 9.18 Gbps）。
  const double rtt_s = std::max(double(srtt_us) / 1e6, 1e-6);
  const double t = double(now - epoch_start_) / 1e6;
  const double b = cfg_.cubic_beta;
  const double seg = w_max_seg_ * b + (3.0 * (1.0 - b) / (1.0 + b)) * (t / rtt_s);
  return seg * double(cfg_.mss);
}

double CubicCc::TargetBytes(Time now, u64 srtt_us) const {
  if (phase_ != CcPhase::kCongAvoid) return cwnd_;
  if (cfg_.algo == CcAlgo::kReno) return cwnd_;
  // 取三次曲线与 Reno 友好估计的较大者——低 BDP / 短 RTT 时由后者兜底，
  // 否则 CUBIC 会长期停在平台期，比 Reno 还慢（RFC 9438 §4.3 的 TCP-friendly 区域）。
  const double target = std::max(CubicCurveBytes(now), RenoFriendlyBytes(now, srtt_us));
  return std::max(target, cwnd_);  // 拥塞避免阶段只升不降
}

void CubicCc::OnPacketSent(u64 pn) {
  if (pn > max_pn_sent_) max_pn_sent_ = pn;
}

void CubicCc::EnterCongAvoid(Time now) {
  phase_ = CcPhase::kCongAvoid;
  // 从慢启动直接进入拥塞避免（HyStart 判定，没有发生丢包）：
  // 以当前窗口为原点重新开始三次曲线，K=0，曲线从平台期缓慢抬升。
  w_max_seg_ = CwndSeg();
  k_s_ = 0.0;
  epoch_start_ = now;
}

void CubicCc::EndRound(Time now) {
#ifdef XPORT_DEBUG
  if (cwnd_ > 30000) {
    std::fprintf(stderr, "[round] r=%llu n=%u cwnd=%.1fKB delay_min=%.1fms round_min=%.1fms ph=%d\n",
                 (unsigned long long)round_, round_samples_, cwnd_ / 1024.0, delay_min_us_ / 1000.0,
                 round_min_us_ / 1000.0, int(phase_));
  }
#endif
  if (cfg_.hystart && cfg_.algo == CcAlgo::kCubic && round_samples_ >= cfg_.hystart_min_samples &&
      cwnd_ >= double(cfg_.hystart_min_cwnd) && delay_min_us_ < 1e17) {
    // 阈值 clamp 在 [4ms, 16ms]：低于 4ms 会被抖动噪声误触发，高于 16ms 反应太慢
    double thr = delay_min_us_ / 8.0;
    thr = std::max(thr, cfg_.hystart_thresh_lo_us);
    thr = std::min(thr, cfg_.hystart_thresh_hi_us);

    if (round_min_us_ >= delay_min_us_ + thr) {
      if (phase_ == CcPhase::kSlowStart) {
        phase_ = CcPhase::kConsSlowStart;
        css_exit_cwnd_ = cwnd_ * 2.0;  // 再涨一倍仍未丢包就走拥塞避免
        ssthresh_ = css_exit_cwnd_;
      } else if (phase_ == CcPhase::kConsSlowStart) {
        EnterCongAvoid(now);
      }
    }
  }
  round_min_us_ = 1e18;
  round_samples_ = 0;
  ++round_;
}

void CubicCc::OnAck(u64 acked, u64 largest_pn, Time now, u64 srtt_us, u64 sample_us,
                    bool cwnd_limited) {
  const Time since_last = (has_last_ack_ && now > last_ack_) ? now - last_ack_ : 0;
  last_ack_ = now;
  has_last_ack_ = true;

  if (sample_us > 0) {
    const double s = double(sample_us);
    delay_min_us_ = std::min(delay_min_us_, s);
    round_min_us_ = std::min(round_min_us_, s);
    ++round_samples_;
  }

  // 轮次边界：本轮开始时发出的包都被 ACK 覆盖了
  if (largest_pn >= round_end_pn_) {
    EndRound(now);
    round_end_pn_ = max_pn_sent_;
  }

  if (acked == 0) return;

  // 应用受限：窗口没被用满，ACK 不能证明网络扛得住更大的窗口，不增窗。
  // 拥塞避免阶段还要把 epoch 往后平移这段时间——三次曲线按墙钟时间算目标，
  // 不平移的话恢复发送时 t 已经很大，目标窗口会一步跳到很高（Linux 的做法相同）。
  if (!cwnd_limited) {
    if (phase_ == CcPhase::kCongAvoid) epoch_start_ += since_last;
    return;
  }

  switch (phase_) {
    case CcPhase::kSlowStart:
      cwnd_ += double(acked);
      if (cwnd_ >= ssthresh_) {
        EnterCongAvoid(now);
        ssthresh_ = cwnd_;
      }
      break;

    case CcPhase::kConsSlowStart:
      // 每 RTT 只涨 1/4：足以在 HyStart 误判时继续试探，又不会瞬间打爆队列
      cwnd_ += double(acked) * 0.25;
      if (cwnd_ >= css_exit_cwnd_) {
        EnterCongAvoid(now);
      }
      break;

    case CcPhase::kCongAvoid: {
      if (cfg_.algo == CcAlgo::kReno) {
        cwnd_ += double(acked) * double(cfg_.mss) / std::max(cwnd_, 1.0);
        break;
      }
      const double target = TargetBytes(now, srtt_us);
      if (target > cwnd_) {
        // RFC 9438 §4.1：每 ACK 增长 (target - cwnd) / cwnd 个 MSS
        cwnd_ += (target - cwnd_) * double(acked) / std::max(cwnd_, 1.0);
      }
      break;
    }
  }

  cwnd_ = std::min(cwnd_, double(cfg_.max_cwnd));
  cwnd_ = std::max(cwnd_, double(cfg_.min_cwnd));
}

void CubicCc::OnCongestion(Time now) {
  ++events_;
  last_pre_cwnd_ = cwnd_;
  const bool had_event = has_congestion_;  // 首轮没有历史 W_max，不能走快速收敛
  has_congestion_ = true;
  recovery_start_ = now;

  if (cfg_.algo == CcAlgo::kReno) {
    cwnd_ = std::max(cwnd_ * 0.5, double(cfg_.min_cwnd));
    ssthresh_ = cwnd_;
    phase_ = CcPhase::kCongAvoid;
    epoch_start_ = now;
    return;
  }

  const double w = CwndSeg();
  // 快速收敛：本次窗口仍低于历史 W_max，说明网络容量估计偏大，把 W_max 压到
  // 新旧窗口的中间值，让曲线更快逼近真实容量（RFC 9438 §4.6）
  if (had_event && w < w_max_seg_) {
    w_max_seg_ = w * (1.0 + cfg_.cubic_beta) / 2.0;
  } else {
    w_max_seg_ = w;
  }

  cwnd_ = std::max(w * cfg_.cubic_beta * double(cfg_.mss), double(cfg_.min_cwnd));
  ssthresh_ = cwnd_;
  // K 的定义：从当前窗口涨回 W_max 所需的时间
  k_s_ = std::cbrt(std::max((w_max_seg_ - CwndSeg()) / cfg_.cubic_c, 0.0));
  epoch_start_ = now;
  phase_ = CcPhase::kCongAvoid;
}

void CubicCc::OnPersistentCongestion(Time now) {
  cwnd_ = double(cfg_.min_cwnd);
  phase_ = CcPhase::kSlowStart;
  has_congestion_ = true;
  recovery_start_ = now;  // 之前发出的包再丢也不算新事件
}

}  // namespace xport
