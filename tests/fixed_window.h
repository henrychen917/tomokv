// For units that run no worker loop: a window of open multi-key work (src/core/atomic_admission.h) that
// has room for `keys` per worker and that nothing changes.
#pragma once
#include <cstdint>
template <class Server>
void fixed_window(Server& server, uint32_t keys = 256) {
    server.window_climb().limit = keys;
    for (uint32_t i = 0; i < server.nthreads(); ++i) {
        auto& patience = server.thread(i).window_patience();
        patience.took_ns = UINT64_MAX / 4;  // however long a group takes, it does not seem to hang
        patience.opened_ns = 1;             // no receipt bears the mark of the timed one
    }
}
