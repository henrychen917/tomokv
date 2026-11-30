// Immutable end-of-run reports shared by main.cc, genthread.cc and the
// generated fused boot in reorder.cc. Collection borrows joined worker/loop
// state; the resulting value owns every counter and tenure row it renders.
//
// Collection runs after every worker has joined. Human and machine renderers consume only the
// captured value, so cleanup after collection cannot make the two views disagree. The
// final-line guard is declared before every other automatic in main(); its destructor therefore
// emits the machine record after the server, loops, listeners, signal handlers and TLS state have
// all been destroyed.
//
// Every counter here is read after every loop thread has been joined: LoopSignals, WbEngine::Stats
// and the per-thread client lists have no writer alive, and every Client still present in
// clients() is a live object (reap_dead() runs on each loop's exit path before it returns).
//
// The `stuck:` human line is asserted verbatim by tests/gate.sh
// ("stuck: live_conns=0 rob_not_quiesced=0 unsent_bytes_pending=0"); do not reword it. The gate
// parses only the final `shutdown_report {...}` JSON record, whose names are equally stable.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <utility>
#include <vector>

#include "../net/conn.h"
#include "../net/recv_multishot.h"
#include "../net/recv_ring_control.h"
#include "pass_requests.h"
#include "server.h"
#include "signalacct.h"

namespace tomo {

// Main-thread value captured after worker join; owns copied counters and tenure
// vectors, with no borrowed Server/Client pointers. Only the collector can
// populate it; renderers read it unchanged. Move construction transfers the
// captured value to the final-line guard without synchronization. Collection
// may allocate; the value itself provides no wait or failure recovery protocol.
class ShutdownReport final {
public:
    enum class Mode : uint8_t { Split, Fused };
    enum class ThreadRole : uint8_t { Io, Ex, Fused, Idle };

    ShutdownReport(const ShutdownReport&) = delete;
    ShutdownReport& operator=(const ShutdownReport&) = delete;
    ShutdownReport(ShutdownReport&&) noexcept = default;
    ShutdownReport& operator=(ShutdownReport&&) = delete;
    ~ShutdownReport() = default;

private:
    // Owns a copied tenure vector and scalar counters for one joined worker.
    // The collector fills it before rendering; no live worker state is retained.
    struct ThreadRow {
        uint64_t ops = 0;
        uint64_t iterations = 0;
        uint64_t busy_ns = 0;
        uint64_t idle_ns = 0;
        uint64_t cpu_ns = 0;
        uint64_t wakes_sent = 0;
        uint64_t wakes_recv = 0;
        Exec1sCounters exec1s;
        RecvMultishotSnapshot recv_multishot;  // multishot receive; zero when unused
        uint32_t tid = 0;
        ThreadRole role = ThreadRole::Idle;
        std::vector<IoTenureRecord> io_tenures;
    };

    struct Work {
        uint64_t dispatched = 0;
        uint64_t executed = 0;
        uint64_t unified = 0;
    };

    struct Wb {
        uint64_t sends_submitted = 0;
        uint64_t sends_completed = 0;
        uint64_t short_writes = 0;
        uint64_t send_errors = 0;
        uint64_t peer_aborts = 0;
        uint64_t serves = 0;
        uint64_t serves_empty = 0;
        uint64_t bytes_sent = 0;
        uint64_t retired = 0;
        uint64_t direct = 0;
        uint64_t zc_sends = 0;
        uint64_t zc_bytes = 0;
        uint64_t zc_releases = 0;
    };

    struct Tls {
        uint64_t accepts = 0;
        uint64_t handshakes_started = 0;
        uint64_t handshakes_completed = 0;
        uint64_t handshakes_failed = 0;
        uint64_t connections_freed = 0;
        uint64_t want_read = 0;
        uint64_t want_write = 0;
        uint64_t ciphertext_input_bytes = 0;
        uint64_t plaintext_input_bytes = 0;
        uint64_t ciphertext_output_bytes = 0;
        uint64_t plaintext_output_bytes = 0;
        uint64_t zc_suppressed = 0;
        uint64_t ktls_active = 0;
        uint64_t ktls_fallback = 0;
    };

    struct Stuck {
        uint64_t live_connections = 0;
        uint64_t rob_not_quiesced = 0;
        uint64_t unsent_bytes_pending = 0;
        uint64_t slots_done = 0;
        uint64_t slots_issued = 0;
        uint64_t slots_free = 0;
        uint64_t flag_set = 0;
    };

    struct Epoll {
        bool enabled = false;
        uint64_t events = 0;
        uint64_t recvs = 0;
    };

    struct Accept {
        uint64_t accepts = 0;
        uint64_t errors = 0;
        uint64_t rearms = 0;
        uint64_t sqe_starved = 0;
        uint64_t notify_drop = 0;
    };

    ShutdownReport() = default;

    Mode mode_ = Mode::Split;
    uint32_t thread_count_ = 0;
    bool recv_multishot_ = false;  // some IO thread registered a provided-buffer ring
    bool recv_adaptive_ = false;   // some IO thread switches connections adaptively
    std::array<ThreadRow, kMaxThreads> threads_{};
    Work work_{};
    Wb wb_{};
    Tls tls_{};
    Stuck stuck_{};
    Epoll epoll_{};
    Accept accept_{};
    AofManager::PersistenceReport persistence_{};

    template <class IoLoops>
    friend ShutdownReport collect_shutdown_report(Server&, IoLoops&);
    friend void print_shutdown_report_human(const ShutdownReport&);
    friend void print_shutdown_report_json(const ShutdownReport&);
};

// Main-thread collector after all workers join, before loop/client destruction.
// Server and every supplied loop must remain alive and no producer may mutate
// their counters/lists. Join supplies quiescence; ROB states and retire flags
// are additionally acquire-loaded. Returns an owned immutable snapshot without
// changing runtime state or waiting on peers. Tenure-vector allocation may throw.
template <class IoLoops>
ShutdownReport collect_shutdown_report(Server& server, IoLoops& io_loops) {
    ShutdownReport report;
    report.mode_ = server.thread_mode() == ThreadMode::Fused ? ShutdownReport::Mode::Fused
                                                             : ShutdownReport::Mode::Split;
    report.thread_count_ = server.nthreads();
    report.epoll_.enabled = server.cfg().net_io == NetIoEngine::Epoll;
    report.persistence_ = server.aof().persistence_report();

    for (uint32_t tid = 0; tid < server.nthreads(); tid++) {
        const LoopSignals& signals = server.thread(tid).sig();
        ShutdownReport::ThreadRow& row = report.threads_[tid];
        row.tid = tid;
        row.ops = signals.ops;
        row.iterations = signals.iterations;
        row.busy_ns = signals.busy_ns;
        row.idle_ns = signals.idle_ns;
        row.cpu_ns = signals.cpu_ns;
        row.wakes_sent = signals.wakes_sent;
        row.wakes_recv = signals.wakes_recv;
        row.exec1s = exec1s_counters[tid];
        row.exec1s.io_enters = exec1s_ring_counters[2 * tid].enters;
        row.exec1s.ex_enters = exec1s_ring_counters[2 * tid + 1].enters;
        row.exec1s.io_waits = exec1s_ring_counters[2 * tid].waits;
        row.exec1s.ex_waits = exec1s_ring_counters[2 * tid + 1].waits;
        row.recv_multishot = recv_multishot_snapshot(tid);
        if (row.recv_multishot.enabled) report.recv_multishot_ = true;
        if (row.recv_multishot.adaptive) report.recv_adaptive_ = true;
        row.io_tenures = server.io_tenures(tid);
        if (report.mode_ == ShutdownReport::Mode::Fused) {
            row.role = ShutdownReport::ThreadRole::Fused;
            report.work_.unified += signals.ops;
        } else {
            const Role role = server.thread(tid).role();
            row.role = role == Role::Ifid ? ShutdownReport::ThreadRole::Io
                       : role == Role::Ex ? ShutdownReport::ThreadRole::Ex
                                          : ShutdownReport::ThreadRole::Idle;
            // Split rollup charges lifetime-cumulative LoopSignals::ops to the
            // final role: IO counts as dispatched, all other roles as executed.
            // This is not exact across role tenures: exact per-tenure attribution
            // would need new operation-path increments, which shutdown reporting must not add.
            (role == Role::Ifid ? report.work_.dispatched : report.work_.executed) += signals.ops;
        }

        report.accept_.accepts += signals.accepts;
        report.accept_.errors += signals.accept_err;
        report.accept_.rearms += signals.accept_rearm;
        report.accept_.sqe_starved += signals.sqe_starved;
        report.accept_.notify_drop += signals.notify_drop;

        report.tls_.accepts += signals.tls_accepts;
        report.tls_.handshakes_started += signals.tls_handshakes_started;
        report.tls_.handshakes_completed += signals.tls_handshakes_completed;
        report.tls_.handshakes_failed += signals.tls_handshakes_failed;
        report.tls_.connections_freed += signals.tls_connections_freed;
        report.tls_.want_read += signals.tls_want_read;
        report.tls_.want_write += signals.tls_want_write;
        report.tls_.ciphertext_input_bytes += signals.tls_ciphertext_input_bytes;
        report.tls_.plaintext_input_bytes += signals.tls_plaintext_input_bytes;
        report.tls_.ciphertext_output_bytes += signals.tls_ciphertext_output_bytes;
        report.tls_.plaintext_output_bytes += signals.tls_plaintext_output_bytes;
        report.tls_.zc_suppressed += signals.tls_zc_suppressed;
        report.tls_.ktls_active += signals.tls_ktls_active;
        report.tls_.ktls_fallback += signals.tls_ktls_fallback;

        report.epoll_.events += signals.epoll_events;
        report.epoll_.recvs += signals.epoll_recvs;
    }

    for (auto& loop : io_loops) {
        const auto& stats = loop.engine().stats();
        report.wb_.sends_submitted += stats.sends_submitted;
        report.wb_.sends_completed += stats.sends_completed;
        report.wb_.short_writes += stats.short_writes;
        report.wb_.send_errors += stats.send_errors;
        report.wb_.peer_aborts += stats.peer_aborts;
        report.wb_.serves += stats.serves;
        report.wb_.serves_empty += stats.serves_empty;
        report.wb_.bytes_sent += stats.bytes_sent;
        report.wb_.retired += stats.retired;
        report.wb_.direct += stats.direct;
        report.wb_.zc_sends += stats.zc_sends;
        report.wb_.zc_bytes += stats.zc_bytes;
        report.wb_.zc_releases += stats.zc_releases;
    }

    for (uint32_t tid = 0; tid < server.nthreads(); tid++) {
        for (Client* client : server.thread(tid).clients()) {
            if (!client) continue;
            report.stuck_.live_connections++;
            if (!client->rob().quiesced()) {
                report.stuck_.rob_not_quiesced++;
                const bool flag = client->retire_queued().load(std::memory_order_acquire);
                if (flag) report.stuck_.flag_set++;
                for (uint64_t id = client->rob().flush_id(), end = client->rob().dispatch_id();
                     id != end; id++) {
                    switch (client->rob().at(id).state.load(std::memory_order_acquire)) {
                        case OpState::Done:
                            report.stuck_.slots_done++;
                            break;
                        case OpState::Issued:
                        case OpState::AofWait:
                            report.stuck_.slots_issued++;
                            break;
                        default:
                            report.stuck_.slots_free++;
                            break;
                    }
                }
            }
            if (!client->nothing_to_write()) report.stuck_.unsent_bytes_pending++;
        }
    }
    return report;
}

// Multishot receive row, printed only when some IO thread registered its buffer ring (so the
// epoll report is unchanged). JSON mode emits a "recv_multishot" member plus a comma.
inline void recv_multishot_print(const RecvMultishotSnapshot& s, bool json) {
    std::printf(json ? "\"recv_multishot\":{\"enabled\":%llu,\"arms\":%llu,\"rearms\":%llu,"
                       "\"completions\":%llu,\"bytes\":%llu,\"ends\":%llu,\"enobufs\":%llu,"
                       "\"holds\":%llu,\"held\":%llu,\"held_hwm\":%llu,\"cancels\":%llu},"
                     : "recv_multishot enabled=%llu arms=%llu rearms=%llu completions=%llu "
                       "bytes=%llu ends=%llu enobufs=%llu holds=%llu held=%llu held_hwm=%llu "
                       "cancels=%llu\n",
                static_cast<unsigned long long>(s.enabled), static_cast<unsigned long long>(s.arms),
                static_cast<unsigned long long>(s.rearms),
                static_cast<unsigned long long>(s.completions),
                static_cast<unsigned long long>(s.bytes), static_cast<unsigned long long>(s.ends),
                static_cast<unsigned long long>(s.enobufs),
                static_cast<unsigned long long>(s.holds), static_cast<unsigned long long>(s.held),
                static_cast<unsigned long long>(s.held_hwm),
                static_cast<unsigned long long>(s.cancels));
}

// Adaptive receive row (switches between multishot and single-shot), printed only when some IO
// thread runs the adaptive receive. JSON mode emits a "recv_adaptive" member plus a comma.
inline void recv_adaptive_print(const RecvMultishotSnapshot& s, bool json) {
    std::printf(json ? "\"recv_adaptive\":{\"to_single\":%llu,\"to_multishot\":%llu,"
                       "\"single_recvs\":%llu},"
                     : "recv_adaptive to_single=%llu to_multishot=%llu single_recvs=%llu\n",
                static_cast<unsigned long long>(s.to_single),
                static_cast<unsigned long long>(s.to_multishot),
                static_cast<unsigned long long>(s.single_recvs));
}

inline const char* shutdown_thread_role_human(ShutdownReport::ThreadRole role) {
    switch (role) {
        case ShutdownReport::ThreadRole::Io:
            return "io";
        case ShutdownReport::ThreadRole::Ex:
            return "ex";
        case ShutdownReport::ThreadRole::Fused:
            return "uni";
        case ShutdownReport::ThreadRole::Idle:
            return "idle";
    }
    return "idle";
}

inline const char* shutdown_thread_role_json(ShutdownReport::ThreadRole role) {
    switch (role) {
        case ShutdownReport::ThreadRole::Io:
            return "io";
        case ShutdownReport::ThreadRole::Ex:
            return "ex";
        case ShutdownReport::ThreadRole::Fused:
            return "fused";
        case ShutdownReport::ThreadRole::Idle:
            return "idle";
    }
    return "idle";
}

// Main-thread renderer of an already-collected report, before runtime teardown.
// Borrows only the immutable value and writes stdout in the stable human grammar.
// Publishes no runtime state; stdio may block and output errors are ignored.
inline void print_shutdown_report_human(const ShutdownReport& report) {
    const auto& persistence = report.persistence_;
    std::printf(
        "persistence: enabled=%u posted=%llu flushed=%llu durable=%llu refused=%llu"
        " pending_chunks=%llu producers_with_pending=%llu drain_gave_up=%u failed=%u\n",
        persistence.enabled, static_cast<unsigned long long>(persistence.posted),
        static_cast<unsigned long long>(persistence.flushed),
        static_cast<unsigned long long>(persistence.durable),
        static_cast<unsigned long long>(persistence.refused),
        static_cast<unsigned long long>(persistence.pending_chunks),
        static_cast<unsigned long long>(persistence.producers_with_pending),
        persistence.drain_gave_up, persistence.failed);
    std::printf("\n%-6s %-4s %12s %10s %9s %9s %9s %9s %8s\n", "thread", "role", "ops", "iters",
                "busy_ms", "idle_ms", "cpu_ms", "wake_tx", "wake_rx");
    for (uint32_t index = 0; index < report.thread_count_; index++) {
        const ShutdownReport::ThreadRow& row = report.threads_[index];
        std::printf("t%-5u %-4s %12llu %10llu %9.1f %9.1f %9.1f %9llu %8llu\n", row.tid,
                    shutdown_thread_role_human(row.role), static_cast<unsigned long long>(row.ops),
                    static_cast<unsigned long long>(row.iterations), row.busy_ns / 1e6,
                    row.idle_ns / 1e6, row.cpu_ns / 1e6,
                    static_cast<unsigned long long>(row.wakes_sent),
                    static_cast<unsigned long long>(row.wakes_recv));
        std::printf("t%u ", row.tid);
        exec1s_print(row.exec1s, false);
        if (report.recv_multishot_) {
            std::printf("t%u ", row.tid);
            recv_multishot_print(row.recv_multishot, false);
        }
        std::printf("%s%s", recv_ring_report(row.tid).c_str(), pass_requests_report(row.tid).c_str());
        if (report.recv_adaptive_) {
            std::printf("t%u ", row.tid);
            recv_adaptive_print(row.recv_multishot, false);
        }
        for (size_t tenure = 0; tenure < row.io_tenures.size(); ++tenure) {
            const auto& tenure_record = row.io_tenures[tenure];
            std::printf(
                "io_tenure t%u/%zu busy_ns=%llu idle_ns=%llu entry_ns=%llu "
                "begin_ns=%llu end_ns=%llu exit_ns=%llu role_exit=%u stopped=%u\n",
                row.tid, tenure, static_cast<unsigned long long>(tenure_record.busy_ns),
                static_cast<unsigned long long>(tenure_record.idle_ns),
                static_cast<unsigned long long>(tenure_record.entry_ns),
                static_cast<unsigned long long>(tenure_record.begin_ns),
                static_cast<unsigned long long>(tenure_record.end_ns),
                static_cast<unsigned long long>(tenure_record.exit_ns), tenure_record.role_exit,
                tenure_record.stopped);
        }
    }

    const ShutdownReport::Wb& wb = report.wb_;
    std::printf(
        "wb: retired=%llu direct=%llu sends=%llu/%llu short=%llu err=%llu"
        " peer_aborts=%llu bytes=%llu"
        " zc_sends=%llu zc_bytes=%llu zc_releases=%llu serves=%llu empty=%llu\n",
        static_cast<unsigned long long>(wb.retired), static_cast<unsigned long long>(wb.direct),
        static_cast<unsigned long long>(wb.sends_completed),
        static_cast<unsigned long long>(wb.sends_submitted),
        static_cast<unsigned long long>(wb.short_writes),
        static_cast<unsigned long long>(wb.send_errors),
        static_cast<unsigned long long>(wb.peer_aborts),
        static_cast<unsigned long long>(wb.bytes_sent),
        static_cast<unsigned long long>(wb.zc_sends), static_cast<unsigned long long>(wb.zc_bytes),
        static_cast<unsigned long long>(wb.zc_releases), static_cast<unsigned long long>(wb.serves),
        static_cast<unsigned long long>(wb.serves_empty));

    const ShutdownReport::Tls& tls = report.tls_;
    std::printf(
        "tls: accepts=%llu handshakes=%llu/%llu failed=%llu freed=%llu"
        " want_read=%llu want_write=%llu cipher_in=%llu plain_in=%llu"
        " cipher_out=%llu plain_out=%llu zc_suppressed=%llu"
        " ktls_active=%llu ktls_fallback=%llu\n",
        static_cast<unsigned long long>(tls.accepts),
        static_cast<unsigned long long>(tls.handshakes_completed),
        static_cast<unsigned long long>(tls.handshakes_started),
        static_cast<unsigned long long>(tls.handshakes_failed),
        static_cast<unsigned long long>(tls.connections_freed),
        static_cast<unsigned long long>(tls.want_read),
        static_cast<unsigned long long>(tls.want_write),
        static_cast<unsigned long long>(tls.ciphertext_input_bytes),
        static_cast<unsigned long long>(tls.plaintext_input_bytes),
        static_cast<unsigned long long>(tls.ciphertext_output_bytes),
        static_cast<unsigned long long>(tls.plaintext_output_bytes),
        static_cast<unsigned long long>(tls.zc_suppressed),
        static_cast<unsigned long long>(tls.ktls_active),
        static_cast<unsigned long long>(tls.ktls_fallback));

    const ShutdownReport::Stuck& stuck = report.stuck_;
    std::printf(
        "stuck: live_conns=%llu rob_not_quiesced=%llu unsent_bytes_pending=%llu"
        " | slots done=%llu issued=%llu free=%llu flag_set=%llu\n",
        static_cast<unsigned long long>(stuck.live_connections),
        static_cast<unsigned long long>(stuck.rob_not_quiesced),
        static_cast<unsigned long long>(stuck.unsent_bytes_pending),
        static_cast<unsigned long long>(stuck.slots_done),
        static_cast<unsigned long long>(stuck.slots_issued),
        static_cast<unsigned long long>(stuck.slots_free),
        static_cast<unsigned long long>(stuck.flag_set));

    if (report.epoll_.enabled) {
        std::printf("epoll: events=%llu recvs=%llu\n",
                    static_cast<unsigned long long>(report.epoll_.events),
                    static_cast<unsigned long long>(report.epoll_.recvs));
    }

    if (report.recv_multishot_) {
        RecvMultishotSnapshot total;
        for (uint32_t index = 0; index < report.thread_count_; index++) {
            const RecvMultishotSnapshot& s = report.threads_[index].recv_multishot;
            total.enabled += s.enabled;
            total.arms += s.arms;
            total.rearms += s.rearms;
            total.completions += s.completions;
            total.bytes += s.bytes;
            total.ends += s.ends;
            total.enobufs += s.enobufs;
            total.holds += s.holds;
            total.held += s.held;
            total.held_hwm = std::max(total.held_hwm, s.held_hwm);
            total.cancels += s.cancels;
            total.to_single += s.to_single;
            total.to_multishot += s.to_multishot;
            total.single_recvs += s.single_recvs;
        }
        std::printf("total ");  // enabled = IO threads with a registered buffer ring
        recv_multishot_print(total, false);
        if (report.recv_adaptive_) {
            std::printf("total ");
            recv_adaptive_print(total, false);
        }
    }

    const ShutdownReport::Accept& accept = report.accept_;
    if (report.mode_ == ShutdownReport::Mode::Split) {
        std::printf(
            "shutdown: dispatched=%llu executed=%llu accepts=%llu accept_err=%llu "
            "rearm=%llu sqe_starved=%llu notify_drop=%llu\n",
            static_cast<unsigned long long>(report.work_.dispatched),
            static_cast<unsigned long long>(report.work_.executed),
            static_cast<unsigned long long>(accept.accepts),
            static_cast<unsigned long long>(accept.errors),
            static_cast<unsigned long long>(accept.rearms),
            static_cast<unsigned long long>(accept.sqe_starved),
            static_cast<unsigned long long>(accept.notify_drop));
    } else {
        std::printf(
            "shutdown: unified_work=%llu accepts=%llu accept_err=%llu rearm=%llu"
            " sqe_starved=%llu notify_drop=%llu\n",
            static_cast<unsigned long long>(report.work_.unified),
            static_cast<unsigned long long>(accept.accepts),
            static_cast<unsigned long long>(accept.errors),
            static_cast<unsigned long long>(accept.rearms),
            static_cast<unsigned long long>(accept.sqe_starved),
            static_cast<unsigned long long>(accept.notify_drop));
    }
}

// Final-line guard calls this on main after runtime teardown. Borrow only the
// captured report, never destroyed Server/loop state; emit one schema-1 JSON
// record with stable field names. Stdio may block and errors are not propagated;
// the guard, rather than this renderer, flushes the stream.
inline void print_shutdown_report_json(const ShutdownReport& report) {
    std::printf("shutdown_report {\"schema\":1,\"thread_mode\":\"%s\",\"work\":{",
                report.mode_ == ShutdownReport::Mode::Fused ? "1s" : "2s");
    if (report.mode_ == ShutdownReport::Mode::Fused) {
        std::printf("\"kind\":\"fused\",\"unified\":%llu",
                    static_cast<unsigned long long>(report.work_.unified));
    } else {
        std::printf("\"kind\":\"split\",\"dispatched\":%llu,\"executed\":%llu",
                    static_cast<unsigned long long>(report.work_.dispatched),
                    static_cast<unsigned long long>(report.work_.executed));
    }
    std::printf("},\"threads\":[");
    for (uint32_t index = 0; index < report.thread_count_; index++) {
        const ShutdownReport::ThreadRow& row = report.threads_[index];
        if (index) std::putchar(',');
        std::putchar('{');
        exec1s_print(row.exec1s, true);
        if (report.recv_multishot_) recv_multishot_print(row.recv_multishot, true);
        if (report.recv_adaptive_) recv_adaptive_print(row.recv_multishot, true);
        std::printf("%s%s", recv_ring_report(row.tid, true).c_str(), pass_requests_report(row.tid, true).c_str());
        std::printf(
            "\"tid\":%u,\"role\":\"%s\",\"ops\":%llu,\"iterations\":%llu,"
            "\"busy_ns\":%llu,\"idle_ns\":%llu,\"cpu_ns\":%llu,"
            "\"wake_tx\":%llu,\"wake_rx\":%llu,\"io_tenures\":[",
            row.tid, shutdown_thread_role_json(row.role), static_cast<unsigned long long>(row.ops),
            static_cast<unsigned long long>(row.iterations),
            static_cast<unsigned long long>(row.busy_ns),
            static_cast<unsigned long long>(row.idle_ns),
            static_cast<unsigned long long>(row.cpu_ns),
            static_cast<unsigned long long>(row.wakes_sent),
            static_cast<unsigned long long>(row.wakes_recv));
        for (size_t tenure = 0; tenure < row.io_tenures.size(); ++tenure) {
            const auto& tenure_record = row.io_tenures[tenure];
            if (tenure) std::putchar(',');
            std::printf(
                "{\"entry_ns\":%llu,\"begin_ns\":%llu,\"end_ns\":%llu,"
                "\"exit_ns\":%llu,\"busy_ns\":%llu,\"idle_ns\":%llu,"
                "\"role_exit\":%s,\"stopped\":%s,\"did_submit\":%llu,"
                "\"sweep_submit\":%llu,\"park\":%llu}",
                static_cast<unsigned long long>(tenure_record.entry_ns),
                static_cast<unsigned long long>(tenure_record.begin_ns),
                static_cast<unsigned long long>(tenure_record.end_ns),
                static_cast<unsigned long long>(tenure_record.exit_ns),
                static_cast<unsigned long long>(tenure_record.busy_ns),
                static_cast<unsigned long long>(tenure_record.idle_ns),
                tenure_record.role_exit ? "true" : "false",
                tenure_record.stopped ? "true" : "false",
                static_cast<unsigned long long>(tenure_record.did_submit),
                static_cast<unsigned long long>(tenure_record.sweep_submit),
                static_cast<unsigned long long>(tenure_record.park));
        }
        std::printf("]}");
    }
    const ShutdownReport::Wb& wb = report.wb_;
    std::printf(
        "],\"wb\":{\"retired\":%llu,\"direct\":%llu,"
        "\"sends_completed\":%llu,\"sends_submitted\":%llu,"
        "\"short_writes\":%llu,\"send_errors\":%llu,\"peer_aborts\":%llu,"
        "\"bytes_sent\":%llu,\"zc_sends\":%llu,\"zc_bytes\":%llu,"
        "\"zc_releases\":%llu,\"serves\":%llu,\"serves_empty\":%llu}",
        static_cast<unsigned long long>(wb.retired), static_cast<unsigned long long>(wb.direct),
        static_cast<unsigned long long>(wb.sends_completed),
        static_cast<unsigned long long>(wb.sends_submitted),
        static_cast<unsigned long long>(wb.short_writes),
        static_cast<unsigned long long>(wb.send_errors),
        static_cast<unsigned long long>(wb.peer_aborts),
        static_cast<unsigned long long>(wb.bytes_sent),
        static_cast<unsigned long long>(wb.zc_sends), static_cast<unsigned long long>(wb.zc_bytes),
        static_cast<unsigned long long>(wb.zc_releases), static_cast<unsigned long long>(wb.serves),
        static_cast<unsigned long long>(wb.serves_empty));

    const ShutdownReport::Tls& tls = report.tls_;
    std::printf(
        ",\"tls\":{\"accepts\":%llu,\"handshakes_completed\":%llu,"
        "\"handshakes_started\":%llu,\"handshakes_failed\":%llu,"
        "\"connections_freed\":%llu,\"want_read\":%llu,\"want_write\":%llu,"
        "\"ciphertext_input_bytes\":%llu,\"plaintext_input_bytes\":%llu,"
        "\"ciphertext_output_bytes\":%llu,\"plaintext_output_bytes\":%llu,"
        "\"zc_suppressed\":%llu,\"ktls_active\":%llu,\"ktls_fallback\":%llu}",
        static_cast<unsigned long long>(tls.accepts),
        static_cast<unsigned long long>(tls.handshakes_completed),
        static_cast<unsigned long long>(tls.handshakes_started),
        static_cast<unsigned long long>(tls.handshakes_failed),
        static_cast<unsigned long long>(tls.connections_freed),
        static_cast<unsigned long long>(tls.want_read),
        static_cast<unsigned long long>(tls.want_write),
        static_cast<unsigned long long>(tls.ciphertext_input_bytes),
        static_cast<unsigned long long>(tls.plaintext_input_bytes),
        static_cast<unsigned long long>(tls.ciphertext_output_bytes),
        static_cast<unsigned long long>(tls.plaintext_output_bytes),
        static_cast<unsigned long long>(tls.zc_suppressed),
        static_cast<unsigned long long>(tls.ktls_active),
        static_cast<unsigned long long>(tls.ktls_fallback));

    const ShutdownReport::Stuck& stuck = report.stuck_;
    std::printf(
        ",\"stuck\":{\"live_conns\":%llu,\"rob_not_quiesced\":%llu,"
        "\"unsent_bytes_pending\":%llu,\"slots_done\":%llu,"
        "\"slots_issued\":%llu,\"slots_free\":%llu,\"flag_set\":%llu}",
        static_cast<unsigned long long>(stuck.live_connections),
        static_cast<unsigned long long>(stuck.rob_not_quiesced),
        static_cast<unsigned long long>(stuck.unsent_bytes_pending),
        static_cast<unsigned long long>(stuck.slots_done),
        static_cast<unsigned long long>(stuck.slots_issued),
        static_cast<unsigned long long>(stuck.slots_free),
        static_cast<unsigned long long>(stuck.flag_set));

    std::printf(",\"epoll\":{\"enabled\":%s,\"events\":%llu,\"recvs\":%llu}",
                report.epoll_.enabled ? "true" : "false",
                static_cast<unsigned long long>(report.epoll_.events),
                static_cast<unsigned long long>(report.epoll_.recvs));
    const auto& persistence = report.persistence_;
    std::printf(
        ",\"persistence\":{\"enabled\":%s,\"recording\":%s,\"failed\":%s,"
        "\"drain_gave_up\":%s,\"posted\":%llu,\"flushed\":%llu,\"durable\":%llu,"
        "\"refused\":%llu,\"pending_chunks\":%llu,\"records_written\":%llu,"
        "\"producers_with_pending\":%llu,\"producers_stopped\":%llu,"
        "\"producers_expected\":%llu,\"completions_pending\":%llu}",
        persistence.enabled ? "true" : "false", persistence.recording ? "true" : "false",
        persistence.failed ? "true" : "false", persistence.drain_gave_up ? "true" : "false",
        static_cast<unsigned long long>(persistence.posted),
        static_cast<unsigned long long>(persistence.flushed),
        static_cast<unsigned long long>(persistence.durable),
        static_cast<unsigned long long>(persistence.refused),
        static_cast<unsigned long long>(persistence.pending_chunks),
        static_cast<unsigned long long>(persistence.records_written),
        static_cast<unsigned long long>(persistence.producers_with_pending),
        static_cast<unsigned long long>(persistence.producers_stopped),
        static_cast<unsigned long long>(persistence.producers_expected),
        static_cast<unsigned long long>(persistence.completions_pending));
    const ShutdownReport::Accept& accept = report.accept_;
    std::printf(
        ",\"accept\":{\"accepts\":%llu,\"accept_err\":%llu,\"rearm\":%llu,"
        "\"sqe_starved\":%llu,\"notify_drop\":%llu}}\n",
        static_cast<unsigned long long>(accept.accepts),
        static_cast<unsigned long long>(accept.errors),
        static_cast<unsigned long long>(accept.rearms),
        static_cast<unsigned long long>(accept.sqe_starved),
        static_cast<unsigned long long>(accept.notify_drop));
}

// Main-thread guard owning an optional moved report, with no runtime pointers.
// Declare before every other automatic in main and arm only after worker join;
// reverse destruction order places its JSON output after runtime teardown.
// Unarmed destruction emits nothing. Stdio flush errors are ignored; no
// inter-thread publication is needed because arm and destruction share main.
class ShutdownReportFinalLine final {
public:
    ShutdownReportFinalLine() = default;
    ShutdownReportFinalLine(const ShutdownReportFinalLine&) = delete;
    ShutdownReportFinalLine& operator=(const ShutdownReportFinalLine&) = delete;

    ~ShutdownReportFinalLine() {
        if (!report_) return;
        std::fflush(stderr);
        print_shutdown_report_json(*report_);
        std::fflush(stdout);
    }

    void arm(ShutdownReport&& report) { report_.emplace(std::move(report)); }

private:
    std::optional<ShutdownReport> report_;
};

}  // namespace tomo
