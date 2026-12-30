// Owns IO-side pub/sub indexes, subscription continuations, fanout, and cleanup.
// Included in IoLoop's private section by core/io_loop.h, hence compiled in its including
// server/command translation units in both database namespaces. Channel indexes belong
// to their home IO; client catalogs belong to the connection IO and migrate with it.
// This state is IoLoop-private: executors and shards only post heap events (pubsub_event.h),
// never reaching connection state or subscriber indexes.
// Publish ROB slots before remote requests and queue deliveries before publish replies, and
// before the answer to a subscription change of a connection they are queued for.
// Mailbox handoff transfers events; blob references survive until delivery or shutdown.
// Throwing container allocations have no general local recovery contract in these helpers.

enum class PubSubPendingKind : uint8_t { Modify, Publish, Channels, Numsub, Numpat, Reset };
enum class PubSubStartResult : uint8_t { Async, Sync };

// Home-IO outbox for one destination. Owns a blob reference per delivery until flush
// moves it into an event or consumes it locally; results are value records. The home
// fills it during publication and flushes it at the pass boundary. No atomics are needed
// until pubsub_post transfers the event. Allocation failure is not handled by this struct.
// Deliveries that the destination has no room for stay here in order. Their publishers wait for
// the reply, so their own windows bound what can gather.
struct PubSubOutbox {
    std::vector<PubSubDelivery> deliveries;
    uint64_t bytes = 0;  // of all deliveries
    std::vector<PubSubResult> results;
    std::vector<PubSubEvent*> links;  // continuations of notification chains
    // The answer to a SUBSCRIBE, an UNSUBSCRIBE, a RESET or a cleanup that found deliveries
    // queued here (pubsub_answer). `behind` counts those of them that have not left yet. Oldest first, so
    // the counts never decrease along the list.
    struct Answer {
        PubSubEvent* event = nullptr;
        size_t behind = 0;
    };
    std::vector<Answer> answers;
    bool empty() const {
        return deliveries.empty() && results.empty() && links.empty() && answers.empty();
    }
};

// Home-index identity for a remote subscriber: an IO number plus process-unique ID,
// never a borrowed Client pointer. The channel home owns mutations; migration rebinds
// against the live directory, and consumers recheck ownership before delivery.
struct PubSubRef {
    uint32_t io = 0;
    uint64_t conn = 0;
    bool operator==(const PubSubRef& other) const { return io == other.io && conn == other.conn; }
};

// The subscribers of one channel or pattern. Every channel home holds all patterns, each once, so a
// publish matches a pattern once however many connections share it. Dense for the fanout, and
// indexed by connection so that no update scans. A single subscriber needs no index.
struct PubSubMembers {
    std::vector<PubSubRef> refs;
    std::unordered_map<uint64_t, uint32_t> at;  // connection -> position in refs, from two on

    PubSubRef* find(uint64_t conn) {
        if (at.empty()) return !refs.empty() && refs[0].conn == conn ? &refs[0] : nullptr;
        const auto found = at.find(conn);
        return found == at.end() ? nullptr : &refs[found->second];
    }
    bool add(const PubSubRef& ref) {
        if (PubSubRef* known = find(ref.conn)) {
            known->io = ref.io;  // the request comes from the connection's present owner
            return false;
        }
        refs.push_back(ref);
        if (refs.size() == 1) return true;
        try {
            if (at.empty()) at.emplace(refs[0].conn, 0);
            at.emplace(ref.conn, static_cast<uint32_t>(refs.size() - 1));
        } catch (const std::bad_alloc&) {
            refs.pop_back();
            if (refs.size() == 1) at.clear();
            throw;
        }
        return true;
    }
    bool remove(uint64_t conn) {
        if (at.empty()) {
            if (!find(conn)) return false;
            refs.clear();
            return true;
        }
        const auto found = at.find(conn);
        if (found == at.end()) return false;
        const uint32_t hole = found->second;
        at.erase(found);
        if (hole + 1 != refs.size()) {
            refs[hole] = refs.back();
            at.find(refs[hole].conn)->second = hole;
        }
        refs.pop_back();
        if (refs.size() == 1) at.clear();
        return true;
    }
};
using PubSubIndex = std::unordered_map<std::string, PubSubMembers>;

// What one name takes in a home's directory, what each subscriber adds to it (its place in the list
// and, from two on, its index entry), and what the name takes at the connection.
static uint64_t pubsub_home_name_bytes(const std::string& name) {
    return client_storage::heap(name) + client_storage::node(PubSubIndex{});
}
static uint64_t pubsub_home_member_bytes() {
    return sizeof(PubSubRef) + client_storage::node(decltype(PubSubMembers::at){});
}
static uint64_t pubsub_local_name_bytes(const std::string& name) {
    return client_storage::heap(name) + client_storage::node(std::unordered_set<std::string>{});
}

// Connection-IO subscription catalog. Owns the sets and cleanup counters, borrows client,
// and migrates with the connection at the ownership commit. Pending replies/cleanup
// keep that client alive; teardown waits for every home acknowledgement before erasing
// this record. Container allocation failures are not translated here.
struct PubSubLocalConn {
    Client* client = nullptr;
    PubSubRoom::Part room;
    std::unordered_set<std::string> channels;
    std::unordered_set<std::string> patterns;
    std::unordered_set<std::string> shard_channels;
    size_t name_storage = 0;
    uint32_t pending = 0;
    uint32_t cleanup_remaining = 0;
    bool cleanup_started = false;
    bool cleanup_done = false;
    bool sealed = false;    // its homes keep its deliveries back, see pubsub_seal
    uint32_t unsealed = 0;  // homes that have not confirmed that yet
};

// Connection-IO command continuation. Owns copied arguments, home results, and deferred
// push bytes; borrows a live ROB slot or committed EXEC child/state. Home replies arrive
// through the mailbox before completion release-stores Done. The pending count/barrier
// keeps the connection alive. No allocation rollback guarantee is established here.
struct PubSubPending {
    PubSubPendingKind kind = PubSubPendingKind::Modify;
    uint64_t op_id = 0;
    uint32_t remaining = 0;
    bool pattern = false;
    bool shard = false;
    bool subscribe = false;
    std::vector<std::string> items;
    std::vector<int8_t> changes;
    std::vector<uint64_t> counts;
    std::vector<std::string> channels;
    uint64_t count = 0;
    output_limit::HeldFrame deferred;
    Op* exec_child = nullptr;
    void* exec_state = nullptr;

    // Either the slot that the connection dispatches next, or a child of its EXEC.
    void bind(Client* client, Op& op, void* state, uint64_t exec_id) {
        op_id = state ? exec_id : client->rob().dispatch_id();
        exec_child = state ? &op : nullptr;
        exec_state = state;
    }
};

static std::string pubsub_string(Slice value) { return std::string(value.p, value.n); }

PubSubEvent* pubsub_new_event(PubSubEventKind kind) {
    PubSubEvent* event = new PubSubEvent;
    event->kind = kind;
    srv_->pubsub_event_created();
    return event;
}

void pubsub_delete_event(PubSubEvent* event) {
    // A batch that never reached its destination (shutdown) still owns one blob reference per
    // undelivered item.  Releasing here is what keeps the blob gauge honest on every path.
    for (PubSubDelivery& item : event->deliveries) pubsub_blob_unref(item.blob);
    if (event->acl_permissions) Server::acl_release_event(event->acl_permissions);
    if (event->bytes) pubsub_return_room(event->target_io, event->bytes);
    delete event;
    srv_->pubsub_event_retired();
}

// What a charged event brought has been sent, or the producer could not post it.
void pubsub_return_room(uint32_t io, uint64_t bytes) {
    pubsub_call(srv_->pubsub_inbox(io).release(bytes, srv_->pubsub_room_limit()));
}

// These have room now. An empty burst is enough: a producer looks at the end of its next pass, and
// this one has such a pass ahead.
void pubsub_call(const ClimonIoMask& called) {
    if (!called) return;
    for (uint32_t producer : srv_->placement().ifid_threads())
        if (called.contains(producer) && producer != self_->id())
            delivery_marker(srv_->thread(producer), true);
}

// How many of the first `left` deliveries in the outbox to `io` have room there now, and their
// bytes. For the rest `io` calls this IO.
size_t pubsub_reserve_room(uint32_t io, PubSubOutbox& box, size_t left, uint64_t& bytes) {
    for (;;) {
        ClimonIoMask called;
        const uint64_t room =
            srv_->pubsub_inbox(io).ask(self_->id(), box.deliveries.front().bytes(), box.bytes,
                                       srv_->pubsub_room_limit(), called);
        pubsub_call(called);
        bytes = 0;
        if (!room) return 0;
        size_t gone = 0;
        if (room == box.bytes && left == box.deliveries.size()) {
            bytes = room;
            gone = left;
        }
        while (gone < left && bytes + box.deliveries[gone].bytes() <= room)
            bytes += box.deliveries[gone++].bytes();
        if (bytes < room) pubsub_return_room(io, room - bytes);
        if (gone) return gone;
    }
}

// Post one event of `bytes` within the destination's room. False when there is none; the caller
// keeps the event and is not called.
bool pubsub_post_within(uint32_t io, PubSubEvent* event, uint64_t bytes) {
    if (io != self_->id()) {
        if (!srv_->pubsub_inbox(io).reserve(bytes, bytes, srv_->pubsub_room_limit())) return false;
        event->target_io = io;
        event->bytes = bytes;
    }
    pubsub_post(io, event);
    return true;
}

// ---- encode-once delivery blobs --------------------------------------------------------------
PubSubBlob* pubsub_blob_new(const std::string& channel, const std::string& message, bool shard) {
    PubSubBlob* blob = new PubSubBlob;
    blob->refs.store(1, std::memory_order_relaxed);  // the builder's own reference
    blob->shard = shard;
    SmallBuf<256> frame;
    reply_array_header(frame, 3);
    if (shard)
        reply_bulk(frame, Slice("smessage", 8));
    else
        reply_bulk(frame, Slice("message", 7));
    blob->body_off = static_cast<uint32_t>(frame.size());
    reply_bulk(frame, Slice(channel.data(), channel.size()));
    reply_bulk(frame, Slice(message.data(), message.size()));
    if (!frame.failed()) blob->frame.assign(frame.data(), frame.size());
    srv_->pubsub_blob_created();
    return blob;
}

void pubsub_blob_unref(PubSubBlob* blob) {
    if (blob->refs.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    if (blob->link && blob->link->last_publication())
        pubsub_delete_event(blob->link);  // shutdown: it has never got its place
    delete blob;
    srv_->pubsub_blob_retired();
}

// Transfer event ownership from the calling IO to its local queue or the target's
// mutex-protected inbox. Requires a valid target IO and a heap event counted as created.
// Only the first event of a remote burst posts a wake marker; a refused one is posted again later. Allocation failure is not handled locally. Consumers
// own deletion and any delivery-blob references after a successful enqueue.
void pubsub_post(uint32_t target_io, PubSubEvent* event) {
    if (target_io == self_->id()) {
        pubsub_local_events_.push_back(event);
        pubsub_pass_pending_ = true;
        return;
    }
    ThreadCtx& target = srv_->thread(target_io);
    // Posting returns whether this event opened a burst and so owes a marker: one nullptr in the
    // client channel wakes one whole burst. The bit reserved for this source at the peer carries a
    // refused marker, nobody waits for room in the channel.
    delivery_marker(target, target.post_pubsub_event(event));
}

uint32_t pubsub_home_for(Slice channel) const {
    const auto& ios = srv_->placement().ifid_threads();
    const uint64_t hash = FlatStore::hash_key(notify_home_key(channel));
    return ios[hash % ios.size()];
}

uint32_t pubsub_home_for(const std::string& channel) const {
    return pubsub_home_for(Slice(channel.data(), channel.size()));
}

bool pubsub_home_add_channel(const std::string& channel, const PubSubRef& ref, bool shard) {
    auto& index = shard ? pubsub_shard_channels_ : pubsub_channels_;
    PubSubMembers& members = index[channel];
    if (!members.add(ref)) return false;
    srv_->pubsub_home_entry_added();
    srv_->pubsub_names_added(pubsub_home_member_bytes());
    if (members.refs.size() == 1) {
        srv_->pubsub_names_added(pubsub_home_name_bytes(index.find(channel)->first));
        srv_->pubsub_active_channel_added(shard);
        if (!shard) notify_subscription(channel, false, true);
    }
    return true;
}

bool pubsub_home_remove_channel(const std::string& channel, uint64_t conn, bool shard) {
    auto& index = shard ? pubsub_shard_channels_ : pubsub_channels_;
    const auto found = index.find(channel);
    if (found == index.end() || !found->second.remove(conn)) return false;
    srv_->pubsub_home_entry_removed();
    srv_->pubsub_names_removed(pubsub_home_member_bytes());
    if (found->second.refs.empty()) {
        srv_->pubsub_names_removed(pubsub_home_name_bytes(found->first));
        if (!shard) notify_subscription(channel, false, false);
        index.erase(found);
        srv_->pubsub_active_channel_removed(shard);
    }
    return true;
}

bool pubsub_home_add_pattern(const std::string& pattern, const PubSubRef& ref) {
    PubSubMembers& members = pubsub_patterns_[pattern];
    if (!members.add(ref)) return false;
    srv_->pubsub_home_entry_added();
    srv_->pubsub_names_added(pubsub_home_member_bytes());
    if (members.refs.size() == 1) {
        srv_->pubsub_names_added(pubsub_home_name_bytes(pubsub_patterns_.find(pattern)->first));
        notify_subscription(pattern, true, true);
    }
    return true;
}

bool pubsub_home_remove_pattern(const std::string& pattern, uint64_t conn) {
    const auto found = pubsub_patterns_.find(pattern);
    if (found == pubsub_patterns_.end() || !found->second.remove(conn)) return false;
    srv_->pubsub_home_entry_removed();
    srv_->pubsub_names_removed(pubsub_home_member_bytes());
    if (found->second.refs.empty()) {
        srv_->pubsub_names_removed(pubsub_home_name_bytes(found->first));
        notify_subscription(pattern, true, false);
        pubsub_patterns_.erase(found);
    }
    return true;
}

// A ModifyRequest with `rebind` set updates the existing registration in place.  It never
// creates a subscription: if an unsubscribe raced an old migration event, absence wins.  The
// live directory read also makes repeated migrations converge even when requests from two
// former owners reach this home in the opposite order.
void pubsub_home_rebind_channel(const std::string& channel, uint64_t conn, bool shard) {
    uint32_t live_io = 0;
    if (!command_client_directory_find(conn, live_io)) return;
    auto& index = shard ? pubsub_shard_channels_ : pubsub_channels_;
    const auto found = index.find(channel);
    if (found == index.end()) return;
    if (PubSubRef* ref = found->second.find(conn)) ref->io = live_io;
}

void pubsub_home_rebind_pattern(const std::string& pattern, uint64_t conn) {
    uint32_t live_io = 0;
    if (!command_client_directory_find(conn, live_io)) return;
    const auto found = pubsub_patterns_.find(pattern);
    if (found == pubsub_patterns_.end()) return;
    if (PubSubRef* ref = found->second.find(conn)) ref->io = live_io;
}

void pubsub_home_ensure_channel(const std::string& channel, uint64_t conn, bool shard) {
    uint32_t live_io = 0;
    if (!command_client_directory_find(conn, live_io)) return;
    (void)pubsub_home_add_channel(channel, PubSubRef{live_io, conn}, shard);
}

void pubsub_home_ensure_pattern(const std::string& pattern, uint64_t conn) {
    uint32_t live_io = 0;
    if (!command_client_directory_find(conn, live_io)) return;
    (void)pubsub_home_add_pattern(pattern, PubSubRef{live_io, conn});
}

void pubsub_clear_home_indexes() {
    for (PubSubIndex* index : {&pubsub_channels_, &pubsub_shard_channels_, &pubsub_patterns_}) {
        const bool shard = index == &pubsub_shard_channels_, pattern = index == &pubsub_patterns_;
        for (const auto& [name, members] : *index) {
            for (size_t i = 0; i < members.refs.size(); i++) srv_->pubsub_home_entry_removed();
            srv_->pubsub_names_removed(pubsub_home_name_bytes(name) +
                                       members.refs.size() * pubsub_home_member_bytes());
            if (!pattern) srv_->pubsub_active_channel_removed(shard);
            if (!shard) notify_subscription(name, pattern, false);
        }
        index->clear();
    }
}

void pubsub_begin_rehome_epoch(uint64_t epoch) {
    if (!epoch || pubsub_rehome_epoch_ == epoch) return;
    pubsub_clear_home_indexes();
    pubsub_rehome_epoch_ = epoch;
}

// ---- a subscriber moves ----------------------------------------------------------------------
// Its present owner first asks every home to keep its deliveries back. A home that confirms has
// posted all earlier ones, so after the last confirmation none is on its way and the connection
// can leave. The release then sends the kept ones, in order, to whoever owns it by then. The
// publishers of the kept messages wait for their replies meanwhile, as for any delivery that has
// no place yet, so nothing they publish afterwards can overtake them.

// True once no delivery is on its way here. Asks the homes at the first call.
bool pubsub_seal(const Client& client) {
    const auto found = pubsub_local_.find(client.id());
    if (found == pubsub_local_.end()) return true;
    PubSubLocalConn& local = found->second;
    if (!local.sealed) {
        if (local.unsealed) return false;  // answers to an abandoned request
        local.sealed = true;
        local.unsealed = srv_->placement().ifid_threads().size();
        pubsub_sealed_ = client.id();
        pubsub_post_all(PubSubEventKind::SubscriberHold, client.id());
        pubsub_drain_events();
    }
    return !local.unsealed;
}

bool pubsub_seal_complete(const Client& client) const {
    const auto found = pubsub_local_.find(client.id());
    return found == pubsub_local_.end() || (found->second.sealed && !found->second.unsealed);
}

// The move did not happen.
void pubsub_unseal() {
    const uint64_t id = std::exchange(pubsub_sealed_, 0);
    const auto found = pubsub_local_.find(id);
    if (found == pubsub_local_.end() || !found->second.sealed) return;
    found->second.sealed = false;
    pubsub_post_all(PubSubEventKind::SubscriberRelease, id);
}

void pubsub_post_all(PubSubEventKind kind, uint64_t conn) {
    for (uint32_t io : srv_->placement().ifid_threads()) {
        PubSubEvent* event = pubsub_new_event(kind);
        event->origin_io = self_->id();
        event->conn_id = conn;
        pubsub_post(io, event);
    }
}

void pubsub_home_hold(uint64_t conn, uint32_t owner) {
    auto& kept = pubsub_held_[conn];
    // Deliveries that still wait for room in the owner's inbox stay here too.
    PubSubOutbox& box = pubsub_outbox_for(owner);
    std::vector<PubSubDelivery> others;
    // An answer that waits in this outbox keeps its place among the deliveries that stay: `moved`
    // of those ahead of it leave without going to the owner first.
    size_t seen = 0, moved = 0;
    auto answer = box.answers.begin();
    for (PubSubDelivery& item : box.deliveries) {
        for (; answer != box.answers.end() && answer->behind == seen; ++answer)
            answer->behind -= moved;
        ++seen;
        if (item.conn == conn) {
            kept.push_back(std::move(item));
            ++moved;
        } else {
            others.push_back(std::move(item));
        }
    }
    for (; answer != box.answers.end(); ++answer) answer->behind -= std::min(answer->behind, moved);
    box.deliveries.swap(others);
    box.bytes = 0;
    for (const PubSubDelivery& item : box.deliveries) box.bytes += item.bytes();
    if (box.deliveries.empty())
        pubsub_call(srv_->pubsub_inbox(owner).leave(self_->id(), srv_->pubsub_room_limit()));
    pubsub_answers_follow(owner, box, 0);  // those that waited for nothing else
    PubSubEvent* held = pubsub_new_event(PubSubEventKind::SubscriberHeld);
    held->conn_id = conn;
    pubsub_post(owner, held);
}

void pubsub_home_release(uint64_t conn, bool live) {
    auto kept = pubsub_held_.extract(conn);
    if (kept.empty()) return;
    uint32_t io = 0;
    live = live && command_client_directory_find(conn, io);
    for (PubSubDelivery& item : kept.mapped()) {
        if (live) {
            PubSubOutbox& box = pubsub_outbox_for(io);
            box.bytes += item.bytes();
            box.deliveries.push_back(std::move(item));
        } else {
            pubsub_delivery_placed(*item.blob);
            pubsub_blob_unref(item.blob);
        }
    }
}

// A connection leaves. The request names what it may hold here, so nothing else is visited.
enum class PubSubNameKind : uint32_t { Channel, Shard, Pattern };  // PubSubEventItem::index

void pubsub_home_cleanup(const PubSubEvent& request) {
    pubsub_home_release(request.conn_id, false);
    for (const PubSubEventItem& item : request.items) {
        const auto kind = PubSubNameKind(item.index);
        if (kind == PubSubNameKind::Pattern)
            pubsub_home_remove_pattern(item.value, request.conn_id);
        else
            pubsub_home_remove_channel(item.value, request.conn_id, kind == PubSubNameKind::Shard);
    }
}

// The requests that remove a connection everywhere: to the home of each channel and to all homes
// for its patterns. Its own lists name them, with those of a SUBSCRIBE still under way: that one
// is ahead of the cleanup in the same inbox. While the connection is sealed for a move every
// home may keep deliveries for it, so every home is asked.
std::vector<PubSubEvent*> pubsub_cleanup_requests(const PubSubLocalConn& local, uint64_t conn,
                                                  PubSubEventKind kind) {
    std::vector<PubSubEvent*> events;
    std::vector<PubSubEvent*> homes(kMaxThreads);
    const auto home = [&](uint32_t io) -> PubSubEvent& {
        if (homes[io]) return *homes[io];
        PubSubEvent* event = pubsub_new_event(kind);
        event->origin_io = self_->id();
        event->target_io = io;
        event->conn_id = conn;
        events.push_back(event);
        return *(homes[io] = event);
    };
    const auto name = [&](const std::string& value, PubSubNameKind what) {
        const PubSubEventItem item{static_cast<uint32_t>(what), false, 0, value};
        if (what != PubSubNameKind::Pattern)
            home(pubsub_home_for(value)).items.push_back(item);
        else
            for (uint32_t io : srv_->placement().ifid_threads()) home(io).items.push_back(item);
    };
    for (const std::string& value : local.channels) name(value, PubSubNameKind::Channel);
    for (const std::string& value : local.shard_channels) name(value, PubSubNameKind::Shard);
    for (const std::string& value : local.patterns) name(value, PubSubNameKind::Pattern);
    if (const auto found = pubsub_pending_.find(conn);
        found != pubsub_pending_.end() && found->second.kind == PubSubPendingKind::Modify &&
        found->second.subscribe)
        for (const std::string& value : found->second.items)
            name(value, found->second.pattern ? PubSubNameKind::Pattern
                        : found->second.shard ? PubSubNameKind::Shard
                                              : PubSubNameKind::Channel);
    if (local.sealed || local.unsealed)
        for (uint32_t io : srv_->placement().ifid_threads()) home(io);
    return events;
}

// Appends one already-encoded frame to a subscriber.  RESP3 subscribers get the same bytes
// with the leading array byte swapped for the push byte, appended as two pieces so the payload
// is never copied a second time.
void pubsub_emit(Client* client, const char* p, size_t n, bool resp3) {
    static constexpr char kPush = '>';
    if (!output_admit_push(client, n)) return;
    auto pending_it =
        pubsub_pending_.empty() ? pubsub_pending_.end() : pubsub_pending_.find(client->id());
    if (pending_it != pubsub_pending_.end()) {
        // A subscription control is mid-flight on this connection: park the push behind it so
        // the acknowledgement it is waiting for still lands in the Redis-mandated order.
        auto& deferred = pending_it->second.deferred;
        try {
            const size_t start = deferred.bytes.size();
            deferred.append(*client, p, n);
            if (resp3) deferred.bytes[start] = kPush;
        } catch (const std::bad_alloc&) {
            client->fail_output();
            enqueue_serve(client);
            mark_active(client);
        }
        return;
    }
    // Append a complete frame at a frame boundary. A borrowed Op reply has a separate
    // header and body, so appending to its reply buffer could split that frame.
    // Client::append_oob seals the fill buffer into the segment queue when needed, so a
    // frame cannot jump ahead of already-staged bytes or overwrite a live direct-reply region.
    // WbEngine::defer_oob holds it behind earlier replies not yet staged, including its own
    // SSUBSCRIBE acknowledgement.
    // A parked blocking head is the latency-bounded exception.
    const bool deferred =
        resp3 ? wb_.defer_oob(*client, &kPush, 1, p + 1, n - 1) : wb_.defer_oob(*client, p, n);
    if (__builtin_expect(deferred, false)) {
        srv_->note_oob_frame_deferred();
    } else {
        const bool segmented =
            resp3 ? client->append_oob(&kPush, 1, p + 1, n - 1) : client->append_oob(p, n);
        if (__builtin_expect(segmented, false)) srv_->note_oob_frame_segmented();
    }
    enqueue_serve(client);
    mark_active(client);
}

// The bytes of a subscriber that still wait for its socket. One that is about to close sends nothing.
static uint64_t pubsub_unsent(const Client& client) {
    return client.closing() || client.dead() || client.output_failed()
               ? 0
               : client.staged_output_bytes();
}

// Once in a pass, before anything new is handed out: what the sockets have taken is room again.
uint32_t pubsub_serve_room() {
    const uint64_t pass = self_->sig().iterations;
    if (pubsub_room_.looked() == pass) return 0;
    const bool work = !pubsub_room_.empty();
    if (const uint64_t back = pubsub_room_.look(pass, wb_.turn_bytes(), pubsub_unsent))
        pubsub_return_room(self_->id(), back);
    return work;
}

void /* TOMO_TOOL_BIND pubsub_deliver_one */ pubsub_deliver_one(const PubSubDelivery& item) {
    auto local_it = pubsub_local_.find(item.conn);
    Client* client = local_it == pubsub_local_.end() ? nullptr : local_it->second.client;
    if (!client || client->closing() || client->dead()) return pubsub_room_.give_back(item.bytes());
    const bool resp3 = client->resp3();
    const PubSubBlob& blob = *item.blob;
    const auto sent = [&](size_t frame) {
        pubsub_room_.hold(local_it->second.room, *client, item.bytes(), frame, pubsub_unsent);
    };
    if (blob.frame.empty()) {  // encoding failed before publication
        client->fail_output();
        enqueue_serve(client);
        mark_active(client);
        return sent(0);
    }
    if (!item.is_pattern) {
        pubsub_emit(client, blob.frame.data(), blob.frame.size(), resp3);
        return sent(blob.frame.size());
    }
    // `pmessage` reuses the blob's channel+payload tail verbatim behind its own header.
    SmallBuf<128> head;
    if (resp3)
        reply_push_header(head, 4);
    else
        reply_array_header(head, 4);
    reply_bulk(head, Slice("pmessage", 8));
    reply_bulk(head, Slice(item.pattern.data(), item.pattern.size()));
    head.append(blob.frame.data() + blob.body_off, blob.frame.size() - blob.body_off);
    if (head.failed()) {
        client->fail_output();
        enqueue_serve(client);
        mark_active(client);
        return sent(0);
    }
    pubsub_emit(client, head.data(), head.size(), false);
    sent(head.size());
}

// The subscriber is on this IO or gone: a connection never moves with a delivery in flight.
void pubsub_deliver_batch(std::vector<PubSubDelivery>& items, size_t count) {
    for (size_t i = 0; i < count; i++) {
        pubsub_deliver_one(items[i]);
        pubsub_blob_unref(items[i].blob);
    }
    srv_->pubsub_deliveries_added(count);
    items.erase(items.begin(), items.begin() + count);
    pubsub_pass_pending_ = true;  // their room comes back later (pubsub_serve_room)
}

PubSubOutbox& pubsub_outbox_for(uint32_t io) {
    if (pubsub_outbox_.empty()) pubsub_outbox_.resize(kMaxThreads);  // first pub/sub use only
    PubSubOutbox& box = pubsub_outbox_[io];
    if (box.empty()) pubsub_outbox_dirty_.push_back(io);
    pubsub_pass_pending_ = true;
    return box;
}

// A home answers a SUBSCRIBE, an UNSUBSCRIBE, a RESET or the cleanup of a closed connection
// behind the deliveries it has queued for the connection's IO, and so in the order of the
// requests. Those wait in the outbox for the flush at the pass boundary, or longer for
// room at their destination. An answer posted at once overtook them: the connection got the
// acknowledgement first and the message of the channel it had left afterwards, which a RESP2
// connection that had left subscriber mode read as the reply to its next command. Everything a
// home sends to one IO about its subscribers is one sequence now, as the mailbox between the two
// already was. The answer waits for the deliveries queued before it and for no later one; with
// none queued it leaves at once, as before.
void pubsub_answer(uint32_t io, PubSubEvent* answer) {
    if (pubsub_outbox_.empty() || pubsub_outbox_[io].deliveries.empty()) {
        pubsub_post(io, answer);
        return;
    }
    PubSubOutbox& box = pubsub_outbox_[io];  // holds deliveries, so the flush will visit it
    box.answers.push_back({answer, box.deliveries.size()});
}

// `left` deliveries have gone from the front of an outbox to their IO: the answers that waited
// only for them follow.
void pubsub_answers_follow(uint32_t io, PubSubOutbox& box, size_t left) {
    size_t ready = 0;
    for (PubSubOutbox::Answer& answer : box.answers) {
        answer.behind -= std::min(answer.behind, left);
        if (!answer.behind) ready++;
    }
    for (size_t i = 0; i < ready; i++) pubsub_post(io, box.answers[i].event);
    box.answers.erase(box.answers.begin(), box.answers.begin() + ready);
}

void pubsub_queue_delivery(const PubSubRef& ref, PubSubBlob* blob, const std::string* pattern) {
    blob->refs.fetch_add(1, std::memory_order_relaxed);
    blob->unplaced++;
    PubSubDelivery item{blob, ref.conn, pattern ? *pattern : std::string(), pattern != nullptr};
    if (__builtin_expect(!pubsub_held_.empty(), false))
        if (const auto kept = pubsub_held_.find(ref.conn); kept != pubsub_held_.end()) {
            kept->second.push_back(std::move(item));
            return;
        }
    PubSubOutbox& box = pubsub_outbox_for(ref.io);
    box.bytes += item.bytes();
    box.deliveries.push_back(std::move(item));
}

// Every delivery of one publication has its place. Its publisher may see the reply now, or its
// chain go on: the flush sends both after the deliveries.
void pubsub_publication_placed(uint32_t io, const PubSubResult& result, PubSubEvent* link) {
    if (link) {
        if (!link->last_publication()) return;
        link->kind = PubSubEventKind::NotificationContinue;
        link->count = result.count;
        pubsub_outbox_for(io).links.push_back(link);
    } else if (result.conn_id) {
        pubsub_outbox_for(io).results.push_back(result);
    }
}

void pubsub_delivery_placed(PubSubBlob& blob) {
    if (--blob.unplaced == 0)
        pubsub_publication_placed(blob.origin_io, blob.result, std::exchange(blob.link, nullptr));
}

// The request of a chain is its own answer: it goes back when it has its place (see pubsub_drain_events).
uint64_t /* TOMO_TOOL_BIND pubsub_home_publish */ pubsub_home_publish(PubSubEvent& request) {
    PubSubEvent* const link = request.notification ? &request : nullptr;
    auto& index = request.shard ? pubsub_shard_channels_ : pubsub_channels_;
    auto exact = index.find(request.channel);
    const bool has_exact = exact != index.end();
    // Shard pub/sub is an exact-only namespace. Redis returns before its pattern walk too.
    const bool walk_patterns = !request.shard && !pubsub_patterns_.empty();
    PubSubResult result{request.conn_id, request.op_id, 0};
    if (has_exact || walk_patterns) {
        PubSubBlob* blob = pubsub_blob_new(request.channel, request.message, request.shard);
        if (has_exact)
            for (const PubSubRef& ref : exact->second.refs)
                pubsub_queue_delivery(ref, blob, nullptr);
        if (walk_patterns) {
            const Slice channel(request.channel.data(), request.channel.size());
            for (const auto& [pattern, members] : pubsub_patterns_) {
                if (!command_glob_match(Slice(pattern.data(), pattern.size()), channel)) continue;
                for (const PubSubRef& ref : members.refs)
                    pubsub_queue_delivery(ref, blob, &pattern);
            }
        }
        result.count = blob->unplaced;
        if (result.count) {
            blob->origin_io = request.origin_io;
            blob->result = result;
            blob->link = link;
        }
        pubsub_blob_unref(blob);  // drop the builder reference; zero receivers frees it right here
    }
    if (!result.count) pubsub_publication_placed(request.origin_io, result, link);
    return result.count;
}

// Hand over what the destination has room for. The rest keeps its order and waits here.
uint32_t pubsub_place_deliveries(uint32_t io, PubSubOutbox& box) {
    uint32_t work = 0;
    while (!box.deliveries.empty()) {
        uint64_t bytes;
        const size_t gone = pubsub_reserve_room(io, box, box.deliveries.size(), bytes);
        if (!gone) break;
        PubSubEvent* event = pubsub_new_event(PubSubEventKind::DeliveryBatch);
        event->origin_io = self_->id();
        event->target_io = io;
        event->bytes = bytes;
        box.bytes -= bytes;
        if (gone == box.deliveries.size()) {
            event->deliveries.swap(box.deliveries);
        } else {
            const auto end = box.deliveries.begin() + gone;
            event->deliveries.assign(std::make_move_iterator(box.deliveries.begin()),
                                     std::make_move_iterator(end));
            box.deliveries.erase(box.deliveries.begin(), end);
        }
        for (const PubSubDelivery& item : event->deliveries) pubsub_delivery_placed(*item.blob);
        srv_->pubsub_delivery_batch_posted();
        const size_t left = event->deliveries.size();
        pubsub_post(io, event);
        pubsub_answers_follow(io, box, left);
        work++;
    }
    return work;
}

// Flush this home's resolved fanout once per destination IO and pass. Each receiving
// owner appends the burst before serving its clients, allowing output coalescing.
uint32_t pubsub_flush_outboxes() {
    uint32_t work = 0;
    std::vector<uint32_t> dirty;
    dirty.swap(pubsub_outbox_dirty_);

    // Queue deliveries before any publish reply leaves this home. A publisher that waits
    // for its reply before publishing again cannot have a later message overtake the first
    // at a shared subscriber, even across channel homes. Posting into the ordered inbox is
    // sufficient; processing need not have finished. Pipelined publishing across different
    // homes has no cross-channel ordering guarantee; each home orders its own channel.
    for (uint32_t io : dirty) {
        PubSubOutbox& box = pubsub_outbox_[io];
        if (box.deliveries.empty()) continue;
        if (io != self_->id()) {
            work += pubsub_place_deliveries(io, box);
            continue;
        }
        // This worker's own subscribers get theirs without a mailbox. An event of a chain that comes behind
        // others was let go because these are in the mailboxes: so what lies in this one goes first. What
        // that lets go comes in the next round.
        const size_t left = box.deliveries.size();
        if (std::exchange(pubsub_links_gone_, false)) {
            work += pubsub_drain_events();
            if (!pubsub_arrived_.empty()) {  // some of it has to wait (pubsub_drain_events)
                pubsub_links_gone_ = true;
                continue;
            }
        }
        uint64_t bytes;
        const size_t gone = pubsub_reserve_room(io, box, left, bytes);
        if (!gone) continue;
        box.bytes -= bytes;
        for (size_t i = 0; i < gone; i++) pubsub_delivery_placed(*box.deliveries[i].blob);
        pubsub_deliver_batch(box.deliveries, gone);
        pubsub_answers_follow(io, box, gone);
        work++;
    }

    // PASS B -- publish replies, strictly after every delivery above is queued. Placing the last
    // delivery of a publication marked its publisher's outbox.
    dirty.insert(dirty.end(), pubsub_outbox_dirty_.begin(), pubsub_outbox_dirty_.end());
    pubsub_outbox_dirty_.clear();
    for (uint32_t io : dirty) {
        PubSubOutbox& box = pubsub_outbox_[io];
        for (PubSubEvent* link : box.links) {
            // Not before: from here on another home may let events go that come behind this unit.
            if (const auto& chain = link->notification; !--chain->unplaced && chain->gone)
                pubsub_unit_over(chain);
            pubsub_post(io, link);
        }
        work += box.links.size();
        box.links.clear();
        if (!box.results.empty()) {
            work++;
            if (io == self_->id()) {
                for (const PubSubResult& result : box.results) pubsub_finish_publish(result);
                box.results.clear();
            } else {
                PubSubEvent* event = pubsub_new_event(PubSubEventKind::DeliveryBatch);
                event->origin_io = self_->id();
                event->target_io = io;
                event->results.swap(box.results);
                pubsub_post(io, event);
            }
        }
        if (!box.deliveries.empty()) pubsub_outbox_dirty_.push_back(io);  // still no room
    }
    return work;
}

void pubsub_handle_delivery_batch(PubSubEvent& event) {
    pubsub_deliver_batch(event.deliveries, event.deliveries.size());
    event.bytes = 0;  // the subscribers hold them now
    for (const PubSubResult& result : event.results) pubsub_finish_publish(result);
}

// ---- keyspace events in order (docs/design/keyspace-events.md) -----------------------------------------
// A chain holds the events of one unit. Its coordinator posts them link by link to the homes of their channels:
// those for one home at once, the next one for another home when they have their place at the subscribers.
// All events of a channel go through its home anyway, so there they get their order: the home holds a link
// back until every unit ahead has ended or has gone through here. So every subscriber gets its part of a
// chain in this order, and behind its part of whatever the chain comes behind.

// Has every unit ahead of this chain ended, or gone through `home`? If not, the chain now waits at one that
// has not, and comes back to this worker when that one moves (pubsub_notification_release). Nobody is ever
// `at` kEnded and still ahead, so with that name for the home the question is whether all have ended.
bool pubsub_notification_follows(const std::shared_ptr<PubSubNotificationChain>& chain,
                                 uint32_t home) {
    if (!chain->turn) return true;
    chain->waits_at = self_->id();
    auto& after = chain->turn.place()->after;
    for (size_t i = 0; i < after.size();) {
        const uint32_t at = after[i]->at();
        if (at == NotifyPlace::kEnded)
            after.erase(i);
        else if (at == home)
            ++i;
        else if (after[i]->wait(at, chain)) {
            chain->held_by = after[i].get();
            return false;  // if not, it has just moved: look again
        }
    }
    return true;
}

// The coordinator's bound is its backlog, at which it stops parsing writes. From there on the links that
// nobody ahead holds back may have the output of one subscriber under way together. They end whatever
// happens to the others. One that waits for a unit ahead does not count: that unit can wait for this room.
bool pubsub_notification_counts(const PubSubNotificationChain& chain, uint32_t home) const {
    if (!notify_backlog_full()) return false;
    if (chain.turn)
        for (size_t i = 0; i < chain.turn.place()->after.size(); ++i)
            if (const uint32_t at = chain.turn.place()->after[i]->at();
                at != NotifyPlace::kEnded && at != home)
                return false;
    return true;
}
uint64_t pubsub_notification_bytes(const PubSubNotificationChain& chain) const {
    const PubSubNotificationItem& item = chain.items.at(chain.index);
    return chain.counted ? sizeof(PubSubDelivery) + item.channel.size() + item.message.size() : 0;
}
bool pubsub_notification_room(uint64_t bytes) const {
    const uint64_t limit = srv_->pubsub_hard_limit(),
                   going = srv_->notify_going(self_->id()).load(std::memory_order_relaxed);
    return !bytes || !limit || !going || going + bytes <= limit;
}

// The coordinator: post what may be posted now.
void pubsub_notification_send(const std::shared_ptr<PubSubNotificationChain>& chain) {
    while (chain->index < chain->links()) {
        const bool stage = chain->tracking_stage();
        const uint32_t home =
            stage ? NotifyPlace::kEnded : pubsub_home_for(chain->items[chain->index].channel);
        if (chain->under_way && home != chain->home) return;
        // A stage goes to several workers at once, so everything ahead has to have ended.
        if (stage && !pubsub_notification_follows(chain, home)) return pubsub_hold(*chain);
        if (!chain->under_way) {
            chain->home = home;
            chain->counted = !stage && pubsub_notification_counts(*chain, home);
        }
        const uint64_t bytes = stage ? 0 : pubsub_notification_bytes(*chain);
        if (stage) {
            strict_tracking_send(chain);
        } else if (!pubsub_notification_room(bytes)) {
            if (!chain->under_way) pubsub_chains_held_.push(chain);
            return;
        } else if (!pubsub_notification_post(chain)) {
            // No memory. Try again at the pass boundary, unless a link under way brings it back anyway.
            chain->waits_at = self_->id();
            if (!chain->under_way) pubsub_chains_released_.push(chain);
            pubsub_pass_pending_ = pubsub_no_memory_ = true;
            return;
        }
        chain->sent_bytes += bytes;
        notify_going_add(bytes);
        ++chain->under_way;
        ++chain->index;
    }
    if (chain->under_way) return;
    // The home of its last link ends a unit. One without events, a message and a stage are ended here.
    if (chain->completed || !chain->links()) {
        if (!pubsub_notification_follows(chain, NotifyPlace::kEnded)) return pubsub_hold(*chain);
        if (!chain->completed)
            pubsub_notification_release(chain->turn.place()->move(NotifyPlace::kEnded));
    }
    notify_backlog_release(chain->bytes);
    if (chain->completed) chain->completed(chain->completion);
}

bool pubsub_notification_post(const std::shared_ptr<PubSubNotificationChain>& chain) {
    PubSubNotificationItem& item = chain->items[chain->index];
    PubSubEvent* request = nullptr;
    try {
        request = pubsub_new_event(PubSubEventKind::NotificationRequest);
        request->origin_io = chain->coordinator_io;
        request->op_id = chain->index;
        request->channel = std::move(item.channel);
        request->message = std::move(item.message);
        request->shard = item.shard;
        request->notification = chain;
        // One request and one answer for a run at the same home. Keep individual requests
        // for explicit replies, tracking stages and links counted against output room.
        uint32_t end = chain->index + 1;
        if (!chain->counted && !chain->completed && !item.reply)
            while (end < chain->items.size() && !chain->items[end].reply &&
                   pubsub_home_for(chain->items[end].channel) == chain->home)
                ++end;
        request->publications = end - chain->index;
        pubsub_post(chain->home, request);
        chain->index = end - 1;
        return true;
    } catch (const std::bad_alloc&) {
        if (request) {
            item.channel = std::move(request->channel);
            item.message = std::move(request->message);
            pubsub_delete_event(request);
        }
        return false;
    }
}

void pubsub_notification_enqueue(std::shared_ptr<PubSubNotificationChain> chain) {
    if (!chain || (!chain->links() && !chain->turn)) return;
    chain->coordinator_io = self_->id();
    chain->server = srv_;
    if (chain->turn) chain->turn.place()->retired.store(true, std::memory_order_relaxed);
    notify_backlog_add(chain->bytes);
    pubsub_notification_send(chain);
}

// One link has its place. Those under way together finish in any order.
void pubsub_notification_continue(PubSubEvent& event) {
    const std::shared_ptr<PubSubNotificationChain> chain = std::move(event.notification);
    if (!chain || !chain->under_way) std::abort();
    if (!chain->tracking_stage())
        if (Op* reply = chain->items.at(event.op_id).reply) reply_int(reply->sink(), event.count);
    if (--chain->under_way) return;
    notify_going_add(-std::exchange(chain->sent_bytes, 0));
    while (pubsub_chains_held_.first &&
           pubsub_notification_room(pubsub_notification_bytes(*pubsub_chains_held_.first)))
        pubsub_notification_send(pubsub_chains_held_.pop());
    pubsub_notification_send(chain);
}

// The home: a link has come. The chain keeps it now, and not the other way round.
void pubsub_link_arrived(PubSubEvent& link) {
    const std::shared_ptr<PubSubNotificationChain> chain = std::move(link.notification);
    const bool first = !chain->arrived;
    (first ? chain->arrived : chain->arrived_last->next) = &link;
    chain->arrived_last = &link;
    if (first) pubsub_links_go(chain);
}
void pubsub_links_go(const std::shared_ptr<PubSubNotificationChain>& chain) {
    while (PubSubEvent* const link = chain->arrived) {
        if (!pubsub_notification_follows(chain, self_->id())) return pubsub_hold(*chain);
        chain->arrived = std::exchange(link->next, nullptr);
        ++chain->unplaced;
        pubsub_links_gone_ = true;
        const uint32_t publications = link->publications;
        if (chain->turn && !chain->completed && link->op_id + publications == chain->items.size()) {
            chain->gone = true;
            pubsub_notification_release(
                chain->turn.place()->move(self_->id()));  // they look after this step
        }
        link->notification = chain;
        pubsub_home_publish(*link);
        for (uint32_t i = 1; i < publications; ++i) {
            auto& item = chain->items[link->op_id + i];
            link->channel = std::move(item.channel);
            link->message = std::move(item.message);
            link->shard = item.shard;
            pubsub_home_publish(*link);
        }
    }
}
// All links have their place. The unit ends when all that it comes behind has ended.
void pubsub_unit_over(const std::shared_ptr<PubSubNotificationChain>& chain) {
    if (!pubsub_notification_follows(chain, NotifyPlace::kEnded)) return pubsub_hold(*chain);
    pubsub_notification_release(chain->turn.place()->move(NotifyPlace::kEnded));
}

// What this worker holds back. It stays on its coordinator's account, which bounds it (notify_backlog_full).
// A unit ahead always ends when it goes away. It can only be late: a slow command runs before it in its
// connection, so it has not retired, or some worker stands in one pass, with a script for example. Nothing may
// make others wait longer than a script may (busy-reply-threshold). This is looked at once in that time, and a
// late unit then counts as ended. Its own events come when its worker gets to them, and their order is open.
// A line of units that move is no reason, however long it is.
void pubsub_hold(PubSubNotificationChain& chain) {
    // The clock of the pass runs only while there is a timer.
    chain.held_since = pubsub_holds_due_ ? cached_now_ms_ : now_ns() / 1000000;
    chain.held_prev = std::exchange(pubsub_holds_last_, &chain);
    (chain.held_prev ? chain.held_prev->held_next : pubsub_holds_first_) = &chain;
    const int64_t limit = srv_->script_time_limit(self_->id());
    const uint64_t due = chain.held_since + limit;
    if (limit <= 0 || (pubsub_holds_due_ && pubsub_holds_due_ <= due)) return;
    try {
        if (!pubsub_holds_due_) {
            pubsub_passes_.resize(srv_->nthreads());
            append_client_timer(
                DeferredTimer{nullptr, 0, due, 0, {}, DeferredTimerKind::EventHeld});
            pubsub_worker_stands();
        }
        for (DeferredTimer& timer : deferred_timers_)  // the limit has been lowered
            if (timer.kind == DeferredTimerKind::EventHeld) timer.deadline_ms = due;
        pubsub_holds_due_ = due;
        timers_due_ms_ = 0;
    } catch (const std::bad_alloc&) {
        // The next one that has to wait tries again.
    }
}
void pubsub_unhold(PubSubNotificationChain& chain) {
    if (!std::exchange(chain.held_since, 0)) return;
    (chain.held_prev ? chain.held_prev->held_next : pubsub_holds_first_) = chain.held_next;
    (chain.held_next ? chain.held_next->held_prev : pubsub_holds_last_) = chain.held_prev;
    chain.held_prev = chain.held_next = nullptr;
}
// Is some worker awake and still in the pass in which the last look found it?
bool pubsub_worker_stands() {
    bool stands = false;
    for (uint32_t tid = 0; tid < pubsub_passes_.size(); ++tid) {
        const uint64_t pass = srv_->asleep(tid) ? 0 : srv_->thread(tid).sig().iterations;
        stands |= std::exchange(pubsub_passes_[tid], pass) == pass && pass;
    }
    return stands;
}
// Returns when to look again, or 0 if nothing is held.
uint64_t pubsub_give_up(uint64_t now_ms) {
    const uint64_t limit = std::max<int64_t>(srv_->script_time_limit(self_->id()), 0);
    if (!limit || !pubsub_holds_first_) return 0;
    const bool stands = pubsub_worker_stands();
    for (auto *chain = pubsub_holds_first_, *next = chain;
         chain && chain->held_since + limit <= now_ms; chain = next) {
        next = chain->held_next;
        if (!stands && chain->held_by->retired.load(std::memory_order_relaxed)) continue;
        pubsub_unhold(*chain);
        pubsub_notification_release(chain->held_by->move(NotifyPlace::kEnded));
    }
    return pubsub_holds_first_ ? now_ms + limit : 0;
}

// A unit has moved on, and these chains waited for it. This also runs while a unit is dropped, so it must
// not need memory.
void pubsub_notification_release(std::shared_ptr<PubSubNotificationChain> chains) {
    while (chains) {
        std::shared_ptr<PubSubNotificationChain> next = std::move(chains->next);
        pubsub_chains_released_.push(std::exchange(chains, std::move(next)));
        pubsub_pass_pending_ = true;
    }
}
void pubsub_notification_go_on(const std::shared_ptr<PubSubNotificationChain>& chain) {
    pubsub_unhold(*chain);
    if (chain->arrived)
        pubsub_links_go(chain);
    else if (chain->gone)
        pubsub_unit_over(chain);
    else
        pubsub_notification_send(chain);
}

// Nobody else holds a chain that waits. It goes on where it has begun to wait, mostly here. What goes to
// another worker goes in one mail. Each chain that goes can let the next one go, and this follows the line.
// A slow command can have held up the events of many others, so not for more than one long step, or twice
// as many as have come meanwhile: everything new joins the line, and it has to get shorter.
uint32_t pubsub_notification_resume(uint32_t come) {
    PubSubChainList away;
    uint32_t work = 0;
    uint64_t start = 0;
    while (pubsub_chains_released_.first && !pubsub_no_memory_) {
        if (!(++work % 16) && work > 2 * come) {
            const uint64_t now = now_ns();
            if (!start) start = now;
            if (slices::threshold && now - start > slices::threshold) break;
        }
        auto chain = pubsub_chains_released_.pop();
        if (chain->waits_at == self_->id())
            pubsub_notification_go_on(chain);
        else
            away.push(std::move(chain));
    }
    while (away.first) {
        const uint32_t io = away.first->waits_at;
        PubSubChainList same, others;
        while (away.first) {
            auto chain = away.pop();
            (chain->waits_at == io ? same : others).push(std::move(chain));
        }
        away = std::move(others);
        PubSubEvent* event = nullptr;
        try {
            event = pubsub_new_event(PubSubEventKind::NotificationEnqueue);
            event->notification = std::move(same.first);
            pubsub_post(io, event);
        } catch (const std::bad_alloc&) {
            if (event) {
                same.first = std::move(event->notification);
                pubsub_delete_event(event);
            }
            while (same.first) pubsub_chains_released_.push(same.pop());
            pubsub_pass_pending_ = pubsub_no_memory_ = true;
        }
    }
    return work;
}

// Handle a borrowed mailbox request on its channel/pattern home IO. Only that home
// mutates its indexes; connection identities cross threads without Client pointers.
// Transfer newly built result events through pubsub_post; notification continuations
// follow flushed deliveries so the coordinator cannot reorder links, and the answer to a
// subscription change or RESET follows the deliveries queued for its IO (pubsub_answer).
// pubsub_handle_event routes only the eight request kinds here; any other kind aborts.
// Container/event allocation exceptions propagate; pubsub_post may spin for
// the burst wake marker when its client channel is full.
void pubsub_handle_home_request(PubSubEvent& event) {
    const PubSubRef ref{event.origin_io, event.conn_id};
    switch (event.kind) {
        case PubSubEventKind::ModifyRequest: {
            if (event.rebind) {
                if (event.op_id) pubsub_begin_rehome_epoch(event.op_id);
                for (const PubSubEventItem& item : event.items) {
                    if (event.op_id && event.subscribe) {
                        if (event.pattern)
                            pubsub_home_ensure_pattern(item.value, event.conn_id);
                        else
                            pubsub_home_ensure_channel(item.value, event.conn_id, event.shard);
                    } else if (event.pattern) {
                        pubsub_home_rebind_pattern(item.value, event.conn_id);
                    } else {
                        pubsub_home_rebind_channel(item.value, event.conn_id, event.shard);
                    }
                }
                break;
            }
            PubSubEvent* result = pubsub_new_event(PubSubEventKind::ModifyResult);
            result->conn_id = event.conn_id;
            result->op_id = event.op_id;
            result->pattern = event.pattern;
            result->shard = event.shard;
            result->subscribe = event.subscribe;
            result->items = event.items;
            for (PubSubEventItem& item : result->items) {
                item.changed =
                    event.pattern
                        ? (event.subscribe ? pubsub_home_add_pattern(item.value, ref)
                                           : pubsub_home_remove_pattern(item.value, ref.conn))
                        : (event.subscribe
                               ? pubsub_home_add_channel(item.value, ref, event.shard)
                               : pubsub_home_remove_channel(item.value, ref.conn, event.shard));
            }
            pubsub_answer(event.origin_io, result);
            break;
        }
        case PubSubEventKind::PublishRequest:
            pubsub_home_publish(event);
            break;
        case PubSubEventKind::NotificationRequest:
            // This home's deliveries must reach their owners BEFORE the coordinator sends anything
            // to another home, or two homes could race the same subscriber out of order. The
            // flush at the pass boundary sends the continuation once they have their place.
            pubsub_link_arrived(event);
            break;
        case PubSubEventKind::ChannelsRequest: {
            PubSubEvent* result = pubsub_new_event(PubSubEventKind::ChannelsResult);
            result->conn_id = event.conn_id;
            result->op_id = event.op_id;
            const bool filtered = event.pattern;
            const auto& index = event.shard ? pubsub_shard_channels_ : pubsub_channels_;
            for (const auto& item : index) {
                if (filtered &&
                    !command_glob_match(Slice(event.pattern_text.data(), event.pattern_text.size()),
                                        Slice(item.first.data(), item.first.size())))
                    continue;
                result->items.push_back(PubSubEventItem{0, false, 0, item.first});
            }
            pubsub_post(event.origin_io, result);
            break;
        }
        case PubSubEventKind::NumsubRequest: {
            PubSubEvent* result = pubsub_new_event(PubSubEventKind::NumsubResult);
            result->conn_id = event.conn_id;
            result->op_id = event.op_id;
            result->items = event.items;
            const auto& index = event.shard ? pubsub_shard_channels_ : pubsub_channels_;
            for (PubSubEventItem& item : result->items) {
                auto found = index.find(item.value);
                item.count = found == index.end() ? 0 : found->second.refs.size();
            }
            pubsub_post(event.origin_io, result);
            break;
        }
        case PubSubEventKind::NumpatRequest: {
            PubSubEvent* result = pubsub_new_event(PubSubEventKind::NumpatResult);
            result->conn_id = event.conn_id;
            result->op_id = event.op_id;
            // Distinct patterns, not subscriptions. Every home holds them all.
            result->count = pubsub_patterns_.size();
            pubsub_post(event.origin_io, result);
            break;
        }
        case PubSubEventKind::ResetRequest: {
            pubsub_home_cleanup(event);
            PubSubEvent* result = pubsub_new_event(PubSubEventKind::ResetResult);
            result->conn_id = event.conn_id;
            result->op_id = event.op_id;
            pubsub_answer(event.origin_io, result);
            break;
        }
        case PubSubEventKind::CleanupRequest: {
            pubsub_home_cleanup(event);
            PubSubEvent* result = pubsub_new_event(PubSubEventKind::CleanupResult);
            result->conn_id = event.conn_id;
            // Behind an answer that still waits for the same connection: its IO counts the
            // subscriptions of that answer before the cleanup takes them all off again.
            pubsub_answer(event.origin_io, result);
            break;
        }
        default:
            std::abort();
    }
}

void pubsub_account_local_change(PubSubLocalConn& local, bool pattern, bool shard, bool subscribe,
                                 const std::string& value) {
    auto& values = shard ? local.shard_channels : (pattern ? local.patterns : local.channels);
    if (subscribe) {
        if (auto [it, added] = values.insert(value); added) {
            local.name_storage += client_storage::heap(*it);
            srv_->pubsub_names_added(pubsub_local_name_bytes(*it));
            srv_->pubsub_subscription_added(pattern, shard);
        }
    } else if (auto it = values.find(value); it != values.end()) {
        local.name_storage -= client_storage::heap(*it);
        srv_->pubsub_names_removed(pubsub_local_name_bytes(*it));
        values.erase(it);
        srv_->pubsub_subscription_removed(pattern, shard);
    }
    if (local.client)
        command_client_set_subscriptions(local.client, static_cast<uint32_t>(local.channels.size()),
                                         static_cast<uint32_t>(local.patterns.size()),
                                         static_cast<uint32_t>(local.shard_channels.size()));
}

static uint64_t pubsub_subscription_count(const PubSubLocalConn& local) {
    return local.channels.size() + local.patterns.size();
}

static uint64_t pubsub_shard_subscription_count(const PubSubLocalConn& local) {
    return local.shard_channels.size();
}

static uint64_t pubsub_total_subscription_count(const PubSubLocalConn& local) {
    return pubsub_subscription_count(local) + pubsub_shard_subscription_count(local);
}

void pubsub_append_ack(Op::Sink& sink, bool pattern, bool shard, bool subscribe,
                       const std::string* value, uint64_t count, bool resp3) {
    const char* label = nullptr;
    uint32_t label_len = 0;
    if (shard) {
        label = subscribe ? "ssubscribe" : "sunsubscribe";
        label_len = subscribe ? 10 : 12;
    } else if (pattern) {
        label = subscribe ? "psubscribe" : "punsubscribe";
        label_len = subscribe ? 10 : 12;
    } else {
        label = subscribe ? "subscribe" : "unsubscribe";
        label_len = subscribe ? 9 : 11;
    }
    if (resp3)
        reply_push_header(sink, 3);
    else
        reply_array_header(sink, 3);
    reply_bulk(sink, Slice(label, label_len));
    if (value)
        reply_bulk(sink, Slice(value->data(), value->size()));
    else
        reply_null(sink, resp3);
    reply_int(sink, static_cast<long long>(count));
}

void pubsub_clear_local_subscriptions(PubSubLocalConn& local) {
    for (size_t i = 0; i < local.channels.size(); i++) srv_->pubsub_subscription_removed(false);
    for (size_t i = 0; i < local.patterns.size(); i++) srv_->pubsub_subscription_removed(true);
    for (size_t i = 0; i < local.shard_channels.size(); i++)
        srv_->pubsub_subscription_removed(false, true);
    for (const auto* names : {&local.channels, &local.patterns, &local.shard_channels})
        for (const std::string& name : *names)
            srv_->pubsub_names_removed(pubsub_local_name_bytes(name));
    local.channels.clear();
    local.patterns.clear();
    local.shard_channels.clear();
    local.name_storage = 0;
    if (local.client) command_client_set_subscriptions(local.client, 0, 0, 0);
    if (local.client) local.client->set_subscriber_mode(false);
}

// Finish a fully collected command on its connection IO owner. The caller establishes
// remaining == 0 and keeps the client/ROB or EXEC child alive. Assemble acknowledgements
// and deferred pushes in protocol order, release-store Done, then remove pending state.
// Absent pending/local entries return harmlessly; zero local pending count aborts.
// Allocation exceptions are not recovered here; serving/completion continues through
// the IO FIFO or the borrowed EXEC coordinator after this method returns.
void pubsub_finish_pending(uint64_t conn_id) {
    auto pending_it = pubsub_pending_.find(conn_id);
    auto local_it = pubsub_local_.find(conn_id);
    if (pending_it == pubsub_pending_.end() || local_it == pubsub_local_.end()) return;
    PubSubPending& pending = pending_it->second;
    PubSubLocalConn& local = local_it->second;
    Client* client = local.client;
    Op& op = pending.exec_child ? *pending.exec_child : client->rob().at(pending.op_id);

    // Subscription confirmations are pushes, including their RESP2 carriage.
    // CLIENT REPLY has already consumed SKIP; it cannot discard these frames.
    if (pending.kind == PubSubPendingKind::Modify) op.clear_reply_skip();

    // Publications are independent frames. Suppression may discard only the command reply, and the reply of a transaction
    // is one frame, which none can stand in: they follow it.
    pending.deferred.release(*client);
    if ((pending.exec_child || op.reply_skip()) && !pending.deferred.bytes.empty()) {
        wb_.defer_oob(*client, pending.deferred.bytes.data(), pending.deferred.bytes.size());
        pending.deferred.bytes.clear();
    }
    if (!pending.exec_child && !op.reply_skip() &&
        (pending.kind == PubSubPendingKind::Reset ||
         (pending.kind == PubSubPendingKind::Modify && !pending.subscribe)))
        wb_.take_oob(*client, op);
    auto sink = op.sink();
    switch (pending.kind) {
        case PubSubPendingKind::Modify:
            if (!pending.subscribe && !pending.deferred.bytes.empty())
                sink.append(pending.deferred.bytes.data(), pending.deferred.bytes.size());
            for (const std::string& item : pending.items) {
                pubsub_account_local_change(local, pending.pattern, pending.shard,
                                            pending.subscribe, item);
                pubsub_append_ack(sink, pending.pattern, pending.shard, pending.subscribe, &item,
                                  pending.shard ? pubsub_shard_subscription_count(local)
                                                : pubsub_subscription_count(local),
                                  op.resp3());
            }
            if (pending.subscribe && !pending.deferred.bytes.empty())
                sink.append(pending.deferred.bytes.data(), pending.deferred.bytes.size());
            client->set_subscriber_mode(pubsub_total_subscription_count(local) != 0);
            break;
        case PubSubPendingKind::Publish:
            reply_int(sink, static_cast<long long>(pending.count));
            break;
        case PubSubPendingKind::Channels:
            std::sort(pending.channels.begin(), pending.channels.end());
            pending.channels.erase(std::unique(pending.channels.begin(), pending.channels.end()),
                                   pending.channels.end());
            reply_array_header(sink, pending.channels.size());
            for (const std::string& channel : pending.channels)
                reply_bulk(sink, Slice(channel.data(), channel.size()));
            break;
        case PubSubPendingKind::Numsub:
            reply_array_header(sink, pending.items.size() * 2);
            for (size_t i = 0; i < pending.items.size(); i++) {
                reply_bulk(sink, Slice(pending.items[i].data(), pending.items[i].size()));
                reply_int(sink, static_cast<long long>(pending.counts[i]));
            }
            break;
        case PubSubPendingKind::Numpat:
            reply_int(sink, static_cast<long long>(pending.count));
            break;
        case PubSubPendingKind::Reset:
            if (!pending.deferred.bytes.empty())
                sink.append(pending.deferred.bytes.data(), pending.deferred.bytes.size());
            pubsub_clear_local_subscriptions(local);
            command_set_local_context(client, self_);
            op.spec->handler(srv_->shard(0), op);
            command_set_local_context(nullptr, nullptr);
            break;
    }

    if (pending.kind != PubSubPendingKind::Modify && pending.kind != PubSubPendingKind::Reset &&
        !pending.deferred.bytes.empty())
        sink.append(pending.deferred.bytes.data(), pending.deferred.bytes.size());
    void* exec_state = pending.exec_state;
    op.state.store(OpState::Done, std::memory_order_release);
    if (!exec_state) {
        enqueue_serve(client);
        mark_active(client);
    }
    if (!local.pending) std::abort();
    local.pending--;
    srv_->pubsub_pending_finished();
    pubsub_pending_.erase(pending_it);
    if (!client->closing() && !local.pending && local.channels.empty() && local.patterns.empty() &&
        local.shard_channels.empty() && !local.cleanup_started)
        pubsub_local_.erase(local_it);
    if (exec_state) multi_io_child_completed(exec_state);
}

void pubsub_finish_publish(const PubSubResult& result) {
    auto local_it = pubsub_local_.find(result.conn_id);
    if (local_it == pubsub_local_.end()) return;
    PubSubLocalConn& local = local_it->second;
    Client* client = local.client;
    if (!client || !local.pending) return;

    Op& op = client->rob().at(result.op_id);
    reply_int(op.sink(), static_cast<long long>(result.count));
    op.state.store(OpState::Done, std::memory_order_release);
    enqueue_serve(client);
    mark_active(client);
    local.pending--;
    // Completion, not retirement, ends the relaxed publish suffix wait. This
    // callback already queues/activates the client for buffered input in this pass.
    if (!local.pending) client->barrier_release(BarrierOwner::Publish);
    srv_->pubsub_pending_finished();
    if (!client->closing() && !local.pending && local.channels.empty() && local.patterns.empty() &&
        local.shard_channels.empty() && !local.cleanup_started)
        pubsub_local_.erase(local_it);
}

void pubsub_handle_result(PubSubEvent& event) {
    auto pending_it = pubsub_pending_.find(event.conn_id);
    if (pending_it == pubsub_pending_.end() || pending_it->second.op_id != event.op_id) return;
    PubSubPending& pending = pending_it->second;
    switch (event.kind) {
        case PubSubEventKind::ModifyResult:
            for (const PubSubEventItem& item : event.items)
                if (item.index < pending.changes.size() && pending.changes[item.index] < 0)
                    pending.changes[item.index] = item.changed ? 1 : 0;
            break;
        case PubSubEventKind::ChannelsResult:
            for (const PubSubEventItem& item : event.items) pending.channels.push_back(item.value);
            break;
        case PubSubEventKind::NumsubResult:
            for (const PubSubEventItem& item : event.items)
                if (item.index < pending.counts.size()) pending.counts[item.index] = item.count;
            break;
        case PubSubEventKind::NumpatResult:
            pending.count = event.count;
            break;
        case PubSubEventKind::ResetResult:
            break;
        default:
            std::abort();
    }
    if (!pending.remaining) std::abort();
    if (--pending.remaining == 0) pubsub_finish_pending(event.conn_id);
}

void pubsub_handle_cleanup_result(PubSubEvent& event) {
    auto it = pubsub_local_.find(event.conn_id);
    if (it == pubsub_local_.end() || !it->second.cleanup_started || !it->second.cleanup_remaining)
        return;
    PubSubLocalConn& local = it->second;
    if (--local.cleanup_remaining == 0) {
        pubsub_clear_local_subscriptions(local);
        local.cleanup_done = true;
        if (local.client && !local.client->dead()) mark_active(local.client);
    }
}

void pubsub_handle_acl_event(PubSubEvent& event) {
    acl_forget_held(event.acl_user_index);
    const auto* permissions = static_cast<const AclPerm*>(event.acl_permissions);
    const bool kill_all = event.kind == PubSubEventKind::AclUserDeleted;
    std::vector<Client*> targets;
    for (Client* client : self_->clients()) {
        if (!client || client->dead() || client->closing() ||
            client->acl_user_idx() != event.acl_user_index)
            continue;
        bool subscribed = false;
        bool violating = kill_all;
        auto found = pubsub_local_.find(client->id());
        if (found != pubsub_local_.end()) {
            const PubSubLocalConn& local = found->second;
            subscribed = pubsub_total_subscription_count(local) != 0;
            if (!kill_all && permissions) {
                for (const std::string& pattern : local.patterns) {
                    const Slice value(pattern.data(), static_cast<uint32_t>(pattern.size()));
                    violating |= !acl_channel_allowed_any(*permissions, value, true);
                }
                for (const std::string& channel : local.channels) {
                    const Slice value(channel.data(), static_cast<uint32_t>(channel.size()));
                    violating |= !acl_channel_allowed_any(*permissions, value, false);
                }
                for (const std::string& channel : local.shard_channels) {
                    const Slice value(channel.data(), static_cast<uint32_t>(channel.size()));
                    violating |= !acl_channel_allowed_any(*permissions, value, false);
                }
            }
        }
        // A SUBSCRIBE that its homes still answer was admitted under the old rules. Redis has
        // finished it by now, so it counts like the subscriptions above.
        const auto pending = pubsub_pending_.find(client->id());
        if (pending != pubsub_pending_.end() && pending->second.kind == PubSubPendingKind::Modify &&
            pending->second.subscribe && !pending->second.items.empty()) {
            subscribed = true;
            if (!kill_all && permissions)
                for (const std::string& name : pending->second.items)
                    violating |= !acl_channel_allowed_any(
                        *permissions, Slice(name.data(), static_cast<uint32_t>(name.size())),
                        pending->second.pattern);
        }
        if (!violating) continue;
        // Whoever ends its own connection by ACL gets the reply first, as with CLIENT KILL.
        if (client == acl_caller_)
            acl_caller_ended_ = true;
        else
            targets.push_back(client);
        if (subscribed) srv_->acl_pubsub_client_killed();
    }
    for (Client* client : targets) close_client(client);
    srv_->client_scan_end();
    if (kill_all) srv_->acl_kill_broadcast_finished();
}

void acl_broadcast_user_change(uint32_t user_index, const AclPerm* permissions, bool deleted) {
    srv_->client_scan_begin(srv_->placement().ifid_threads().size());
    if (deleted) srv_->acl_kill_broadcast_started(srv_->placement().ifid_threads().size());
    for (uint32_t io : srv_->placement().ifid_threads()) {
        PubSubEvent* event = pubsub_new_event(deleted ? PubSubEventKind::AclUserDeleted
                                                      : PubSubEventKind::AclPermissionsChanged);
        event->acl_user_index = user_index;
        if (permissions) Server::acl_retain_event(permissions);
        event->acl_permissions = permissions;
        pubsub_post(io, event);
    }
    // Remote IOs are woken through their client-in channel. The local event has no wake
    // marker, so consume it before returning or a same-IO client can retain revoked access.
    pubsub_drain_events();
}

void pubsub_handle_event(PubSubEvent& event) {
    if (climon_handle_event(event)) return;
    switch (event.kind) {
        case PubSubEventKind::NotificationEnqueue:
            while (const auto chain = std::move(event.notification)) {
                event.notification = std::move(chain->next);
                if (chain->coordinator_io == UINT32_MAX)
                    pubsub_notification_enqueue(chain);
                else
                    pubsub_notification_go_on(chain);
            }
            break;
        case PubSubEventKind::NotificationContinue:
            pubsub_notification_continue(event);
            break;
        case PubSubEventKind::ModifyRequest:
        case PubSubEventKind::PublishRequest:
        case PubSubEventKind::NotificationRequest:
        case PubSubEventKind::ChannelsRequest:
        case PubSubEventKind::NumsubRequest:
        case PubSubEventKind::NumpatRequest:
        case PubSubEventKind::ResetRequest:
        case PubSubEventKind::CleanupRequest:
            pubsub_handle_home_request(event);
            break;
        case PubSubEventKind::AclPermissionsChanged:
        case PubSubEventKind::AclUserDeleted:
            pubsub_handle_acl_event(event);
            break;
        case PubSubEventKind::DeliveryBatch:
            pubsub_handle_delivery_batch(event);
            break;
        case PubSubEventKind::CleanupResult:
            pubsub_handle_cleanup_result(event);
            break;
        case PubSubEventKind::SubscriberHold:
            pubsub_home_hold(event.conn_id, event.origin_io);
            break;
        case PubSubEventKind::SubscriberHeld:
            if (const auto local = pubsub_local_.find(event.conn_id); local != pubsub_local_.end())
                local->second.unsealed--;
            break;
        case PubSubEventKind::SubscriberRelease:
            pubsub_home_release(event.conn_id, true);
            break;
        default:
            pubsub_handle_result(event);
            break;
    }
}

uint32_t pubsub_drain_events() {
    uint32_t count = pubsub_serve_room();
    std::deque<PubSubEvent*> events;
    if (self_->take_pubsub_events(events)) tracking_owe_flush(ClimonIoMask::only(self_->id()));
    // A connection that moves here was posted ahead of every event that can name it. Until it is
    // installed, which the next pass does first, all events wait, and so they keep their order.
    // They also wait when an event brings us here: CLIENT KILL and a change of permissions close
    // connections, and a closed one asks the homes of its channels. The loop below still has older
    // events in hand then. Handled at once, the younger ones overtook them, and the messages of
    // others arrived in another order than they were sent in.
    const bool wait = pubsub_in_event_ || !self_->client_transfers_quiesced();
    if (__builtin_expect(wait || !pubsub_arrived_.empty(), false)) {
        pubsub_arrived_.insert(pubsub_arrived_.end(), events.begin(), events.end());
        events.clear();
        if (wait) {
            pubsub_pass_pending_ = true;
            return count;
        }
        events.swap(pubsub_arrived_);
    }
    struct InEvent {
        bool& flag;
        explicit InEvent(bool& in) : flag(in) { flag = true; }
        ~InEvent() { flag = false; }
    } in_event(pubsub_in_event_);
    pubsub_no_memory_ = false;
    for (;;) {
        while (!events.empty()) {
            PubSubEvent* event = events.front();
            events.pop_front();
            const bool link = event->kind == PubSubEventKind::NotificationRequest;
            pubsub_handle_event(*event);
            count++;
            if (link) continue;  // it goes back as its own answer
            if (event->bytes) {
                pubsub_room_.give_back(std::exchange(event->bytes, 0));
                pubsub_pass_pending_ = true;
            }
            pubsub_delete_event(event);
        }
        if (pubsub_chains_released_.first) count += pubsub_notification_resume(count);
        if (pubsub_local_events_.empty()) break;
        events.swap(pubsub_local_events_);
    }
    return count;
}

// THE pass boundary for pub/sub, called once per IO loop pass from flush_ready behind a single
// predicted branch. Everything a pass parsed, resolved and owes is settled here in one go:
// that batching window is what a pipelined publisher's coalescing is made of. Out-of-line and
// cold, so a server with no subscribers pays one bool test per pass and nothing else.
__attribute__((noinline)) uint32_t pubsub_pass_flush() {
    uint32_t work = pubsub_serve_room();
    for (int guard = 0; guard < 8; guard++) {
        if (!pubsub_local_events_.empty() || !pubsub_arrived_.empty() ||
            pubsub_chains_released_.first)
            work += pubsub_drain_events();
        if (pubsub_outbox_dirty_.empty()) break;
        work += pubsub_flush_outboxes();
        if (pubsub_local_events_.empty()) break;
    }
    if (monitor_held_ && !climon_monitor_full()) {
        monitor_held_ = false;
        climon_release_held();
        work++;
    }
    // Results that wait for commands in flight (CLIENT KILL, CLIENT PAUSE): what has completed
    // in this pass may release one. This IO keeps coming here while it owes any.
    if (__builtin_expect(!climon_fence_waits_.empty(), false)) work += climon_fence_settle();
    // Draining notifications can enroll BCAST keys in this same pass. Flush
    // them after the drain, before clearing the shared pending bit below.
    work += tracking_bcast_flush();
    work += tracking_flush_pass();
    if (delivery_markers_) work += delivery_retry_markers();
    pubsub_pass_pending_ = !pubsub_local_events_.empty() || !pubsub_arrived_.empty() ||
                           !pubsub_outbox_dirty_.empty() || pubsub_chains_released_.first ||
                           monitor_held_ || !pubsub_room_.empty() || tracking_flush_owed_ ||
                           !climon_fence_waits_.empty();
    return work;
}

PubSubLocalConn& pubsub_track(Client* client) {
    auto [it, inserted] = pubsub_local_.try_emplace(client->id());
    if (inserted) it->second.client = client;
    return it->second;
}

bool pubsub_prepare_rebind_events(const PubSubLocalConn& local, uint64_t client_id,
                                  uint32_t destination, std::vector<PubSubEvent*>& events) {
    auto make = [&](uint32_t target, bool pattern, bool shard) -> PubSubEvent* {
        auto* event = new (std::nothrow) PubSubEvent;
        if (!event) return nullptr;
        event->kind = PubSubEventKind::ModifyRequest;
        event->target_io = target;
        event->origin_io = destination;
        event->conn_id = client_id;
        event->pattern = pattern;
        event->shard = shard;
        event->rebind = true;
        events.push_back(event);
        return event;
    };
    auto exact = [&](const auto& values, bool shard) {
        std::unordered_map<uint32_t, PubSubEvent*> homes;
        for (const std::string& value : values) {
            const uint32_t home = pubsub_home_for(value);
            PubSubEvent*& event = homes[home];
            if (!event && !(event = make(home, false, shard))) return false;
            event->items.push_back(PubSubEventItem{0, false, 0, value});
        }
        return true;
    };
    if (!exact(local.channels, false) || !exact(local.shard_channels, true)) return false;
    for (uint32_t io : srv_->placement().ifid_threads()) {
        if (local.patterns.empty()) break;
        PubSubEvent* event = make(io, true, false);
        if (!event) return false;
        for (const std::string& pattern : local.patterns)
            event->items.push_back(PubSubEventItem{0, false, 0, pattern});
    }
    return true;
}

__attribute__((noinline)) PubSubStartResult
pubsub_begin_pending(Client* client, PubSubPending&& pending, std::vector<PubSubEvent*>& events) {
    if (events.empty()) std::abort();
    const uint64_t conn_id = client->id();
    PubSubLocalConn& local = pubsub_track(client);
    local.pending++;
    pending.remaining = events.size();
    const uint64_t op_id = pending.op_id;
    const bool exec_child = pending.exec_child != nullptr;
    if (!pubsub_pending_.emplace(conn_id, std::move(pending)).second) std::abort();
    srv_->pubsub_pending_started();

    // Publish the ROB slot before any home can answer it. The response event may race all the
    // way back to this IO, but it can never complete an operation absent from dispatch_.
    if (!exec_child) client->rob().publish();
    // Released by the quiescence backstop in flush_ready: the transition's parked lifetime is
    // its ROB slot, which retires only once every channel home has answered.
    if (!exec_child) barrier_arm(client, BarrierOwner::PubSub);
    for (PubSubEvent* event : events) {
        event->origin_io = self_->id();
        event->conn_id = conn_id;
        event->op_id = op_id;
    }
    for (PubSubEvent* event : events) pubsub_post(event->target_io, event);
    pubsub_drain_events();
    return PubSubStartResult::Async;
}

// Begin a validated subscription change on the connection IO worker. Copy arguments
// before handing requests to channel homes (all homes for patterns). A no-argument unsubscribe
// expands to the connection's subscriptions of that kind; only an empty resulting set gets
// a synchronous acknowledgement. Otherwise pubsub_begin_pending owns the
// continuation/events and publishes the ROB slot before requests can answer. An EXEC
// caller supplies a live child and coordinator state instead. Throwing allocations have
// no local recovery path; async completion waits for every home result.
PubSubStartResult pubsub_start_modify(Client* client, Op& op, bool pattern, bool subscribe,
                                      bool shard = false, void* exec_state = nullptr,
                                      uint64_t exec_id = 0) {
    PubSubPending pending;
    pending.kind = PubSubPendingKind::Modify;
    pending.bind(client, op, exec_state, exec_id);
    pending.pattern = pattern;
    pending.shard = shard;
    pending.subscribe = subscribe;

    if (subscribe || op.argc() > 1) {
        pending.items.reserve(op.argc() - 1);
        for (uint32_t i = 1; i < op.argc(); i++) pending.items.push_back(pubsub_string(op.arg(i)));
    } else {
        auto local_it = pubsub_local_.find(client->id());
        if (local_it != pubsub_local_.end()) {
            const auto& values =
                shard ? local_it->second.shard_channels
                      : (pattern ? local_it->second.patterns : local_it->second.channels);
            pending.items.assign(values.begin(), values.end());
        }
        if (pending.items.empty()) {
            op.clear_reply_skip();
            auto sink = op.sink();
            pubsub_append_ack(sink, pattern, shard, false, nullptr,
                              local_it == pubsub_local_.end()
                                  ? 0
                                  : (shard ? pubsub_shard_subscription_count(local_it->second)
                                           : pubsub_subscription_count(local_it->second)),
                              op.resp3());
            return PubSubStartResult::Sync;
        }
    }
    pending.changes.assign(pending.items.size(), -1);

    const auto& ios = srv_->placement().ifid_threads();
    std::vector<PubSubEvent*> events;
    if (pattern) {
        events.reserve(ios.size());
        for (uint32_t io : ios) {
            PubSubEvent* event = pubsub_new_event(PubSubEventKind::ModifyRequest);
            event->pattern = true;
            event->shard = false;
            event->subscribe = subscribe;
            event->target_io = io;
            for (uint32_t i = 0; i < pending.items.size(); i++)
                event->items.push_back(PubSubEventItem{i, false, 0, pending.items[i]});
            events.push_back(event);
        }
    } else {
        std::unordered_map<uint32_t, PubSubEvent*> homes;
        for (uint32_t i = 0; i < pending.items.size(); i++) {
            const uint32_t home = pubsub_home_for(pending.items[i]);
            PubSubEvent*& event = homes[home];
            if (!event) {
                event = pubsub_new_event(PubSubEventKind::ModifyRequest);
                event->shard = shard;
                event->subscribe = subscribe;
                event->target_io = home;
                events.push_back(event);
            }
            event->items.push_back(PubSubEventItem{i, false, 0, pending.items[i]});
        }
    }
    return pubsub_begin_pending(client, std::move(pending), events);
}

PubSubStartResult pubsub_start_publish(Client* client, Op& op, bool shard = false) {
    const bool subscribers =
        shard ? srv_->pubsub_any_shard_subscribers() : srv_->pubsub_any_subscribers();
    if (!subscribers) {
        reply_int(op.sink(), 0);
        return PubSubStartResult::Sync;
    }
    std::string channel = pubsub_string(op.arg(1));
    std::string message = pubsub_string(op.arg(2));
    const uint32_t home = pubsub_home_for(channel);

    PubSubEvent* event = pubsub_new_event(PubSubEventKind::PublishRequest);
    event->origin_io = self_->id();
    event->conn_id = client->id();
    event->op_id = client->rob().dispatch_id();
    event->shard = shard;
    event->channel = std::move(channel);
    event->message = std::move(message);
    event->target_io = home;

    PubSubLocalConn& local = pubsub_track(client);
    local.pending++;
    srv_->pubsub_pending_started();
    // One producer enters each channel home's FIFO in parse order. Relaxed
    // admission has joined older non-publishes; consecutive publishes may now
    // coalesce across homes. The conditional owner holds younger non-publishes
    // until the last home result, independently of ROB reply retirement.
    if ((!strict_order_ || kStrictBuild) && !client->barrier_held_by(BarrierOwner::Publish))
        barrier_arm(client, BarrierOwner::Publish);
    client->rob().publish();
    // The ROB window bounds this connection's in-flight publishes, and subscriber output
    // limits bound buffered deliveries. Defer draining to the pass boundary so a pipeline
    // can coalesce into one batch per destination without a separate publish cap.
    pubsub_post(event->target_io, event);
    return PubSubStartResult::Async;
}

// As in Redis 7.4, CHANNELS/SHARDCHANNELS arity failures and unknown subcommands use
// the subcommand-syntax reply, echoing the token as spelled. HELP and NUMPAT arity
// failures use pubsub_reply_bad_arity. command_reply_subcommand_error supplies the grammar.
void pubsub_reply_bad_subcommand(Op& op, bool unknown) {
    command_reply_subcommand_error(op, "PUBSUB", unknown);
}

void pubsub_reply_bad_arity(Op& op, const char* arm) {
    std::string message = "ERR wrong number of arguments for 'pubsub|";
    message += arm;
    message += "' command";
    reply_err(op.sink(), message.c_str());
}

PubSubStartResult pubsub_start_channels(Client* client, Op& op, bool shard, void* exec_state,
                                        uint64_t exec_id) {
    if (op.argc() > 3) {
        pubsub_reply_bad_subcommand(op, false);
        return PubSubStartResult::Sync;
    }
    PubSubPending pending;
    pending.kind = PubSubPendingKind::Channels;
    pending.bind(client, op, exec_state, exec_id);
    const std::string pattern = op.argc() == 3 ? pubsub_string(op.arg(2)) : std::string();
    std::vector<PubSubEvent*> events;
    for (uint32_t io : srv_->placement().ifid_threads()) {
        PubSubEvent* event = pubsub_new_event(PubSubEventKind::ChannelsRequest);
        event->shard = shard;
        event->pattern_text = pattern;
        event->pattern = op.argc() == 3;
        event->target_io = io;
        events.push_back(event);
    }
    return pubsub_begin_pending(client, std::move(pending), events);
}

PubSubStartResult pubsub_start_numsub(Client* client, Op& op, bool shard, void* exec_state,
                                      uint64_t exec_id) {
    if (op.argc() == 2) {
        reply_array_header(op.sink(), 0);
        return PubSubStartResult::Sync;
    }
    PubSubPending pending;
    pending.kind = PubSubPendingKind::Numsub;
    pending.bind(client, op, exec_state, exec_id);
    for (uint32_t i = 2; i < op.argc(); i++) pending.items.push_back(pubsub_string(op.arg(i)));
    pending.counts.resize(pending.items.size());
    std::unordered_map<uint32_t, PubSubEvent*> homes;
    std::vector<PubSubEvent*> events;
    for (uint32_t i = 0; i < pending.items.size(); i++) {
        const uint32_t home = pubsub_home_for(pending.items[i]);
        PubSubEvent*& event = homes[home];
        if (!event) {
            event = pubsub_new_event(PubSubEventKind::NumsubRequest);
            event->shard = shard;
            event->target_io = home;
            events.push_back(event);
        }
        event->items.push_back(PubSubEventItem{i, false, 0, pending.items[i]});
    }
    return pubsub_begin_pending(client, std::move(pending), events);
}

PubSubStartResult pubsub_start_numpat(Client* client, Op& op, void* exec_state, uint64_t exec_id) {
    if (op.argc() != 2) {
        pubsub_reply_bad_arity(op, "numpat");
        return PubSubStartResult::Sync;
    }
    PubSubPending pending;
    pending.kind = PubSubPendingKind::Numpat;
    pending.bind(client, op, exec_state, exec_id);
    PubSubEvent* event = pubsub_new_event(PubSubEventKind::NumpatRequest);
    event->target_io = srv_->placement().ifid_threads().front();
    std::vector<PubSubEvent*> events{event};
    return pubsub_begin_pending(client, std::move(pending), events);
}

PubSubStartResult pubsub_start_reset(Client* client, Op&) {
    PubSubPending pending;
    pending.kind = PubSubPendingKind::Reset;
    pending.op_id = client->rob().dispatch_id();
    std::vector<PubSubEvent*> events =
        pubsub_cleanup_requests(pubsub_track(client), client->id(), PubSubEventKind::ResetRequest);
    if (events.empty()) {
        // Nothing to remove. The reply still takes the way through a home: this IO's own.
        events.push_back(pubsub_new_event(PubSubEventKind::ResetRequest));
        events.back()->target_io = self_->id();
    }
    return pubsub_begin_pending(client, std::move(pending), events);
}

PubSubStartResult pubsub_start_help(Op& op) {
    static constexpr const char* kHelp[] = {
        "PUBSUB <subcommand> [<arg> [value] [opt] ...]. Subcommands are:",
        "CHANNELS [<pattern>]",
        "    Return the currently active channels matching a <pattern> (default: '*').",
        "NUMPAT",
        "    Return number of subscriptions to patterns.",
        "NUMSUB [<channel> ...]",
        "    Return the number of subscribers for the specified channels, excluding",
        "    pattern subscriptions(default: no channels).",
        "SHARDCHANNELS [<pattern>]",
        "    Return the currently active shard level channels matching a <pattern> (default: '*').",
        "SHARDNUMSUB [<shardchannel> ...]",
        "    Return the number of subscribers for the specified shard level channel(s)",
        "HELP",
        "    Print this help.",
    };
    auto sink = op.sink();
    reply_array_header(sink, sizeof(kHelp) / sizeof(kHelp[0]));
    for (const char* line : kHelp) reply_simple(sink, line);
    return PubSubStartResult::Sync;
}

// PUBSUB. An EXEC passes its live child and its state, as to pubsub_start_modify, and waits for the
// homes' answers between two of its commands.
PubSubStartResult pubsub_start_query(Client* client, Op& op, void* exec_state = nullptr,
                                     uint64_t exec_id = 0) {
    if (op.arg(1).eq_icase("help")) {
        if (op.argc() != 2) {
            pubsub_reply_bad_arity(op, "help");
            return PubSubStartResult::Sync;
        }
        return pubsub_start_help(op);
    }
    if (op.arg(1).eq_icase("channels"))
        return pubsub_start_channels(client, op, false, exec_state, exec_id);
    if (op.arg(1).eq_icase("numsub"))
        return pubsub_start_numsub(client, op, false, exec_state, exec_id);
    if (op.arg(1).eq_icase("numpat")) return pubsub_start_numpat(client, op, exec_state, exec_id);
    if (op.arg(1).eq_icase("shardchannels"))
        return pubsub_start_channels(client, op, true, exec_state, exec_id);
    if (op.arg(1).eq_icase("shardnumsub"))
        return pubsub_start_numsub(client, op, true, exec_state, exec_id);
    pubsub_reply_bad_subcommand(op, true);
    return PubSubStartResult::Sync;
}

// Route a registry/arity-validated pub/sub or CLIENT/MONITOR command on its IO owner.
// Check channel ACLs before publication. Sync leaves reply bytes for caller completion;
// Async delegates ownership to the pending/home-event protocol, which publishes before
// posting and later release-stores Done. Errors produce synchronous protocol replies;
// allocation failure is not translated into a reply in this dispatcher.
__attribute__((noinline, noipa)) PubSubStartResult pubsub_start_command(Client* client, Op& op) {
    LatencyTrackingScope latency(self_->id(), op);
    const auto allowed = [&](bool pattern) {
        return !srv_->acl_active() || acl_pubsub_channel_entry(*client, op, pattern, *self_);
    };
    // SUBSCRIBE is a deny-oom command: Redis refuses it over `maxmemory`, after the ACL. The names
    // lie outside every shard's budget, like libraries and scripts, and are counted with them. The
    // command's own names count too: Redis has them in its query buffer when it asks.
    const auto room = [&](bool pattern) {
        if (__builtin_expect(!srv_->maxmemory_configured(), true)) return true;
        const uint64_t homes = pattern ? srv_->placement().ifid_threads().size() : 1;
        uint64_t growth = 0;
        for (uint32_t i = 1; i < op.argc(); i++) {
            const std::string name = pubsub_string(op.arg(i));
            growth += pubsub_local_name_bytes(name) +
                      homes * (pubsub_home_name_bytes(name) + pubsub_home_member_bytes());
        }
        if (!multi_library_oom(*srv_, self_->id(), growth)) return true;
        reply_maxmemory_oom(op);
        return false;
    };
    switch (op.spec->verb()) {
        case CommandVerb::Client:
        case CommandVerb::Monitor:
            return climon_start_client_command(client, op) == ClimonStartResult::Async
                       ? PubSubStartResult::Async
                       : PubSubStartResult::Sync;
        case CommandVerb::Subscribe:
            if (!allowed(false) || !room(false)) return PubSubStartResult::Sync;
            return pubsub_start_modify(client, op, false, true);
        case CommandVerb::Unsubscribe:
            return pubsub_start_modify(client, op, false, false);
        case CommandVerb::Psubscribe:
            if (!allowed(true) || !room(true)) return PubSubStartResult::Sync;
            return pubsub_start_modify(client, op, true, true);
        case CommandVerb::Punsubscribe:
            return pubsub_start_modify(client, op, true, false);
        case CommandVerb::Ssubscribe:
            if (!allowed(false) || !room(false)) return PubSubStartResult::Sync;
            return pubsub_start_modify(client, op, false, true, true);
        case CommandVerb::Sunsubscribe:
            return pubsub_start_modify(client, op, false, false, true);
        case CommandVerb::Publish:
            if (!allowed(false)) return PubSubStartResult::Sync;
            return pubsub_start_publish(client, op);
        case CommandVerb::Spublish:
            if (!allowed(false)) return PubSubStartResult::Sync;
            return pubsub_start_publish(client, op, true);
        case CommandVerb::Pubsub:
            break;
        default:
            reply_err(op.sink(), "ERR internal pubsub command error");
            return PubSubStartResult::Sync;
    }
    return pubsub_start_query(client, op);
}

void pubsub_reply_ping(Op& op) {
    auto sink = op.sink();
    reply_array_header(sink, 2);
    reply_bulk(sink, Slice("pong", 4));
    if (op.argc() == 2)
        reply_bulk(sink, op.arg(1));
    else
        reply_bulk(sink, Slice("", 0));
}

void pubsub_reply_restricted(Op& op) {
    std::string command(op.cmd_name().p, op.cmd_name().n);
    for (char& ch : command)
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + ('a' - 'A'));
    if (op.spec->verb() == CommandVerb::Pubsub) {
        const bool known = op.arg(1).eq_icase("help") || op.arg(1).eq_icase("channels") ||
                           op.arg(1).eq_icase("numsub") || op.arg(1).eq_icase("numpat") ||
                           op.arg(1).eq_icase("shardchannels") || op.arg(1).eq_icase("shardnumsub");
        if (!known) {
            pubsub_reply_bad_subcommand(op, true);
            return;
        }
        if ((op.arg(1).eq_icase("help") || op.arg(1).eq_icase("numpat")) && op.argc() != 2) {
            pubsub_reply_bad_arity(op, op.arg(1).eq_icase("help") ? "help" : "numpat");
            return;
        }
        command += '|';
        const size_t subcommand = command.size();
        command.append(op.arg(1).p, op.arg(1).n);
        for (size_t index = subcommand; index < command.size(); index++)
            if (command[index] >= 'A' && command[index] <= 'Z')
                command[index] = static_cast<char>(command[index] + ('a' - 'A'));
    }
    // A refused EXEC says so before the reason (rejectCommand, execCommandAbort).
    std::string message =
        command == "exec" ? "EXECABORT Transaction discarded because of: " : "ERR ";
    message += "Can't execute '";
    message += command;
    message +=
        "': only (P|S)SUBSCRIBE / (P|S)UNSUBSCRIBE / PING / QUIT / RESET are allowed in this context";
    reply_err(op.sink(), message.c_str());
}

bool pubsub_disconnect_ready(Client* client) {
    // A committed EXEC may still be applying subscription children on IO.
    // Wait for its ROB retirement before the one cleanup sweep, otherwise
    // a later child can install a home entry after that sweep has passed.
    if (client->multi_session() && !client->rob().quiesced()) return false;
    // connection set, the close waits here (still owned, counted and allocated).
    auto it = pubsub_local_.find(client->id());
    if (it == pubsub_local_.end()) return true;
    PubSubLocalConn& local = it->second;
    if (!local.cleanup_started) {
        if (!local.pending && local.channels.empty() && local.patterns.empty() &&
            local.shard_channels.empty()) {
            pubsub_local_.erase(it);
            return true;
        }
        local.cleanup_started = true;
        const auto events =
            pubsub_cleanup_requests(local, client->id(), PubSubEventKind::CleanupRequest);
        local.cleanup_remaining = events.size();
        local.cleanup_done = events.empty();  // only a publication is still under way
        for (PubSubEvent* event : events) pubsub_post(event->target_io, event);
        pubsub_drain_events();
        return false;
    }
    // A strict notification chain may not have reached its home before cleanup.
    // The pending publisher still owns a ROB slot and pins the client.
    if (!local.cleanup_done || local.pending) return false;
    pubsub_local_.erase(it);
    return true;
}

void pubsub_shutdown_events() {
    std::deque<PubSubEvent*> events;
    self_->take_pubsub_events(events);
    for (auto* queue : {&pubsub_local_events_, &pubsub_arrived_}) {
        events.insert(events.end(), queue->begin(), queue->end());
        queue->clear();
    }
    for (auto& [conn, kept] : pubsub_held_)
        for (PubSubDelivery& item : kept) pubsub_blob_unref(item.blob);
    pubsub_held_.clear();
    // Un-flushed outbox items still hold one blob reference each; the gauge must reach zero.
    for (uint32_t io : pubsub_outbox_dirty_) {
        PubSubOutbox& box = pubsub_outbox_[io];
        events.insert(events.end(), box.links.begin(), box.links.end());
        for (const PubSubOutbox::Answer& answer : box.answers) events.push_back(answer.event);
        for (PubSubDelivery& item : box.deliveries) pubsub_blob_unref(item.blob);
        box = {};
    }
    for (PubSubEvent* event : events) {
        event->bytes = 0;  // nobody waits for this room any more
        pubsub_delete_event(event);
    }
    pubsub_outbox_dirty_.clear();
    pubsub_pass_pending_ = false;
    pubsub_holds_first_ = pubsub_holds_last_ = nullptr;
    for (auto* chains : {&pubsub_chains_held_, &pubsub_chains_released_})
        while (chains->first) chains->pop();
}

PubSubIndex pubsub_channels_;
PubSubIndex pubsub_shard_channels_;
PubSubIndex pubsub_patterns_;
PubSubRoom pubsub_room_;  // what this IO's subscribers hold of the room in its inbox
std::unordered_map<uint64_t, PubSubLocalConn> pubsub_local_;
std::unordered_map<uint64_t, PubSubPending> pubsub_pending_;
std::deque<PubSubEvent*> pubsub_local_events_;
std::deque<PubSubEvent*> pubsub_arrived_;  // from other IOs, possibly behind a transfer
std::unordered_map<uint64_t, std::vector<PubSubDelivery>> pubsub_held_;  // moving subscribers
uint64_t pubsub_sealed_ = 0;               // the subscriber that this IO is about to move
std::vector<PubSubOutbox> pubsub_outbox_;  // sized on first pub/sub use, never before
std::vector<uint32_t> pubsub_outbox_dirty_;
bool pubsub_pass_pending_ = false;  // the one hot-path bit flush_ready tests
bool pubsub_in_event_ = false;      // pubsub_drain_events is at work: no second one inside it
bool pubsub_no_memory_ = false;     // some released chains only wait for that, until the next look
bool pubsub_links_gone_ = false;    // events of chains lie in the outboxes since the last flush
PubSubChainList pubsub_chains_held_;  // of keyspace events, waiting for room (Server::notify_going)
PubSubNotificationChain *pubsub_holds_first_ = nullptr,
                        *pubsub_holds_last_ = nullptr;  // see pubsub_hold
uint64_t pubsub_holds_due_ = 0;  // when a timer looks after them; 0: there is none
Client* acl_caller_ = nullptr;   // whose ACL command runs now,
bool acl_caller_ended_ = false;  // and whether that command ends the caller's connection
uint64_t pubsub_rehome_epoch_ = 0;
