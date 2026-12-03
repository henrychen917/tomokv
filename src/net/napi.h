// Cold listener placement and per-IO NAPI setup. No Client/Op/ThreadCtx storage.
#pragma once
#include <linux/filter.h>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace tomo {
// Listener order is the kernel's listen(2) order, not thread/CPU order. -1 is
// unknown L3 / kernel hash. Exact CPU wins; otherwise choose a same-L3 listener.
std::vector<int> napi_cpu_map(std::span<const int> listener_cpus,
                              std::span<const int> cpu_l3);
std::vector<sock_filter> napi_selector(std::span<const int> cpu_map);

// Only the enabled placement path calls these. listen/close and group-index
// bookkeeping are serialized together. No ring/epoll operation runs here.
int napi_listen(int fd, int backlog, int owner_cpu);
void napi_close_listener(int fd);
struct NapiListenerOwner { int fd, cpu; };
void napi_reassign_listeners(std::span<const NapiListenerOwner> owners);

// Issuer only, after engine initialization, before any wait. A zero timeout
// issues no registration syscall. Errors are positive errno values in INFO.
void napi_init_io(unsigned tid, int cpu, int engine_fd, bool epoll,
                  uint32_t busy_poll_us, bool prefer);
void napi_info(std::string& body, unsigned tid, bool active);
void napi_selector_info(std::string& body);

struct NapiIncoming {
    // Trivial on purpose: the RLIMIT-sized FLIP pending array initializes only
    // occupied descriptors, rather than touching every slot at reservation.
    int cpu, cpu_error, napi_error;
    uint32_t napi_id;
};
NapiIncoming napi_incoming(int fd, bool tcp);

// Accept-only stack state. Samples before admission and accounts exactly once,
// including refusals, against the selected owner (which may be a handoff target).
// FLIP retains the original sample with the fd until its final owner admits it.
class NapiAccept {
public:
    NapiAccept(int fd, unsigned tid, bool tcp, const NapiIncoming* retained = nullptr);
    ~NapiAccept();
    void owner(unsigned tid) { tid_ = tid; }
    NapiAccept(const NapiAccept&) = delete;
    NapiAccept& operator=(const NapiAccept&) = delete;
private:
    unsigned tid_;
    NapiIncoming incoming_;
    bool tcp_;
};
}  // namespace tomo
