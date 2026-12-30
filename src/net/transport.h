#pragma once
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace tomo {

// A socket CQE has already consumed its request (or one shot of a multishot
// request). The owner decides when it can arm again, after settling the pin.
inline bool retryable_socket_completion(int res) {
    return res == -EINTR || res == -EAGAIN || res == -EWOULDBLOCK;
}

// An interrupted nonblocking syscall still owns the readiness edge.
// Retry with the same buffer and offset before releasing either.
template <class Call>
inline auto retry_interrupted(Call call) {
    auto result = call();
    while (result < 0 && errno == EINTR) result = call();
    return result;
}

// We cannot rebuild a live issuer's registrations or infer which operations
// finished. Stop before anyone can reuse a buffer still named by the kernel.
[[noreturn, gnu::cold]] inline void transport_failure(const char* operation, int error) {
    std::fprintf(stderr, "fatal: %s failed: %s (%d)\n", operation, std::strerror(error), error);
    std::abort();
}

// Interrupted waits return to the owner to recompute its absolute deadline.
inline int poll_result(const char* operation, int n) {
    if (n >= 0) return n;
    const int error = errno;
    if (error == EINTR || error == EAGAIN) return -error;
    transport_failure(operation, error);
}

}  // namespace tomo
