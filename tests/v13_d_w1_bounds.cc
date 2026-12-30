// D2 and routing witnesses: no lost invalidation, one byte bound per root, exact key routes.
// Run separately so that each fault starts with a fresh registration, clock and queue.
#include "netcmd_unit.h"
#include "src/core/io_loop.h"
#include "src/cmd/notify_batch.h"

namespace {
size_t fail_bytes;
unsigned failed;
bool fail_once(size_t size) {
    if (!fail_bytes || size != fail_bytes) return false;
    fail_bytes = 0;
    ++failed;
    return true;
}
}
extern "C" void* real_new(size_t) asm("__real__Znwm");
extern "C" void* fault_new(size_t) asm("__wrap__Znwm");
extern "C" void* fault_new(size_t size) {
    if (fail_once(size)) throw std::bad_alloc();
    return real_new(size);
}
extern "C" void* real_nt(size_t, const std::nothrow_t&) asm("__real__ZnwmRKSt9nothrow_t");
extern "C" void* fault_nt(size_t, const std::nothrow_t&) asm("__wrap__ZnwmRKSt9nothrow_t");
extern "C" void* fault_nt(size_t size, const std::nothrow_t& tag) {
    return fail_once(size) ? nullptr : real_nt(size, tag);
}

namespace tomo {
struct NetcmdRegression {
    Server server;
    IoLoop loop[2];
    Client reader{-1};
    Shard& shard;

    NetcmdRegression() : shard(add_shard()) {
        const_cast<std::vector<uint32_t>&>(server.placement().ifid_threads()) = {0, 1};
        for (unsigned i : {0, 1}) {
            server.threads_.emplace_back(std::make_unique<ThreadCtx>());
            server.thread(i).init(i, Role::Ifid, 2, 0);
            loop[i].self_ = &server.thread(i);
            loop[i].srv_ = &server;
        }
        server.router_.build_uniform(1);
    }
    Shard& add_shard() {
        auto& added = *server.shards_.emplace_back(std::make_unique<Shard>());
        added.init_private(&server, int32_t(server.shards_.size() - 1), {}, {});
        return added;
    }
    void track(unsigned io) {
        reader.set_id(1);
        reader.set_ifid_thread(io);
        reader.set_resp3(true);
        auto& local = loop[io].climon_conn_[reader.id()];
        local.client = &reader;
        local.tracking_on = true;
        server.climon_tracking_added();
        server.climon_set_tracking_io(io, true);
        shard.set_notify_mask(NOTIFY_TRACKING);
    }
    void limit(uint64_t bytes) {
        ClientOutputBufferLimits limits{};
        limits.pubsub.hard_bytes = bytes;
        server.store_client_output_buffer_limits(limits);
    }
    // Everything the two IOs and the shard owner would do next.
    void pump() {
        for (unsigned round = 0; round < 4; ++round) {
            notify_ex_pass_entry(server, shard, 0, server.thread(0), loop[0].ring_,
                                 server.thread(0).sig());
            for (auto& io : loop) {
                io.self_->drain_clients([](Client* c) { check(!c, "peer marker"); });
                io.pubsub_drain_events();
                if (io.pubsub_pass_pending_) io.pubsub_pass_flush();
            }
        }
    }
    std::string pushed() { return {reader.fill_buf().data(), reader.fill_buf().size()}; }

    void keyless() {
        track(0);
        // Tracking is armed but nobody tracks this key. No peer can hold the drain.
        bool paid = true;
        for (unsigned turn = 0; turn < 2; ++turn) {
            for (unsigned i = 0; i < 33; ++i)
                check(notify_record_keyless(shard, NOTIFY_EVICTED, NotifyEventId::Evicted,
                                            Slice("cold")), "queued eviction");
            auto& queue = shard.notify_state_slot()->keyless;
            const auto before = queue.size();
            const auto work = notify_ex_pass_entry(server, shard, 0, server.thread(0),
                                                    loop[0].ring_, server.thread(0).sig());
            std::printf("keyless before=%zu retired=%u left=%zu\n", before, work, queue.size());
            paid &= before == 33 && work == before && queue.empty();
        }
        check(paid, "the owner owes the entire ready prefix");
    }

    void loss(std::string_view mode) {
        const unsigned home = mode == "remote";
        track(home);
        auto& io = loop[home];
        std::string key(std::numeric_limits<uint64_t>::digits, 'k');
        io.tracking_register_key(reader.id(), key, {tracking_clock_commit(), 0});
        if (mode == "reap") {
            // A reap without any command. The first keyless record needs the shard's state.
            shard.notify_state_slot().reset();
            fail_bytes = sizeof(NotifyShardState);
            notify_record_keyless(shard, NOTIFY_EVICTED, NotifyEventId::Evicted,
                                  Slice(key.data(), key.size()));
        } else {
            Op carrier, write;
            args(carrier, {"EXEC"});
            args(write, {"SET", key.c_str(), "changed"});
            notify_execute_enter(shard, carrier, write);
            if (mode == "spill") {
                for (size_t i = 0; i < std::extent_v<decltype(NotifyBatch::inline_records)>; ++i)
                    check(notify_record(shard, write, NOTIFY_STRING, NotifyEventId::Set,
                                        Slice("other")), "filled inline record");
                fail_bytes = sizeof(NotifyRecordImpl);
            } else if (mode == "batch") fail_bytes = sizeof(NotifyBatch);
            else if (mode == "key") fail_bytes = key.size() + 1;
            write.spec->handler_notify(shard, write);
            notify_execute_leave(shard);
            check(std::string_view(write.reply.data(), write.reply.size()) == "+OK\r\n" &&
                  execute(shard, {"GET", key.c_str()}) == "$7\r\nchanged\r\n",
                  "write actually committed");
            // The frame below, copied as a string on its way to the client, or the peer's event.
            if (mode == "frame")
                fail_bytes = sizeof(">2\r\n$10\r\ninvalidate\r\n*1\r\n$64\r\n\r\n") + key.size();
            if (mode == "remote") fail_bytes = sizeof(PubSubEvent);
            notify_retire_batch_entry(loop[0], notify_take_batch(carrier), 2);
        }
        check(failed == unsigned(mode != "control"), "one requested fault reached");
        pump();
        const bool enrolled = io.climon_conn_.at(reader.id()).tracking_enrolled.contains(key);
        std::printf("fault=%u stale=%u pushed=%zu inflight=%lu\n", failed, enrolled,
                    reader.fill_buf().size(), server.pubsub_inflight());
        check(!server.pubsub_inflight(), "retire all delivery references");
        check(reader.closing() || (!enrolled && reader.fill_buf().size()),
              "committed SET left a cacheable sentinel");
        const std::string flush = ">2\r\n$10\r\ninvalidate\r\n_\r\n";
        check(mode == "control" ? pushed().find(key) != std::string::npos : pushed() == flush,
              "exactly one invalidation: the key, or the whole cache after a loss");
        // The connection stays usable: the next enrollment is found and invalidated again.
        reader.fill_buf().clear();
        io.tracking_register_key(reader.id(), key, {tracking_clock_commit(), 0});
        loop[0].tracking_broadcast_keys({key}, 2, tracking_clock_commit());
        pump();
        check(pushed().find(key) != std::string::npos, "later write invalidates the new result");
    }

    void routes() {
        track(0);
        auto& io = loop[0];
        constexpr unsigned states = 1000;
        for (unsigned wave = 0; wave < states; ++wave) {
            for (unsigned i = 0; i < states; ++i)
                io.tracking_register_key(reader.id(), std::to_string(wave * states + i),
                                         {tracking_clock_commit(), 0});
            io.tracking_broadcast_flush();
            reader.fill_buf().clear();
            check(io.climon_track_keys_.empty(), "flush withdrew all memberships");
        }
        for (unsigned i = 2; i <= states; ++i) {
            loop[1].climon_conn_[i].tracking_on = true;
            loop[1].tracking_register_key(i, "unrelated", {tracking_clock_commit(), 0});
        }
        server.climon_set_tracking_io(1, true);
        io.tracking_register_key(reader.id(), "match", {tracking_clock_commit(), 0});
        auto queued = [&](const char* key) {
            io.tracking_broadcast_keys({key}, 2, tracking_clock_commit());
            std::deque<PubSubEvent*> events;
            server.thread(1).take_pubsub_events(events);
            for (auto* event : events) io.pubsub_delete_event(event);
            server.thread(1).drain_clients([](Client* c) { check(!c, "peer marker"); });
            return events.size();
        };
        const auto forgotten = queued("0");
        check(!reader.fill_buf().size(), "flush did not leave a local enrollment");
        const auto unrelated = queued("match");
        check(reader.fill_buf().size() && !server.pubsub_inflight(), "live route and release");
        const auto live = queued("unrelated");
        std::printf("churn=%u states=%u stale=%zu unrelated=%zu live=%zu\n", states * states,
                    states, forgotten, unrelated, live);
        check(live == 1, "the owning peer still hears of its key");
        check(!forgotten && !unrelated, "peer received an unowned key");
    }

    // ---- byte bounds of one root -------------------------------------------------------------

    // The base has neither call. There the rest of each check decides.
    template <typename S>
    static void open_root(S& owner) {
        if constexpr (requires { notify_open_root(owner); }) notify_open_root(owner);
    }
    template <typename S>
    static uint64_t dropped_bytes(S& counters, uint64_t absent) {
        if constexpr (requires { counters.notify_events_dropped_bytes(); })
            return counters.notify_events_dropped_bytes();
        else
            return absent;
    }

    static std::string name(unsigned i, size_t width = 6) {
        std::string key = std::to_string(i);
        key.insert(0, width - key.size(), '0');
        return key;
    }
    uint64_t frame(const std::string& key) {
        auto* blob = loop[0].pubsub_blob_new("__keyevent@0__:set", key, false);
        const uint64_t bytes = blob->frame.size();
        loop[0].pubsub_blob_unref(blob);
        return bytes;
    }
    struct Child {
        uint64_t unit;
        std::string key;
        Shard* owner;
    };
    // Record the children in this arrival order under one EXEC, retire it and return what it
    // publishes, in order: what lies in the mailboxes of the homes, and what follows when that has its place.
    std::vector<std::string> publish(const std::vector<Child>& children, bool reopen = false) {
        auto& io = loop[0];
        Op carrier, command;
        args(carrier, {"EXEC"});
        args(command, {"SET", "x", "v"});
        for (const auto& child : children) {
            notify_execute_enter(*child.owner, carrier, command, child.unit);
            if (reopen) {
                open_root(*child.owner);
                limit(1);
                reopen = false;
            }
            notify_record(*child.owner, command, NOTIFY_STRING, NotifyEventId::Set,
                          Slice(child.key.data(), child.key.size()));
            notify_execute_leave(*child.owner);
        }
        notify_retire_batch_entry(io, notify_take_batch(carrier), 0);
        std::vector<std::string> out;
        std::deque<PubSubEvent*> mail;
        for (unsigned to = 0; to < 2; ++to) (void)server.thread(to).take_pubsub_events(mail);
        mail.insert(mail.end(), io.pubsub_local_events_.begin(), io.pubsub_local_events_.end());
        io.pubsub_local_events_.clear();
        std::shared_ptr<PubSubNotificationChain> chain;
        for (PubSubEvent* event : mail) {
            check(event->kind == PubSubEventKind::NotificationRequest && (!chain || chain == event->notification) &&
                      event->op_id == out.size(), "the links of one chain, in order");
            chain = event->notification;
            out.push_back(event->message);
            for (uint32_t i = 1; i < event->publications; ++i)
                out.push_back(chain->items.at(event->op_id + i).message);
            io.pubsub_delete_event(event);
        }
        // With a small limit the chain can wait for room, before its first link or behind some.
        auto& waiting = io.pubsub_chains_held_;
        check(!waiting.first || (waiting.first.get() == waiting.last && !chain), "one chain waits for room");
        if (waiting.first) chain = waiting.pop();
        if (chain)
            for (size_t i = chain->index; i < chain->items.size(); ++i) out.push_back(chain->items[i].message);
        server.notify_going(0).store(0);  // nobody answers here
        return out;
    }
    void expect(const std::vector<std::string>& got, unsigned kept, uint64_t dropped,
                uint64_t bytes, const char* what) {
        std::printf("%s: kept=%zu expected=%u dropped=%lu expected=%lu\n", what, got.size(), kept,
                    server.notify_events_dropped(), dropped);
        check(got.size() == kept, what);
        for (unsigned i = 0; i < kept; ++i) check(got[i] == name(i), "prefix in program order");
        check(server.notify_events_dropped() == dropped, "exact dropped event count");
        check(dropped_bytes(server, bytes) == bytes, "exact dropped byte count");
    }
    void bytes(std::string_view mode) {
        constexpr unsigned n = 1500;  // more than any count the old caps allowed in one batch
        const uint64_t one = frame(name(0));
        auto& second = add_shard();
        for (auto* owner : {&shard, &second}) owner->set_notify_mask(NOTIFY_KEYEVENT | NOTIFY_STRING);
        server.pubsub_active_channel_added(false);
        notify_subscription("__key*", true, true);
        // Arrival is the reverse of program order, so only positions decide what is kept.
        std::vector<Child> children;
        for (unsigned i = n; i--;) children.push_back({i, name(i), &shard});

        if (mode == "fit") {
            limit(n * one);
            expect(publish(children), n, 0, 0, "exact fit");
        } else if (mode == "over") {
            limit(n * one - 1);
            expect(publish(children), n - 1, 1, one, "one byte over");
        } else if (mode == "oversized") {
            limit(one - 1);
            expect(publish(children), 0, n, n * one, "single event over");
        } else if (mode == "unlimited") {
            limit(0);
            expect(publish(children), n, 0, 0, "zero limit");
        } else if (mode == "crossing") {
            // The long event does not fit. The short ones behind it would, and are still dropped.
            constexpr unsigned at = 10;
            children[n - 1 - at].key.append(4 * one, '#');
            const uint64_t big = frame(children[n - 1 - at].key);
            limit(at * one + big - 1);
            expect(publish(children), at, n - at, big + (n - at - 1) * one, "suffix after a crossing");
        } else if (mode == "fragments") {
            // Two owners of one root share the bound. A second root has its own.
            for (auto& child : children) child.owner = child.unit % 2 ? &second : &shard;
            limit(n * one - 1);
            expect(publish(children), n - 1, 1, one, "two owners");
            expect(publish(children), n - 1, 2, 2 * one, "second root");
        } else if (mode == "roots") {
            limit(n * one);
            for (unsigned root = 0; root < 2; ++root)
                expect(publish(children), n, 0, 0, "independent root of the same size");
        } else if (mode == "config") {
            limit(n * one);
            expect(publish(children, true), n, 0, 0, "limit changed inside the root");
            expect(publish(children), 0, n, n * one, "the next root sees the change");
        } else check(false, "bytes mode");
    }

    // The invalidations of a root have the same bound. Beyond it one flush replaces them all.
    void tracking_bytes() {
        track(0);
        auto& io = loop[0];
        constexpr unsigned n = 40;
        for (unsigned i = 0; i < n; ++i)
            io.tracking_register_key(reader.id(), name(i), {tracking_clock_commit(), 0});
        const uint64_t one = sizeof(">2\r\n$10\r\ninvalidate\r\n*1\r\n$6\r\n000000\r\n") - 1;
        for (const unsigned fits : {n, n - 1}) {
            limit(fits * one);
            Op carrier, command;
            args(carrier, {"EXEC"});
            args(command, {"SET", "x", "v"});
            for (unsigned i = 0; i < n; ++i) {
                notify_execute_enter(shard, carrier, command, i);
                const std::string key = name(i);
                notify_record(shard, command, NOTIFY_STRING, NotifyEventId::Set,
                              Slice(key.data(), key.size()));
                notify_execute_leave(shard);
            }
            // A key of the lost tail, read again after the root's own write of it.
            NotifyBatch* batch = notify_take_batch(carrier);
            const auto stamp = notify_tracking_read_stamp(batch, Slice(name(n - 1).c_str()), n);
            notify_retire_batch_entry(io, batch, 2);
            pump();
            const bool flushed = pushed() == ">2\r\n$10\r\ninvalidate\r\n_\r\n";
            std::printf("fits=%u flushed=%u bytes=%zu left=%zu stamp=%lu\n", fits, flushed,
                        reader.fill_buf().size(), io.climon_track_keys_.size(), stamp);
            check(io.climon_track_keys_.empty(), "every key of the root is invalidated");
            if (fits == n) check(reader.fill_buf().size() == n * one && stamp, "each key once");
            else check(flushed && !stamp, "one whole-cache invalidation, no certificate");
            check(!server.pubsub_inflight(), "delivery released");
            reader.fill_buf().clear();
            for (unsigned i = 0; i < n; ++i)
                io.tracking_register_key(reader.id(), name(i), {tracking_clock_commit(), 0});
        }
    }

    // Each channel has an unrelated subscriber too. Removing the broad one must forget a
    // learned match even though that table still has entries.
    void coverage() {
        auto heard = [&](uint32_t route, const char* key, uint8_t db = 0,
                         NotifyEventId kind = NotifyEventId::Set) {
            shard.set_notify_mask(route | NOTIFY_STRING);
            Op write;
            args(write, {"SET", key, "v"});
            write.db = db;
            notify_execute_enter(shard, write, write);
            const bool result = notify_record(shard, write, NOTIFY_STRING, kind, write.arg(1));
            notify_execute_leave(shard);
            notify_abort_op(write);
            return result;
        };
        notify_subscription("__keyspace@0__:x*", true, true);
        notify_subscription("__keyevent@0__:append", false, true);
        check(heard(NOTIFY_KEYSPACE, "x") && !heard(NOTIFY_KEYSPACE, "y"), "key prefix is not a whole database");
        notify_subscription("__keyspace@0__:*", true, true);
        notify_subscription("__keyevent@0__:set", false, true);
        for (const auto route : {NOTIFY_KEYSPACE, NOTIFY_KEYEVENT}) {
            check(heard(route, "y") && heard(route, "z"), "both keys heard");
            check(!heard(route, "z", 1), "another database");
        }
        check(!heard(NOTIFY_KEYEVENT, "z", 0, NotifyEventId::Setrange), "another kind of event");
        notify_subscription("__keyspace@0__:*", true, false);
        notify_subscription("__keyevent@0__:set", false, false);
        check(!heard(NOTIFY_KEYSPACE, "y") && !heard(NOTIFY_KEYEVENT, "y"), "removed subscriptions");
        check(heard(NOTIFY_KEYSPACE, "x"), "narrow subscription remains");
        notify_subscription("__keyspace@0__:x*", true, false);
        notify_subscription("__keyevent@0__:append", false, false);
    }

    // Delay both listeners as during a move. The last delivery, whichever one it is,
    // owes the one answer. At shutdown the last unplaced blob owns deletion instead.
    void grouped() {
        server.script_time_state_ = std::make_unique<ScriptTimeState>();
        server.set_script_time_limit(0);
        limit(0);
        const std::string space = "__keyspace@0__:x", event = "__keyevent@0__:set";
        const uint32_t home = loop[0].pubsub_home_for(space), writer = 1 - home;
        auto& peer = loop[home];
        auto& io = loop[writer];
        shard.set_notify_mask(NOTIFY_KEYSPACE | NOTIFY_KEYEVENT | NOTIFY_STRING);
        check(peer.pubsub_home_add_channel(space, {writer, 1}, false), "keyspace listener");
        check(peer.pubsub_home_add_channel(event, {writer, 2}, false), "keyevent listener");
        for (unsigned first : {1, 2, 0}) {
            peer.pubsub_held_[1];
            peer.pubsub_held_[2];
            Op write;
            args(write, {"SET", "x", "v"});
            notify_execute_enter(shard, write, write);
            check(notify_record(shard, write, NOTIFY_STRING, NotifyEventId::Set, write.arg(1)), "both heard");
            notify_execute_leave(shard);
            notify_retire_batch_entry(io, notify_take_batch(write), 0);
            pump();
            auto& a = peer.pubsub_held_.at(1);
            auto& b = peer.pubsub_held_.at(2);
            check(a.size() == 1 && b.size() == 1 && a[0].blob != b[0].blob, "one delivery per subscriber");
            auto* link = a[0].blob->link;
            check(link && link == b[0].blob->link && link->publications == 2, "one request for both");
            auto unit = link->notification->turn.place();
            check(unit->at() == home, "gone through the home");
            if (!first) {
                peer.pubsub_shutdown_events();
                check(!server.pubsub_blobs() && !server.pubsub_inflight(), "one deletion at shutdown");
                break;
            }
            peer.pubsub_home_release(first, false);
            pump();
            check(unit->at() == home && server.notify_backlog(writer).load(), "first delivery cannot end a pair");
            peer.pubsub_home_release(3 - first, false);
            pump();
            check(unit->at() == NotifyPlace::kEnded && !server.notify_backlog(writer).load(), "last delivery ends it");
            check(!server.pubsub_blobs() && !server.pubsub_inflight(), "one answer for both");
        }
        peer.pubsub_clear_home_indexes();
    }

    // One writer, unrelated keys, no conflict. Keep every home stopped until the writer parks.
    // The second publication of each change fills the window just as the first one does.
    void window() {
        server.script_time_state_ = std::make_unique<ScriptTimeState>();
        server.set_script_time_limit(0);  // only a delivery can open this window
        auto& io = loop[0];
        reader.set_id(7);
        reader.set_ifid_thread(0);
        shard.set_notify_mask(NOTIFY_KEYEVENT | NOTIFY_KEYSPACE | NOTIFY_STRING);
        server.pubsub_active_channel_added(false);
        notify_subscription("__key*", true, true);
        limit(0);  // no help from the byte limit
        Op read, next;
        args(read, {"GET", "x"});
        args(next, {"SET", "x", "v"});
        for (unsigned i = 0; i < kRobWindow / 2; ++i) {
            const std::string key = name(i);
            Op write;
            args(write, {"SET", key.c_str(), "v"});
            check(!io.climon_armed_gate(&reader, write), "room before the last pair");
            notify_execute_enter(shard, write, write);
            check(notify_record(shard, write, NOTIFY_STRING, NotifyEventId::Set, write.arg(1)), "recorded");
            notify_execute_leave(shard);
            notify_retire_batch_entry(io, notify_take_batch(write), reader.id(), &reader);
        }
        check(!io.notify_backlog_full() && io.climon_armed_gate(&reader, next), "own events alone stop a write");
        check(reader.events_ahead()->held && !reader.serve_pending(), "parked for a completion");
        check(io.climon_armed_gate(&reader, next) && !io.climon_armed_gate(&reader, read), "writes alone wait");
        for (unsigned i = 0; i < kRobWindow && !reader.serve_pending(); ++i) pump();
        check(reader.serve_pending() && reader.in_active() && !reader.events_ahead()->held, "awake without more input");
        check(!io.climon_armed_gate(&reader, next), "the writer has room again");
        for (unsigned i = 0; i < kRobWindow && server.pubsub_inflight(); ++i) pump();
        check(!server.pubsub_inflight() && !server.notify_backlog(0).load(), "all events placed and released");
        check(!server.notify_events_dropped(), "no events dropped");
    }

    // Independent roots are never dropped for each other. The writer waits instead.
    void backlog() {
        // Choose the writer opposite the home. Every event name in this database lives there.
        const char* channel = "__keyevent@0__:set";
        const uint32_t home = loop[0].pubsub_home_for(Slice(channel));
        const uint32_t owner = 1 - home;
        auto& io = loop[owner];
        Client writer(-1);
        writer.set_id(7);
        writer.set_ifid_thread(owner);
        check(io.pubsub_home_for(Slice("__keyspace@0__:x")) == home, "paired channels share a home");
        check(notify_home_key(Slice("__keyevent@15__:set")).sv() == "15" &&
              notify_home_key(Slice("__keyspace@15__:a__:b")).sv() == "15", "the database is the common part");
        check(notify_home_key(Slice("__keyspace@x__:k")).sv() == "__keyspace@x__:k", "ordinary channel");
        const uint64_t one = [&] {
            auto* blob = io.pubsub_blob_new(channel, name(0), false);
            const uint64_t size = blob->frame.size();
            io.pubsub_blob_unref(blob);
            // A chain with one event counts with all that it takes.
            return size + sizeof(PubSubNotificationChain) + sizeof(NotifyPlace) + sizeof(PubSubNotificationItem) +
                   sizeof(PubSubEvent);
        }();
        shard.set_notify_mask(NOTIFY_KEYEVENT | NOTIFY_STRING);
        server.pubsub_active_channel_added(false);
        notify_subscription("__key*", true, true);
        constexpr unsigned n = 70000, room = kRobWindow / 2;  // n is beyond the old in-flight cap
        limit(room * one);
        uint64_t most = 0;
        unsigned held = 0;
        auto drain = [&] {
            for (auto* side : {&loop[home], &io}) {
                side->self_->drain_clients([](Client* c) { check(!c, "peer marker"); });
                side->pubsub_drain_events();
                side->pubsub_pass_flush();
            }
        };
        for (unsigned i = 0; i < n; ++i) {
            const std::string key = name(i);
            Op write;
            args(write, {"SET", key.c_str(), "v"});
            for (unsigned spin = 0; io.climon_armed_gate(&writer, write); ++spin) {
                check(spin < room * 4, "a held writer is let go");
                ++held;
                drain();
            }
            notify_execute_enter(shard, write, write);
            notify_record(shard, write, NOTIFY_STRING, NotifyEventId::Set, write.arg(1));
            notify_execute_leave(shard);
            // No completion of the peer arrives while this root retires.
            notify_retire_batch_entry(io, notify_take_batch(write), writer.id(), &writer);
            most = std::max<uint64_t>(most, server.notify_backlog(owner).load() / one);
        }
        const auto dropped = server.notify_events_dropped();
        while (server.notify_backlog(owner).load()) drain();
        std::printf("roots=%u queued at most=%lu allowed=%u held=%u dropped=%lu\n", n, most,
                    room, held, dropped);
        check(!dropped, "a root was dropped for the load of others");
        check(most <= room, "queued chains exceed one limit");
        check(held, "the writer was never held");
        check(!server.pubsub_inflight(), "all chains released");
        Op read;
        args(read, {"GET", "x"});
        check(!io.climon_armed_gate(&writer, read), "reads are not held");
    }
};
}

int main(int argc, char** argv) {
    check(argc >= 2 && tomo::command_registry_init(false), "select a witness");
    auto test = std::make_unique<tomo::NetcmdRegression>();
    const std::string_view mode(argv[1]);
    if (mode == "routes") test->routes();
    else if (mode == "bytes" && argc == 3) test->bytes(argv[2]);
    else if (mode == "tracking") test->tracking_bytes();
    else if (mode == "keyless") test->keyless();
    else if (mode == "backlog") test->backlog();
    else if (mode == "coverage") test->coverage();
    else if (mode == "grouped") test->grouped();
    else if (mode == "window") test->window();
    else test->loss(mode);
    std::printf("PASS %s %s\n", argv[1], argc > 2 ? argv[2] : "");
}
