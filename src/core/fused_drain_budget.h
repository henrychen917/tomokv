// One physical-owner sweep across ordinary, priority and mask-independent service.
#pragma once
#include <atomic>
#include <memory>
#include "../base/accounting.h"
#include "cleanup_floor.h"
#include "config.h"
#include "signal.h"
#include "round.h"
#include "pull_measure.h"

namespace tomo {

struct alignas(64) FusedDrainBudget {
    struct Sweep {
        rounds::Cost cost;
        rounds::Maintenance maintenance;
        std::array<rounds::Visit, NotifyMask::kBits> lanes{};
        uint64_t pending[NotifyMask::kWords]{};
        uint64_t generation = 0, units = 0, gaps = 0, excluded = 0, cuts = 0;
        uint64_t service_ns = 0, service_clocks = 0, excluded_ns = 0;
        uint32_t depth = 0, word = 0;
        uint32_t warm = 0;  // tasks at the front whose data is already on its way
        bool active = false;
        uint32_t local = 0;
        uint64_t parsed = 0;
        bool has_work() {
            while (word < NotifyMask::kWords && !pending[word]) ++word;
            return word < NotifyMask::kWords;
        }
        uint32_t first() const { return word * 64 + std::countr_zero(pending[word]); }
        void advance() { pending[word] &= pending[word] - 1; }
        // After has_work(): the lane at first() is the only one with captured tasks left.
        bool last_lane() const {
            if (pending[word] & (pending[word] - 1)) return false;
            for (uint32_t w = word + 1; w < NotifyMask::kWords; ++w)
                if (pending[w]) return false;
            return true;
        }
    };
    std::unique_ptr<Sweep> sweep = std::make_unique<Sweep>();
    // Owner writes once per invocation. Readers are limited to these INFO fields.
    std::atomic<uint64_t> hits{0}, max_us{0}, batches{0}, capped_batches{0};

    // Native dispatch reports actual completions. Synthetic drains can instead
    // supply a whole unit and let the driver close its cohort.
    struct Service {
        uint64_t ns = 0;
        uint32_t count = 0;
        bool excluded = false;
        bool accounted = false;
        // When the last command of the unit was done, if the executor read the clock there. The
        // driver then takes this reading for the end of the unit and reads none of its own. What
        // the unit does after it (completion notices, room, counts) is charged with the next unit
        // of an uninterrupted run, and is not in the charge of the last one.
        uint64_t end = 0;
    };
    // Cold pointer in existing tail padding. Even so the allocation retains
    // its prior size with balancing disarmed.
    std::unique_ptr<pull::Account> account;
    pull::Account* load_account() const { return account.get(); }
    // Remaining bytes on the physical owner's line. No reader writes here.
    CleanupFloor cleanup_floor;

    // Gather from one physical inbox. The callback owns every received task,
    // including any ordered suffix transferred by the batch executor. Restore
    // notifications on interruption, but never use them to extend a saved visit.
    template<class Hooks, class Item>
    [[gnu::cold, gnu::noinline]] static void miscount(const char* name, uint64_t held,
                                                    uint64_t returned, Hooks& hooks,
                                                    const Item* head) {
        tomokv_accounting::error(name, held, returned);
        // Synthetic drains have no connection. The real driver keeps its
        // batch and the client lifetime scope through this call.
        if constexpr (requires { hooks.broken(*head); })
            if (head) hooks.broken(*head);
    }

    template<class Mask, class Inbox, class Receive, class Execute, class Clock, class Hooks,
             class Item = void>
    uint32_t drain(Mask& notify, Inbox& inbox, uint32_t producers, bool unmasked,
                   Receive&& recv, Execute&& exec, Clock&& clock, Hooks& hooks, const Item* batch = nullptr) {
        static_assert(Mask::kWords == NotifyMask::kWords);
        auto& s = *sweep;
        constexpr bool driver = requires { hooks.open(); };
        if (!s.active) {
            if (producers > s.lanes.size()) std::abort();
            s.word = 0;
            for (uint32_t w = 0; w < Mask::kWords; ++w) {
                uint64_t bits = notify.take(w);
                if (unmasked) bits = UINT64_MAX;
                uint64_t ready = 0;
                while (bits) {
                    const uint32_t p = w * 64 + std::countr_zero(bits);
                    if (p >= producers) break;
                    const auto bit = bits & -bits;
                    bits -= bit;
                    uint32_t n = inbox.depth(p);
                    if (!n) continue;
                    if constexpr (driver) {
                        const auto allowed = hooks.capture(n);
                        if (allowed < n) notify.restore(w, bit);
                        n = allowed;
                    }
                    if (!n) continue;
                    s.lanes[p].capture(n);
                    ready |= bit;
                }
                s.pending[w] = ready;
            }
            if (!s.has_work()) return 0;
            s.active = true;
            s.warm = 0;
            ++s.generation;
            s.cost.begin();
        }
        if (!s.has_work()) return 0;
        ++s.depth;
        uint32_t taken = 0, ran = 0, cuts = 0;
        uint64_t initial = 0, end = 0;
        bool contiguous = false;
        // The end of a lane's turn: it has used its allowance, by its own tasks or by a held read that
        // its head waited for, and something else waits. It leaves the sweep first, then the caller lets
        // IO in. So a sweep is interrupted once per lane at most (S3), and a lane whose head depends on
        // many held reads takes one turn per sweep like every other.
        [[maybe_unused]] auto spent = [&](uint32_t p, auto& visit, auto& gates) {
            if (visit.charged < visit.allowance || !gates.waiting(s.has_work() &&
                (s.first() != p || (s.pending[s.word] & (s.pending[s.word]-1)) ||
                 (s.word+1 < Mask::kWords && s.pending[s.word+1])))) return false;
            // The executing callback may have advanced past this lane in a
            // nested pass. Never debit a younger lane or refill the old one.
            if (visit.pending() && s.has_work() && s.first() == p) {
                s.advance();
                notify.restore(p/64, uint64_t{1} << (p%64));
            }
            ++cuts;
            ++s.cuts;
            return true;
        };
        while (s.has_work()) {
            if constexpr (driver) if (!hooks.open()) break;
            // Capture acquired every published slot in this visit. Only this consumer
            // moves its head. Ask again after forced or nested dispatch, never for
            // the producer's later tail while inspecting this prefix.
            auto front = [&](uint32_t p) {
                if constexpr (requires { inbox.peek(p, 0u); }) return &inbox.peek(p, 0u);
                else return inbox.front(p);
            };
            // Leave the requesting head published until its last predecessor
            // has crossed dispatch. Each admission owns a separate service
            // interval and can close the gate or cut the original visit.
            if constexpr (requires { hooks.dependency(inbox.front(s.first())); }) {
                const auto p = s.first();
                const auto* head = front(p);
                if (hooks.dependency(head)) {
                    auto& visit = s.lanes[p];
                    visit.start(s.cost.current);
                    const auto start = clock();
                    if (!ran) initial = start;
                    // A nested visit may advance the inbox while the predecessor runs.
                    const auto pending = *head;
                    hooks.force(head);
                    end = clock();
                    if (end < start) [[unlikely]] {
                        miscount("forced service clock", end, start, hooks, &pending);
                        end = start;
                    }
                    visit.charged = rounds::add<uint64_t>(visit.charged, std::max(s.cost.tick,end-start));
                    ++ran;
                    ++s.units;
                    ++s.excluded;
                    contiguous = false;
                    if (!hooks.open()) break;
                    hooks.boundary();
                    if (!hooks.open()) break;
                    if (spent(p, visit, hooks) && hooks.cut()) break;
                    continue;
                }
            }
            // No owner service or control call between this point and
            // dispatch. Refresh the classifier on every new gather, after
            // any forced predecessor, nested work or previous completion.
            [[maybe_unused]] auto classify = [&] {
                if constexpr (requires { hooks.classifier(); }) return hooks.classifier();
                else if constexpr (driver) return [&](const auto* task) { return hooks.single(task); };
                else return nullptr;
            }();
            constexpr bool peeks = requires { hooks.warm(inbox.peek(0u, 0u), 0u); };
            // The visits' tasks were published before their depth was captured. A command that runs
            // alone leaves the rest warm for the rounds that follow.
            if constexpr (peeks)
                if (!s.warm) {
                    const uint32_t lone = s.first();
                    if (s.lanes[lone].end - s.lanes[lone].head == 1 && s.last_lane()) {
                        // One task is all that was captured. It is looked at next, so its queue
                        // entry and the way to its slot are read at once and need no asking for.
                        // What is left of the three steps is the last: the lines of the slot.
                        hooks.warm(inbox.peek(lone, 0u), 2u);
                        s.warm = 1;
                    } else {
                        // No pop or callback can release a slot between warm stages.
                        // Walk the mask once, then reuse the addresses in the same order.
                        decltype(front(lone)) slots[rounds::width];
                        uint32_t count = 0;
                        for (uint32_t w = s.word; w < Mask::kWords && count < rounds::width; ++w)
                            for (uint64_t bits = s.pending[w]; bits && count < rounds::width;
                                 bits &= bits - 1) {
                                const uint32_t p = w * 64 + std::countr_zero(bits);
                                const auto n = std::min<uint64_t>(rounds::width - count,
                                                                  s.lanes[p].end - s.lanes[p].head);
                                for (uint32_t i = 0; i < n; ++i) {
                                    const auto& slot = inbox.peek(p, i);
                                    slots[count++] = &slot;
                                    hooks.warm(slot, 0u);
                                }
                            }
                        for (uint32_t i = 0; i < count; ++i) hooks.warm(*slots[i], 1u);
                        for (uint32_t i = 0; i < count; ++i) hooks.warm(*slots[i], 2u);
                        s.warm = count;
                    }
                }
            rounds::Shares shares;
            bool standalone = false, alone = false;
            do {
                const auto p = s.first();
                auto& visit = s.lanes[p];
                const auto begin = shares.total;
                const auto room = rounds::width - begin;
                const auto limit = std::min<uint64_t>(room, visit.end - visit.head);
                uint32_t n = 0;
                for (; n < limit;) {
                    if constexpr (driver) {
                        if (classify(front(p))) {
                            standalone = true;
                            if (begin + n) break;
                        }
                    }
                    if (!recv(p, begin + n)) std::abort(); // sole consumer of a published prefix
                    ++visit.head;
                    ++n;
                    if (standalone) { alone = true; break; }
                }
                if (n) {
                    visit.start(s.cost.current);
                    shares.append(p, n);
                }
                if (!visit.pending()) s.advance();
                if (standalone) break;
            } while (shares.total < rounds::width && s.has_work());
            s.warm -= std::min(s.warm, shares.total);
            const auto p = shares.parts[shares.used - 1].lane;
            auto& visit = s.lanes[p];
            const auto prior = s.units;
            if (!contiguous) {
                end = clock();
                if (!ran) initial = end;
                else ++s.gaps;
            }
            // A reading made just now also serves the executor for the start of what it times in
            // this unit. After an uninterrupted unit there is none: `end` is older than its tail.
            if constexpr (requires { hooks.unit_start(end); }) hooks.unit_start(contiguous ? 0 : end);
            // The class of every task was asked for above. What was gathered is ordinary and depends
            // on nothing that is held; only a unit of its own can be anything else.
            if constexpr (requires { hooks.unit_alone(alone); }) hooks.unit_alone(alone);
            // Borrow S1's actual endpoints, including discontiguous visits.
            // The completion seam inside exec has no elapsed time yet.
            auto* account = pull::local;
            pull::Unit unit;
            if (account && !account->data().shards.empty()) account->begin(unit, shares.total);
            else account = nullptr;
            // Only the normal owner driver can vouch for a short visit.
            // Retire the prediction before publishing the space edge.
            auto* prediction = [&]() -> wblat::ShortVisit* {
                if constexpr (requires { hooks.short_visit(p, visit, end); })
                    if (!standalone && shares.used == 1 && s.depth == 1)
                        return hooks.short_visit(p, visit, end);
                return nullptr;
            }();
            const auto service = exec(shares.total);
            if (prediction) prediction->end();
            // Retain all contributing frontiers through dispatch. A nested
            // control pass may not acknowledge the outer gather as quiescent.
            for (unsigned i = 0; i < shares.used; ++i) {
                const auto [lane, n] = shares.parts[i];
                if constexpr (requires { inbox.retire_n(lane, n); }) inbox.retire_n(lane, n);
                else for (uint32_t j = 0; j < n; ++j) inbox.retire(lane);
            }
            if constexpr (requires { inbox.released(shares); }) inbox.released(shares);
            // A post can refill the popped slots before released() tests
            // demand. Its SC fence still orders this independent wake.
            if constexpr (requires { hooks.wake_visit_end(p); })
                if (prediction) hooks.wake_visit_end(p);
            auto sample = service.end ? service.end : clock();
            if (sample < end) [[unlikely]] {
                miscount("batch service clock", sample, end, hooks, batch);
                sample = end;
            }
            const auto elapsed = sample - end;
            if (account) account->end(unit, elapsed, prior == s.units);
            end = sample;
            taken += shares.total;
            ++ran;
            shares.charge(s.lanes, elapsed);
            contiguous = true;
            if (service.accounted) {
                // The dispatch spans have already trained the shared owner clock.
                if (service.count > shares.total) [[unlikely]]
                    miscount("commands in a batch", shares.total, service.count, hooks, batch);
                else
                    s.excluded = rounds::add<uint64_t>(s.excluded, shares.total - service.count);
                s.excluded_ns = rounds::add(s.excluded_ns, elapsed - std::min(elapsed, service.ns));
            } else if (prior != s.units || service.excluded) {
                s.excluded = rounds::add<uint64_t>(s.excluded, shares.total);
            } else if (s.cost.tick && s.cost.complete(shares.total, elapsed)) {
                if constexpr (driver) s.cost.refresh(hooks.reference());
                contiguous = false;
            }
            ++s.units;
            if constexpr (driver) {
                if (!hooks.open()) break;
                if (hooks.boundary()) contiguous = false;
                if (!hooks.open()) break;
                if (spent(p, visit, hooks)) {
                    if (hooks.cut()) break;
                    contiguous = false;
                }
            }
        }
        if (!--s.depth) {
            if (!s.has_work()) {
                s.active = false;
                s.cost.finish();
            } else {
                for (unsigned w = s.word; w < Mask::kWords; ++w)
                    if (s.pending[w]) notify.restore(w, s.pending[w]);
            }
        }
        if (ran) {
            batches.store(batches.load(std::memory_order_relaxed) + ran, std::memory_order_relaxed);
            if (cuts) {
                hits.store(hits.load(std::memory_order_relaxed) + cuts, std::memory_order_relaxed);
                capped_batches.store(capped_batches.load(std::memory_order_relaxed) + cuts,
                                     std::memory_order_relaxed);
            }
            const auto us = rounds::add<uint64_t>(end - std::min(end, initial), 999) / 1000;
            if (us > max_us.load(std::memory_order_relaxed))
                max_us.store(us, std::memory_order_relaxed);
        }
        return taken;
    }
};
static_assert(sizeof(FusedDrainBudget) == 64);

} // namespace tomo
