// CLIENT connection control, MONITOR delivery and the shared ClimonConn arming state.
// IoLoop methods operate on their connection IO's maps; remote requests carry IDs
// through pub/sub transport and are resolved by the receiving IO. PAUSE/UNPAUSE
// also run during MULTI owner execution and use Server's atomic pause state.
// CLIENT TRACKING implementation is in tracking.cc. The armed dispatch gate shares
// the notification branch; cold command/retirement paths have separate entry points.

#include "../core/io_loop.h"
#include "cmdmeta.h"
#include "debug.h"
#include "client_pause.h"
#include "scripting.h"

#include <cinttypes>

namespace tomo {

// Only the IO that owns these maps walks them. Directory buckets, routing
// indexes, shared fanout payloads and provided buffers belong to the server.
// Charge private nodes and capacities, including empty retained tables.
void IoLoop::client_budget_refresh(Client& c) {
    using namespace client_storage;
    const auto strings = [](const std::vector<std::string>& v) {
        size_t n = heap(v);
        for (const auto& s : v) n += heap(s);
        return n;
    };
    uint64_t n = wb_.deferred_storage(c);
    if (const TlsConn* tls = tls_slot_conn(&c)) {
        n += heap(tls);
        if (tls->memory_bio()) n += 2 * allocation(TlsConn::kBioBytes);
    }
    if (auto i = pubsub_local_.find(c.id()); i != pubsub_local_.end()) {
        const auto& p = i->second;
        n += node(pubsub_local_) + table(p.channels) + table(p.patterns) + table(p.shard_channels) +
             p.name_storage;
    }
    if (auto i = pubsub_pending_.find(c.id()); i != pubsub_pending_.end()) {
        const auto& p = i->second;
        n += node(pubsub_pending_) + strings(p.items) + strings(p.channels) + heap(p.changes) +
             heap(p.counts);  // deferred frame is in held_storage_
    }
    if (auto i = climon_pending_.find(c.id()); i != climon_pending_.end())
        n += node(climon_pending_) + heap(i->second.body);
    if (auto* s = climon_conn_find(c.id())) {
        n += node(climon_conn_) + strings(s->prefixes) + heap(s->monitor_pending) +
             table(s->tracking_enrolled) + s->enrolled_storage + table(s->tracking_pending) +
             table(s->tracking_reads) +
             s->prefixes.size() *
                 allocation(
                     sizeof(std::_Rb_tree_node<decltype(TrackingPrefix::members)::value_type>));
        for (const auto& m : s->monitor_pending) n += heap(m.line);
        for (const auto& [key, p] : s->tracking_pending) n += heap(p.key->first);
        for (const auto& [op, r] : s->tracking_reads) {
            // Owners fill single cells meanwhile. No storage changes throughout the handoff.
            n += heap(r.get()) + heap(r->script_reads);
            for (const auto& [name, at] : r->script_keys)
                n += allocation(sizeof(
                         std::_Rb_tree_node<decltype(TrackingRead::script_keys)::value_type>)) +
                     heap(name);
        }
    }
    command_client_storage(c, n,
                           !c.dead() && !c.closing() && !find_client_migration(&c) &&
                               !receive_eof_pending(&c) && !receive_tls_draining(&c));
}

// Both reasons to disconnect the largest client end here: maxmemory-clients, and a system that has
// no memory for more unsent replies.
uint32_t IoLoop::client_budget_evict(bool beat) {
    if (script_busy_active_) return 0;
    // A claim immediately deducts the balance from projected usage and
    // excludes it from selection, even while Close still owns the bytes.
    // Stop on a changed winner or a peer's turn, without polling either. In a round of the shortage
    // the turn goes to that peer, and a candidate that has shrunk meanwhile makes room for the next.
    auto& shortage = output_limit::shortage;
    // For maxmemory-clients the peer hears of it on our beat. It can be asleep, and its cron at rest:
    // whatever wakes it starts that again.
    const auto ring = [&](uint32_t peer) {
        if (peer != output_limit::Shortage::kNobody &&
            (beat || shortage.chosen.load(std::memory_order_relaxed) == peer))
            srv_->handoff_wake(peer);
    };
    uint32_t claimed = 0;
    for (size_t turns = self_->clients().size() + 1; turns && srv_->client_budget.wanting();
         --turns) {
        const auto largest = command_client_victim(*srv_, self_->id());
        if (!largest.client) {
            ring(largest.peer);
            break;
        }
        client_budget_refresh(*largest.client);
        const auto taken = command_client_victim(*srv_, self_->id(), largest.client);
        if (!taken.client) {
            if (taken.peer != output_limit::Shortage::kNobody ||
                !shortage.round.load(std::memory_order_acquire)) {
                ring(taken.peer);
                break;
            }
            continue;
        }
        ++claimed;
        if (taken.promised) shortage_victims_.push_back({taken.client, taken.promised});
        if (taken.for_room) {
            output_limit::storage.closes.fetch_add(1, std::memory_order_relaxed);
            std::fprintf(
                stderr,
                "Client id=%llu closed: the system has no memory for more unsent replies, and "
                "this client held the most, %llu bytes.\n",
                static_cast<unsigned long long>(taken.client->id()),
                static_cast<unsigned long long>(taken.promised));
        }
        force_close_client(taken.client);
    }
    return claimed;
}

// One worker's part in a round of the shortage (net/reply_shortage.h).
uint32_t IoLoop::client_shortage_pass() {
    if (script_busy_active_) return 0;
    const uint64_t round = output_limit::shortage.round.load(std::memory_order_acquire);
    if (round && round != shortage_reported_) {
        shortage_reported_ = round;
        for (Client* c : self_->clients()) client_budget_refresh(*c);
        const auto report = command_client_report(*srv_, self_->id(), round);
        if (report.first) srv_->handoff_wake_all();
        if (!report.complete) return 1;
        // What the allocator keeps and nobody uses goes back first. No client should pay for it.
        idle_buffers_.purge();
        command_client_settle(*srv_, round, memory_room::system.now());
    }
    client_budget_evict();
    return 1;
}

// A client that was chosen is freed. The limit stays where it is, so what its replies held is room
// for others at once: the system counts freed pages with a delay, and a reading at this moment would
// make the next largest pay for the same shortage. The pages go back now, for the next beat to see.
void IoLoop::client_shortage_returned(uint64_t promised) {
    idle_buffers_.purge();
    command_client_returned(promised);
}
uint64_t IoLoop::client_shortage_victim(const Client* c) {
    const auto at = std::find_if(shortage_victims_.begin(), shortage_victims_.end(),
                                 [&](const auto& v) { return v.first == c; });
    if (at == shortage_victims_.end()) return 0;
    const uint64_t promised = at->second;
    shortage_victims_.erase(at);
    return promised;
}

// Refresh one balance per unit of completed work, at most once around
// the live population. Idle clients still get their scheduled cron visit.
uint32_t IoLoop::client_budget_pass(uint32_t work) {
    const auto& clients = self_->clients();
    const size_t visits = std::min<size_t>(clients.size(), work);
    for (size_t i = 0; i < visits; ++i) {
        if (client_budget_cursor_ >= clients.size()) client_budget_cursor_ = 0;
        client_budget_refresh(*clients[client_budget_cursor_++]);
    }
    return client_budget_evict();
}

[[gnu::noipa, gnu::cold]] bool clientcompat_post() { return true; }

namespace {

// Redis quotes MONITOR arguments with the same escaping sdscatrepr uses for DEBUG output.
void climon_quote_arg(Slice value, std::string& out) {
    out.push_back('"');
    for (uint32_t i = 0; i < value.n; i++) {
        const unsigned char ch = static_cast<unsigned char>(value.p[i]);
        switch (ch) {
            case '\\':
                out += "\\\\";
                break;
            case '"':
                out += "\\\"";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            case '\a':
                out += "\\a";
                break;
            case '\b':
                out += "\\b";
                break;
            default:
                if (ch >= ' ' && ch <= '~') {
                    out.push_back(static_cast<char>(ch));
                } else {
                    char hex[8];
                    std::snprintf(hex, sizeof(hex), "\\x%02x", ch);
                    out += hex;
                }
        }
    }
    out.push_back('"');
}

bool climon_eq_on_off(Slice value, bool& enabled) {
    if (value.eq_icase("on")) {
        enabled = true;
        return true;
    }
    if (value.eq_icase("off")) {
        enabled = false;
        return true;
    }
    return false;
}

constexpr const char* kClimonHelp[] = {
    "CLIENT <subcommand> [<arg> [value] [opt] ...]. Subcommands are:",
    "CACHING (YES|NO)",
    "    Enable/disable tracking of the keys for next command in OPTIN/OPTOUT modes.",
    "GETREDIR",
    "    Return the client ID we are redirecting to when tracking is enabled.",
    "GETNAME",
    "    Return the name of the current connection.",
    "ID",
    "    Return the ID of the current connection.",
    "INFO",
    "    Return information about the current client connection.",
    "KILL <ip:port>",
    "    Kill connection made from <ip:port>.",
    "KILL <option> <value> [<option> <value> [...]]",
    "    Kill connections. Options are:",
    "    * ADDR (<ip:port>|<unixsocket>:0)",
    "      Kill connections made from the specified address",
    "    * LADDR (<ip:port>|<unixsocket>:0)",
    "      Kill connections made to specified local address",
    "    * TYPE (NORMAL|MASTER|REPLICA|PUBSUB)",
    "      Kill connections by type.",
    "    * USER <username>",
    "      Kill connections authenticated by <username>.",
    "    * SKIPME (YES|NO)",
    "      Skip killing current connection (default: yes).",
    "    * ID <client-id>",
    "      Kill connections by client id.",
    "    * MAXAGE <maxage>",
    "      Kill connections older than the specified age.",
    "LIST [options ...]",
    "    Return information about client connections. Options:",
    "    * TYPE (NORMAL|MASTER|REPLICA|PUBSUB)",
    "      Return clients of specified type.",
    "UNPAUSE",
    "    Stop the current client pause, resuming traffic.",
    "PAUSE <timeout> [WRITE|ALL]",
    "    Suspend all, or just write, clients for <timeout> milliseconds.",
    "REPLY (ON|OFF|SKIP)",
    "    Control the replies sent to the current connection.",
    "SETNAME <name>",
    "    Assign the name <name> to the current connection.",
    "SETINFO <option> <value>",
    "    Set client meta attr. Options are:",
    "    * LIB-NAME: the client lib name.",
    "    * LIB-VER: the client lib version.",
    "UNBLOCK <clientid> [TIMEOUT|ERROR]",
    "    Unblock the specified blocked client.",
    "TRACKING (ON|OFF) [REDIRECT <id>] [BCAST] [PREFIX <prefix> [...]]",
    "         [OPTIN] [OPTOUT] [NOLOOP]",
    "    Control server assisted client side caching.",
    "TRACKINGINFO",
    "    Report tracking status for the current connection.",
    "NO-EVICT (ON|OFF)",
    "    Protect current client connection from eviction.",
    "NO-TOUCH (ON|OFF)",
    "    Will not touch LRU/LFU stats when this mode is on.",
    "HELP",
    "    Print this help.",
};

}  // namespace

// Redis reports a per-subcommand arity error, not a generic syntax error. Shared with
// tracking.cc, which owns the TRACKING/CACHING/GETREDIR/TRACKINGINFO half of the surface.
void climon_wrong_args(Op& op, const char* subcommand) {
    std::string error = "ERR wrong number of arguments for 'client|";
    error += subcommand;
    error += "' command";
    reply_err(op.sink(), error.c_str());
}

static bool client_parse_i64(Slice value, int64_t& out) {
    if (!value.n) return false;
    uint32_t pos = 0;
    bool negative = false;
    if (value.p[pos] == '-') {
        negative = true;
        if (++pos == value.n) return false;
    }
    // Canonical decimal, as redis's string2ll: no leading '+', no leading zeroes, no negative
    // zero. This rejects "CLIENT UNBLOCK 05" and "CLIENT KILL ID 05".
    if (value.p[pos] == '0') {
        if (negative || pos + 1 != value.n) return false;
        out = 0;
        return true;
    }
    if (value.p[pos] < '1' || value.p[pos] > '9') return false;
    uint64_t magnitude = 0;
    const uint64_t limit = negative ? uint64_t{INT64_MAX} + 1 : uint64_t{INT64_MAX};
    for (; pos < value.n; pos++) {
        const char ch = value.p[pos];
        if (ch < '0' || ch > '9') return false;
        const uint32_t digit = static_cast<uint32_t>(ch - '0');
        if (magnitude > (limit - digit) / 10) return false;
        magnitude = magnitude * 10 + digit;
    }
    if (negative) {
        out = magnitude == uint64_t{INT64_MAX} + 1 ? INT64_MIN : -static_cast<int64_t>(magnitude);
    } else {
        out = static_cast<int64_t>(magnitude);
    }
    return true;
}
bool IoLoop::climon_parse_i64(Slice value, int64_t& out) { return client_parse_i64(value, out); }

std::string IoLoop::climon_string(Slice value) { return std::string(value.p, value.n); }

bool IoLoop::climon_parse_client_type(Slice value, ClientTypeFilter& type) {
    if (value.eq_icase("normal"))
        type = ClientTypeFilter::Normal;
    else if (value.eq_icase("master"))
        type = ClientTypeFilter::Master;
    else if (value.eq_icase("replica") || value.eq_icase("slave"))
        type = ClientTypeFilter::Replica;
    else if (value.eq_icase("pubsub"))
        type = ClientTypeFilter::Pubsub;
    else
        return false;
    return true;
}

void IoLoop::climon_copy_client_filter(PubSubEvent& target, const PubSubEvent& source) {
    target.client_filter_mask = source.client_filter_mask;
    target.client_type = source.client_type;
    target.client_id = source.client_id;
    target.client_max_age = source.client_max_age;
    target.caller_id = source.caller_id;
    target.client_skipme = source.client_skipme;
    target.client_old_form = source.client_old_form;
    target.client_addr = source.client_addr;
    target.client_laddr = source.client_laddr;
    target.client_user = source.client_user;
    target.items = source.items;
}

// ---- connection-control state ---------------------------------------------------------------

// Handle PAUSE/UNPAUSE for IO dispatch and MULTI owner execution; op is borrowed
// and its sink receives the reply. Other commands return false without a reply.
// Invalid arguments reply synchronously. A nonzero time_base_ms supplies the
// transaction time cut; otherwise use the monotonic clock. Server uses relaxed
// pause mode/deadline operations and refresh_climon_armed's acq_rel exchange.
// UNPAUSE wakes peers when waker names a thread; this helper does not park clients.
// `paused` is set when the command armed a pause: its caller may then keep the OK back until the
// commands accepted before the pause have taken effect (IoLoop::climon_handle_fence_request).
bool command_client_pause(Server& server, Op& op, uint64_t time_base_ms, uint32_t waker,
                          bool* paused) {
    if (op.spec->verb() != CommandVerb::Client || op.argc() < 2) return false;
    const Slice sub = op.arg(1);
    if (sub.eq_icase("unpause")) {
        if (op.argc() != 2) {
            climon_wrong_args(op, "unpause");
            return true;
        }
        server.climon_clear_pause();
        // IOs holding paused frames notice only at their next pass: wake them now, as Redis
        // resumes paused clients at once.
        if (waker != UINT32_MAX) server.wake_peers_from(waker, false);
        reply_ok(op.sink());
        return true;
    }

    if (sub.eq_icase("pause")) {
        if (op.argc() < 3) {
            climon_wrong_args(op, "pause");
            return true;
        }
        if (op.argc() > 4) {
            reply_err(op.sink(),
                      "ERR unknown subcommand or wrong number of arguments for "
                      "'PAUSE'. Try CLIENT HELP.");
            return true;
        }
        int64_t timeout = 0;
        if (!client_parse_i64(op.arg(2), timeout)) {
            reply_err(op.sink(), "ERR timeout is not an integer or out of range");
            return true;
        }
        if (timeout < 0) {
            reply_err(op.sink(), "ERR timeout is negative");
            return true;
        }
        uint8_t mode = Server::kPauseAll;
        if (op.argc() == 4) {
            if (op.arg(3).eq_icase("write"))
                mode = Server::kPauseWrite;
            else if (op.arg(3).eq_icase("all"))
                mode = Server::kPauseAll;
            else {
                reply_err(op.sink(), "ERR CLIENT PAUSE mode must be WRITE or ALL");
                return true;
            }
        }
        const uint64_t now_ms = time_base_ms ? time_base_ms : now_ns() / 1000000ull;
        server.climon_set_pause(now_ms + static_cast<uint64_t>(timeout), mode, now_ms);
        if (paused) *paused = true;
        reply_ok(op.sink());
        return true;
    }

    return false;
}

void IoLoop::notify_backlog_release(uint64_t bytes) {
    auto& backlog = srv_->notify_backlog(self_->id());
    const uint64_t left = backlog.load(std::memory_order_relaxed) - bytes;
    backlog.store(left, std::memory_order_relaxed);
    const uint64_t uncovered = std::min(bytes, notify_uncovered_);
    notify_uncovered_ -= uncovered;
    output_limit::credit.give(bytes - uncovered);
    if (!notify_held_ || left > srv_->pubsub_hard_limit() / 2 || notify_uncovered_) return;
    notify_held_ = false;
    climon_release_held();
}

// Those that were held go on, in the order of their turns. After a few commands the gate can be shut again.
void IoLoop::climon_release_held() {
    for (Client* client : turns_.held) enqueue_serve(client);
    turns_.open();
}

bool IoLoop::climon_monitor_full() {
    const uint64_t limit = srv_->pubsub_room_limit();
    if (!limit) return false;
    const ClimonIoMask monitors = srv_->climon_monitor_io_mask();
    for (uint32_t io : srv_->placement().ifid_threads()) {
        if (io == self_->id() || !monitors.contains(io)) continue;
        if (!srv_->pubsub_inbox(io).line_waits(self_->id(), limit, monitor_waited_.contains(io)))
            continue;
        monitor_waited_.add(io);
        return true;
    }
    return false;
}

uint32_t IoLoop::delivery_retry_markers() {
    // An IO may already have taken the burst via a local drain. A late marker
    // then just finds an empty inbox. Only the marker is retried, never data.
    uint32_t posted = 0;
    for (uint32_t w = 0; w < std::size(delivery_markers_.words); ++w) {
        auto& pending = delivery_markers_.words[w];
        for (uint64_t bits = pending; bits; bits &= bits - 1) {
            const uint32_t bit = __builtin_ctzll(bits);
            ThreadCtx& peer = srv_->thread(w * std::numeric_limits<uint64_t>::digits + bit);
            if (peer.post<Door::Client>(*self_, ring_, nullptr) == Posted::Kept) continue;
            pending &= ~(uint64_t{1} << bit);
            ++posted;
        }
    }
    // A marker refused again waits for the door Room (run_loop), not for the next pass.
    return posted;
}

// Records that have become idle go here. A refresh can come at any point of a pass, and its caller may
// hold a record.
void IoLoop::climon_pass_begin() {
    if (std::exchange(climon_idle_, false))
        std::erase_if(climon_conn_, [](const auto& entry) { return entry.second.idle(); });
    climon_refresh_armed();
}

void IoLoop::climon_refresh_armed() {
    uint32_t before = climon_armed_cached_;
    climon_armed_cached_ = srv_->climon_armed();
    if (delivery_markers_ || tracking_flush_clients_) pubsub_pass_pending_ = true;
    // The monitor-lifetime branch also services pending records.
    // On the first 0->1 transition there cannot yet be pending monitor work.
    if (before & Server::kClimonMonitor) {
        if (climon_armed_cached_ & Server::kClimonMonitor) {
            for (auto& [id, state] : climon_conn_) {
                if (state.client && state.client->rob().flush_id())
                    climon_monitor_flush(state, state.client->rob().flush_id() - 1);
                if (state.monitor_script_id != UINT64_MAX || !state.monitor_pending.empty())
                    climon_armed_cached_ |= kClimonRefreshPending;
            }
        } else {
            // MONITOR retry receipts belong only to the armed lifetime.
            for (auto& [id, state] : climon_conn_) {
                state.monitor_pending.clear();
                state.monitor_script_id = UINT64_MAX;
            }
            climon_idle_ = true;
        }
    }
    if (climon_idle_ || ((climon_armed_cached_ & Server::kClimonTracking) && !tracking_none_left()))
        climon_armed_cached_ |= kClimonRefreshPending;
    // The private refresh bit does not change the parse variants.
    before = (before & ~kClimonRefreshPending) | (climon_armed_cached_ & kClimonRefreshPending);
    // parse_and_dispatch caches the armed word ONCE per pass (that is what makes it free when
    // off). A CLIENT subcommand that arms or disarms the lane therefore invalidates the cache of
    // the very pass it is running in -- a pipelined `CLIENT REPLY OFF; PING` would otherwise
    // answer the PING. Flag it; the cold dispatch branches end the pass so the next one re-reads.
    if (climon_armed_cached_ != before) climon_armed_dirty_ = true;
    notify_armed_ = notify_config_armed_ || save_config_armed_ || climon_armed_cached_ != 0;
    climon_pause_deadline_ms_ = srv_->climon_pause_end_ms();
    const uint8_t mode = std::exchange(climon_pause_mode_, srv_->climon_pause_mode());
    // A held connection is out of the walk (DispatchResult::Held). Whoever ends
    // the pause (the UNPAUSE caller, or any owner whose clock passed the deadline) clears the global
    // bit; EVERY owner observes that here on its next batch and lets its own connections go on. The
    // next pause may have begun before this owner has looked. While one lasts it gets only stricter,
    // so a milder one is a new one.
    if ((before & Server::kClimonPause) &&
        (!(climon_armed_cached_ & Server::kClimonPause) ||
         (mode == Server::kPauseAll && climon_pause_mode_ == Server::kPauseWrite))) {
        for (auto& [id, state] : climon_conn_) {
            if (!state.pause_blocked) continue;
            state.pause_blocked = false;
            command_client_set_pause_blocked(state.client, false);
            state.client->set_last_interaction_s(cached_now_s_);  // not its silence
            srv_->blocking_client_unparked();
        }
        climon_idle_ = true;
        climon_armed_cached_ |= kClimonRefreshPending;
        // A blocked client can wait for this as well, with an element that is there (blocking_paused).
        for (Client* client : self_->clients())
            if (client && !client->dead()) mark_active(client);
        climon_release_held();
    }
}

// Is a refresh work, or does it wait? A held record of MONITOR goes with the end of its EXEC or
// script. This worker retires that command, and only then is there something to do for the record.
bool IoLoop::climon_refresh_owed() const {
    const uint32_t changed = srv_->climon_armed() ^ climon_armed_cached_;
    if (__builtin_expect(changed != kClimonRefreshPending, true)) return changed;
    if (tracking_flush_clients_) return true;  // there was no memory for a frame
    if (climon_idle_ || tracking_none_left_soon()) return true;
    for (const auto& [id, state] : climon_conn_)
        if (state.client && state.monitor_record_due(state.client->rob().flush_id())) return true;
    return false;
}

IoLoop::ClimonConn* IoLoop::climon_conn_find(uint64_t id) {
    auto found = climon_conn_.find(id);
    return found == climon_conn_.end() ? nullptr : &found->second;
}

IoLoop::ClimonConn& IoLoop::climon_conn_get(Client* client) {
    ClimonConn& state = climon_conn_[client->id()];
    state.client = client;
    return state;
}

// Drop the map entry once a connection is back to defaults, so a server that briefly used one of
// these features returns to holding nothing per connection.
void IoLoop::climon_conn_release(uint64_t id) {
    auto found = climon_conn_.find(id);
    if (found != climon_conn_.end() && found->second.idle()) climon_conn_.erase(found);
}

void IoLoop::climon_track_client(Client* client) {
    command_client_directory_add(client, self_->id());
}

// Subscribers, trackers and redirect targets move. MONITOR and BCAST clients stay: every IO that
// has one gets a copy of each event, so a move could show them one event twice.
bool IoLoop::climon_migration_ready(const Client* client) const {
    if (!client || climon_pending_.contains(client->id())) return false;
    if (routing_arrived_.contains(client->id())) return false;
    const auto pubsub = pubsub_local_.find(client->id());
    if (pubsub != pubsub_local_.end() && (pubsub->second.pending || pubsub->second.cleanup_started))
        return false;
    const auto climon = climon_conn_.find(client->id());
    if (climon == climon_conn_.end()) return true;
    const auto& state = climon->second;
    return !state.bcast && !state.tracking_draining && !state.tracking_exec &&
           !state.tracking_flush && !tracking_flush_owed_ && state.tracking_reads.empty() &&
           !state.monitor && state.monitor_script_id == UINT64_MAX && state.monitor_pending.empty();
}

// The IO that serves a connection. While its route is open here, that is the IO it moved to,
// also before that IO has installed and published it.
bool IoLoop::client_find(uint64_t client_id, uint32_t& io) const {
    const auto route = routing_forward_.find(client_id);
    if (route == routing_forward_.end()) return command_client_directory_find(client_id, io);
    io = route->second.destination;
    return true;
}

bool IoLoop::client_routing_prepare(ClientMigration& migration, std::string& error) {
    if (migration.routing || !migration.client) return migration.routing != nullptr;
    const uint64_t id = migration.client->id();
    std::unique_ptr<ClientRoutingMigration> routing;
    try {
        routing = std::make_unique<ClientRoutingMigration>();
        routing->client_id = id;
        routing->source = self_->id();
        routing->destination = migration.destination;
        const auto& ios = srv_->placement().ifid_threads();
        const auto add = [&](PubSubEventKind kind) {
            for (uint32_t io : ios) {
                routing->events.push_back(nullptr);
                PubSubEvent* event = routing->events.back() = new PubSubEvent;
                event->kind = kind;
                event->origin_io = self_->id();
                event->target_io = io;
                event->conn_id = id;
            }
        };
        const auto pubsub = pubsub_local_.find(id);
        if (pubsub != pubsub_local_.end()) {
            if (!pubsub_prepare_rebind_events(pubsub->second, id, routing->destination,
                                              routing->events)) {
                error = "could not allocate pub/sub rebind events";
                return false;
            }
            if (pubsub->second.sealed) add(PubSubEventKind::SubscriberRelease);
        }
        add(PubSubEventKind::ClientRouteFence);

        ClientForwardRoute route;
        route.destination = routing->destination;
        route.unanswered = ios.size();
        const auto climon = climon_conn_.find(id);
        if (climon != climon_conn_.end()) {
            route.tracking = climon->second.tracking_on;
            route.keys.reserve(climon->second.tracking_enrolled.size());
            for (const auto& [key, stamp] : climon->second.tracking_enrolled)
                route.keys.push_back(key);
        }
        std::unordered_set<uint64_t> arrived{id};
        routing->arrived = arrived.extract(id);
        std::unordered_map<uint64_t, ClientForwardRoute> prepared;
        const auto entry = prepared.emplace(id, std::move(route)).first;
        tracking_route_hold(entry->second.keys);
        routing->forward = prepared.extract(entry);
    } catch (const std::bad_alloc&) {
        error = "could not allocate connection routing transfer state";
        return false;
    }
    migration.routing = routing.release();
    return true;
}

void IoLoop::client_routing_commit_extract(ClientMigration& migration) {
    auto* routing = static_cast<ClientRoutingMigration*>(migration.routing);
    if (!routing || routing->client_id != migration.client->id() ||
        routing->source != self_->id() || routing->destination != migration.destination)
        std::abort();

    // Until this irreversible point the source owns the original gate
    // in place. A lift simply reopens it. Carry the actual map node so
    // neither exit has to reframe bytes or reconstruct a slot allowance.
    if (auto* pass = pass_requests_local) {
        routing->gate = pass->paused.extract(migration.client);
        pass->retried.erase(migration.client);
    }
    if (__builtin_expect(!climon_fence_waits_.empty(), false))
        climon_fence_forget(migration.client);
    routing->pubsub = pubsub_local_.extract(routing->client_id);
    if (!routing->pubsub.empty()) {
        routing->pubsub.mapped().sealed = false;
        routing->pubsub.mapped().room.leave();
    }
    if (pubsub_sealed_ == routing->client_id) pubsub_sealed_ = 0;
    routing->climon = climon_conn_.extract(routing->client_id);
    if (!routing->climon.empty()) {
        const ClimonConn& state = routing->climon.mapped();
        if (state.tracking_on) {
            tracking_depart(routing->client_id, state);
            if (!climon_local_trackers_) std::abort();
            climon_local_trackers_--;
        }
        if (state.reply_mode != kClimonReplyOn) {
            if (!climon_local_reply_) std::abort();
            climon_local_reply_--;
        }
    }
    if (!routing_forward_.insert(std::move(routing->forward)).inserted) std::abort();
    client_routing_refresh_masks();
}

// The connection is complete here before it can be looked up here. An event that comes for it any
// earlier was passed on by its old owner, behind the transfer (pubsub_drain_events).
bool IoLoop::client_routing_install(void* opaque, Client* client, uint32_t source) {
    std::unique_ptr<ClientRoutingMigration> routing(static_cast<ClientRoutingMigration*>(opaque));
    if (!routing || !client || routing->client_id != client->id() || routing->source != source ||
        routing->destination != self_->id())
        return false;
    const uint64_t id = client->id();

    if (!routing->gate.empty()) {
        auto& gate = routing->gate.mapped();
        gate.group_begin = gate.dispatch;  // prefix sent on the source
        gate.room = {};                    // its lane subscriptions ended there
        if (!pass_requests_local ||
            !pass_requests_local->paused.insert(std::move(routing->gate)).inserted)
            std::abort();
    }
    if (!routing->pubsub.empty()) {
        routing->pubsub.mapped().client = client;
        if (!pubsub_local_.insert(std::move(routing->pubsub)).inserted) return false;
    }
    if (!routing->climon.empty()) {
        routing->climon.mapped().client = client;
        auto inserted = climon_conn_.insert(std::move(routing->climon));
        if (!inserted.inserted) return false;
        ClimonConn& state = inserted.position->second;
        if (state.tracking_on) {
            climon_local_trackers_++;
            tracking_arrive(id, state);
        }
        if (state.reply_mode != kClimonReplyOn) climon_local_reply_++;
    }
    client_routing_refresh_masks();
    if (!routing_arrived_.insert(std::move(routing->arrived)).inserted) return false;
    command_client_directory_move(id, self_->id());
    for (PubSubEvent*& slot : routing->events) {
        PubSubEvent* const event = std::exchange(slot, nullptr);
        srv_->pubsub_event_created();
        pubsub_post(event->target_io, event);
    }
    srv_->lb_client_move_committed(id, source, self_->id());
    return true;
}

void IoLoop::client_routing_discard(void* opaque) {
    auto* routing = static_cast<ClientRoutingMigration*>(opaque);
    if (routing && !routing->forward.empty()) {
        const auto& keys = routing->forward.mapped().keys;
        tracking_route_release(keys, keys.size());
    }
    delete routing;
}

// One IO has no event for this connection left on its way here. After the last one says so the
// route is closed, and its new owner may move it on.
void IoLoop::client_routing_answered(uint64_t client_id) {
    const auto route = routing_forward_.find(client_id);
    if (route == routing_forward_.end() || !route->second.unanswered) std::abort();
    if (--route->second.unanswered) return;
    const uint32_t destination = route->second.destination;
    const auto keys = std::move(route->second.keys);
    routing_forward_.erase(route);
    tracking_route_release(keys, keys.size());
    client_routing_refresh_masks();
    PubSubEvent* closed = pubsub_new_event(PubSubEventKind::ClientRouteClosed);
    closed->conn_id = client_id;
    pubsub_post(destination, closed);
}

void IoLoop::client_routing_refresh_masks() {
    bool tracking = climon_local_trackers_ != 0;
    for (const auto& entry : routing_forward_) tracking |= entry.second.tracking;
    srv_->climon_set_tracking_io(self_->id(), tracking);
}

void IoLoop::climon_untrack_client(Client* client) {
    // Every release passes here, so no result waits for a client that is gone.
    if (__builtin_expect(!climon_fence_waits_.empty(), false)) climon_fence_forget(client);
    const uint64_t id = client->id();
    command_client_directory_remove(id);
    auto found = climon_conn_.find(id);
    if (found == climon_conn_.end()) return;
    ClimonConn& state = found->second;
    std::erase_if(state.monitor_pending,
                  [](const auto& pending) { return pending.id == UINT64_MAX; });
    climon_monitor_flush(state, UINT64_MAX);
    if (state.monitor) climon_monitor_stop(client, id);
    // Every command has retired. A receipt that is left belongs to a frame that was held back and never ran.
    for (auto& [op, read] : state.tracking_reads)
        if (!read->canceled) tracking_release_read(state, *read);
    state.tracking_reads.clear();
    // Reads of an EXEC that turned tracking on for itself are claims as well.
    if (state.tracking_on || state.bcast || !state.tracking_pending.empty())
        tracking_forget_client(id, state);
    state.tracking_exec = false;  // an EXEC may still wait for its owners
    tracking_drained(state);
    if (state.reply_mode != kClimonReplyOn) {
        if (climon_local_reply_) climon_local_reply_--;
        srv_->climon_reply_removed();
    }
    if (state.pause_blocked) srv_->blocking_client_unparked();
    climon_conn_.erase(id);
    climon_refresh_armed();
}

void IoLoop::climon_reset_client(Client* client, Op& op) {
    // RESET answers +RESET even when it is the command that lifts CLIENT REPLY OFF (redis clears
    // the reply flags before it replies), so drop the mark the armed gate made for this very op.
    // Required whenever the connection stays on the suppressing serve below; harmless when the
    // hot serve, which never reads the mark, takes over.
    op.clear_reply_skip();
    // NO-TOUCH alone sets the connection bit without creating a ClimonConn.
    client->set_no_touch(false);
    auto found = climon_conn_.find(client->id());
    if (found == climon_conn_.end()) return;
    ClimonConn& state = found->second;
    if (state.monitor) climon_monitor_stop(client, client->id());
    if (state.tracking_on || state.bcast) tracking_forget_client(client->id(), state);
    if (state.reply_mode != kClimonReplyOn) {
        // Same rule as CLIENT REPLY ON below: ops marked while OFF may still be un-retired, and
        // only the suppressing serve honours the mark. This op is not yet published, so
        // in_flight() counts exactly the older ops; while any exist, leave through the SkipNow
        // drain state and let climon_serve_suppressed finish the switch to ON (and the arming
        // counters) once the ROB has quiesced.
        if (client->rob().in_flight() != 0) {
            state.reply_mode = kClimonReplySkipNow;
        } else {
            state.reply_mode = kClimonReplyOn;
            if (climon_local_reply_) climon_local_reply_--;
            srv_->climon_reply_removed();
        }
    }
    state.broken_redirect = false;
    climon_conn_release(client->id());
    climon_refresh_armed();
}

// ---- THE armed gate ------------------------------------------------------------------------
// parse_and_dispatch and its R7 envelope call inside the notification branch.
// The cached control mask can still be zero when keyspace notifications alone
// are armed; return immediately then. Returning true holds the connection: the
// frame is not consumed and CLIENT PAUSE retries it on a later pass.

bool IoLoop::climon_armed_gate(Client* client, Op& op) {
    const uint32_t armed = climon_armed_cached_;
    // The IO accounts for bytes. Each connection also has a window of publications.
    const auto& ahead = client->events_ahead();
    if (__builtin_expect(
            notify_held_ || notify_backlog_full() ||
                (ahead && (ahead->held || ahead->events >= kRobWindow)),
            false) &&
        (command_pause_write(op) ||
         (op.spec->verb() == CommandVerb::Exec && multi_pause_writes(*client)))) {
        // Nobody goes past those that are held, or they could wait for ever.
        if (notify_held_ || notify_backlog_full()) return notify_held_ = true;
        if (notify_window_full(*client)) return true;
    }
    if ((armed & Server::kClimonMonitor) && (monitor_held_ || climon_monitor_full())) {
        monitor_held_ = pubsub_pass_pending_ = true;
        return true;
    }
    // Keyspace notifications can be configured with client control idle. That case must not
    // walk any of the machinery below.
    if (__builtin_expect(armed == 0, true)) return false;

    if (armed & Server::kClimonPause) {
        if (climon_pause_holds(*client, op)) {
            ClimonConn& held = climon_conn_get(client);
            if (!held.pause_blocked) {
                held.pause_blocked = true;
                command_client_set_pause_blocked(client, true);
                command_client_note_command(client, op);
                srv_->blocking_client_parked();
            }
            srv_->climon_note_pause_hold();
            return true;
        }
    }
    ClimonConn* state = climon_conn_find(client->id());
    if (!state && (armed & Server::kClimonMonitor)) state = &climon_conn_get(client);
    if (state) {
        const uint64_t id = client->rob().dispatch_id();
        if (state->gate_op_id == id) {
            // No frame was consumed on the previous attempt. Restore its mark
            // without consuming SKIP/CACHING or feeding MONITOR a second time.
            if (state->gate_reply_skip) op.mark_reply_skip();
            if (auto read = state->tracking_reads.find(&op); read != state->tracking_reads.end()) {
                if (read->second->canceled && state->tracking_on) {
                    // A FLUSH took all claims back while it waited, and the word of that goes out
                    // before its reply. The choice of CLIENT CACHING was made for this command.
                    state->caching_armed = state->optin;
                    tracking_register_read(client, *state, op);
                    return false;
                }
                read->second->count_frames();
                if (!multi_session_active(*client)) op.spec = read->second.get();
            }
            return false;
        }
        state->gate_op_id = id;
        state->write_ahead = state->write_end_id > client->rob().flush_id();
        if ((op.spec->flags & (CmdFlags::Write | CmdFlags::ScriptRoute)) ||
            op.spec->verb() == CommandVerb::Exec)
            state->write_end_id = id + 1;
        // A read is tracked while tracking is on, except a command that MULTI only queues: EXEC
        // registers its children when it runs them (tracking_prepare_multi). The session itself is
        // asked at every command of a tracking connection. A copy of its answer kept here went
        // stale wherever a session ended without refreshing it: at the publication of a non-empty
        // EXEC, and at a DISCARD or EXEC answered during a busy script. Every later plain read of
        // the connection then stayed untracked.
        if (state->tracking_on && (!multi_session_active(*client) || !clientcompat_post()))
            tracking_register_read(client, *state, op);
    }
    if (armed & Server::kClimonMonitor) climon_monitor_feed(client, op);
    climon_mark_reply(client, op);
    if (state) state->gate_reply_skip = op.reply_skip();
    return false;
}

// All owner fragments have completed before the retire callback reaches this hook, and the change is
// shown before anybody is told. A tracked read that follows the invalidation therefore cannot bring a
// value back that FLUSH has removed.
// A database swap changes what every cached name means, so it invalidates like a FLUSH (Redis
// sends nothing for SWAPDB).
void IoLoop::climon_flush_completed(const Client& client, const Op& op) {
    if ((climon_armed_cached_ & Server::kClimonTracking) &&
        (xshard_flush_command(op) || xshard_image_replaced(op) || multi_swapped_databases(op))) {
        notify_shown_first(*srv_, client, op);
        tracking_broadcast_flush();
    }
}

void IoLoop::climon_mark_reply(Client* client, Op& op) {
    if (climon_armed_cached_ & Server::kClimonReply) {
        ClimonConn* state = climon_conn_find(client->id());
        if (state) {
            if (state->reply_mode == kClimonReplyOff) {
                op.mark_reply_skip();
            } else if (state->reply_mode == kClimonReplySkipNext) {
                // SKIP covers the command AFTER `CLIENT REPLY SKIP` itself -- which is this one.
                // Marking the Op (not the connection) is what makes a pipelined
                // SKIP;PING;PING drop exactly one reply instead of the whole batch. The
                // connection stays counted as armed until the marked op has actually been
                // served, so the suppressing serve variant is still selected when it retires.
                op.mark_reply_skip();
                state->reply_mode = kClimonReplySkipNow;
            }
        }
    }
}

// Mirrors pubsub_emit's ordering rule, and shares its machinery: an out-of-band frame is a WHOLE
// frame that must land on a frame boundary, never inside another reply's byte range. Client picks
// the output channel (see Client::append_oob); a frame raised from inside this connection's own
// retire drain -- which is where the tracking invalidation and MONITOR hooks fire, with the
// connection's newest reply only partially staged -- or behind an earlier-issued, unretired reply
// parks on the send engine until a drain stages that frontier. Only the connection's own io thread
// ever runs this.
void IoLoop::climon_push_wire(Client* client, const std::string& frame) {
    if (!output_admit_push(client, frame.size())) return;
    if (__builtin_expect(wb_.defer_oob(*client, frame.data(), frame.size()), false)) {
        srv_->note_oob_frame_deferred();
    } else if (__builtin_expect(client->append_oob(frame.data(), frame.size()), false)) {
        srv_->note_oob_frame_segmented();
    }
    enqueue_serve(client);
    mark_active(client);
}

bool IoLoop::climon_unblock_local(uint64_t id, bool error_flavor) {
    for (Client* c : self_->clients()) {
        if (!c || c->id() != id) continue;
        if (c->dead() || !c->blocked()) return false;
        for (size_t i = 0; i < deferred_timers_.size(); ++i) {
            const DeferredTimer timer = deferred_timers_[i];
            if (timer.client != c || timer.kind != DeferredTimerKind::WaitZero) continue;
            Op& waiting = c->rob().at(timer.op_id);
            if (error_flavor)
                reply_err(waiting.sink(), "UNBLOCKED client unblocked via CLIENT UNBLOCK");
            else
                server_tail_reply_wait(waiting, c);
            waiting.state.store(OpState::Done, std::memory_order_release);
            c->set_blocked(false);
            c->set_last_interaction_s(cached_now_s_);
            srv_->blocking_client_unparked();
            deferred_timers_[i] = deferred_timers_.back();
            deferred_timers_.pop_back();
            enqueue_serve(c);
            mark_active(c);
            return true;
        }
        if (!blocking_unblock_client(*srv_, *self_, ring_, *c, error_flavor)) return false;
        enqueue_serve(c);
        mark_active(c);
        return true;
    }
    return false;
}

// ---- CLIENT REPLY --------------------------------------------------------------------------

// Cheap owner-local gate: the suppressing serve is only worth entering while THIS connection is
// in a non-default CLIENT REPLY mode. One map probe on a connection whose owner already knows a
// reply mode exists somewhere.
bool IoLoop::climon_reply_suppressed(Client* client) {
    if (!climon_local_reply_ && !climon_local_trackers_) return false;
    const ClimonConn* state = climon_conn_find(client->id());
    return state &&
           (state->reply_mode != kClimonReplyOn || state->tracking_on || state->tracking_draining);
}

// SkipNow is the DRAIN state: a marked op may still be un-retired, so the suppressing variant
// must keep being selected. A one-shot SKIP enters it at the armed gate; CLIENT REPLY ON and RESET
// enter it when they lift OFF with older ops in flight. It ends -- and the connection leaves the
// lane's arming counters -- only once the ROB has quiesced after a suppressing drain.
uint32_t IoLoop::climon_serve_suppressed(Client* client) {
    bool did = false;
    if (TlsConn* tls = tls_engine(client)) {
        bool submit_allowed = true;
        did = climon_prepare_suppressed(client, submit_allowed) != 0;
        if (submit_allowed) {
            did |= epoll_ ? wb_.pump_tls<true>(*client, *tls) : wb_.pump_tls<false>(*client, *tls);
            if (tls->socket_userspace() && tls->has_pinned_plain()) {
                if (epoll_)
                    arm_tls_socket_poll<true>(client, tls->wanted());
                else
                    arm_tls_socket_poll<false>(client, tls->wanted());
            }
            if (tls->failed())
                close_client(client, tls->output_pending() || client->send_inflight());
        }
    } else
        did = wb_.serve_suppressing(*client, tracking_retire_plain(client));
    ClimonConn* state = climon_conn_find(client->id());
    if (state && state->reply_mode == kClimonReplySkipNow && client->rob().quiesced() &&
        state->gate_op_id != client->rob().dispatch_id()) {
        state->reply_mode = kClimonReplyOn;
        if (climon_local_reply_) climon_local_reply_--;
        srv_->climon_reply_removed();
        climon_conn_release(client->id());
        climon_refresh_armed();
    }
    return did ? 1u : 0u;
}

uint32_t IoLoop::climon_prepare_suppressed(Client* client, bool& submit_allowed) {
    const bool did =
        wb_.prepare_suppressing(*client, submit_allowed, tracking_retire_plain(client));
    ClimonConn* state = climon_conn_find(client->id());
    // The drain state disarms once every marked op has actually retired -- not when it was
    // marked, and not when CLIENT REPLY ON ran -- or the suppressing variant would stop being
    // selected before the suppressed reply reached the drain.
    if (state && state->reply_mode == kClimonReplySkipNow && client->rob().quiesced() &&
        state->gate_op_id != client->rob().dispatch_id()) {
        state->reply_mode = kClimonReplyOn;
        if (climon_local_reply_) climon_local_reply_--;
        srv_->climon_reply_removed();
        climon_conn_release(client->id());
        climon_refresh_armed();
    }
    return did ? 1u : 0u;
}

// ---- CLIENT PAUSE --------------------------------------------------------------------------

void IoLoop::climon_unpark_paused(Client* client) {
    auto* state = climon_conn_find(client->id());
    if (!state || !state->pause_blocked) return;
    state->pause_blocked = false;
    command_client_set_pause_blocked(client, false);
    srv_->blocking_client_unparked();
}

bool command_pause_write(const Op& op) {
    if (!op.spec) return false;
    if (op.spec->flags & CmdFlags::ScriptRoute)
        return function_is_fcall(op) ? function_metadata_write(op) : script_metadata_write(op);
    // Containers expose subcommand flags in Redis. XGROUP HELP is read-only;
    // FUNCTION's library mutations are WRITE even though FUNCTION itself has
    // no root flags. The other supported containers have no WRITE children.
    if (clientcompat_post() && op.argc() >= 2) {
        if (op.spec->verb() == CommandVerb::Xgroup && op.arg(1).eq_icase("help")) return false;
        if (op.spec->verb() == CommandVerb::Function) {
            const Slice sub = op.arg(1);
            return sub.eq_icase("load") || sub.eq_icase("flush") || sub.eq_icase("restore") ||
                   sub.eq_icase("delete");
        }
    }
    // Redis's MAY_REPLICATE flag is deliberately absent from COMMAND INFO.
    return (op.spec->flags & CmdFlags::Write) || op.spec->verb() == CommandVerb::Pfcount ||
           (op.spec->flags & CmdFlags::Publish);
}

bool IoLoop::climon_pause_holds(const Client& client, Op& op) {
    if (!climon_pause_deadline_ms_) return false;
    // Cheap monotonic re-check: the per-batch clock in run_loop already refreshed cached_now_ms_
    // while the pause bit is armed.
    if (cached_now_ms_ >= climon_pause_deadline_ms_) return false;
    const CommandSpec* spec = op.spec;
    if (!spec) return false;
    if ((spec->flags & CmdFlags::Climon) && !clientcompat_post()) return false;
    // Redis postpones every valid command under ALL, including CLIENT UNPAUSE,
    // RESET and MONITOR. WRITE uses WRITE | MAY_REPLICATE, including queued
    // EXEC children; DENYOOM alone is not a pause classification.
    if (srv_->climon_pause_mode() == Server::kPauseWrite)
        return command_pause_write(op) ||
               (op.spec->verb() == CommandVerb::Exec && multi_pause_writes(client));
    return true;
}

void IoLoop::climon_release_pause() {
    srv_->climon_expire_pause(cached_now_ms_);
    climon_refresh_armed();  // the 1->0 transition re-marks this owner's held connections
}

// ---- MONITOR -------------------------------------------------------------------------------

void IoLoop::climon_monitor_format(Client* client, Op& op, std::string& out) {
    // Redis format: "<sec>.<usec> [<db> <addr>] "CMD" "arg" ...", delivered as a simple status.
    struct timespec ts;
    ::clock_gettime(CLOCK_REALTIME, &ts);
    char head[96];
    const std::string addr = command_client_addr(client);
    std::snprintf(head, sizeof(head), "+%lld.%06lld [%u %s]", static_cast<long long>(ts.tv_sec),
                  static_cast<long long>(ts.tv_nsec / 1000), client->session().db_index,
                  addr.c_str());
    out.assign(head);
    uint32_t hello_cursor = 2;
    for (uint32_t i = 0; i < op.argc(); i++) {
        out.push_back(' ');
        if (diagnostic_redact_argument(op, i, hello_cursor)) {
            out += "\"(redacted)\"";
            continue;
        }
        climon_quote_arg(multidb_display_argument(op, i), out);
    }
    out += "\r\n";
}

void IoLoop::climon_monitor_feed(Client* client, Op& op) {
    // Redis excludes both admin and skip_monitor, including container subcommands.
    // MONITOR itself is admin; ordinary commands from a monitor are still visible.
    if (op.spec->verb() == CommandVerb::Monitor) return;
    if (command_metadata_skip_monitor(op)) return;
    std::string line;
    climon_monitor_format(client, op, line);
    // RESET removes its issuer from MONITOR before Redis publishes the command.
    // Keep the line for other monitors, without queueing an echo to the issuer.
    const uint64_t excluded =
        op.spec->verb() == CommandVerb::Reset && op.argc() == 1 ? client->id() : 0;
    auto& state = climon_conn_get(client);
    const uint64_t id = client->rob().dispatch_id();
    const bool script = (op.spec->flags & CmdFlags::ScriptRoute) != 0;
    if (multi_session_active(*client)) {
        if (op.spec->verb() == CommandVerb::Exec) {
            for (auto& pending : state.monitor_pending)
                if (pending.id == UINT64_MAX) pending.id = id;
        } else if (op.spec->verb() == CommandVerb::Discard ||
                   op.spec->verb() == CommandVerb::Reset) {
            std::erase_if(state.monitor_pending,
                          [](const auto& pending) { return pending.id == UINT64_MAX; });
        } else if (op.spec->verb() != CommandVerb::Multi) {
            // QUEUED is not execution. Keep the transaction's records until its
            // EXEC retires, when nested script records can be interleaved by child.
            state.monitor_pending.push_back(
                {UINT64_MAX, excluded, script, multi_session_queue_size(*client), std::move(line)});
            climon_armed_cached_ |= kClimonRefreshPending;
            return;
        }
    }
    if (state.monitor_script_id != UINT64_MAX || !state.monitor_pending.empty()) {
        state.monitor_pending.push_back({id, excluded, script, UINT64_MAX, std::move(line)});
    } else {
        climon_monitor_broadcast(std::move(line), excluded);
        if (script) state.monitor_script_id = id;
    }
    if (state.monitor_script_id != UINT64_MAX || !state.monitor_pending.empty())
        climon_armed_cached_ |= kClimonRefreshPending;
}

void IoLoop::climon_monitor_flush(ClimonConn& state, uint64_t completed, bool before_script) {
    if (state.monitor_script_id <= completed) state.monitor_script_id = UINT64_MAX;
    while (state.monitor_script_id == UINT64_MAX && !state.monitor_pending.empty()) {
        auto& pending = state.monitor_pending.front();
        if (pending.multi_order != UINT64_MAX && pending.id > completed) break;
        if (before_script && pending.id > completed) break;
        if (pending.multi_order != UINT64_MAX && pending.id != UINT64_MAX && state.client) {
            // Consume the final EXEC reply while its ROB generation is retained.
            // Both local EXECABORT and owner-side WATCH aborts arrive here, after
            // completion and before the next parser pass can reuse the slot.
            const auto& rob = state.client->rob();
            if (pending.id < rob.dispatch_id() && rob.dispatch_id() - pending.id <= kRobWindow) {
                const auto& op = rob.at(pending.id);
                const bool null_reply =
                    op.reply_code_ == static_cast<uint8_t>(ReplyCode::NullArray) ||
                    op.reply_code_ == static_cast<uint8_t>(ReplyCode::NullResp3);
                if (null_reply ||
                    (op.reply.size() && (op.reply.data()[0] == '-' || op.reply.data()[0] == '_' ||
                                         (op.reply.size() >= 3 && op.reply.data()[0] == '*' &&
                                          op.reply.data()[1] == '-')))) {
                    const uint64_t aborted = pending.id;
                    std::erase_if(state.monitor_pending, [aborted](const auto& record) {
                        return record.id == aborted && record.multi_order != UINT64_MAX;
                    });
                    continue;
                }
            }
        }
        climon_monitor_broadcast(std::move(pending.line), pending.excluded);
        if (pending.script && pending.id > completed) state.monitor_script_id = pending.id;
        state.monitor_pending.pop_front();
    }
}

void IoLoop::climon_monitor_script_deliver(uint64_t writer_id,
                                           std::vector<MonitorScriptLine>& lines) {
    if (lines.empty()) return;
    auto* state = climon_conn_find(writer_id);
    // Called by the ordinary ROB retirement callback, before flush_id advances.
    const uint64_t id = state && state->client ? state->client->rob().flush_id() : 0;
    if (state && lines.front().multi_order != UINT64_MAX) {
        if (id) climon_monitor_flush(*state, id - 1, true);
        std::stable_sort(lines.begin(), lines.end(), [](const auto& a, const auto& b) {
            return a.multi_order < b.multi_order;
        });
        size_t next = 0;
        while (!state->monitor_pending.empty()) {
            auto& pending = state->monitor_pending.front();
            if (pending.id != id || pending.multi_order == UINT64_MAX) break;
            climon_monitor_broadcast(std::move(pending.line), pending.excluded);
            while (next < lines.size() && lines[next].multi_order <= pending.multi_order)
                climon_monitor_broadcast(std::move(lines[next++].line));
            state->monitor_pending.pop_front();
        }
        while (next < lines.size()) climon_monitor_broadcast(std::move(lines[next++].line));
    } else {
        if (state) climon_monitor_flush(*state, id, true);
        for (auto& line : lines) climon_monitor_broadcast(std::move(line.line));
    }
    if (state) climon_monitor_flush(*state, id);
}

std::string climon_monitor_script_format(Op& op) {
    timespec ts;
    ::clock_gettime(CLOCK_REALTIME, &ts);
    char head[80];
    std::snprintf(head, sizeof(head), "+%lld.%06lld [%u lua]", static_cast<long long>(ts.tv_sec),
                  static_cast<long long>(ts.tv_nsec / 1000), op.db);
    std::string line(head);
    for (uint32_t i = 0; i < op.argc(); ++i) {
        line.push_back(' ');
        climon_quote_arg(multidb_display_argument(op, i), line);
    }
    line += "\r\n";
    return line;
}

void IoLoop::climon_monitor_broadcast(std::string line, uint64_t excluded) {
    srv_->climon_note_monitor_line();

    // Encode once, share the blob with every owner that actually has a monitor.
    auto blob = std::make_shared<const std::string>(std::move(line));
    const ClimonIoMask mask = srv_->climon_monitor_io_mask();
    if (climon_local_monitors_) climon_monitor_deliver(*blob, excluded);
    for (uint32_t io : srv_->placement().ifid_threads()) {
        if (io == self_->id()) continue;
        if (!mask.contains(io)) continue;
        ClimonEvent event(*this, PubSubEventKind::MonitorFeed);
        event->target_io = io;
        event->origin_io = self_->id();
        event->route_mask = mask;
        event->blob = blob;
        event->caller_id = excluded;
        event->bytes = blob->size();
        srv_->pubsub_inbox(io).charge(event->bytes);
        monitor_waited_.remove(io);
        event.post(io);
    }
}

void IoLoop::climon_monitor_deliver(const std::string& line, uint64_t excluded) {
    for (auto& entry : climon_conn_) {
        ClimonConn& state = entry.second;
        if (!state.monitor || !state.client) continue;
        Client* target = state.client;
        if (target->dead() || target->closing() || target->id() == excluded) continue;
        climon_push_wire(target, line);
    }
}

IoLoop::ClimonStartResult IoLoop::climon_start_monitor(Client* client, Op& op) {
    ClimonConn& state = climon_conn_get(client);
    if (state.monitor) {
        // A second MONITOR on a monitoring connection is silently ignored by redis -- no reply
        // at all, not an error. The op still retires; it simply carries no bytes.
        climon_conn_release(client->id());
        return ClimonStartResult::Sync;
    }
    state.monitor = true;
    command_client_set_monitor(client, true);
    climon_local_monitors_++;
    srv_->climon_set_monitor_io(self_->id(), true);
    srv_->climon_monitor_added();
    climon_refresh_armed();
    reply_ok(op.sink());
    return ClimonStartResult::Sync;
}

void IoLoop::climon_monitor_stop(Client* client, uint64_t id) {
    ClimonConn* state = climon_conn_find(id);
    if (!state || !state->monitor) return;
    state->monitor = false;
    command_client_set_monitor(client, false);
    if (climon_local_monitors_) climon_local_monitors_--;
    if (!climon_local_monitors_) srv_->climon_set_monitor_io(self_->id(), false);
    srv_->climon_monitor_removed();
}

// ---- CLIENT subcommands owned by this file --------------------------------------------------

// Run on the requesting connection IO with the current unpublished CLIENT slot.
// Validate and answer local/missing targets synchronously. For a remote target,
// retain the request in climon_pending_, release-publish the ROB slot and arm
// the Climon barrier until the result retires. pubsub_post transfers the event
// under the target queue mutex and can spin for wake-channel space. Allocation
// exceptions propagate; a duplicate pending request aborts. No foreign Client
// pointer is sent to the target owner.
IoLoop::ClimonStartResult IoLoop::climon_start_client_unblock(Client* client, Op& op) {
    if (op.argc() != 3 && op.argc() != 4) {
        climon_wrong_args(op, "unblock");
        return ClimonStartResult::Sync;
    }
    int64_t id = 0;
    if (!climon_parse_i64(op.arg(2), id)) {
        reply_err(op.sink(), "ERR value is not an integer or out of range");
        return ClimonStartResult::Sync;
    }
    bool error_flavor = false;
    if (op.argc() == 4) {
        if (op.arg(3).eq_icase("timeout"))
            error_flavor = false;
        else if (op.arg(3).eq_icase("error"))
            error_flavor = true;
        else {
            reply_err(op.sink(), "ERR CLIENT UNBLOCK reason should be TIMEOUT or ERROR");
            return ClimonStartResult::Sync;
        }
    }
    uint32_t owner = 0;
    if (id <= 0 || !command_client_directory_find(static_cast<uint64_t>(id), owner)) {
        reply_int(op.sink(), 0);
        return ClimonStartResult::Sync;
    }
    // Same-owner is answered inline; a remote owner gets one request and replies once. The
    // blocked client is only ever touched by the thread that owns it.
    if (owner == self_->id()) {
        const bool unblocked = climon_unblock_local(static_cast<uint64_t>(id), error_flavor);
        reply_int(op.sink(), unblocked ? 1 : 0);
        return ClimonStartResult::Sync;
    }

    ClimonPending pending;
    pending.kind = ClimonPendingKind::ClientUnblock;
    pending.client = client;
    pending.op_id = client->rob().dispatch_id();
    pending.remaining = 1;
    if (!climon_pending_.emplace(client->id(), std::move(pending)).second) std::abort();

    srv_->client_scatter_started();
    client->rob().publish();
    // Released by the quiescence backstop in flush_ready when the remote owner's reply retires
    // this slot. Note this is CLIENT UNBLOCK, not CLIENT PAUSE -- PAUSE parks a connection through
    // climon_pause_holds() and never touches the barrier at all.
    barrier_arm(client, BarrierOwner::Climon);
    PubSubEvent* event = pubsub_new_event(PubSubEventKind::ClientUnblockRequest);
    event->target_io = owner;
    event->origin_io = self_->id();
    event->conn_id = client->id();
    event->op_id = client->rob().dispatch_id() - 1;
    event->client_id = static_cast<uint64_t>(id);
    event->subscribe = error_flavor;
    pubsub_post(owner, event);
    pubsub_drain_events();
    return ClimonStartResult::Async;
}

IoLoop::ClimonStartResult IoLoop::climon_start_client_list(Client* client, Op& op) {
    PubSubEvent filter;
    filter.caller_id = client->id();
    if (op.argc() == 2) {
        // No filter.
    } else if (op.argc() == 4 && op.arg(2).eq_icase("type")) {
        if (!climon_parse_client_type(op.arg(3), filter.client_type)) {
            std::string error = "ERR Unknown client type '";
            error.append(op.arg(3).p, op.arg(3).n);
            error.push_back('\'');
            reply_err(op.sink(), error.c_str());
            return ClimonStartResult::Sync;
        }
        filter.client_filter_mask |= ClientFilterType;
    } else if (op.argc() > 3 && op.arg(2).eq_icase("id")) {
        filter.client_filter_mask |= ClientFilterIdList;
        for (uint32_t arg = 3; arg < op.argc(); arg++) {
            int64_t id = 0;
            if (!climon_parse_i64(op.arg(arg), id)) {
                reply_err(op.sink(), "ERR Invalid client ID");
                return ClimonStartResult::Sync;
            }
            if (id >= 0)
                filter.items.push_back(PubSubEventItem{0, false, static_cast<uint64_t>(id), {}});
        }
    } else {
        reply_syntax(op.sink());
        return ClimonStartResult::Sync;
    }
    return climon_begin_client_scatter(client, filter, ClimonPendingKind::ClientList);
}

// Parse CLIENT KILL on the requesting connection IO into an owned filter.
// The caller supplies the current unpublished CLIENT slot. Syntax/argument
// errors return Sync with a reply; a valid filter enters the shared scatter
// path, which release-publishes the ROB slot and holds the Climon barrier
// while owner-local results arrive. Allocations may throw; remote posting
// can wait for wake-channel space in pubsub_post.
IoLoop::ClimonStartResult IoLoop::climon_start_client_kill(Client* client, Op& op) {
    if (op.argc() == 2) {
        reply_err(op.sink(), "ERR wrong number of arguments for 'client|kill' command");
        return ClimonStartResult::Sync;
    }
    PubSubEvent filter;
    filter.caller_id = client->id();
    filter.client_skipme = true;
    if (op.argc() == 3) {
        filter.client_old_form = true;
        filter.client_skipme = false;
        filter.client_filter_mask = ClientFilterAddr;
        filter.client_addr = climon_string(op.arg(2));
    } else {
        for (uint32_t arg = 2; arg < op.argc();) {
            if (arg + 1 >= op.argc()) {
                reply_syntax(op.sink());
                return ClimonStartResult::Sync;
            }
            const Slice option = op.arg(arg);
            const Slice value = op.arg(arg + 1);
            if (option.eq_icase("id")) {
                int64_t id = 0;
                if (!climon_parse_i64(value, id) || id <= 0) {
                    reply_err(op.sink(), "ERR client-id should be greater than 0");
                    return ClimonStartResult::Sync;
                }
                filter.client_filter_mask |= ClientFilterId;
                filter.client_id = static_cast<uint64_t>(id);
            } else if (option.eq_icase("maxage")) {
                int64_t age = 0;
                if (!climon_parse_i64(value, age)) {
                    reply_err(op.sink(), "ERR maxage is not an integer or out of range");
                    return ClimonStartResult::Sync;
                }
                if (age <= 0) {
                    reply_err(op.sink(), "ERR maxage should be greater than 0");
                    return ClimonStartResult::Sync;
                }
                filter.client_filter_mask |= ClientFilterMaxAge;
                filter.client_max_age = static_cast<uint64_t>(age);
            } else if (option.eq_icase("type")) {
                if (!climon_parse_client_type(value, filter.client_type)) {
                    std::string error = "ERR Unknown client type '";
                    error.append(value.p, value.n);
                    error.push_back('\'');
                    reply_err(op.sink(), error.c_str());
                    return ClimonStartResult::Sync;
                }
                filter.client_filter_mask |= ClientFilterType;
            } else if (option.eq_icase("addr")) {
                filter.client_filter_mask |= ClientFilterAddr;
                filter.client_addr = climon_string(value);
            } else if (option.eq_icase("laddr")) {
                filter.client_filter_mask |= ClientFilterLaddr;
                filter.client_laddr = climon_string(value);
            } else if (option.eq_icase("user")) {
                uint32_t user_index = 0;
                if (!acl_find_user(value, user_index)) {
                    std::string error = "ERR No such user '";
                    error.append(value.p, value.n);
                    error.push_back('\'');
                    reply_err(op.sink(), error.c_str());
                    return ClimonStartResult::Sync;
                }
                (void)user_index;
                filter.client_filter_mask |= ClientFilterUser;
                filter.client_user = climon_string(value);
            } else if (option.eq_icase("skipme")) {
                if (value.eq_icase("yes"))
                    filter.client_skipme = true;
                else if (value.eq_icase("no"))
                    filter.client_skipme = false;
                else {
                    reply_syntax(op.sink());
                    return ClimonStartResult::Sync;
                }
            } else {
                reply_syntax(op.sink());
                return ClimonStartResult::Sync;
            }
            arg += 2;
        }
    }
    return climon_begin_client_scatter(client, filter, ClimonPendingKind::ClientKill);
}

// `publish` is false for a command of the connection-local door (climon_fence_begin): its
// dispatcher publishes the slot itself, so nothing here may run a result against it yet.
IoLoop::ClimonStartResult IoLoop::climon_begin_client_scatter(Client* client,
                                                              const PubSubEvent& filter,
                                                              ClimonPendingKind kind,
                                                              bool publish) {
    const auto& ios = srv_->placement().ifid_threads();
    std::vector<PubSubEvent*> events;
    events.reserve(ios.size());
    for (uint32_t io : ios) {
        PubSubEvent* event = pubsub_new_event(
            kind == ClimonPendingKind::ClientList ? PubSubEventKind::ClientListRequest
            : kind == ClimonPendingKind::Fence    ? PubSubEventKind::ClientFenceRequest
                                                  : PubSubEventKind::ClientKillRequest);
        event->target_io = io;
        climon_copy_client_filter(*event, filter);
        events.push_back(event);
    }

    ClimonPending pending;
    pending.kind = kind;
    pending.client = client;
    pending.op_id = client->rob().dispatch_id();
    pending.remaining = static_cast<uint32_t>(events.size());
    pending.old_form = filter.client_old_form;
    if (!climon_pending_.emplace(client->id(), std::move(pending)).second) std::abort();

    const uint64_t op_id = client->rob().dispatch_id();
    srv_->client_scatter_started();
    if (publish) client->rob().publish();
    srv_->client_scan_begin(events.size());
    // CLIENT LIST / CLIENT KILL fan-out. Released by the quiescence backstop in flush_ready once
    // every io thread has answered and this slot retires.
    barrier_arm(client, BarrierOwner::Climon);
    for (PubSubEvent* event : events) {
        event->origin_io = self_->id();
        event->conn_id = client->id();
        event->op_id = op_id;
        pubsub_post(event->target_io, event);
    }
    // Without the slot published, the request to this IO itself waits for the boundary of this
    // pass, which the dispatcher reaches at once.
    if (publish) pubsub_drain_events();
    return ClimonStartResult::Async;
}

// An ACL change holds at once for every command still to be accepted: the checks at dispatch
// read the registry itself. Like CLIENT PAUSE it answers only when every IO has answered that
// the commands it had accepted before have taken effect (ACL SETUSER of an existing user,
// DELUSER, LOAD; Redis runs them after every earlier command). The reply is in the slot. The
// dispatcher of connection-local commands publishes the slot and leaves it unfinished when it
// finds this barrier armed. A child of EXEC is answered with its transaction and does not wait,
// and a caller that its own change has closed gets no reply at all.
void IoLoop::climon_fence_begin(Client& client, Op& op) {
    if (&op != client.rob().materialized_at(client.rob().dispatch_id()) || client.closing() ||
        client.dead())
        return;
    climon_begin_client_scatter(&client, PubSubEvent{}, ClimonPendingKind::Fence, false);
}

// Dispatch validated MONITOR or CLIENT (argc >= 2) on the connection IO.
// Borrow the current unpublished ROB slot and mutate this IO's control state.
// Sync returns through pubsub_start_command to dispatch's finish_prebuilt.
// Async helpers publish the slot and install their barrier/deferred state.
// The fallback temporarily binds command/snapshot context for the registry
// handler. Validation errors reply synchronously; allocation exceptions propagate
// unless a helper handles them. Remote requests can wait for transport space.
IoLoop::ClimonStartResult IoLoop::climon_start_client_command(Client* client, Op& op) {
    if (op.spec->verb() == CommandVerb::Monitor) {
        if (op.argc() != 1) {
            reply_err(op.sink(), "ERR wrong number of arguments for 'monitor' command");
            return ClimonStartResult::Sync;
        }
        return climon_start_monitor(client, op);
    }

    const Slice sub = op.arg(1);
    if (sub.eq_icase("list")) return climon_start_client_list(client, op);
    if (sub.eq_icase("kill")) return climon_start_client_kill(client, op);
    if (sub.eq_icase("unblock")) return climon_start_client_unblock(client, op);

    if (sub.eq_icase("help")) {
        if (op.argc() != 2) {
            climon_wrong_args(op, "help");
            return ClimonStartResult::Sync;
        }
        auto sink = op.sink();
        reply_array_header(sink, sizeof(kClimonHelp) / sizeof(kClimonHelp[0]));
        for (const char* line : kClimonHelp) reply_simple(sink, line);
        return ClimonStartResult::Sync;
    }

    if (sub.eq_icase("no-touch")) {
        if (op.argc() != 3) {
            climon_wrong_args(op, "no-touch");
            return ClimonStartResult::Sync;
        }
        bool enabled = false;
        if (!climon_eq_on_off(op.arg(2), enabled)) {
            reply_syntax(op.sink());
            return ClimonStartResult::Sync;
        }
        // Two writes, both cold: the connection flag byte (which every Op captures for free, and
        // which the executor reads only when maxmemory is enabled) and the CLIENT INFO catalog.
        client->set_no_touch(enabled);
        command_set_local_context(client, self_);
        command_client_set_no_touch(client, enabled);
        command_set_local_context(nullptr, nullptr);
        reply_ok(op.sink());
        return ClimonStartResult::Sync;
    }

    if (sub.eq_icase("reply")) {
        if (op.argc() != 3) {
            climon_wrong_args(op, "reply");
            return ClimonStartResult::Sync;
        }
        ClimonConn& state = climon_conn_get(client);
        const uint8_t before = state.reply_mode;
        if (op.arg(2).eq_icase("on")) {
            // CLIENT REPLY ON always answers, including the call that lifts OFF -- so undo the
            // mark the armed gate just made for this very op.
            op.clear_reply_skip();
            // Reply-skip marks are read by suppressing serve, selected while
            // reply_mode != ON. In a pipeline such as REPLY OFF; MGET; REPLY ON,
            // this Sync handler can run while the older MGET scatter is in flight.
            // Keep suppressing serve until that marked array (header, borrowed bulks,
            // CRLFs) retires, or hot serve would put it on the wire before this +OK.
            // OFF and a pending SKIP therefore leave through SkipNow. The armed gate
            // marks nothing in that state; climon_serve_suppressed restores ON after
            // ROB quiescence. This slot is unpublished, so in_flight() counts just
            // older ops: with none, ON is immediate and the next drain uses hot serve.
            state.reply_mode = (before != kClimonReplyOn && client->rob().in_flight() != 0)
                                   ? kClimonReplySkipNow
                                   : kClimonReplyOn;
            reply_ok(op.sink());
        } else if (op.arg(2).eq_icase("off")) {
            state.reply_mode = kClimonReplyOff;
        } else if (op.arg(2).eq_icase("skip")) {
            // SKIP does not suppress its own (absent) reply, and re-arming while OFF is a no-op.
            if (state.reply_mode != kClimonReplyOff) state.reply_mode = kClimonReplySkipNext;
        } else {
            reply_syntax(op.sink());
            return ClimonStartResult::Sync;
        }
        const bool was_armed = before != kClimonReplyOn;
        const bool now_armed = state.reply_mode != kClimonReplyOn;
        if (!was_armed && now_armed) {
            climon_local_reply_++;
            srv_->climon_reply_added();
        } else if (was_armed && !now_armed) {
            if (climon_local_reply_) climon_local_reply_--;
            srv_->climon_reply_removed();
        }
        climon_conn_release(client->id());
        climon_refresh_armed();
        return ClimonStartResult::Sync;
    }

    bool paused = false;
    if (command_client_pause(*srv_, op, 0, self_->id(), &paused)) {
        climon_refresh_armed();
        climon_release_pause();
        // The OK is in the slot. It leaves when every IO has answered: each holds from then on
        // what the pause holds, and the commands it had accepted before have taken effect. Redis
        // runs PAUSE after every earlier command, and a caller that reads several keys, takes a
        // backup or fails over after the OK relies on that.
        if (paused)
            return climon_begin_client_scatter(client, PubSubEvent{}, ClimonPendingKind::Fence);
        return ClimonStartResult::Sync;
    }

    const ClimonStartResult tracked = tracking_client_subcommand(client, op);
    if (tracked != ClimonStartResult::NotHandled) return tracked;

    // Ordinary CLIENT subcommands stay owner-local. Keeping this fallback in the cold object
    // prevents LIST/KILL support from changing parse_and_dispatch's code placement.
    command_set_local_context(client, self_);
    snapshot_bind_io(self_, &ring_);
    op.spec->handler(srv_->shard(0), op);
    snapshot_bind_io(nullptr, nullptr);
    command_set_local_context(nullptr, nullptr);
    return ClimonStartResult::Sync;
}

// ---- IO-to-IO transport ----------------------------------------------------------------------

void IoLoop::climon_handle_client_request(PubSubEvent& event) {
    srv_->client_scatter_io_replied();
    // CLIENT traffic is cold and needs a current age/MAXAGE snapshot even when timeout and
    // output-buffer cron are disabled. Each owner samples once for its entire local pass.
    cached_now_ms_ = now_ns() / 1000000ull;
    cached_now_s_ = static_cast<uint32_t>(cached_now_ms_ / 1000);
    const bool list = event.kind == PubSubEventKind::ClientListRequest;
    PubSubEvent* result = pubsub_new_event(list ? PubSubEventKind::ClientListResult
                                                : PubSubEventKind::ClientKillResult);
    result->conn_id = event.conn_id;
    result->op_id = event.op_id;
    // A client that waits to send its last replies is still connected; one whose transport is
    // gone is not, but commands it had accepted may still run.
    std::vector<Client*> victims, busy;
    for (Client* candidate : self_->clients()) {
        if (!candidate || candidate->transport_lost() ||
            !command_client_filter_match(*candidate, event, cached_now_ms_))
            continue;
        if (list)
            result->message += command_client_info_line(*candidate, cached_now_ms_);
        else
            victims.push_back(candidate);
    }
    if (!list) {
        // close_client takes them out of clients(). A command that serves this request is itself
        // served from a walk over this list, which leaves a gap where a connection went.
        for (Client* gone : active_.v)
            if (gone && gone->transport_lost() && !climon_work_done(gone) &&
                command_client_filter_match(*gone, event, cached_now_ms_))
                busy.push_back(gone);
        result->count = victims.size();
        for (Client* victim : victims) {
            if (victim->id() == event.caller_id) {
                command_client_closing(victim);
                victim->mark_closing();
                mark_active(victim);
            } else {
                force_close_client(victim);
                if (!climon_work_done(victim)) busy.push_back(victim);
            }
        }
    }
    srv_->client_scan_end();
    if (busy.empty()) {
        pubsub_post(event.origin_io, result);
        return;
    }
    // Redis has freed the victims when it answers KILL, so a caller may use KILL as a write
    // fence. Answer once no command of theirs can still take effect.
    ClimonFenceWait wait{event.origin_io,
                         event.conn_id,
                         event.op_id,
                         result->count,
                         PubSubEventKind::ClientKillResult,
                         {}};
    for (Client* victim : busy) climon_fence_collect(victim, true, wait.under_way);
    pubsub_delete_event(result);
    climon_fence_owe(std::move(wait));
}

// A command that this IO has published and whose effect can still be outstanding. `all` is the
// rule of CLIENT KILL, which this file has had since 1.3 began: whatever a closed connection had
// accepted runs to its one decision, a parked command to its cancellation, and KILL waits for
// each of them. The fan-out of a CLIENT LIST, KILL or PAUSE of the connection's own is the one
// exception: it has no effect left, and two connections that kill or pause each other would
// wait for each other.
// For a connection that stays open (CLIENT PAUSE, ACL) the list is what handoff_may_reach keeps
// for a shard move, without the shard: not a command that has run and waits for the log, not
// one that waits in registries only (whoever serves it asks the permissions again, and its way
// back to this IO asks the pause), and none that waits for time or for other connections and
// has no effect of its own left: a subscription change, CLIENT, MONITOR, WAIT, DEBUG SLEEP, ACL.
bool IoLoop::climon_under_way(const Client& client, uint64_t id, bool all) const {
    const Op& op = client.rob().at(id);
    const OpState state = op.state.load(std::memory_order_acquire);
    if (state == OpState::Done) return false;
    const auto own = climon_pending_.find(client.id());
    if (own != climon_pending_.end() && own->second.op_id == id) return false;
    if (all || client.closing()) return true;
    if (state == OpState::AofWait) return false;
    if (client.blocked() && blocking_registry_only(op)) return false;
    const CommandSpec* spec = op.spec;
    if (!spec) return true;
    if ((spec->flags & CmdFlags::PubSub) && !(spec->flags & CmdFlags::Publish)) return false;
    if ((spec->flags & CmdFlags::ConnLocal) && !(spec->flags & CmdFlags::Transaction)) return false;
    if ((spec->flags & CmdFlags::DebugSleep) && client.barrier_held_by(BarrierOwner::Sleep))
        return false;
    return true;
}

// Every accepted command of a closing client has run (see climon_under_way for its own fan-out).
bool IoLoop::climon_work_done(Client* client) {
    const auto& rob = client->rob();
    for (uint64_t id = rob.flush_id(); id != rob.dispatch_id(); ++id)
        if (climon_under_way(*client, id, true)) return false;
    return true;
}

void IoLoop::climon_fence_collect(Client* client, bool all, ClimonCommands& under_way) {
    const auto& rob = client->rob();
    for (uint64_t id = rob.flush_id(); id != rob.dispatch_id(); ++id)
        if (climon_under_way(*client, id, all)) under_way.emplace_back(client, id);
}

// CLIENT PAUSE or an ACL change of another connection asks this IO for the end of what it had
// accepted. The pause, or the new permissions with their security flags, were published before
// the request was posted. Every visit of a connection takes the controls anew, and a visit in
// which this request is handled parses no further frame (it ends at the barrier of the command
// that drained the inbox). So from here on this IO holds what the pause holds and refuses what
// the change forbids, and the commands that can still take effect are the ones it has
// published by now.
void IoLoop::climon_handle_fence_request(PubSubEvent& event) {
    srv_->client_scatter_io_replied();
    climon_refresh_armed();
    ClimonFenceWait wait{
        event.origin_io, event.conn_id, event.op_id, 0, PubSubEventKind::ClientFenceResult, {}};
    for (Client* client : self_->clients())
        if (client && !client->transport_lost())
            climon_fence_collect(client, false, wait.under_way);
    // close_client can already have taken a connection out of clients(); what it had accepted
    // still runs.
    for (Client* client : active_.v)
        if (client && client->transport_lost()) climon_fence_collect(client, true, wait.under_way);
    srv_->client_scan_end();
    climon_fence_owe(std::move(wait));
}

// Post the result now, or keep it until the listed commands have taken effect.
void IoLoop::climon_fence_owe(ClimonFenceWait&& wait) {
    if (!wait.under_way.empty()) {
        climon_fence_waits_.push_back(std::move(wait));
        pubsub_pass_pending_ = true;  // looked through at every pass boundary from now on
        return;
    }
    PubSubEvent* result = pubsub_new_event(wait.result);
    result->conn_id = wait.conn_id;
    result->op_id = wait.op_id;
    result->count = wait.count;
    pubsub_post(wait.origin_io, result);
}

// Looks through the results still owed: at every pass boundary while there are any
// (pubsub_pass_flush), and at every visit of a closing connection. The completion of a command
// rings this IO and so brings the pass that finds it here. The return value counts as work of
// the pass.
uint32_t IoLoop::climon_fence_settle() {
    uint32_t work = 0;
    bool resting = true;
    for (size_t i = 0; i < climon_fence_waits_.size();) {
        ClimonFenceWait& wait = climon_fence_waits_[i];
        const bool all = wait.result == PubSubEventKind::ClientKillResult;
        std::erase_if(wait.under_way, [&](const auto& command) {
            // A command that has left the ROB is finished, and its slot may serve another.
            return command.first->rob().flush_id() > command.second ||
                   !climon_under_way(*command.first, command.second, all);
        });
        if (!wait.under_way.empty()) {
            // A blocking command on its way into the registries rings nobody when it comes to
            // rest there. Until then this IO looks again instead of going to sleep. It is the
            // newest command of its connection.
            for (const auto& command : wait.under_way)
                resting &= command.first->closing() || !command.first->blocked() ||
                           command.second + 1 != command.first->rob().dispatch_id();
            ++i;
            continue;
        }
        ClimonFenceWait done = std::move(wait);
        climon_fence_waits_[i] = std::move(climon_fence_waits_.back());
        climon_fence_waits_.pop_back();
        climon_fence_owe(std::move(done));
        ++work;
    }
    return work + !resting;
}

// The connection leaves this IO, released or moved to another one. Both need its ROB to be
// empty, so nothing of it is under way; only the list must not keep its address.
void IoLoop::climon_fence_forget(Client* client) {
    for (ClimonFenceWait& wait : climon_fence_waits_)
        std::erase_if(wait.under_way,
                      [client](const auto& command) { return command.first == client; });
    climon_fence_settle();
}

void IoLoop::climon_finish_client_pending(uint64_t conn_id) {
    auto found = climon_pending_.find(conn_id);
    if (found == climon_pending_.end()) return;
    ClimonPending& pending = found->second;
    Client* client = pending.client;
    if (!client || client->dead()) {
        climon_pending_.erase(found);
        return;
    }
    Op& op = client->rob().at(pending.op_id);
    if (pending.kind == ClimonPendingKind::ClientList) {
        reply_verbatim(op.sink(), Slice(pending.body.data(), pending.body.size()), "txt",
                       op.resp3());
    } else if (pending.kind == ClimonPendingKind::ClientKill) {
        if (pending.old_form) {
            if (pending.count)
                reply_ok(op.sink());
            else
                reply_err(op.sink(), "ERR No such client");
        } else {
            reply_int(op.sink(), static_cast<long long>(pending.count));
        }
    } else if (pending.kind != ClimonPendingKind::Fence) {  // a fence wrote its reply at once
        reply_int(op.sink(), static_cast<long long>(pending.count));
    }
    op.state.store(OpState::Done, std::memory_order_release);
    enqueue_serve(client);
    mark_active(client);
    climon_pending_.erase(found);
}

void IoLoop::climon_handle_client_result(PubSubEvent& event) {
    auto found = climon_pending_.find(event.conn_id);
    if (found == climon_pending_.end() || found->second.op_id != event.op_id) return;
    ClimonPending& pending = found->second;
    if (event.kind == PubSubEventKind::ClientListResult)
        pending.body += event.message;
    else
        pending.count += event.count;
    if (!pending.remaining) std::abort();
    if (--pending.remaining == 0) climon_finish_client_pending(event.conn_id);
}

bool IoLoop::climon_handle_event(PubSubEvent& event) {
    switch (event.kind) {
        case PubSubEventKind::ClientListRequest:
        case PubSubEventKind::ClientKillRequest:
            climon_handle_client_request(event);
            return true;
        case PubSubEventKind::ClientFenceRequest:
            climon_handle_fence_request(event);
            return true;
        case PubSubEventKind::ClientListResult:
        case PubSubEventKind::ClientKillResult:
        case PubSubEventKind::ClientFenceResult:
        case PubSubEventKind::ClientUnblockResult:
            climon_handle_client_result(event);
            return true;
        case PubSubEventKind::ClientUnblockRequest: {
            PubSubEvent* result = pubsub_new_event(PubSubEventKind::ClientUnblockResult);
            result->conn_id = event.conn_id;
            result->op_id = event.op_id;
            result->count = climon_unblock_local(event.client_id, event.subscribe) ? 1 : 0;
            pubsub_post(event.origin_io, result);
            return true;
        }
        case PubSubEventKind::MonitorFeed:
            if (event.blob) climon_monitor_deliver(*event.blob, event.caller_id);
            return true;
        case PubSubEventKind::ClientRouteFence: {
            // Everything this IO posted under the connection's old address is ahead of this.
            PubSubEvent* answer = pubsub_new_event(PubSubEventKind::ClientRouteAnswer);
            answer->conn_id = event.conn_id;
            pubsub_post(event.origin_io, answer);
            return true;
        }
        case PubSubEventKind::ClientRouteAnswer:
            client_routing_answered(event.conn_id);
            return true;
        case PubSubEventKind::ClientRouteClosed:
            routing_arrived_.erase(event.conn_id);
            return true;
        case PubSubEventKind::TrackingInvalidate:
        case PubSubEventKind::TrackingFlush:
        case PubSubEventKind::TrackingDeliver:
            tracking_handle_event(event);
            return true;
        default:
            return false;
    }
}

}  // namespace tomo
