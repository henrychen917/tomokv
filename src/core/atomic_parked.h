// Owner-local parked-task indexes, included by ex_loop.h in executor translation units.
// FIFO order serves in-order xshard_retries_ retry, boundary-note scans and writer promotion;
// per-connection order serves dependency polling (next_oldest, younger) and predecessor checks (older).
// Entries borrow Client/ROB lifetimes and name a shard. Remove them from every index before
// executing or forwarding: Done lets IO retire the slot. The container must be empty before
#pragma once
#include "thread.h"
#include "../net/conn.h"
#include <algorithm>
#include <deque>
#include <list>
#include <map>
#include <memory>
#include <unordered_map>

namespace tomo {
// Contract: one executor owns the container and all its indexes; no method synchronizes with
// another owner. Task copies borrow their Client and ROB slots until removed. The first park
// allocates state; empty() allocates nothing. erase/pop require a live entry, and oldest/front/
// rotation require a nonempty container. Allocation failures propagate; an exception rollback
// guarantee is not established here. removed_/added_ occupy std::deque's start/finish cursor
// offsets (16/48), so empty() compares the same words as deque::empty(); the deque-sized footprint
// keeps following ExLoop offsets.
class AtomicParkedTasks {
    using Fifo = std::list<Task>;
    using ByOp = std::multimap<uint64_t, Fifo::iterator>;
    // Borrows FIFO iterators and its rotation node from State. poll selects an oldest op id;
    // equal-id siblings rotate without allowing a younger same-connection op to pass them.
    // Its younger ones have a turn of their own (younger()): `passing` is the next of them.
    struct Connection {
        uint64_t turn = 0;
        ByOp tasks;
        ByOp::iterator poll;
        ByOp::iterator passing;
        std::list<Client*>::iterator rotation;
    };
    // Owns all three indexes. Only this executor may mutate them, and removal unlinks both
    // secondary indexes before destroying the FIFO node; the indexed Tasks own no Client.
    struct State {
        uint64_t generation = 0;
        bool polling = false;
        Fifo fifo;
        std::unordered_map<Client*, Connection> connections;
        std::list<Client*> rotation;
    };
    std::unique_ptr<State> state_;
    uint64_t reserved_ = 0;
    uint64_t removed_ = 0;
    std::byte gap_[24]{};
    uint64_t added_ = 0;
    std::byte tail_[24]{};

    void remove(Fifo::iterator task) {
        auto found = state_->connections.find(task->client);
        auto& connection = found->second;
        auto it = connection.tasks.lower_bound(task->op_id);
        while (it->second != task) ++it;
        const bool polled = connection.poll == it;
        if (connection.passing == it) ++connection.passing;
        connection.tasks.erase(it);
        if (connection.tasks.empty()) {
            state_->rotation.erase(connection.rotation);
            state_->connections.erase(found);
        } else if (polled || connection.poll->first != connection.tasks.begin()->first) {
            connection.poll = connection.tasks.begin();
            if (polled && state_->polling) {
                connection.turn = state_->generation;
                state_->rotation.splice(state_->rotation.end(), state_->rotation,
                                        connection.rotation);
            }
        }
        state_->fifo.erase(task);
        ++removed_;
    }

public:
    bool empty() const { return removed_ == added_; }
    size_t size() const { return added_ - removed_; }
    auto begin() { return state_ ? state_->fifo.begin() : Fifo::iterator{}; }
    auto end() { return state_ ? state_->fifo.end() : Fifo::iterator{}; }
    auto begin() const { return state_ ? state_->fifo.cbegin() : Fifo::const_iterator{}; }
    auto end() const { return state_ ? state_->fifo.cend() : Fifo::const_iterator{}; }
    auto erase(Fifo::iterator task) {
        auto next = std::next(task);
        remove(task);
        return next;
    }
    void push_back(const Task& task) {
        if (!state_) state_ = std::make_unique<State>();
        state_->fifo.push_back(task);
        auto [it, fresh] = state_->connections.try_emplace(task.client);
        auto& connection = it->second;
        if (fresh) {
            connection.turn = state_->generation;
            state_->rotation.push_back(task.client);
            connection.rotation = std::prev(state_->rotation.end());
            connection.passing = connection.tasks.end();
        }
        // The parts of a command take turns. One that ran and was refused comes back here, and it has had
        // its turn: so it goes in front of the part that is next, as the last of the circle. At the end of
        // its command it would be up again before those that the pointer has yet to come round to, and two
        // such parts would take all turns, also those of the younger commands behind them.
        auto place = connection.tasks.upper_bound(task.op_id);
        if (!fresh && connection.poll->first == task.op_id)
            place = connection.poll;
        else if (connection.passing != connection.tasks.end() &&
                 connection.passing->first == task.op_id)
            place = connection.passing;
        connection.tasks.emplace_hint(place, task.op_id, std::prev(state_->fifo.end()));
        if (fresh || task.op_id < connection.poll->first)
            connection.poll = connection.tasks.begin();
        ++added_;
    }
    const Task& front() const { return state_->fifo.front(); }
    // Has this task just gone back to the end of the queue?
    bool newest_is(const Task& task) const {
        if (empty()) return false;
        const Task& last = state_->fifo.back();
        return last.client == task.client && last.op_id == task.op_id && last.shard == task.shard;
    }
    // The most looks that one connection needs until all its tasks here have had one. Those of its oldest
    // command take turns (rotate_oldest), and with `passing` those of its younger ones do too (younger).
    size_t turns(bool passing) const {
        size_t most = 0;
        if (!empty())
            for (const auto& [client, connection] : state_->connections) {
                const size_t oldest = connection.tasks.count(connection.tasks.begin()->first);
                most = std::max({most, oldest, passing ? connection.tasks.size() - oldest : 0});
            }
        return most;
    }
    void pop_front() { remove(state_->fifo.begin()); }
    size_t connections() const { return empty() ? 0 : state_->connections.size(); }
    // A resumed task can remove another head at a transaction boundary or
    // park again. The count alone would then admit a follower in this lap.
    bool begin_poll() {
        if (state_->polling) return false;
        state_->polling = true;
        ++state_->generation;
        return true;
    }
    void end_poll() { state_->polling = false; }
    bool poll_pending() const {
        return !empty() &&
               state_->connections.at(state_->rotation.front()).turn != state_->generation;
    }
    const Task& oldest() const {
        return *state_->connections.at(state_->rotation.front()).poll->second;
    }
    // Rotate equal-op siblings too: a destination phase may need its source
    // fragment on this same owner. Younger operations are never polled first.
    void rotate_oldest() {
        auto& connection = state_->connections.at(state_->rotation.front());
        connection.turn = state_->generation;
        auto next = std::next(connection.poll);
        connection.poll =
            next == connection.tasks.end() || next->first != connection.tasks.begin()->first
                ? connection.tasks.begin()
                : next;
        state_->rotation.splice(state_->rotation.end(), state_->rotation, state_->rotation.begin());
    }
    // This connection's turn: the next task of its oldest command.
    Fifo::iterator next_oldest() {
        const auto task = state_->connections.at(state_->rotation.front()).poll->second;
        rotate_oldest();
        return task;
    }
    // The next task of a younger command of this connection, by turns; end() if it has none.
    // Commands of one connection keep their order where they share a key, and a fresh one passes an older one
    // that waits for another key. A parked one has to be able to as well: it can have a place in the line of
    // its key, where others wait for it (txn_writer_episode, rule 2).
    Fifo::iterator younger(Client* client) {
        if (empty()) return end();
        const auto found = state_->connections.find(client);
        if (found == state_->connections.end()) return end();
        auto& connection = found->second;
        const auto first = connection.tasks.upper_bound(connection.tasks.begin()->first);
        if (first == connection.tasks.end()) return end();
        auto& next = connection.passing;
        if (next == connection.tasks.end() || next->first < first->first) next = first;
        return (next++)->second;
    }
    void pop_oldest() { remove(next_oldest()); }
    template <class Fn>
    bool older(Client* client, uint64_t op_id, Fn&& match) const {
        if (empty()) return false;
        auto found = state_->connections.find(client);
        if (found == state_->connections.end()) return false;
        for (auto it = found->second.tasks.begin();
             it != found->second.tasks.end() && it->first < op_id; ++it)
            if (match(*it->second)) return true;
        return false;
    }
    bool promote_writer(const void* token, int32_t sid) {
        if (empty()) return false;
        for (auto it = state_->fifo.begin(); it != state_->fifo.end(); ++it) {
            if (!it->client) continue;
            auto& op = it->client->rob().at(it->op_id);
            if (&op != token || (it->shard >= 0 ? it->shard : op.shard) != sid) continue;
            auto& connection = state_->connections.at(it->client);
            if (!state_->polling || connection.turn != state_->generation)
                state_->rotation.splice(state_->rotation.begin(), state_->rotation,
                                        connection.rotation);
            if (it == state_->fifo.begin()) return false;
            state_->fifo.splice(state_->fifo.begin(), state_->fifo, it);
            return true;
        }
        return false;
    }
};
static_assert(sizeof(AtomicParkedTasks) == sizeof(std::deque<Task>));
static_assert(alignof(AtomicParkedTasks) == alignof(std::deque<Task>));
}  // namespace tomo
