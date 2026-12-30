// Real sendmsg on a nonblocking socket pair. The packed adapter explicitly
// owns the trailing delimiter. No production value is assumed to have one.
#include "src/net/conn.h"
#include <cassert>
#include <climits>
#include <cstdio>
#include <string>
#include <vector>
#include <sys/socket.h>
#include <unistd.h>

namespace tomo {
void multi_session_destroy(MultiSession*) {}
}
using namespace tomo;

static unsigned errors;
static void report(bool ok, const char* label, size_t have, size_t want) {
    std::printf("%s %s %zu/%zu\n", ok ? "PASS" : "FAIL", label, have, want);
    errors += !ok;
}

static void kernel_limit(unsigned cap) {
    Client c(-1);
    const char letters[] = "abcdefghijklmnopqrstuvwxyz";
    for (unsigned i = 0; i < cap + 3; ++i) c.append_static_segment(letters + i % 26, 1);
    bool borrowed;
    uint32_t bytes;
    auto n = c.build_segment_iov(borrowed, bytes);
    report(n == cap && bytes == cap && !borrowed, "kernel IOV_MAX", n, cap);
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair));
    std::vector<char> readback(cap);
    unsigned consumed = 0;
    while (c.has_pending_segments()) {
        n = c.build_segment_iov(borrowed, bytes);
        assert(n && n <= cap && n == bytes);
        for (unsigned i = 0; i < n; ++i)
            assert(c.send_msg()->msg_iov[i].iov_base == letters + (consumed+i)%26);
        assert(sendmsg(pair[0], c.send_msg(), MSG_NOSIGNAL) == n);
        assert(recv(pair[1], readback.data(), n, MSG_WAITALL) == n);
        for (unsigned i=0; i<n; ++i) assert(readback[i] == letters[(consumed+i)%26]);
        consumed += n;
        c.consume_segments(n, [](int, const char*) { std::abort(); });
    }
    assert(consumed == cap + 3);
    close(pair[0]);
    close(pair[1]);
    // Do not dereference the synthetic maximum-length segment.
    c.append_static_segment(letters, UINT32_MAX);
    n = c.build_segment_iov(borrowed, bytes);
    const auto limit = INT_MAX & ~(::sysconf(_SC_PAGESIZE) - 1);
    report(n == 1 && long(bytes) == limit, "kernel MAX_RW_COUNT", bytes, limit);
}

static void wire(unsigned size, unsigned cap) {
    int fd[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fd));
    Client c(fd[0]);
    std::string expected;
    constexpr unsigned depth = kRobWindow;
    std::vector<std::string> values(depth), headers(depth);
    for (unsigned i = 0; i < depth; ++i) {
        headers[i] = (i ? "\r\n$" : "$") + std::to_string(size) + "\r\n";
        values[i].assign(size, static_cast<char>(i));
        if (i+1 == depth) values[i] += "\r\n";
        expected += headers[i] + values[i];
        c.append_static_segment(headers[i].data(), headers[i].size());
        assert(c.append_borrow_segment(values[i].data(), values[i].size(), i));
    }
    int window;
    socklen_t len = sizeof(window);
    assert(!getsockopt(fd[0], SOL_SOCKET, SO_SNDBUF, &window, &len));
    const bool large = expected.size() > unsigned(window);
    std::string actual(expected.size(), '?');
    unsigned releases = 0, sends = 0, shorts = 0;
    size_t done = 0;
    while (c.has_pending_segments()) {
        bool borrowed;
        uint32_t bytes;
        const auto n = c.build_segment_iov(borrowed, bytes);
        assert(n && n <= cap && bytes);
        if (!sends) report(n == std::min(2*depth, cap) && borrowed, "packed window", n,
                           std::min(2*depth, cap));
        c.set_segmented_send(true);
        c.set_send_inflight(true);
        // A second active client must not overwrite the first client's vectors.
        {
            auto first = c.send_msg()->msg_iov[0];
            Client other(-1);
            for (unsigned i = 0; i < depth; ++i) other.append_static_segment("!", 1);
            uint32_t other_bytes;
            other.build_segment_iov(borrowed, other_bytes);
            assert(first.iov_base == c.send_msg()->msg_iov[0].iov_base);
        }
        const auto sent = sendmsg(fd[0], c.send_msg(), MSG_DONTWAIT | MSG_NOSIGNAL);
        assert(sent > 0 && sent <= bytes);
        c.set_send_inflight(false);
        ++sends;
        shorts += sent < bytes;
        c.consume_segments(sent, [&](int sid, const char* ptr) {
            assert(sid == int(releases) && ptr == values[sid].data());
            ++releases;
        });
        for (size_t left = sent; left; ) {
            auto got = recv(fd[1], actual.data()+done, left, MSG_DONTWAIT);
            assert(got > 0);
            done += got;
            left -= got;
        }
    }
    assert(expected == actual && releases == depth && done == expected.size());
    if (large) report(shorts, "real short sends", shorts, 1);
    else if (cap >= depth*2) report(sends == 1, "one eligible send", sends, 1);
    close(fd[0]);
    close(fd[1]);
}

static void pressure(unsigned cap) {
    assert(cap > kRobWindow);
    Client c(-1);
    for (unsigned i=0; i<kRobWindow; ++i) c.append_static_segment("!",1);
    const auto before = c.allocated_output_bytes();
    const auto credit = output_limit::storage.capacity.load();
    output_limit::storage.give(std::exchange(output_limit::credit.spare, 0));
    output_limit::storage.capacity = output_limit::outstanding();
    uint32_t bytes;
    bool borrowed;
    auto n = c.build_segment_iov(borrowed,bytes);
    assert(n && n < kRobWindow && bytes == n && c.allocated_output_bytes() == before);
    c.consume_segments(n, [](int, const char*){ std::abort(); });
    output_limit::storage.capacity = credit;
    n = c.build_segment_iov(borrowed,bytes);
    assert(n == c.output_list_length() && c.allocated_output_bytes() >= before+cap*sizeof(iovec));
    auto* first = c.send_msg()->msg_iov;
    c.set_segmented_send(true);
    c.set_send_inflight(true);
    c.set_send_inflight(false);
    assert(c.allocated_output_bytes() == before);
    assert(c.build_segment_iov(borrowed,bytes) == n && c.send_msg()->msg_iov == first);
    puts("PASS inline under pressure, charged retry and spare reuse");
}

int main() {
    const auto cap = sysconf(_SC_IOV_MAX);
    assert(cap > 0 && cap < INT_MAX);
    pressure(cap);
    kernel_limit(cap);
    wire(1280, cap);
    wire(65536, cap);
    assert(!output_limit::outstanding());
    return errors != 0;
}
