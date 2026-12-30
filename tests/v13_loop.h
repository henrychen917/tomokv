// Shared by the v13w1wait units: one real IO loop and eight owners, driven by hand over socket pairs and
// a real ring or epoll set. No thread, sleep or race. A case reaches its state with production calls and
// asks for the one allowed outcome. The loop itself is v13_loop.inc, included inside NetcmdRegression
// (IoLoop's test friend).
#pragma once
#define TOMO_CORE_CONCURRENCY_EMBED
#define TOMO_CORE_CONCURRENCY_TEST
#include "tests/core_concurrency_unit.cc"
#include "src/cmd/xshard.cc"

#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

namespace tomo {
struct TxnChainTest {  // the owner side: ExLoop's own test friend
    static void run(ExLoop& owner) {  // both production passes: the masked one and the full sweep
        owner.fused_baseline_pass();
        owner.fused_baseline_sweep();
    }
    static bool idle(ExLoop& owner) { return owner.owner_quiesced(); }
    static void quiet_ring(ExLoop& owner, unsigned& empty) {
        auto& cq = owner.ring_.raw()->cq;
        cq.khead = cq.ktail = &empty;
    }
};

using HandCase = std::pair<const char*, std::function<void()>>;
// Each case in its own process: a crash or a wait that never ends fails that case only.
inline int run_hand_cases(const char* unit, const std::vector<HandCase>& cases, const char* only,
                          const unsigned& failures) {
    unsigned bad = 0, ran = 0;
    for (const auto& [name, body] : cases) {
        if (only && std::strcmp(only, name)) continue;
        ++ran;
        std::fflush(stdout);
        const pid_t child = ::fork();
        if (!child) {
            ::alarm(60);
            if (!command_registry_init(true)) ::_exit(2);
            body();
            std::fflush(stdout);
            ::_exit(failures ? 1 : 0);
        }
        int status = 0;
        if (child < 0 || ::waitpid(child, &status, 0) != child) return 2;
        const bool ok = WIFEXITED(status) && !WEXITSTATUS(status);
        std::printf("%s %s", ok ? "PASS" : "FAIL", name);
        if (WIFSIGNALED(status)) std::printf(" signal %d", WTERMSIG(status));
        std::printf("\n");
        bad += !ok;
    }
    std::printf("%s: %s %u of %u cases failed\n", unit, bad || !ran ? "FAIL" : "PASS", bad, ran);
    return bad || !ran;
}
}  // namespace tomo
