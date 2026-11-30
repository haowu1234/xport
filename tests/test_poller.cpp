// Poller 的用例。计时断言只卡"不早醒"和一个很宽的上界（3 s）：CI 机器负载高时唤醒延迟
// 能到几十毫秒，卡紧的上界迟早变成偶发失败（#18 修过一次同类问题）；但完全不设上界也不行——
// 超时参数传错单位（比如把 µs 当 ms）只会表现为"睡太久"，没有上界就测不出来。
#include <chrono>
#include <string>
#include <thread>

#include "test_framework.h"
#include "xport/poller.h"
#include "xport/udp.h"

using namespace xport;

namespace {

struct ConnectedPair {
  std::unique_ptr<UdpSocket> a, b;
  bool ok = false;
  ConnectedPair() {
    UdpConfig c;
    std::string err;
    a = UdpSocket::Open(c, &err);
    b = UdpSocket::Open(c, &err);
    if (!a || !b) return;
    ok = a->Connect("127.0.0.1", b->bound_port(), &err) &&
         b->Connect("127.0.0.1", a->bound_port(), &err);
  }
};

}  // namespace

TEST(PollerTimesOutWithoutData) {
  ConnectedPair s;
  CHECK(s.ok);
  std::string err;
  auto p = Poller::Create(&err);
  CHECK(p != nullptr);
  if (!s.ok || !p) return;
  CHECK(p->Add(s.b->native_handle(), &err));

  const Time t0 = MonotonicUs();
  const int n = p->Wait(30'000);
  const Time dt = MonotonicUs() - t0;
  CHECK_EQ(n, 0);
  // 不能早醒：早醒意味着调用方以为睡够了，其实定时器还没到期，只能再空转一轮。
  // 留 1 ms 余量给时钟取整
  CHECK(dt + 1000 >= 30'000);
  CHECK(dt < 3'000'000);
  CHECK_EQ(p->timeouts(), 1);
  CHECK_EQ(p->io_wakeups(), 0);
}

TEST(PollerWakesOnReadable) {
  ConnectedPair s;
  CHECK(s.ok);
  std::string err;
  auto p = Poller::Create(&err);
  CHECK(p != nullptr);
  if (!s.ok || !p) return;
  CHECK(p->Add(s.b->native_handle(), &err));

  const u8 msg[16] = {1, 2, 3};
  CHECK(s.a->Send(Bytes(msg, sizeof(msg))));
  const Time t0 = MonotonicUs();
  const int n = p->Wait(5'000'000);  // 包已经在路上，远等不到 5 s
  const Time dt = MonotonicUs() - t0;
  CHECK(n >= 1);
  CHECK(dt < 2'000'000);
  CHECK_EQ(p->io_wakeups(), 1);

  // 醒来之后真的能收到
  Batch b;
  CHECK(s.b->Recv(&b, MonotonicUs()) >= 1);
}

TEST(PollerWaitUntilSpinsWhenDeadlineIsNear) {
  std::string err;
  auto p = Poller::Create(&err);
  CHECK(p != nullptr);
  if (!p) return;

  // 截止时刻已过、或者近到不值得进内核：直接返回，不计一次等待
  CHECK_EQ(p->WaitUntil(1000, 2000, 50), 0);
  CHECK_EQ(p->WaitUntil(1040, 1000, 50), 0);
  CHECK_EQ(p->waits(), 0);
  CHECK_EQ(p->spins(), 2);

  // 远的截止时刻会真的睡，并且提前 spin_us 醒来
  const Time now = MonotonicUs();
  CHECK_EQ(p->WaitUntil(now + 20'000, now, 5'000), 0);
  const Time dt = MonotonicUs() - now;
  CHECK_EQ(p->waits(), 1);
  CHECK(dt + 1000 >= 15'000);
  CHECK(dt < 3'000'000);
}

TEST(PollerReportsBackend) {
  std::string err;
  auto p = Poller::Create(&err);
  CHECK(p != nullptr);
  if (!p) return;
  const std::string b = p->backend();
  CHECK(b == "epoll" || b == "kqueue" || b == "wsapoll" || b == "poll");
}

TEST(PollerStaleTimerDoesNotEndLaterWait) {
  // kqueue 后端为了精确，每次有限期的 Wait 都挂一个一次性定时器。被包提前叫醒时定时器还挂着，
  // 如果不摘掉，它会在随后一次"一直等"里到期，把调用方提前叫醒——表现为凭空多出一次超时。
  ConnectedPair s;
  CHECK(s.ok);
  std::string err;
  auto p = Poller::Create(&err);
  CHECK(p != nullptr);
  if (!s.ok || !p) return;
  CHECK(p->Add(s.b->native_handle(), &err));

  const u8 msg[8] = {9};
  CHECK(s.a->Send(Bytes(msg, sizeof(msg))));
  CHECK(p->Wait(20'000) >= 1);  // 包已到：立刻返回，20 ms 的定时器还没到期
  Batch b;
  for (int i = 0; i < 100 && s.b->Recv(&b, MonotonicUs()) == 0; ++i) {
  }

  // 80 ms 后另一个线程再发一个包；残留定时器会在 20 ms 左右把下面的 Wait 叫醒
  std::thread later([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    s.a->Send(Bytes(msg, sizeof(msg)));
  });
  const int n = p->Wait(kNever);
  later.join();
  CHECK(n >= 1);  // 是被包叫醒的，不是被残留定时器
  CHECK_EQ(p->timeouts(), 0);
}
