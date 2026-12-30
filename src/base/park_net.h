// A worker that sleeps wakes for a completion (epoll: its mailbox eventfd), for its database or shutdown
// descriptor, or for a time of its own. IoLoop::idle_deadline_ns knows all of these times, and
// docs/design/sleep-and-wakeup.md ("Times") lists them. There is no other timer: every producer owes its consumer a wake.
//
// TEST-ONLY DIAGNOSTIC, never a runtime knob and never defined by a production build:
//   make park-net-arm            -> build/park-net/tomokv with -DTOMO_PARK_NET_MS=$(PARK_NET_MS)
// puts a net of that many ms under every sleep. With a short one a wake that is missing costs a few ms
// and shows in INFO: park_wakes_missing and park_work_unannounced count what only the net or the beat of
// the cron delivered. With a long one it is a stall that a test can assert, and not a hang.
#pragma once

#if defined(TOMO_MDBQSBR_LIVE_PARK) && !defined(TOMO_PARK_NET_MS)
// 2 x 3 x (2 x 50 ms x (8 + 1)): beyond the namespace watchdog at the twins' gate geometry.
#define TOMO_PARK_NET_MS 5400
#endif

namespace tomo {
#ifdef TOMO_PARK_NET_MS
inline constexpr unsigned kParkNetMs = TOMO_PARK_NET_MS;
static_assert(TOMO_PARK_NET_MS > 0);
#else
inline constexpr unsigned kParkNetMs = 0;  // none
#endif
}  // namespace tomo
