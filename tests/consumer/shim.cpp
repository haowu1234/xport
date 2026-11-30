#include <vector>

#include "roundtrip.h"
#include "xport/sim.h"
#include "xport/transport.h"

int ConsumerRoundtrip(std::size_t bytes) {
  xport::LinkParams cfg;
  cfg.bandwidth_mbps = 100;
  cfg.delay_us = 2000;
  cfg.loss_pct = 1.0;
  cfg.seed = 7;
  xport::SimLink link(cfg);
  xport::Transport tx(link, /*self=*/1, /*peer=*/2);
  xport::Transport rx(link, /*self=*/2, /*peer=*/1);

  std::vector<xport::u8> payload(bytes);
  for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = xport::u8(i * 13 + 5);
  const xport::u32 sid = tx.OpenStream();
  tx.Write(sid, xport::Bytes(payload));

  std::vector<xport::u8> got;
  std::vector<xport::u8> pkt;
  for (xport::Time now = 0; now < 60'000'000; now += 100) {
    tx.Tick(now);
    rx.Tick(now);
    while (link.Poll(1, &pkt, now)) tx.OnPacket(xport::Bytes(pkt), now);
    while (link.Poll(2, &pkt, now)) rx.OnPacket(xport::Bytes(pkt), now);
    for (;;) {
      const xport::Bytes view = rx.Peek(sid);
      if (view.empty()) break;
      got.insert(got.end(), view.begin(), view.end());
      rx.Consume(sid, view.size());
    }
    if (tx.SendComplete() && got.size() == payload.size()) break;
  }
  return got == payload ? 0 : 1;
}
