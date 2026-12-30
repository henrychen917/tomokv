// O.N02. The GDB driver interleaves three actual Server methods at source
// boundaries. No substitute atomics, injected aggregate or live worker.
#include "src/core/server.h"
#include <cstdio>

using tomo::Server;
Server* target;
static bool witness_arm, witness_read, saw_reply;

extern "C" [[gnu::noinline]] void arm_reply() {
    target->climon_reply_added();
    target->climon_tracking_added();
    target->climon_set_pause(UINT64_MAX, Server::kPauseAll);
    witness_arm = target->climon_armed() & Server::kClimonReply;
}

extern "C" [[gnu::noinline]] void check_writer() {
    if (!(target->dispatch_version() & 1)) std::abort();
}

extern "C" [[gnu::noinline]] void observe_reply() {
    saw_reply = target->climon_armed() ==
                (Server::kClimonReply | Server::kClimonTracking | Server::kClimonPause);
    witness_read = witness_arm;
}

int main() {
    Server server;
    target = &server;
    server.climon_monitor_added();
    server.climon_monitor_removed();
    const bool recovered = server.climon_armed() & Server::kClimonReply;
    std::printf("armed=%d observed=%d recovered=%d\n", witness_arm, saw_reply, recovered);
    if (!witness_arm || !witness_read || !recovered) return 2;
    server.climon_reply_removed();
    server.climon_tracking_removed();
    server.climon_clear_pause();
    return saw_reply && !server.climon_armed() ? 0 : 1;
}
