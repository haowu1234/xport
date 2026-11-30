#pragma once
// "等到某个 socket 可读，或者某个时刻到了"——事件循环需要的唯一一个内核原语。
//
// 平台后端：
//   Linux        epoll（超时优先走 epoll_pwait2 的纳秒 timespec，内核 < 5.11 时运行时回退）
//   macOS / BSD  kqueue（timespec，纳秒）
//   Windows      WSAPoll（毫秒）
//   其它 POSIX   poll（毫秒）
//
// 为什么自己写而不引入 libevent：xport 只需要"带超时的可读等待"这一个原语。定时器由
// Transport::NextWakeup() 给出，事件分发由调用方自己的循环决定；libevent 的回调、
// evbuffer、定时器堆这里一样都用不上，还会打破零依赖。要接进 libevent / asio / libuv
// 的用户，拿 UdpSocket::native_handle() 注册进自己的循环即可，不需要这个类。
//
// 关于精度：毫秒级后端的超时一律**向上取整**——晚醒不到 1 ms，好过早醒后发现
// 什么都还没到期、再空转一轮。微秒级的 pacing 间隔靠睡眠本来就赶不上（一次调度唤醒
// 就要几到几十微秒），所以 WaitUntil 在截止时刻很近时干脆不睡，让调用方自旋。
#include <memory>
#include <string>
#include <vector>

#include "xport/types.h"

namespace xport {

class Poller {
 public:
  ~Poller();
  Poller(const Poller&) = delete;
  Poller& operator=(const Poller&) = delete;

  static std::unique_ptr<Poller> Create(std::string* err);

  // 关注 fd 的可读事件。fd 是 UdpSocket::native_handle() 的返回值。
  bool Add(long long fd, std::string* err);

  // 阻塞到任一 fd 可读或超时。timeout_us == kNever 表示一直等。
  // 返回就绪的 fd 个数；0 表示超时（被信号打断也归一化成 0，调用方重新算截止时刻即可）；
  // 负数表示出错，错误信息见 last_error()。
  int Wait(Time timeout_us);

  // 混合等待，事件循环一般用这个：
  //   * deadline 距 now 不到 spin_us：不进内核，直接返回 0，调用方继续自旋；
  //   * 否则睡到 deadline - spin_us，最后一小段留给调用方自旋对准。
  // 提前 spin_us 醒是有意的：内核的超时只保证"不早于"，常常晚几十微秒，
  // 留出这段余量，定时器才能按时触发。返回值语义同 Wait。
  int WaitUntil(Time deadline, Time now, Time spin_us);

  const char* backend() const { return backend_; }
  const char* last_error() const { return err_; }

  // 计数器：衡量"睡得值不值"。waits 是真正进内核等待的次数；其中 io_wakeups 次被包叫醒，
  // timeouts 次睡到超时。spins 是 WaitUntil 因为截止时刻太近而没睡的次数。
  u64 waits() const { return waits_; }
  u64 io_wakeups() const { return io_wakeups_; }
  u64 timeouts() const { return timeouts_; }
  u64 spins() const { return spins_; }
  void ResetCounters() { waits_ = io_wakeups_ = timeouts_ = spins_ = 0; }

 private:
  Poller() = default;

  long long handle_ = -1;      // epoll / kqueue 的 fd；poll 后端不用
  std::vector<long long> fds_;  // poll / WSAPoll 后端每次都要整组传给内核
  const char* backend_ = "";
  bool timer_armed_ = false;  // kqueue：一次性精确定时器是否还挂着（被包提前叫醒时会残留）
  u64 waits_ = 0;
  u64 io_wakeups_ = 0;
  u64 timeouts_ = 0;
  u64 spins_ = 0;
  char err_[128] = {};
};

}  // namespace xport
