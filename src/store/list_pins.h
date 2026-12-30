// Versions of an expanded list for readers that go on in slices (cmd/long_yield.h).
//
// A list of packed nodes has no dense row index that survives a push at the head, so a version is
// kept by node address, in the spirit of PinnedRows: a reader walks the nodes as they are and looks
// each address up here first. A writer says what it is about to do to a node, and only the first
// change of a node after the newest reader costs anything:
//   keep(node)        the pack changes in place: its pack and links are copied (one node, 8 KiB by default)
//   keep_links(node)  only a link changes because a neighbour comes or goes: two pointers are saved
//   drop(node)        the node leaves the list: its pack moves here, nothing is copied
//   born(node)        the node came after the newest reader: no reader can reach it, nothing is ever saved
//   inherit(list)     the list gives up all its nodes at once (key deleted, other nodes put in their place):
//                     the version stays here as it is
// Every save carries the reader epoch that was newest when it was made. A reader of epoch e takes,
// for an address, the oldest save with a tag of e or more, else the live node: nothing changed it
// since the reader came. So a writer pays per node it changes and not per reader, and a reader pays
// one lookup per node. Saves older than the oldest reader go when a reader ends, the registry goes
// with the last one.
//
// A move between shards makes a second version that shares the nodes (ListVal::chain). That changes nothing
// here: shared nodes are not changed in place by anybody, and what lies behind a node is asked of the
// version that the reader came to, never of the node, whose links may be those of another version.
//
// Owner thread only. Included by typeval.h after ListVal. A failed allocation never lets a reader
// fall through to a changed node: every reader that might have needed the save fails instead.
#pragma once
#include <cstdint>
#include <memory>
#include <new>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace tomo {

class ListPins {
public:
    struct View {
        const Compact* values;
        const ListNode* prev;
        const ListNode* next;
    };

    explicit ListPins(ListVal* list) : list_(list) {}
    ListPins(const ListPins&) = delete;
    ListPins& operator=(const ListPins&) = delete;

    ListVal* list() const { return list_; }
    void detach() { list_ = nullptr; }
    bool has_readers() const { return !readers_.empty(); }

    // A reader comes. Readers that come without a change between them share an epoch, as long as one of them is
    // here: the last entry can be that of an older epoch, whose readers outlived those of the newest.
    uint64_t enter() {
        if (dirty_ || readers_.empty() || readers_.back().first != epoch_) {
            ++epoch_;
            fresh_.clear();
            dirty_ = false;
            readers_.push_back({epoch_, 1});
        } else {
            ++readers_.back().second;
        }
        return epoch_;
    }
    // A reader ends. True: it was the last one, the caller frees the registry.
    bool leave(uint64_t epoch) noexcept {
        for (size_t i = 0; i < readers_.size(); ++i) {
            if (readers_[i].first != epoch) continue;
            if (--readers_[i].second) return false;
            readers_.erase(readers_.begin() + i);
            break;
        }
        if (readers_.empty()) return true;
        prune(readers_.front().first);
        return false;
    }

    // The node at this address as the reader of `epoch` must see it. Throws when a save that the
    // reader may need could not be made.
    View view(const ListNode* node, uint64_t epoch) const {
        if (epoch <= failed_) throw std::bad_alloc();
        const Compact* values = nullptr;
        const Save* links = nullptr;
        if (const auto it = saves_.find(node); it != saves_.end()) {
            for (const Save& save : it->second) {
                if (save.tag < epoch) continue;
                if (!links) links = &save;
                if (save.has_values) {
                    values = &save.values;
                    break;
                }
            }
        }
        // A node that left the list has a save with its pack and links: the freed node is never read.
        if (links) return {values ? values : &node->values, links->prev, links->next};
        const ListVal& list = version(epoch);
        return {&node->values, list.prev(node), list.next(node)};
    }

    void keep(ListNode* node) noexcept { save(node, true, false); }
    void keep_links(ListNode* node) noexcept {
        if (node) save(node, false, false);
    }
    void drop(ListNode* node) noexcept {
        if (!fresh_.erase(node)) save(node, true, true);
        delete node;
    }
    void born(ListNode* node) noexcept {
        dirty_ = true;
        try {
            fresh_.insert(node);
        } catch (...) {
            // Not known as new: it is saved like an old node, which costs a copy and nothing else.
        }
    }
    void inherit(ListVal& list) noexcept {
        // The newest reader has its version here already: nobody has seen the nodes that came after it.
        if (!list.head || (!inherited_.empty() && inherited_.back().first == epoch_)) return;
        dirty_ = true;
        try {
            auto version = std::make_unique<ListVal>();
            inherited_.reserve(inherited_.size() + 1);
            list.give_nodes(*version);
            inherited_.emplace_back(epoch_, std::move(version));
        } catch (...) {
            // The list still has them and frees them, so no reader may walk them any more.
            failed_ = epoch_;
        }
    }

private:
    // The list as the readers of this epoch have it.
    const ListVal& version(uint64_t epoch) const {
        for (const auto& [tag, list] : inherited_)
            if (tag >= epoch) return *list;
        return *list_;
    }
    struct Save {
        uint64_t tag = 0;
        const ListNode* prev = nullptr;
        const ListNode* next = nullptr;
        bool has_values = false;
        Compact values;
    };

    void save(ListNode* node, bool values, bool leaving) noexcept {
        if (!leaving && fresh_.count(node)) return;
        dirty_ = true;
        try {
            auto& history = saves_[node];
            if (history.empty() || history.back().tag != epoch_) {
                history.emplace_back();
                history.back().tag = epoch_;
                history.back().prev = node->prev;
                history.back().next = node->next;
            }
            Save& last = history.back();
            if (values && !last.has_values) {
                if (leaving) last.values = std::move(node->values);
                else last.values = node->values;
                last.has_values = true;
            }
        } catch (...) {
            failed_ = epoch_;
        }
    }
    void prune(uint64_t oldest) noexcept {
        for (auto it = saves_.begin(); it != saves_.end();) {
            auto& history = it->second;
            size_t gone = 0;
            while (gone < history.size() && history[gone].tag < oldest) ++gone;
            if (gone == history.size()) {
                it = saves_.erase(it);
                continue;
            }
            if (gone) history.erase(history.begin(), history.begin() + gone);
            ++it;
        }
        std::erase_if(inherited_, [&](const auto& version) { return version.first < oldest; });
    }

    ListVal* list_;
    std::unordered_map<const ListNode*, std::vector<Save>> saves_;
    std::unordered_set<const ListNode*> fresh_;
    std::vector<std::pair<uint64_t, std::unique_ptr<ListVal>>> inherited_;  // epoch and version, oldest first
    std::vector<std::pair<uint64_t, uint32_t>> readers_;  // epoch and its readers, oldest first
    uint64_t epoch_ = 0, failed_ = 0;
    bool dirty_ = true;
};

// What a reader holds of a list of many nodes from one slice to the next.
class ListVersion {
    ListPins* pins_;
    uint64_t epoch_ = 0;

public:
    explicit ListVersion(ListVal& list) {
        const bool fresh = !list.pins;
        if (fresh) list.pins = new ListPins(&list);
        pins_ = list.pins;
        try {
            epoch_ = pins_->enter();
        } catch (...) {
            if (fresh) delete std::exchange(list.pins, nullptr);
            throw;
        }
    }
    ListVersion(const ListVersion&) = delete;
    ListVersion& operator=(const ListVersion&) = delete;
    ~ListVersion() {
        if (!pins_->leave(epoch_)) return;
        if (ListVal* list = pins_->list()) list->pins = nullptr;
        delete pins_;
    }
    ListPins::View view(const ListNode* node) const { return pins_->view(node, epoch_); }
};

inline void ListVal::keep(ListNode* node) {
    if (__builtin_expect(pins != nullptr, false)) pins->keep(node);
}
inline void ListVal::keep_links(ListNode* node) {
    if (__builtin_expect(pins != nullptr, false)) pins->keep_links(node);
}
inline void ListVal::born(ListNode* node) {
    if (__builtin_expect(pins != nullptr, false)) pins->born(node);
}
inline void ListVal::drop(ListNode* node) {
    if (__builtin_expect(pins != nullptr, false)) pins->drop(node);
    else delete node;
}
inline void ListVal::leave_to_readers() noexcept {
    pins->inherit(*this);
    pins->detach();
}
inline void ListVal::give_nodes(ListVal& other) noexcept {
    other.head = std::exchange(head, nullptr);
    other.tail = std::exchange(tail, nullptr);
    other.chain = std::move(chain);
    other.from = std::exchange(from, nullptr);
    other.to = std::exchange(to, nullptr);
    other.before = std::exchange(before, nullptr);
    other.behind = std::exchange(behind, nullptr);
    other.left_out = std::exchange(left_out, 0);
}

}  // namespace tomo
