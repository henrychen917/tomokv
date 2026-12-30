// Reuse S3's actual predictor, R7 owner, held queue and read-cut checks.
#include "held_fixture.inc"
#include <thread>

namespace tomo {
struct TxnChainTest {
    static void run() {
        auto f = std::make_unique<CoreConcurrencyTest>(false, true);
        auto& c = f->client;
        auto& rob = f->r;
        FusedDrainTest::first(*f);
        const auto& held = rob.at(0);
        const auto cut = held.read_cut(0);
        const auto original = held.arg(1);
        const auto head = frame({"MGET", f->keys[0], f->keys[1]});
        const auto tail = frame({"ECHO", "tail"});
        f->parse(head + tail);
        require(c.has_frame() && c.frame_size() == head.size() && rob.in_flight() == 1,
                "held read must stall the framed MGET");
        const auto* base = c.frame_data();
        const auto bytes = c.rcap();

        // A consumer on another CPU can keep using the original argument.
        // No reader-side coordination with the switch is required.
        std::atomic<bool> stop{}, started{};
        std::thread consumer([&] {
            do {
                require(original == Slice(f->keys[0]), "held argument stable");
                started.store(true, std::memory_order_release);
            } while (!stop.load(std::memory_order_acquire));
        });
        while (!started.load(std::memory_order_acquire)) std::this_thread::yield();
        size_t n;
        require(c.read_space(bytes * 2, n, true) && n >= bytes * 2, "switch while held");
        require(c.rpos() == 0 && c.rlen() == tail.size() &&
                std::string_view(c.rbuf(), c.rlen()) == tail, "only ECHO rebased");
        require(c.frame_data() == base && c.receive_pinned() == bytes, "one distinct old block");
        stop.store(true, std::memory_order_release);
        consumer.join();

        f->ex.held_admit_all(r7::BarrierAdmissions, &c);
        require(held.read_cut(0) == cut && rob.drain([](Op&) {}) == 1, "original cut through drain");
        NetcmdRegression::release(*f);
        c.release_receive_blocks();
        require(c.receive_pinned() == bytes && std::string_view(base, head.size()) == head,
                "unpublished MGET still pins the retired read's block");
        f->parse();
        require(rob.at(1).arg(1).p == base + head.find(f->keys[0]), "MGET original argument");
        require(f->finish() == "*2\r\n$-1\r\n$-1\r\n$4\r\ntail\r\n", "MGET and ECHO once");
        NetcmdRegression::release(*f);
        c.release_receive_blocks();
        require(!c.receive_pinned() && c.receive_allocated() == c.rcap(), "final release");
    }
};
}

int main() {
    tomo::require(tomo::command_registry_init(false), "registry");
    tomo::TxnChainTest::run();
    std::puts("PASS S3 held read, framed wait, switch, independent retire and final byte");
    return tomo::failures != 0;
}
