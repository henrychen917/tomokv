// Close card, strict engine: E.K01 on the one route that reaches it. A lean MGET whose optimistic
// attempts all met a writer falls back to a claimed read from its IO's retry lane. The parser stays
// open behind such a reader. QUIT and CLIENT KILL still wait for it (core/broad_order.h), but a
// protocol error closes the connection at once. The schedule is strict14_lb's. Built with the
// strict engine's own objects.
#define TOMO_CORE_CONCURRENCY_EMBED
#define TOMO_CORE_CONCURRENCY_TEST
#include "tests/core_concurrency_unit.cc"

#if !TOMO_STRICT_BUILD
#error "strict engine only"
#endif

int main(int argc, char** argv) {
    using namespace tomo;
    using T = CoreConcurrencyTest;
    T::require(command_registry_init(true), "command registry");
    T::Strict3 s;
    auto& server = s.f.server;
    auto& reader = s.client();
    auto& writer = s.client();
    const int32_t a = server.thread(1).shards().front()->id();
    const int32_t b = server.thread(2).shards().front()->id();
    std::string keys[8];
    for (unsigned i = 0; i < 8; ++i)
        keys[i] = T::strict14_key(server, i % 2 ? b : a, "close-" + std::to_string(i) + "-");
    s.parse(reader, {{"MGET", keys[0], keys[1], keys[2], keys[3], keys[4], keys[5], keys[6], keys[7]}});
    auto& op = reader.rob().at(0);
    T::Strict14Pool pool{s, {}};
    std::string value;
    for (unsigned wave = 0; wave < order::kLeanAttempts; ++wave) {
        pool.take();
        s.run(pool.pick(reader, 0, a));
        value = std::to_string(wave);
        s.parse(writer, {{"MSET", keys[0], value, keys[1], value, keys[2], value, keys[3], value,
                          keys[4], value, keys[5], value, keys[6], value, keys[7], value}});
        pool.take();
        T::require(pool.run_all(writer) == 2, "MSET touches both hot shards");
        for (unsigned n = 0; n < 8; ++n) s.pump(1);
        T::require(s.retire(writer) == 1, "one writer retires between reader samples");
        T::strict14_io_pass(s);
        s.run(pool.pick(reader, 0, b));
        T::require(server.multi_retry_lane(s.f.io_id).head.load() && op.state.load() != OpState::Done,
                   "the attempt failed and waits in the retry lane");
        if (wave + 1 < order::kLeanAttempts) T::strict14_io_pass(s);
    }
    if (argc > 1) {
        T::require(argc == 2 && !std::strcmp(argv[1], "lost"), "lost-transport schedule");
        // The final validation can itself run on the IO. Its failed check posts
        // the fallback to the next pass of the same retry lane.
        auto& lane = server.multi_retry_lane(s.f.io_id).head;
        if (lane.load()->kind == MultiRetryNode::Kind::StrictLeanRound2) T::strict14_io_pass(s);
        auto* fallback = lane.load();
        T::require(fallback && fallback->kind == MultiRetryNode::Kind::StrictLean &&
                       !reader.serve_pending() && op.state.load() != OpState::Done,
                   "the read awaits claim fallback without a pending IO visit");
        reader.mark_closing(Client::CloseCause::Lost);
        T::strict14_io_pass(s);
        T::require(op.state.load() == OpState::Done && reader.serve_pending(),
                   "lost lean fallback must queue retirement itself");
        std::puts("PASS K01 strict lean MGET lost transport queues retirement");
        std::fflush(stdout);
        ::_exit(0);
    }
    const std::string garbage = "*1\r\n$x\r\n";
    size_t room = 0;
    T::require(reader.read_space_impl<false>(garbage.size(), room, true, 1u << 20, 0) &&
                   room >= garbage.size(), "input room");
    std::memcpy(reader.rbuf() + reader.rlen(), garbage.data(), garbage.size());
    reader.commit_read(garbage.size());
    s.parse_pending(reader);
    T::require(reader.closing() && op.state.load() != OpState::Done,
               "a protocol error overtook the unfinished read");
    for (unsigned turn = 0; turn < 64 && op.state.load() != OpState::Done; ++turn) {
        T::strict14_io_pass(s);
        pool.take();
        pool.run_all(reader);
        s.pump(1);
    }
    T::require(op.state.load() == OpState::Done, "the read is decided");
    std::string want = "*8\r\n";
    for (unsigned i = 0; i < 8; ++i) want += T::strict14_bulk(value);
    const std::string got = T::strict14_reply(s, reader, 0);
    const bool ok = got == want;
    std::printf("%s K01 strict lean MGET, then a protocol error: %s\n", ok ? "PASS" : "FAIL",
                ok ? "eight values" : got.c_str());
    std::fflush(stdout);
    ::_exit(!ok);  // the failing build leaves the schedule half done
}
