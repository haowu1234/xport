#include "xport/poller.h"

#include <climits>
#include <cstdio>
#include <cstring>

#if defined(_WIN32)
#define XPORT_POLL_WSA 1
// WSAPoll 从 Vista（0x0600）起才有。MSVC 的 SDK 默认就是最新版本；老的 MinGW 默认 0x0502，
// 不抬一下连声明都看不到
#if defined(_WIN32_WINNT) && _WIN32_WINNT < 0x0600
#undef _WIN32_WINNT
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <windows.h>
#elif defined(__linux__)
#define XPORT_POLL_EPOLL 1
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
#define XPORT_POLL_KQUEUE 1
#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#else
#define XPORT_POLL_POSIX 1
#include <poll.h>

#include <cerrno>
#endif

namespace xport {
namespace {

#if !defined(XPORT_POLL_KQUEUE)
// 毫秒级后端的超时：向上取整。kNever → -1（一直等）。
// 不向上取整的话，300 µs 会被截成 0 ms，Wait 立刻返回，调用方以为"睡过了"其实在空转。
int TimeoutMs(Time timeout_us) {
  if (timeout_us == kNever) return -1;
  const Time ms = (timeout_us + 999) / 1000;
  return ms > Time(INT_MAX) ? INT_MAX : int(ms);
}
#endif

#if defined(XPORT_POLL_EPOLL) || defined(XPORT_POLL_KQUEUE)
timespec ToTimespec(Time timeout_us) {
  timespec ts;
  ts.tv_sec = time_t(timeout_us / 1'000'000);
  ts.tv_nsec = long(timeout_us % 1'000'000) * 1000;
  return ts;
}
#endif

#if defined(XPORT_POLL_EPOLL)
// epoll_pwait2 是 Linux 5.11 才有的系统调用，glibc 2.35 才有包装函数。直接走 syscall：
// 编译期只要内核头里有号就行，运行时内核太老会返回 ENOSYS，记下来以后都走 epoll_wait。
// -1 = 还没试过，0 = 不可用，1 = 可用
std::atomic<int> g_pwait2{-1};
#endif

constexpr int kMaxEvents = 64;
#if defined(XPORT_POLL_KQUEUE)
// EVFILT_TIMER 的 ident 和 fd 不在同一个命名空间，随便取一个固定值即可
constexpr uintptr_t kTimerIdent = 1;
#endif

}  // namespace

Poller::~Poller() {
#if defined(XPORT_POLL_EPOLL) || defined(XPORT_POLL_KQUEUE)
  if (handle_ >= 0) ::close(int(handle_));
#endif
}

std::unique_ptr<Poller> Poller::Create(std::string* err) {
  std::unique_ptr<Poller> p(new Poller());
#if defined(XPORT_POLL_EPOLL)
  p->handle_ = ::epoll_create1(EPOLL_CLOEXEC);
  if (p->handle_ < 0) {
    if (err) *err = std::string("epoll_create1: ") + std::strerror(errno);
    return nullptr;
  }
  p->backend_ = "epoll";
#elif defined(XPORT_POLL_KQUEUE)
  p->handle_ = ::kqueue();
  if (p->handle_ < 0) {
    if (err) *err = std::string("kqueue: ") + std::strerror(errno);
    return nullptr;
  }
  p->backend_ = "kqueue";
#elif defined(XPORT_POLL_WSA)
  (void)err;
  p->backend_ = "wsapoll";
#else
  (void)err;
  p->backend_ = "poll";
#endif
  return p;
}

bool Poller::Add(long long fd, std::string* err) {
#if defined(XPORT_POLL_EPOLL)
  epoll_event ev{};
  ev.events = EPOLLIN;
  ev.data.fd = int(fd);
  if (::epoll_ctl(int(handle_), EPOLL_CTL_ADD, int(fd), &ev) != 0) {
    if (err) *err = std::string("epoll_ctl: ") + std::strerror(errno);
    return false;
  }
#elif defined(XPORT_POLL_KQUEUE)
  struct kevent ev;
  EV_SET(&ev, uintptr_t(fd), EVFILT_READ, EV_ADD, 0, 0, nullptr);
  if (::kevent(int(handle_), &ev, 1, nullptr, 0, nullptr) != 0) {
    if (err) *err = std::string("kevent: ") + std::strerror(errno);
    return false;
  }
#else
  (void)err;
#endif
  fds_.push_back(fd);
  return true;
}

int Poller::Wait(Time timeout_us) {
  ++waits_;
  int n = 0;
#if defined(XPORT_POLL_EPOLL)
  epoll_event evs[kMaxEvents];
  n = -2;  // -2 = 还没等过
#if defined(SYS_epoll_pwait2)
  if (timeout_us != kNever && g_pwait2.load(std::memory_order_relaxed) != 0) {
    const timespec ts = ToTimespec(timeout_us);
    // sigmask 传空，内核不会检查最后的 sigsetsize
    n = int(::syscall(SYS_epoll_pwait2, int(handle_), evs, kMaxEvents, &ts, nullptr, 0));
    if (n < 0 && errno == ENOSYS) {
      g_pwait2.store(0, std::memory_order_relaxed);
      n = -2;
    } else if (n >= 0) {
      g_pwait2.store(1, std::memory_order_relaxed);
    }
  }
#endif
  if (n == -2) n = ::epoll_wait(int(handle_), evs, kMaxEvents, TimeoutMs(timeout_us));
  if (n < 0 && errno == EINTR) n = 0;
  if (n < 0) std::snprintf(err_, sizeof(err_), "epoll_wait: %s", std::strerror(errno));
#elif defined(XPORT_POLL_KQUEUE)
  struct kevent evs[kMaxEvents];
#if defined(NOTE_CRITICAL) && defined(NOTE_USECONDS)
  // macOS 会合并 kevent 的超时：实测晚醒 ≈ 超时的 12.5%，上限约 1 ms（5 ms 超时晚 0.64 ms，
  // 小消息 RPC 每轮因此多出 0.4 ms）。改挂一个一次性 EVFILT_TIMER 并带 NOTE_CRITICAL
  // 退出合并；注册和等待在同一次 kevent 调用里完成，不多一次 syscall。
  // timespec 仍然带上、放宽 2 ms，作为定时器注册失败时的兜底——否则会一直睡下去。
  struct kevent chg;
  int nchg = 0;
  if (timeout_us != kNever) {
    EV_SET(&chg, kTimerIdent, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_USECONDS | NOTE_CRITICAL,
           intptr_t(timeout_us), nullptr);
    nchg = 1;
    timer_armed_ = true;
  } else if (timer_armed_) {
    // 上一次是被包叫醒的，定时器还挂着：一直等之前要摘掉，否则它会在之后某次 Wait 里误触发
    EV_SET(&chg, kTimerIdent, EVFILT_TIMER, EV_DELETE, 0, 0, nullptr);
    nchg = 1;
    timer_armed_ = false;
  }
  const timespec backstop = ToTimespec(timeout_us == kNever ? 0 : timeout_us + 2000);
  const int got = ::kevent(int(handle_), &chg, nchg, evs, kMaxEvents,
                           timeout_us == kNever ? nullptr : &backstop);
  if (got < 0 && errno == EINTR) {
    n = 0;
  } else if (got < 0) {
    n = -1;
    std::snprintf(err_, sizeof(err_), "kevent: %s", std::strerror(errno));
  } else {
    // 只数可读的 fd：定时器到期、以及摘除不存在的定时器回报的 EV_ERROR 都不算
    n = 0;
    for (int i = 0; i < got; ++i) {
      if (evs[i].filter == EVFILT_TIMER) {
        timer_armed_ = false;
      } else if (evs[i].filter == EVFILT_READ && !(evs[i].flags & EV_ERROR)) {
        ++n;
      }
    }
  }
#else
  const timespec ts = ToTimespec(timeout_us == kNever ? 0 : timeout_us);
  n = ::kevent(int(handle_), nullptr, 0, evs, kMaxEvents, timeout_us == kNever ? nullptr : &ts);
  if (n < 0 && errno == EINTR) n = 0;
  if (n < 0) std::snprintf(err_, sizeof(err_), "kevent: %s", std::strerror(errno));
#endif
#elif defined(XPORT_POLL_WSA)
  if (fds_.empty()) {
    // WSAPoll 不接受空集合：没有 fd 时它就是一次睡眠
    if (timeout_us != kNever) ::Sleep(DWORD(TimeoutMs(timeout_us)));
    n = 0;
  } else {
    std::vector<WSAPOLLFD> pfds(fds_.size());
    for (std::size_t i = 0; i < fds_.size(); ++i) {
      pfds[i].fd = SOCKET(fds_[i]);
      pfds[i].events = POLLRDNORM;
      pfds[i].revents = 0;
    }
    n = ::WSAPoll(pfds.data(), ULONG(pfds.size()), TimeoutMs(timeout_us));
    if (n < 0) std::snprintf(err_, sizeof(err_), "WSAPoll: %d", ::WSAGetLastError());
  }
#else
  std::vector<pollfd> pfds(fds_.size());
  for (std::size_t i = 0; i < fds_.size(); ++i) {
    pfds[i].fd = int(fds_[i]);
    pfds[i].events = POLLIN;
    pfds[i].revents = 0;
  }
  n = ::poll(pfds.data(), nfds_t(pfds.size()), TimeoutMs(timeout_us));
  if (n < 0 && errno == EINTR) n = 0;
  if (n < 0) std::snprintf(err_, sizeof(err_), "poll: %s", std::strerror(errno));
#endif
  if (n > 0) ++io_wakeups_;
  if (n == 0) ++timeouts_;
  return n;
}

int Poller::WaitUntil(Time deadline, Time now, Time spin_us) {
  if (deadline <= now || deadline - now <= spin_us) {
    ++spins_;
    return 0;
  }
  return Wait(deadline == kNever ? kNever : deadline - now - spin_us);
}

}  // namespace xport
