// Which connections a pass of a worker looks at, and in which order (docs/design/worker-scheduling.md). A pass pays
// for those that it serves and for those to whom something has happened, not for all that are there.
// Worker-private, no atomics. Client carries a flag for each of the two lists: in_active and turn_due.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>
#include <vector>

namespace tomo {

// The connections that the next round looks at: something has happened to them, or they wait for
// something that nobody announces. During a round no place changes: who leaves, leaves a gap (nullptr),
// and the end of the round closes the gaps in order. Outside of a round there are none. A round knows
// the place of whom it visits. Only two are searched for: who is closed or moves away outside of its
// own visit, and whose turn comes while it is in here, too. Allocation failure is not handled here.
template <class Client>
struct WalkList {
    std::vector<Client*> v;
    uint32_t gaps = 0;
    bool walking = false;

    size_t size() const { return v.size(); }
    Client* at(size_t i) const { return v[i]; }
    void insert(Client* c) { v.push_back(c); }
    void erase(Client* c) {
        const auto at = std::find(v.begin(), v.end(), c);
        if (at == v.end()) return;
        if (walking) return leave_gap(static_cast<size_t>(at - v.begin()));
        *at = v.back();
        v.pop_back();
    }
    void leave_gap(size_t i) {
        v[i] = nullptr;
        ++gaps;
    }
    void close_gaps() {
        if (!gaps) return;
        if (std::exchange(gaps, 0) == v.size()) return v.clear();
        std::erase(v, nullptr);
    }
};

// The line: who was refused by the allowance of a pass and waits for its turn to be parsed. First
// refused, first served. Whatever happens to a connection meanwhile, it keeps its place. When it ends
// or moves away, its place stays empty until the turn comes to it. Only then it is searched for.
// Whoever a gate stops in its turn (a pause, a full queue) has not used it up. It waits beside the line,
// and when the gate opens, the next round begins with all of these, in the order of their turns.
template <class Client>
struct TurnLine {
    std::vector<Client*> v;
    size_t head = 0;
    std::vector<Client*> held;
    bool opened = false;

    // Those who can have a turn.
    size_t size() const { return v.size() - head + (opened ? held.size() : 0); }
    // It stands in line from now on, if it did not already. False: there is no memory for a place.
    bool join(Client* c) {
        if (c->turn_due()) return true;
        if (v.size() == v.capacity() && !make_room()) return false;
        v.push_back(c);
        c->set_turn_due(true);
        return true;
    }
    // A gate has stopped it in its turn. False: there is no memory for a place.
    bool hold(Client* c) {
        if (c->turn_due()) return true;
        try {
            held.push_back(c);
        } catch (const std::bad_alloc&) {
            return false;
        }
        c->set_turn_due(true);
        return true;
    }
    void open() { opened = !held.empty(); }
    // A round begins: how many are in line for it. Without memory the held ones wait for the next round.
    size_t begin() {
        if (opened) try {
                v.insert(v.begin() + static_cast<ptrdiff_t>(head), held.begin(), held.end());
                held.clear();
                opened = false;
            } catch (const std::bad_alloc&) {
            }
        return v.size() - head;
    }
    // The first one leaves the line. nullptr: that place was empty.
    Client* next() {
        Client* c = v[head++];
        if (head == v.size()) {
            v.clear();
            head = 0;
        }
        if (c) c->set_turn_due(false);
        return c;
    }
    void leave(Client* c) {
        if (!c->turn_due()) return;
        c->set_turn_due(false);
        if (std::erase(held, c)) return;
        *std::find(v.begin() + static_cast<ptrdiff_t>(head), v.end(), c) = nullptr;
    }
    void clear() {
        v.clear();
        held.clear();
        head = 0;
        opened = false;
    }

private:
    // The places before the head are free again. When they are as many as the others, those move
    // down: one move for each turn that was taken.
    [[gnu::noinline]] bool make_room() {
        if (head && head >= size()) {
            v.erase(v.begin(), v.begin() + static_cast<ptrdiff_t>(head));
            head = 0;
            return true;
        }
        try {
            v.reserve(2 * v.size() + 1);
        } catch (const std::bad_alloc&) {
            return false;
        }
        return true;
    }
};

// One round. First the line, for as long as the pass can offer a turn, then the list as it was when
// the round began. So nobody is visited twice, and whoever comes into the list meanwhile is visited in
// the next round.
template <class Client>
struct WalkRound {
    WalkList<Client>& list;
    TurnLine<Client>& line;
    size_t waiting, captured, next = 0, place = 0;

    WalkRound(WalkList<Client>& all, TurnLine<Client>& turns)
        : list(all), line(turns), waiting(line.begin()), captured(list.size()) {
        list.walking = true;
    }
    ~WalkRound() {
        list.walking = false;
        list.close_gaps();
    }
    WalkRound(const WalkRound&) = delete;
    WalkRound& operator=(const WalkRound&) = delete;

    // The connection to visit now; nullptr: the round is over.
    template <class Offer>
    [[gnu::always_inline]] Client* step(Offer&& offer) {
        while (waiting) {
            if (!offer()) {
                waiting = 0;
                break;
            }
            --waiting;
            if (Client* c = line.next()) {
                if (c->in_active()) list.erase(c);  // this visit is for all that has happened to it
                enter(c);
                return c;
            }
        }
        while (next < captured) {
            place = next++;
            if (Client* c = list.at(place)) return c;
        }
        return nullptr;
    }
    // False: it was closed or moved away in its own visit. Nothing more may be done with it here.
    bool here(const Client* c) const { return list.at(place) == c; }
    // The connection of this visit needs no further one before something happens to it.
    void leave(Client* c) {
        c->set_in_active(false);
        if (place + 1 == list.size()) list.v.pop_back();
        else list.leave_gap(place);
    }
    // It has had its turn: in the next round it comes behind those that are here now.
    void last(Client* c) {
        if (place + 1 == list.size()) return;
        list.leave_gap(place);
        enter(c);
    }

private:
    void enter(Client* c) {
        c->set_in_active(true);
        place = list.size();
        list.insert(c);
    }
};

}  // namespace tomo
