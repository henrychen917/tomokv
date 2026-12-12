// Strict-only admission telemetry. Each physical thread writes its own row;
// observers use relaxed atomics. No locked RMW and no allocation at knob zero.
#pragma once
#include <atomic>
#include <cstdint>
#include <string>

namespace tomo {
// Lane 2 can guard strict-only storage and mechanisms with TOMO_STRICT_BUILD,
// and use this constant in templates. It selects no new ordering semantics yet.
#if TOMO_STRICT_BUILD
inline constexpr bool kStrictBuild = true;
#else
inline constexpr bool kStrictBuild = false;
#endif
class Server;
// MKOPT: the lean strict reader's two IoLoop friends, declared on io_loop.h's existing friend
// line so that no io_loop.h line moves (an io_loop.h assert embeds __LINE__).
#if TOMO_STRICT_BUILD
// STRICT14 R2IO: the coordinator IO's round 2 (multi.inc) is a third friend on the same line.
#define TOMO_STRICT_LEAN_FRIENDS \
    friend bool strict_lean_dispatch(IoLoop&, Client&, Op&, uint32_t); \
    friend bool strict_lean_fallback(IoLoop&, ScatterState&); \
    friend void strict14_round2_io(IoLoop&, ScatterState&);
#else
#define TOMO_STRICT_LEAN_FRIENDS
#endif
enum class StrictOrderEvent : uint8_t { Unfinished, Watermark, Publish, InlineHit, InlineFallback, AckWatermark,
#if TOMO_STRICT_BUILD
    // STRICT4MK multi-key readers: attempts, failed optimistic validations, claim fallbacks.
    MkreadAttempts, MkreadRetries, MkreadFallbacks,
    // MKOPT lean attempts accepted with no round 2 (one shard), by the remote mark check alone,
    // and attempts that needed an owner validation wave.
    MkreadLeanSingle, MkreadLeanRemote, MkreadLeanOwner,
    // MKOPT3 item 4: remote acceptances (single-shard excluded) that validated a versioned key.
    MkreadLeanVremote,
    // STRICT7STARVE: atomic groups admitted above the full window (connection held no group).
    LeanWindowOver,
#endif
    Count };
struct alignas(128) StrictOrderCounters {
    std::atomic<uint64_t> values[static_cast<unsigned>(StrictOrderEvent::Count)]{};
};
static_assert(sizeof(StrictOrderCounters) == 128);
[[gnu::cold, gnu::noinline]] void strict_order_note(Server&, uint32_t, StrictOrderEvent);
[[gnu::cold, gnu::noinline]] void append_strict_order_info(std::string&, const Server&);
[[gnu::cold, gnu::noinline]] std::string strict_order_debug(const Server&);
}  // namespace tomo
