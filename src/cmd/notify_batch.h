// Cold notification batch internals shared with EXEC compatibility publication.
#pragma once
#include "notify.h"
#include "../core/pubsub_event.h"
#include <algorithm>
#include <compare>
#include <map>
#include <mutex>
#include <optional>
#include <ranges>
#include <tuple>
#include <utility>
#include <vector>

namespace tomo {

struct NotifyPosition {
    uint64_t unit;
    uint64_t call;
    uint32_t arg;
    uint32_t rank;

    auto operator<=>(const NotifyPosition&) const = default;
};

struct NotifyRecordImpl {
    struct FreeKey {
        void operator()(char* bytes) const { ::operator delete(bytes); }
    };
    NotifyPosition order{};
    uint64_t sequence = 0;
    int32_t fragment = 0;
    // Widened from uint8_t for NOTIFY_TRACKING (bit 20). The record is heap batch state, not Op
    // storage; no footprint lock covers it.
    uint32_t routes = 0;
    NotifyEventId event = NotifyEventId::Set;
    uint8_t db = 0;
    bool physical = false;  // lazy deletion survives speculative abort/retry
    Slice key;
    // Set when the carrier's argv does not hold the key. Dropping the record frees its copy.
    std::unique_ptr<char, FreeKey> owned;

    // A total order over one root: program position, then owner, then that owner's order.
    auto position() const { return std::tuple(order, fragment, sequence); }
};

// Encoded bytes of the RESP frames one record publishes. These are the bytes that
// client-output-buffer-limit pubsub charges a subscriber for.
uint64_t notify_event_bytes(uint8_t db, uint32_t routes, NotifyEventId event, Slice key);
uint64_t notify_tracking_bytes(Slice key);

// One logical root: a command, or a whole EXEC or script with every owner's records.
struct NotifyBatch {
    static constexpr uint32_t kEvents = NOTIFY_KEYSPACE | NOTIFY_KEYEVENT;

    uint64_t tracking_stamp = 0;
    std::mutex mutex;
    // Most roots change one key, once. The others grow as they need.
    NotifyRecordImpl inline_records[1];
    uint32_t inline_size = 0;
    uint32_t total = 0;
    uint64_t next_sequence = 0;
    uint32_t physical = 0;
    std::vector<NotifyRecordImpl> spill;
    NotifyTurn turn;  // from the first event on
    // Only scripts with MONITOR armed populate this cold, existing carrier.
    std::vector<MonitorScriptLine> monitor_lines;

    // The pubsub hard limit when the root started, zero for none. It bounds the events and
    // the invalidations of the root separately. Too many events lose the tail in program
    // order, counted. Invalidations are never lost: past the limit, or when one cannot be
    // recorded, the root owes every tracking client a whole-cache invalidation instead.
    uint64_t limit = 0;
    bool opened = false;
    uint64_t event_bytes = 0;
    uint64_t tracking_bytes = 0;
    bool tracking_lost = false;
    // Dropped events of speculative and of physical records. Only a commit counts the former.
    uint64_t dropped[2] = {};
    uint64_t dropped_bytes[2] = {};

    // IO only. Sort the frozen inline and spill records as one logical
    // range. The sorted records themselves are the child index. The optional
    // last-write index borrows key views until retirement.
    using Point = std::pair<uint64_t, uint64_t>;
    using Identity = std::pair<uint32_t, std::string_view>;
    std::map<Identity, Point> last_write;
    bool joined = false;
    bool indexed = false;
    size_t published = 0;
    NotifyRecordImpl& at(size_t i) {
        return i < inline_size ? inline_records[i] : spill[i - inline_size];
    }
    auto records(uint32_t count) {
        return std::views::iota(uint32_t{0}, count) |
               std::views::transform([this](size_t i) -> NotifyRecordImpl& { return at(i); });
    }
    auto range(uint32_t begin, uint32_t end) {
        return std::views::iota(begin, end) |
               std::views::transform([this](size_t i) { return &at(i); });
    }

    // Producers, under the mutex. A throwing append has not kept the record.
    void open(const Server& server);  // the first call fixes the limit
    void append(NotifyRecordImpl&& record);
    void lose_tracking();
    void discard_speculative();

    void join();
    auto child(uint64_t unit) {
        join();
        const auto indices = std::views::iota(uint32_t{0}, total);
        const auto matches = std::ranges::equal_range(
            indices, unit, {}, [this](size_t i) { return at(i).order.unit; });
        return range(matches.begin() - indices.begin(), matches.end() - indices.begin());
    }
    auto before(uint64_t unit) {
        join();
        const size_t start = published;
        while (published < total && at(published).order.unit < unit) ++published;
        return range(start, published);
    }

private:
    // Once an event is dropped, records [0, heaped) hold the kept events as a max heap on
    // position. An event at or after the first dropped position is dropped on arrival.
    using Position = decltype(std::declval<const NotifyRecordImpl&>().position());
    bool trimmed_ = false;
    uint32_t heaped_ = 0;
    std::optional<Position> cut_;

    void bound_events();
    void drop_events(NotifyRecordImpl& record);
    void compact();
};

// Stands for a root whose batch could not be allocated. Nothing is written through it.
NotifyBatch* notify_lost_batch();

bool notify_make_publication(uint8_t db, uint32_t routes, uint8_t route, NotifyEventId event,
                             Slice key, std::string& channel, std::string& message);
std::shared_ptr<PubSubNotificationChain> notify_reserve_chain(
    Server& server, std::shared_ptr<PubSubNotificationChain> chain, NotifyTurn turn);

}  // namespace tomo
