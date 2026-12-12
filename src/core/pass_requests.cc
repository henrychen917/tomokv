// Keep capped traversal code out of the ordinary IO inlining budgets.
#include "io_loop.h"

namespace tomo {
// Parser emission stays with its existing IO owner. Split parsers live in
// main.cc, so their capped callers belong only to server links as well.
// Whole-server source builds (including the gate sanitizers) emit both roles.
#ifndef TOMO_PASS_REQUESTS_FUSED
extern template IoLoop::DispatchResult IoLoop::parse_and_dispatch<false, 0>(Client*);
extern template IoLoop::DispatchResult IoLoop::parse_and_dispatch<false, 0, true>(Client*);
extern template IoLoop::DispatchResult IoLoop::parse_and_dispatch<true, 0>(Client*);
extern template IoLoop::DispatchResult IoLoop::parse_and_dispatch<true, 0, true>(Client*);
template uint32_t IoLoop::visit_active_rotating<false, false, false>();
template uint32_t IoLoop::visit_active_rotating<true, false, false>();
#endif
#ifndef TOMO_PASS_REQUESTS_SPLIT
extern template IoLoop::DispatchResult IoLoop::parse_and_dispatch<false, 32>(Client*);
extern template IoLoop::DispatchResult IoLoop::parse_and_dispatch<false, 32, true>(Client*);
extern template IoLoop::DispatchResult IoLoop::parse_and_dispatch<true, 32>(Client*);
extern template IoLoop::DispatchResult IoLoop::parse_and_dispatch<true, 32, true>(Client*);
template uint32_t IoLoop::visit_active_rotating<false, false, true>();
template uint32_t IoLoop::visit_active_rotating<true, false, true>();
#endif
}  // namespace tomo
