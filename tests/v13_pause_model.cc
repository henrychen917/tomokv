// The versions that paused readers have, in every order of steps: docs/design/long-reads.md. Over the
// real headers, so the model cannot drift away from the code.
//
// Lists (store/list_pins.h): two readers, one from each end, and a writer that changes a node in place, puts
// another in its place, adds and removes at both ends, and gives all nodes to another version at once.
// Dense rows (store/pinned_rows.h: sets, hashes, the pieces of a string): two readers, and a writer that
// changes a row, appends one, and removes one by moving the last into its place.
// Every sequence of DEPTH steps from a small start is run, a reader reads one node or row per step, and at the
// end all go on to their ends. Each must have read what was there when it came, and nothing is left behind the
// last one. Then the notices of the writer, one after the other, are left out: each time a reader sees
// something else, or the notice is not needed.
#include "src/store/typeval.h"
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

using namespace tomo;
namespace {
int failures = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok" : "FAIL", what.c_str());
    failures += !ok;
}

struct Rules {
    bool keep = true;     // a node or row says that it is about to change
    bool links = true;    // ... that only a link of it changes; of rows: that the last one moves
    bool born = true;     // a node is new
    bool leaves = true;   // a node leaves
    bool inherit = true;  // all nodes go to another version
};

// ---------------------------------------------------------------------------------------------- lists
struct Lists {
    enum Step { ChangeFirst, ChangeLast, ReplaceFirst, ReplaceLast, PushFront, PushBack, PopFront, PopBack, GiveAway,
                Read0, Read1, Leave0, Leave1, Steps };
    struct Reader {
        std::unique_ptr<ListVersion> version;
        const ListNode* at;
        std::string want;
        size_t read = 0;
    };
    Rules rules;
    ListVal list;
    std::string now;  // what the list shows, a letter per node
    char letter = 'a';
    std::optional<Reader> readers[2];
    std::vector<std::unique_ptr<ListNode>> freed;  // where a notice is left out: as good as freed, and readable
    bool right = true;

    explicit Lists(const Rules& r) : rules(r) {
        for (int i = 0; i < 3; ++i) push(false);
    }
    ~Lists() {
        for (auto& reader : readers) reader.reset();
        while (list.head) delete std::exchange(list.head, list.head->next);
    }
    ListNode* fresh() {
        auto* node = new ListNode;
        node->values.append(Slice(&letter, 1));
        return node;
    }
    void links(ListNode* node) {
        if (rules.links) list.keep_links(node);
    }
    void gone(ListNode* node) {
        if (rules.leaves) return list.drop(node);
        node->values.clear();
        node->prev = node->next = nullptr;
        freed.emplace_back(node);
    }
    void put(ListNode* node, ListNode* before, ListNode* behind) {
        links(before);
        links(behind);
        node->prev = before;
        node->next = behind;
        (before ? before->next : list.head) = node;
        (behind ? behind->prev : list.tail) = node;
        if (rules.born) list.born(node);
    }
    void push(bool front) {
        put(fresh(), front ? nullptr : list.tail, front ? list.head : nullptr);
        now.insert(front ? now.begin() : now.end(), letter++);
    }
    bool read(int i) {
        auto& reader = readers[i];
        if (!reader) {
            if (now.empty()) return false;
            reader = Reader{std::make_unique<ListVersion>(list), i ? list.tail : list.head,
                            i ? std::string(now.rbegin(), now.rend()) : now};
            return true;
        }
        if (!reader->at) return false;
        const auto view = reader->version->view(reader->at);
        Compact::Entry entry;
        right = right && reader->read < reader->want.size() && view.values->first(entry) && entry.value.n == 1 &&
                entry.value.p[0] == reader->want[reader->read];
        ++reader->read;
        reader->at = right ? (i ? view.prev : view.next) : nullptr;
        return true;
    }
    // False: this step is not possible here.
    bool step(int what) {
        const bool first = what == ChangeFirst || what == ReplaceFirst || what == PushFront || what == PopFront;
        ListNode* const node = first ? list.head : list.tail;
        switch (what) {
            case ChangeFirst: case ChangeLast: {
                if (!node) return false;
                if (rules.keep) list.keep(node);
                Compact::Entry entry;
                node->values.first(entry);
                node->values.replace(entry, Slice(&letter, 1));
                (first ? now.front() : now.back()) = letter++;
                return true;
            }
            case ReplaceFirst: case ReplaceLast: {
                if (!node) return false;
                put(fresh(), node->prev, node->next);
                gone(node);
                (first ? now.front() : now.back()) = letter++;
                return true;
            }
            case PushFront: case PushBack: return push(first), true;
            case PopFront: case PopBack: {
                if (!node) return false;
                ListNode* const other = first ? node->next : node->prev;
                links(other);
                (first ? list.head : list.tail) = other;
                if (other) (first ? other->prev : other->next) = nullptr;
                else list.head = list.tail = nullptr;
                gone(node);
                now.erase(first ? now.begin() : now.end() - 1);
                return true;
            }
            case GiveAway: {  // list_writable in t_list.cc: other nodes with the same elements
                if (!node) return false;
                if (!rules.inherit) {
                    while (list.head) {
                        ListNode* next = list.head->next;
                        list.head->values.clear();
                        list.head->prev = list.head->next = nullptr;
                        freed.emplace_back(std::exchange(list.head, next));
                    }
                } else if (list.pins) {
                    list.pins->inherit(list);
                }
                list.leave_chain();
                const char keep = letter;
                for (char c : now) {
                    letter = c;
                    put(fresh(), list.tail, nullptr);
                }
                letter = keep;
                return true;
            }
            case Read0: case Read1: return read(what - Read0);
            default:
                if (!readers[what - Leave0]) return false;
                readers[what - Leave0].reset();
                return true;
        }
    }
    bool finish() {
        for (int i = 0; i < 2; ++i) {
            while (right && readers[i] && readers[i]->at) read(i);
            right = right && (!readers[i] || readers[i]->read == readers[i]->want.size());
        }
        for (auto& reader : readers) reader.reset();
        return right && !list.pins;
    }
};

// ---------------------------------------------------------------------------------------------- dense rows
struct Rows {
    enum Step { Change0, Change1, Change2, Append, Remove0, Remove1, Read0, Read1, Leave0, Leave1, Steps };
    struct Reader {
        std::shared_ptr<PinnedRows<char>::Version> version;
        std::string want;
        uint32_t read = 0;
    };
    Rules rules;
    std::string now = "abc";
    char letter = 'd';
    PinnedRows<char> versions;
    std::optional<Reader> readers[2];
    bool right = true;

    explicit Rows(const Rules& r) : rules(r) {}
    bool read(int i) {
        auto& reader = readers[i];
        if (!reader) {
            reader = Reader{versions.pin(static_cast<uint32_t>(now.size())), now};
            return true;
        }
        if (reader->read == reader->want.size()) return false;
        const uint32_t at = reader->read++;
        const char* old = reader->version->lookup(at);
        right = right && (old || at < now.size()) && (old ? *old : now[at]) == reader->want[at];
        return true;
    }
    bool step(int what) {
        switch (what) {
            case Change0: case Change1: case Change2: {
                const uint32_t at = what - Change0;
                if (at >= now.size()) return false;
                if (rules.keep) versions.preserve(at, [&] { return now[at]; });
                now[at] = letter++;
                return true;
            }
            case Append: return now.push_back(letter++), true;
            case Remove0: case Remove1: {
                const uint32_t at = what - Remove0;
                if (at >= now.size()) return false;
                const uint32_t last = static_cast<uint32_t>(now.size()) - 1;
                if (rules.leaves) versions.preserve(at, [&] { return now[at]; });
                if (rules.links && at != last) versions.preserve(last, [&] { return now[last]; });
                now[at] = now[last];
                now.pop_back();
                return true;
            }
            case Read0: case Read1: return read(what - Read0);
            default:
                if (!readers[what - Leave0]) return false;
                readers[what - Leave0].reset();
                return true;
        }
    }
    bool finish() {
        for (int i = 0; i < 2; ++i)
            while (right && readers[i] && readers[i]->read < readers[i]->want.size()) read(i);
        for (auto& reader : readers) reader.reset();
        return right && !versions.has_readers();
    }
};

// Every sequence of `depth` possible steps. One with an impossible step is a shorter one, and that is the
// beginning of others. Stops at the first wrong answer when a rule is left out.
template <class World>
bool every(const Rules& rules, int depth, uint64_t& runs, std::string* found = nullptr) {
    std::vector<int> steps(depth, 0);
    bool holds = true;
    for (;;) {
        World world(rules);
        int done = 0;
        while (done < depth && world.step(steps[done])) ++done;
        if (done == depth) {
            ++runs;
            if (!world.finish()) {
                holds = false;
                if (found) {
                    for (int s : steps) *found += (found->empty() ? "" : " ") + std::to_string(s);
                    return false;
                }
            }
        }
        // The next one in order: whatever comes behind an impossible step is skipped.
        int at = std::min(done, depth - 1);
        for (int i = at + 1; i < depth; ++i) steps[i] = 0;
        while (at >= 0 && ++steps[at] == World::Steps) steps[at--] = 0;
        if (at < 0) return holds;
    }
}
template <class World>
void prove(const char* name, int depth, const std::vector<std::pair<const char*, bool Rules::*>>& needed,
           const std::vector<std::pair<const char*, bool Rules::*>>& cost) {
    uint64_t runs = 0;
    const bool holds = every<World>({}, depth, runs);
    check(holds, std::string(name) + ": in " + std::to_string(runs) + " orders of " + std::to_string(depth) +
                     " steps every reader read what was there when it came, and nothing is left");
    for (const auto& [label, rule] : needed) {
        Rules without;
        without.*rule = false;
        std::string found;
        uint64_t some = 0;
        const bool still = every<World>(without, depth, some, &found);
        check(!still, std::string(name) + ": without " + label + " a reader sees something else (steps " + found + ")");
    }
    for (const auto& [label, rule] : cost) {
        Rules without;
        without.*rule = false;
        uint64_t some = 0;
        check(every<World>(without, depth - 1, some),
              std::string(name) + ": " + label + " saves work and decides nothing");
    }
}
}  // namespace

int main() {
    prove<Lists>("lists", 6,
                 {{"the notice that a node changes in place", &Rules::keep},
                  {"the notice that a link changes", &Rules::links},
                  {"the notice that a node leaves", &Rules::leaves},
                  {"giving the nodes to the version", &Rules::inherit}},
                 {{"the notice that a node is new", &Rules::born}});
    prove<Rows>("dense rows", 7,
                {{"the notice that a row changes", &Rules::keep},
                 {"the notice that the last row moves", &Rules::links},
                 {"the notice that a row is removed", &Rules::leaves}},
                {});
    std::printf("%s\n", failures ? "FAILED" : "PASS");
    return failures != 0;
}
