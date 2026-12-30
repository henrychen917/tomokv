// A full metadata array at 2^31 entries cannot be doubled. Expose only the capacity and
// growth routine, never touch the fictitious entries or attempt a 100 GiB allocation.
#include "src/core/client_budget.h"
#include "src/net/conn.h"
#include "captured_stderr.h"
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <string>
#include <thread>
#include <barrier>
#include <cstdlib>
#include <sys/wait.h>
#include <vector>

namespace {
using namespace tomo;
using Q = SegmentQueue<1>;
struct Capacity { using Type = uint32_t Q::*; friend Type field(Capacity); };
struct Grow { using Type = bool (Q::*)(); friend Type field(Grow); };
template <class Key, typename Key::Type P> struct Access {
    friend typename Key::Type field(Key) { return P; }
};
template struct Access<Capacity, &Q::cap_>;
template struct Access<Grow, &Q::make_tail_room>;
void check(bool ok, const char* message) {
    if (ok) return;
    std::fprintf(stderr, "FAIL %s\n", message);
    std::exit(1);
}
volatile bool deny;
volatile unsigned attempts;
}

extern "C" void* __real_malloc(size_t);
extern "C" void* __wrap_malloc(size_t bytes) {
    if (deny) { attempts = attempts + 1; return nullptr; }
    return __real_malloc(bytes);
}

namespace tomo {
void multi_session_destroy(MultiSession* s) { check(!s, "no MULTI"); }
}
int main(int argc, char** argv) {
    check(argc == 2, "one case");
    const std::string test = argv[1];
    if (test == "capacity") {
        Q q;
        deny = true;
        check(!(q.*field(Grow{}))() && attempts == 1, "allocation denial armed");
        q.*field(Capacity{}) = uint32_t{1} << 31;
        check(!(q.*field(Grow{}))() && attempts == 1, "refuse doubling before allocator");
        deny = false;
    } else if (test == "overflow") {
        Client c(-1);
        c.append_static_segment("x", 1);
        deny = true;
        c.append_buf_segment("a", SIZE_MAX, "b", 1);
        deny = false;
        check(c.output_failed() && c.buffered_output_bytes() == 1 && !attempts,
              "reject frame length overflow before allocating its first piece");
    } else if (test == "truncate") {
        Client c(-1);
        c.start_obuf_tracking();
        c.append_buf_segment("old", 3);
        int unpins = 0;
        auto release = [&](int, const char*) { ++unpins; };
        c.consume_segments(1, release);
        check(c.append_borrow_segment("value", 5, 1), "borrow appended");
        c.append_static_segment("\r\n", 2);
        c.truncate_segments(1, release);
        check(c.buffered_output_bytes() == 2 && c.obuf_bytes() == 2 && unpins == 1,
              "suppression preserves partially consumed head");
        c.consume_segments(2, release);
        check(!c.buffered_output_bytes() && !c.obuf_bytes() && unpins == 1, "tail disposed");
    } else if (test == "pressure") {
        Client c(-1);
        std::string v(kWbufInline, 'a');
        c.append_fill(v.data(), v.size());
        c.swap_buffers();
        c.set_send_inflight(true);
        for (unsigned i = 0; i < kRobWindow; ++i) {
            c.append_buf_segment(v.data(), v.size());
            check(c.append_borrow_segment(v.data(), v.size(), 0), "loan accepted");
        }
        const auto used = c.buffered_output_bytes();
        c.release_all_segments([](int, const char*) {});
        c.set_send_inflight(false);
        check(c.buffered_output_bytes() == v.size() && used == (2*kRobWindow + 1)*v.size(),
              "teardown preserves live send balance");
    } else if (test == "headroom") {
        // The old copy and partial loan must stay charged until their final byte.
        std::string v(kWbufInline, 'q');
        Q q;
        output_limit::storage.capacity = good_size(v.size());
        check(q.append_buf(v.data(), v.size()), "exact copy credit");
        auto release = [](int, const char*) { std::abort(); };
        q.consume(1, release);
        const size_t retained = q.allocated_bytes();
        check(retained >= v.size() && output_limit::outstanding() == retained, "whole copy retained");
        deny = true;
        check(!q.append_buf("x", 1) && !attempts, "refuse before allocation");
        deny = false;
        q.consume(v.size() - 1, release);
        check(!output_limit::outstanding(), "copy credit returned");
        // A loan allocates nothing: it needs no credit, however little there is. The queue
        // reports the whole value as kept until its last byte is sent.
        output_limit::storage.capacity = 0;
        SegmentQueue<2> loans;
        check(loans.append_borrow(v.data(), v.size(), 1) && loans.append_borrow("x", 1, 1) &&
              !output_limit::outstanding(), "a loan takes no credit");
        loans.consume(1, release);
        check(loans.allocated_bytes() == v.size() + 1, "partial read keeps the full loan");
        int released = 0;
        loans.release_all([&](int, const char*) { ++released; });
        check(released == 2 && !loans.allocated_bytes(), "every loan released once");
    } else if (test == "lent") {
        // The value that a client's unread reply keeps alive counts as that client's memory.
        Client c(-1);
        const std::string v(1 << 20, 'l');
        const auto idle = c.allocated_bytes();
        for (int i = 0; i < 3; ++i) check(c.append_borrow_segment(v.data(), v.size(), 0), "loan");
        check(c.allocated_bytes() >= idle + 3 * v.size() &&
              c.allocated_bytes() < idle + 3 * v.size() + 4096, "three unread loans count");
        int back = 0;
        auto release = [&](int, const char*) { ++back; };
        c.consume_segments(v.size() + 1, release);
        check(back == 1 && c.allocated_bytes() >= idle + 2 * v.size() &&
              c.allocated_bytes() < idle + 2 * v.size() + 4096, "a loan counts whole until it is sent");
        c.release_all_segments(release);
        check(back == 3 && c.allocated_bytes() < idle + 4096, "nothing is left");
    } else if (test == "room") {
        // The rule on machines this one is not. Each value is the one that the files give now.
        namespace fs = std::filesystem;
        const auto root = fs::temp_directory_path() / ("tomokv-room-" + std::to_string(::getpid()));
        constexpr uint64_t K = 1024, M = 1024 * K, G = 1024 * M;
        auto put = [&](const std::string& name, const std::string& text) {
            fs::create_directories((root / name).parent_path());
            // In place, as the kernel's files are: the reader keeps its descriptor.
            std::ofstream(root / name, std::ios::out | std::ios::trunc) << text;
        };
        auto host = [&](uint64_t free, uint64_t available) {
            put("proc/meminfo", "MemTotal:       999999999 kB\nMemFree:        " + std::to_string(free / K) +
                " kB\nMemAvailable:   " + std::to_string(available / K) + " kB\nBuffers:  1 kB\n");
        };
        auto group = [&](const std::string& path, const std::string& limit, uint64_t current,
                         uint64_t inactive, uint64_t active) {
            put(path + "/memory.max", limit + "\n");
            put(path + "/memory.current", std::to_string(current) + "\n");
            put(path + "/memory.stat", "anon 1\nfile 2\nworkingset_inactive_file 77777\ninactive_file " +
                std::to_string(inactive) + "\nactive_file " + std::to_string(active) + "\n");
        };
        struct { uint64_t page_bytes = 4096; struct G { std::string path; }; std::vector<G> groups; } facts;
        memory_room::Room room;
        auto gives = [&](uint64_t expected, const char* what) {
            const auto now = room.now();
            std::printf("  %-62s %8.1f MB\n", what, double(now) / M);
            check(now == expected, what);
        };
        host(300 * M, 6 * G);
        room.open(facts, root);
        gives(6 * G, "8 GB machine, 300 MB free, the rest of 6 GB is file cache");
        host(100 * M, 2 * G);
        gives(2 * G, "the same after its data has grown");
        host(9 * G, 700 * G);
        gives(700 * G, "768 GB machine");
        // A container of 512 MB on it. What the host has free says nothing about the container.
        facts.groups = {{"/cg/pod/app"}, {"/cg/pod"}, {"/cg"}};
        group("cg/pod/app", "max", 200 * M, 50 * M, 30 * M);
        group("cg/pod", std::to_string(512 * M), 200 * M, 50 * M, 30 * M);
        put("cg/cgroup.controllers", "memory\n");  // the mount root has no limit files
        room.open(facts, root);
        gives(392 * M, "container of 512 MB: 200 used, 80 of that is file cache");
        group("cg/pod", std::to_string(512 * M), 450 * M, 10 * M, 0);
        gives(72 * M, "a neighbour in the same group has grown");
        group("cg/pod", std::to_string(512 * M), 530 * M, 0, 0);
        gives(0, "the group is over its limit");
        group("cg/pod", std::to_string(2 * G), 530 * M, 0, 0);
        gives(2 * G - 530 * M, "its limit was raised while the server runs");
        group("cg/pod/app", std::to_string(600 * M), 500 * M, 0, 0);
        gives(100 * M, "the inner group got a tighter limit of its own");
        host(9 * G, 40 * M);
        gives(40 * M, "the host itself runs out");
        // The older interface: other names, and sums over the groups below.
        facts.groups = {{"/v1/app"}, {"/v1/free"}};
        put("v1/app/memory.limit_in_bytes", std::to_string(512 * M) + "\n");
        put("v1/app/memory.usage_in_bytes", std::to_string(300 * M) + "\n");
        put("v1/app/memory.stat", "inactive_file 5\nactive_file 5\ntotal_inactive_file " +
            std::to_string(20 * M) + "\ntotal_active_file " + std::to_string(10 * M) + "\n");
        put("v1/free/memory.limit_in_bytes", "9223372036854771712\n");
        put("v1/free/memory.usage_in_bytes", std::to_string(3 * G) + "\n");
        host(9 * G, 700 * G);
        room.open(facts, root);
        gives(242 * M, "older control groups, 512 MB, 300 used, 30 of that file cache");
        // The limit follows on every beat, and once more before anything is refused.
        host(9 * G, 64 * M);
        facts.groups.clear();
        output_limit::boot(facts, root.c_str());
        void* held = output_limit::allocate(48 * M);
        check(held && output_limit::storage.capacity == 64 * M, "within what boot found");
        host(9 * G, 16 * M);  // the reply holds what is gone
        output_limit::beat(1000, 100, 4);
        check(memory_room::per_connection == 4 * M, "an equal share for each of four connections");
        check(output_limit::storage.capacity == output_limit::storage.used + 16 * M, "what is held and what is left");
        check(!output_limit::allocate(32 * M), "more than the system can give");
        host(9 * G, 200 * M);
        output_limit::beat(1050, 100, 4);
        check(output_limit::storage.capacity < 100 * M, "one reading per beat");
        void* more = output_limit::allocate(32 * M);
        check(more && output_limit::storage.capacity > 200 * M, "asked again before refusing");
        output_limit::free_block(more);
        // Nothing left at all, or a system that says so by mistake: what piles up is refused, the
        // buffers that a command and a connection work in are not, and neither is a loan.
        host(9 * G, 0);
        output_limit::beat(2000, 100, 0);
        check(output_limit::storage.capacity == output_limit::storage.used, "nothing to give");
        output_limit::storage.give(std::exchange(output_limit::credit.spare, 0));
        output_limit::beat(3000, 100, 0);
        {
            Client c(-1);
            Op op;
            op.sink().append(std::string(3000, 's'));
            check(!op.reply.failed(), "a reply of less than a page is built");
            c.append_fill(op.reply.data(), op.reply.size());
            check(!c.output_failed(), "and staged");
            const std::string value(1 << 20, 'v');
            c.seal_fill_segment();
            Client reader(-1);
            check(reader.append_borrow_segment(value.data(), value.size(), 0) && !reader.output_failed(),
                  "a value is lent");
            reader.release_all_segments([](int, const char*) {});
            Op large;
            large.sink().append(std::string(1 << 20, 'l'));
            check(large.reply.failed(), "a megabyte of copies is refused");
            Client hog(-1);
            unsigned taken = 0;
            while (!hog.output_failed() && taken < 1000) {
                hog.append_buf_segment(value.data(), 1000);
                taken += !hog.output_failed();
            }
            check(taken == 1, "small replies that pile up are refused from the second block on");
        }
        output_limit::free_block(held);
        memory_room::system.close();
        memory_room::per_connection = UINT64_MAX;
        fs::remove_all(root);
    } else if (test == "builders") {
        // Each builder can fit alone. The grant covers exactly one of them.
        output_limit::Account account;
        account.hard = 2 * kInlineReply;
        std::string v(kInlineReply, 'b');
        Op a, b;
        a.bind_output(account);
        b.bind_output(account);
        std::barrier start(2);
        auto build = [&](Op* op) {
            start.arrive_and_wait();
            op->sink().append(v);
        };
        std::thread first(build, &a);
        build(&b);
        first.join();
        check(a.reply.failed() != b.reply.failed() && account.charged == v.size() &&
              account.refused, "shared finite grant");
        a.reset();
        b.reset();
        check(!account.charged, "discarded builders return credit");
    } else if (test == "balance") {
        output_limit::Account account;
        account.hard = kInlineReply;
        Op op;
        op.bind_output(account);
        reply_int(op.sink(), INT64_MIN);
        reply_bulk(op.sink(), Slice("x"));
        check(account.charged == op.reply.size() && op.reply.size() == 30,
              "signed integer and bulk exact charge");
        op.clear_reply();
        check(!account.charged, "replacement clears old prefix");
        op.mark_reply_skip();
        op.sink().append(std::string(kInlineReply, 's'));
        check(!op.reply.failed() && !account.refused && !account.charged,
              "suppressed bytes do not spend a wire grant");
    } else if (test == "receipt") {
        // What goes back is what was taken, not what a buffer holds: a writer may reserve for the
        // worst case and write less, abandon a reservation, or find no storage for it.
        output_limit::Account account;
        account.hard = uint64_t{16} << 30;
        auto write = [&](Op& op) {
            auto sink = op.sink();
            std::memcpy(sink.reserve(100), "+OK\r\n", 5);
            sink.advance(5);
            check(sink.reserve(50) && op.reply.size() == 5, "a reservation that is given up");
        };
        Op op;
        op.bind_output(account);
        write(op);
        check(account.charged == 150, "charged for what was reserved");
        op.clear_reply();
        check(!account.charged, "a replaced reply gives all of it back");
        write(op);
        op.reply_staged();
        check(!op.reply.size() && account.settled == 150, "a part of the reply is staged");
        account.settle(5);  // the connection's own figure
        check(account.charged == 5, "charged for what is staged");
        write(op);
        op.finish_output();
        check(!op.output_account() && account.settled == 155 && account.charged == 155, "the rest too");
        account.settle(10);
        check(account.charged == 10, "nothing but the staged bytes is left");
        account.settle(0);
        check(!account.charged, "sent");
        // A slot that is given up before its command ran, with more than 32 bits can count.
        op.reset();
        op.bind_output(account);
        write(op);
        deny = true;
        check(!op.sink().reserve(size_t{5} << 30), "no storage");
        deny = false;
        check(account.charged == 150 + (uint64_t{5} << 30), "taken all the same");
        op.disarm_direct();
        op.reset();
        check(!account.charged && !account.refused, "an abandoned slot gives all of it back");
    } else if (test == "wrong") {
        // The release server repairs a wrong count, names it once, and marks its connection.
        tomokv_accounting::fatal = false;
        const auto line = [](const char* what, unsigned held, unsigned back) {
            return "Accounting error: " + std::string(what) + ": " + std::to_string(held) + " held, " +
                   std::to_string(back) + " given back. This is a bug, please report it.\n";
        };
        output_limit::Account account;
        check(account.take(10), "ten bytes");
        const std::string said = captured_stderr([&] { account.give(25); });
        check(said == line("unsent reply bytes of a client", 10, 25), "the log names the count and both figures");
        check(!account.charged && (account.refused & output_limit::Account::kBroken) && !account.take(1),
              "put to zero, and the connection gets nothing more");
        // The other counts of a connection.
        Client c(-1);
        c.hold_push(7, 0);
        check(captured_stderr([&] { c.release_push(8, 1); }) ==
                  line("push bytes in line of a client", 7, 8) + line("push storage of a client", 0, 1),
              "both push counts");
        check(c.output_account().refused & output_limit::Account::kBroken, "that connection is marked");
        // A sum over all clients that wrapped would be enormous, and evict everybody.
        ClientBudget<2> budget;
        budget.configure(0, 1000);
        ClientBudget<2>::Balance real{}, stray{400, 1, false};
        budget.publish(real, 300, 0, false);
        check(captured_stderr([&] { budget.publish(stray, 0, 1, true); }).starts_with(
                  line("client memory of a worker", 0, 400)), "a balance that was never counted");
        check(!budget.over() && !budget.bytes() && budget.owner_bytes(0) == 300 && !budget.owner_bytes(1),
              "no sum below zero");
        check(captured_stderr([&] { budget.publish(real, 200, 0, false); }).size() && !budget.over() &&
                  budget.bytes() == 200, "right again with the next figure of each client");
        // Many writers: every surplus is one error, and what remains is what was added.
        const auto before = tomokv_accounting::errors.load();
        std::atomic<uint64_t> gauge{0};
        const std::string lines = captured_stderr([&] {
            std::vector<std::thread> threads;
            for (unsigned t = 0; t < 4; ++t)
                threads.emplace_back([&] {
                    for (unsigned i = 0; i < 1000; ++i) (void)tomokv_accounting::take_off(gauge, 1, "gauge");
                });
            for (auto& t : threads) t.join();
        });
        check(tomokv_accounting::errors - before == 4000 && !gauge, "each one counted, none left behind");
        gauge += 5;
        check(tomokv_accounting::take_off(gauge, 2, "gauge") && gauge == 3, "and it counts on");
        output_limit::storage.give(std::exchange(output_limit::credit.spare, 0));
        check(captured_stderr([] { output_limit::storage.give(64); }) ==
                  line("reply storage of all clients", 0, 64), "storage without an owner");
    } else if (test == "stop") {
        // A build for tests stops at the first one: this fixture never cleared `fatal`.
        int status = 0;
        const std::string said = captured_stderr([&] {
            const pid_t child = ::fork();
            if (!child) {
                output_limit::Account().give(1);
                ::_exit(0);
            }
            ::waitpid(child, &status, 0);
        });
        check(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT &&
                  said.starts_with("Accounting error: unsent reply bytes of a client: 0 held, 1 given back"),
              "named, then stopped");
    } else return 2;
    check(!output_limit::outstanding(), "zero outstanding credit");
    std::printf("PASS %s\n", argv[1]);
}
