// When was a key last used? The five bits in its header (KvObj::eviction_meta) name a STEP: a stretch
// of time in which some of the keys were used. An LRU policy takes the key of the oldest step that it
// meets, OBJECT IDLETIME answers from the times of the steps. One UseSteps per store, its owner's alone.
//
// THE RULE: while keys are evicted, a step ends when it has got its share of the keys. So steps are short
// in a cache that turns over fast and long in one that does not, and they always spread over the keys that
// are there. A key counts as older than another only if it was used earlier, and two keys of one step
// are at most a share apart in the order of their last use. (A step used to be 256 seconds. Which of the
// keys used within that time was evicted was left to chance.)
//   - The share is one part in `maxmemory-samples`. The oldest of n keys drawn at random is that much
//     off the oldest of all as it is, on average; a finer order would be lost in the draw.
//   - A step in which a key was used ends after `longest` in any case: for the evictions to come, and so
//     that OBJECT IDLETIME has something to go by. That is a second, or as long as it takes to keep the
//     walks (below) under a thousandth of the owner's time.
//   - A use costs something only if the key is not in the open step yet. While nobody is evicted that is
//     once in `longest` for each key, however often it is read. Each eviction pays for kPerEviction such
//     uses more, and only steps that are paid for are ended by their share.
//
// THE NAMES. There are 32. A new step takes one that no key carries, so it cannot be taken for the step
// that had the name before. When there is none the open step goes on: the order stays right and gets
// coarser. Names come back in two ways:
//   - The last key that carries it is used, replaced or gone. Every name has the number of keys that may
//     carry it (keys_), which is at least as many as do.
//   - A walk over the keys, when a quarter of the names is left. First, neighbours that hold no more
//     than a share together become one step, and one of the two names is `away`: from then on it
//     means the same as the other. The walk gives each key that carries it the other name (`visited`).
//     A key that moves in the table meanwhile gets it with the move. After the walk nobody carries it.
//     The owner walks a few keys at a time, as many as the uses that take the names call for.
//
// OTHER READERS. Workers that read without the owner (`read-local`) tell him of a use by a report, which
// costs the two about half of what the read costs. So the owner says for which steps they need not
// (`silent`), and until when: he may be asleep. For an LRU policy those are the steps that hold the newer
// half of the keys, or more as long as fewer reports are paid for: evictions pay for them, and while
// there are none a small part of the time does. For another policy it is the steps of the last kReportMs.
//
// docs/design/memory-and-eviction.md has the proof, the figures and where each number in this rule comes from.
// tests/use_steps_model.cc tries every order of steps on this very class.
#pragma once
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <utility>

// The model takes each of the rules out in turn (tests/use_steps_model.cc).
#ifndef TOMO_USE_RULE
#define TOMO_USE_RULE(name) true
#endif

namespace tomo {

// Whether a policy goes by the last use, among how many keys, and how many of them it draws.
struct UseChoice {
    uint64_t keys = 0;
    uint32_t samples = 1;
    bool ordered = false;
    bool readers = false;  // other workers read here
};

template <unsigned Bits>
class UseStepsOf {
public:
    using Name = uint8_t;
    using Names = uint32_t;  // a set, one bit for each
    using Choice = UseChoice;
    static constexpr unsigned kNames = 1u << Bits;
    static constexpr unsigned kQuarter = kNames / 4;
    // What the bits of an object say that was built while no limit was set. No step ever has this name.
    static constexpr Name kUnrecorded = 0;
    // OBJECT IDLETIME answers in seconds.
    static constexpr int64_t kUnitMs = 1000;
    // A key that other workers read is reported at least once in this time or a little more, and OBJECT
    // IDLETIME is exact to that for it.
    static constexpr int64_t kReportMs = 256 * kUnitMs;
    // Uses that an eviction pays for, and what a report by another worker counts for. An eviction and the
    // new key behind it cost as much as some hundred such uses, a report as much as some eight.
    static constexpr unsigned kPerEviction = 64, kPerReport = 8;
    // While nobody is evicted a millisecond pays for one report. That takes the two workers some
    // five-thousandth of it, for each shard.
    static constexpr int64_t kReportsPerMs = 1;

    // ---- uses ----------------------------------------------------------------------------------------
    // The name that a use gives to a key. One that has it already needs nothing.
    Name open() const { return open_; }
    // A key gets that name; `counts` if the policy chooses among such keys. True: the step is full, close().
    bool enter(bool counts = true) {
        if (!counts) return ++keys_[open_], false;
        return !--left_;
    }
    // A key that carries this name has got another one, or has left the table.
    void leave(Name carried) {
        if (--keys_[carried] == (TOMO_USE_RULE(NamesOfNobody) ? 0 : 1)) emptied(carried);
    }
    // A key gets the name of a step that is over.
    void enter_closed(Name name) {
        ++keys_[name];
        if (TOMO_USE_RULE(SeenWhenEntered)) ++seen_[name];
    }
    // Uses of these keys by other workers need no report, up to this time.
    Names silent() const { return silent_; }
    int64_t silent_until() const { return until_; }
    void reported() {
        // A step is silent or not as a whole, so its keys can bring more reports than are paid for. The
        // time that comes makes up for them.
        if (credit_ >= kPerReport) credit_ -= kPerReport;
        else spare_ -= kPerReport;
    }
    // A key was evicted. True: what is silent can have changed.
    bool evicted(int64_t now, const Choice& choice) {
        credit_ += kPerEviction;
        if (!choice.ordered) return false;
        if (part_ == kNever && credit_ >= share_of(choice)) pace(choice, held(open_));
        else if (!choice.readers || credit_ < look_again_) return false;
        refresh(now, now, choice);
        return true;
    }

    // ---- time ----------------------------------------------------------------------------------------
    // The limit is switched on. Until now keys can have come, gone and been used without anybody noting it.
    void start(int64_t now, uint64_t keys, const Choice& choice) {
        for (unsigned i = 0; i < count_; ++i) last_[line_[i]] = now;
        for (unsigned name = 0; name < kNames; ++name)
            if (used_ >> name & 1) keys_[name] = uint32_t(std::min<uint64_t>(keys, kNever));
        share_ = left_;
        if (count_ < 2) (void)open_next(now);
        began_[open_] = now;
        pace(choice, held(open_));
        refresh(now, now, choice);
        if (walking_) count_walk(now);  // from the beginning
    }
    // The same, but the bits of the keys meant something else. Every name is away, and a walk makes them all
    // kUnrecorded. Only a key whose bits happen to name the open step counts as used in it.
    void start_over(int64_t now, uint64_t keys, const Choice& choice) {
        *this = UseStepsOf{longest_};
        used_ = kAll;
        open_ = kNames - 1;
        line_[count_++] = open_;
        order_[open_] = ++ordinal_;
        for (unsigned name = 1; name < open_; ++name) to_[name] = kUnrecorded;
        away_ = kAll & ~bit(open_) & ~bit(kUnrecorded);
        start(now, keys, choice);
        count_walk(now);
        starting_over_ = true;
    }
    bool starting_over() const { return starting_over_; }
    // The table is empty.
    void reset() { *this = UseStepsOf{longest_}; }

    // When time has something to do, on the owner's clock. `before`: when it last served a use.
    int64_t due() const { return due_ms_; }
    void tick(int64_t now, int64_t before, const Choice& choice) {
        if (now - began_[open_] >= longest_) {
            earn(now, choice);
            if (!held(open_)) began_[open_] = now;  // nobody used a key in it
            else if (open_next(now)) pace(choice, 0);
        }
        refresh(now, before, choice);
    }
    // The open step is full. Without a name for the next one it goes on for another share.
    void close(int64_t now, const Choice& choice) {
        earn(now, choice);
        (void)open_next(now);
        pace(choice, 0);
        refresh(now, now, choice);
    }
    // Another policy, or it draws another number of keys.
    void choose(int64_t now, const Choice& choice) {
        pace(choice, held(open_));
        refresh(now, now, choice);
    }

    // ---- what the steps are for --------------------------------------------------------------------
    // The larger, the later was a key used that carries this name.
    uint64_t order(Name carried) const { return order_[to_[carried]]; }
    // For how long at least a key that carries it has not been used, in milliseconds.
    int64_t idle_ms(Name carried, int64_t now) const {
        const Name name = to_[carried];
        return silent_ >> name & 1 ? 0 : std::max<int64_t>(0, now - last_[name]);
    }
    // The step that a use at this instant belongs to: a report can come late. An open step that nobody
    // used begins anew, so there can be time between two steps. It belongs to the later one.
    Name at(int64_t instant) const {
        unsigned i = count_ - 1;
        while (i && began_[line_[i]] > instant) --i;
        if (line_[i] != open_ && !(silent_ >> line_[i] & 1) && last_[line_[i]] < instant) ++i;
        return line_[i];
    }
    // For a key that RESTORE says has been idle for so long: a step of just that time while there are
    // names to spare, otherwise the nearest.
    Name idle_for(int64_t idle, int64_t now) {
        const int64_t instant = now - idle;
        if (idle < kUnitMs || instant >= began_[open_]) return open_;
        const auto off = [&](unsigned i) { return std::abs(last_[line_[i]] - instant); };
        unsigned nearest = 0;
        for (unsigned i = 1; i < count_; ++i)
            if (off(i) <= off(nearest)) nearest = i;
        const Names left = kAll & ~used_;
        if (off(nearest) < kUnitMs || std::popcount(left) <= int(kQuarter)) return line_[nearest];
        unsigned behind = 1;  // the first step that ended later
        while (line_[behind] != open_ && !(silent_ >> line_[behind] & 1) && last_[line_[behind]] <= instant)
            ++behind;
        std::copy_backward(line_ + behind, line_ + count_, line_ + count_ + 1);
        const Name name = line_[behind] = Name(std::countr_zero(left));
        ++count_;
        take(name, instant);
        for (unsigned i = behind; i < count_; ++i) order_[line_[i]] = ++ordinal_;
        return name;
    }

    // ---- the walk ------------------------------------------------------------------------------------
    // Names run short: the owner has to go through its keys.
    bool walk_wanted() const { return !walking_ && std::popcount(used_) >= int(kNames - kQuarter); }
    bool walking() const { return walking_; }
    // Settles which steps become one. Two neighbours that hold more than a share together never do, so at
    // most two steps per share are left, and a quarter of the names at least comes back.
    void begin_walk(int64_t now, const Choice& choice) {
        const uint64_t most = choice.ordered ? share_of(choice) : UINT64_MAX;
        uint64_t keys[kNames];
        std::copy(keys_, keys_ + kNames, keys);
        for (;;) {
            unsigned best = 0;
            double narrowest = std::numeric_limits<double>::infinity();
            // Not the open step, and none whose keys are used without getting another name.
            for (unsigned i = 0; i + 1 < count_ && !(silent_ >> line_[i + 1] & 1); ++i) {
                const Name older = line_[i], newer = line_[i + 1];
                if (keys[older] + keys[newer] > most) continue;
                // How long the two steps lasted together, as a part of the time since: by so much the
                // answer of OBJECT IDLETIME gets less exact. Nothing within the second it is exact to.
                const double width = double(last_[newer] - began_[older]);
                const double age = double(std::max<int64_t>(1, now - began_[older]));
                const double part = width < double(kUnitMs) ? 0 : width / age;
                if (part < narrowest) narrowest = part, best = i + 1;
            }
            // Whatever nobody can tell apart, and beyond that until half of the names are back.
            if (!best || (narrowest > 0 && count_ <= kNames / 2)) break;
            join(best - 1, keys);
        }
        count_walk(now);
    }
    // The name that a key has to carry. For every key that is there, at least once, before end_walk.
    Name visited(Name carried) {
        const Name name = to_[carried];
        ++seen_[name];
        if (name != carried) --keys_[carried], keys_[name] += TOMO_USE_RULE(CountTheRenamed);
        return name;
    }
    // Which part of the walk should be done by now, for it to end before the names do.
    double walk_due(int64_t now) const {
        const double by_time = double(now - walk_since_) / (double(longest_) * walk_names_);
        if (part_ == kNever) return by_time;
        return std::max(by_time, double(entered_ + share_ - left_ - walk_from_) / (double(part_) * walk_names_));
    }
    void end_walk(int64_t now, const Choice& choice) {
        walking_ = starting_over_ = false;
        used_ &= ~std::exchange(away_, 0);
        if (!TOMO_USE_RULE(OnlyWhatWasClosed)) walked_ = used_;
        for (unsigned name = 0; name < kNames; ++name) {
            to_[name] = Name(name);
            // Both count every key that carries it. Who left before its visit is in seen_ not, who
            // left behind it is in keys_ not.
            if (walked_ >> name & 1) keys_[name] = std::min(keys_[name], seen_[name]);
        }
        for (unsigned i = count_ - 1; i-- > 1;)
            if (!keys_[line_[i]]) forget(line_[i]);
        refresh(now, now, choice);
    }
    // How long a whole walk takes. There is one per quarter of the names at most, so steps of this length
    // keep it to a thousandth of the time.
    void walk_takes(double ms) { longest_ = std::max(kUnitMs, int64_t(ms * 1000 / kQuarter)); }

    // ---- for tests ---------------------------------------------------------------------------------
    unsigned steps() const { return count_; }
    Name step(unsigned i) const { return line_[i]; }  // the oldest first
    // The keys that carry this name, at most.
    uint32_t held(Name name) const { return keys_[name] + (name == open_ ? share_ - left_ : 0); }
    uint32_t part() const { return part_; }
    Names used() const { return used_; }
    Names away() const { return away_; }
    Name means(Name carried) const { return to_[carried]; }
    int64_t longest() const { return longest_; }
    uint64_t credit() const { return credit_; }
    void grant(uint64_t credit) { credit_ = credit, spare_ = int64_t(credit); }
    bool looks_again() const { return look_again_ != kAlways; }
    uint32_t seen(Name name) const { return walking_ ? seen_[name] : 0; }
    Names counted() const { return walking_ ? walked_ : 0; }
    uint32_t left() const { return left_; }
    int64_t began(Name name) const { return began_[name]; }
    int64_t last(Name name) const { return last_[name]; }
    template <class Change>
    void each_time(Change&& change) {
        for (unsigned name = 0; name < kNames; ++name) change(began_[name]), change(last_[name]);
        change(due_ms_), change(walk_since_), change(until_);
    }

    UseStepsOf() : UseStepsOf(kUnitMs) {}

private:
    static constexpr uint32_t kNever = std::numeric_limits<uint32_t>::max();
    static constexpr uint64_t kAlways = std::numeric_limits<uint64_t>::max();
    static constexpr Names kAll = Bits == 5 ? ~Names{0} : (Names{1} << (kNames & 31)) - 1;
    static constexpr Names bit(unsigned name) { return Names{1} << name; }

    explicit UseStepsOf(int64_t longest) : longest_(longest) {
        for (unsigned name = 0; name < kNames; ++name) to_[name] = Name(name);
    }

    static uint64_t share_of(const Choice& choice) {
        const uint64_t parts = std::clamp<uint64_t>(choice.samples, 1, kQuarter);  // see begin_walk
        return std::clamp<uint64_t>((choice.keys + parts - 1) / parts, 1, kNever - 1);
    }
    // The open step takes so many keys more. Those that have entered it so far are counted.
    void fill(uint64_t keys) {
        keys_[open_] += share_ - left_;
        entered_ += share_ - left_;
        left_ = share_ = uint32_t(keys);
    }

    void take(Name name, int64_t began) {
        used_ |= bit(name);
        to_[name] = name;
        keys_[name] = seen_[name] = 0;
        began_[name] = last_[name] = began;
    }
    // A new step, if there is a name for it. The one that was open is over with that.
    bool open_next(int64_t now) {
        const Names left = kAll & ~used_;
        if (!left && TOMO_USE_RULE(GoOnWithout)) return false;
        if (!left) forget(line_[1]);  // (what the rule keeps from happening)
        fill(kNever);
        const Name over = std::exchange(open_, Name(std::countr_zero(kAll & ~used_)));
        take(open_, now);
        order_[open_] = ++ordinal_;
        line_[count_++] = open_;
        if (!keys_[over]) emptied(over);
        return true;
    }
    // Nobody carries this name any more. A name that is away stays so until the walk ends, and so does the
    // step whose keys can still carry such a name.
    [[gnu::noinline]] void emptied(Name name) {
        if (name == open_ || name == kUnrecorded || away_ >> name & 1) return;
        if (TOMO_USE_RULE(AlsoByOtherNames))
            for (unsigned other = 0; other < kNames; ++other)
                if (other != name && to_[other] == name) return;
        forget(name);
    }
    void forget(Name name) {
        used_ &= ~bit(name);
        walked_ &= ~bit(name);  // whoever has it next was not there when the walk began
        silent_ &= ~bit(name);
        count_ = unsigned(std::remove(line_, line_ + count_, name) - line_);
    }
    // Two neighbours become one step. The name that fewer keys carry goes away.
    void join(unsigned i, uint64_t* keys) {
        const Name older = line_[i], newer = line_[i + 1];
        const bool keep_older = older == kUnrecorded || keys[older] >= keys[newer];
        const Name kept = keep_older ? older : newer, gone = keep_older ? newer : older;
        for (Name& name : to_)
            if (name == gone) name = kept;
        keys[kept] += keys[gone];
        // A step that RESTORE has put between two others need not have begun and ended between them.
        began_[kept] = std::min(began_[older], began_[newer]);
        last_[kept] = std::max(last_[older], last_[newer]);
        order_[kept] = order_[newer];
        away_ |= bit(gone);
        if (!TOMO_USE_RULE(AwayUntilWalked)) used_ &= ~bit(gone);
        std::copy(line_ + i + 2, line_ + count_, line_ + i + 1);
        line_[i] = kept;
        --count_;
    }
    void count_walk(int64_t now) {
        walking_ = true;
        std::fill(seen_, seen_ + kNames, 0);
        walked_ = used_ & ~away_ & ~bit(open_);
        walk_from_ = entered_ + share_ - left_;
        walk_since_ = now;
        walk_names_ = std::max(1, std::popcount(kAll & ~used_));
    }

    // What the time of the open step pays for, when it ends.
    void earn(int64_t now, const Choice& choice) {
        const int64_t ms = std::clamp<int64_t>(now - began_[open_], 0, kReportMs);
        spare_ = std::min(spare_ + ms * kReportsPerMs * kPerReport, int64_t(choice.keys) * kPerReport);
    }
    // When the open step ends, that holds `there` keys: with its share if the evictions so far pay for one,
    // otherwise only by time.
    void pace(const Choice& choice, uint64_t there) {
        const uint64_t share = share_of(choice);
        credit_ = std::min<uint64_t>(credit_, choice.keys * kPerReport);
        part_ = kNever;
        if (choice.ordered && credit_ >= share) part_ = uint32_t(share), credit_ -= share;
        fill(part_ == kNever ? kNever : there < share ? share - there : 1);
    }

    // Behind every change of the steps: which are silent, and when time has something to do.
    void refresh(int64_t now, int64_t before, const Choice& choice) {
        due_ms_ = began_[open_] + longest_;
        if (due_ms_ <= now) due_ms_ = now + kUnitMs;  // no name was left
        Names silent = bit(open_);
        if (choice.readers) {
            // Reports of the older half of the keys if so many are paid for, otherwise of the oldest part.
            // The newer half is far from being evicted.
            const uint64_t credit = credit_ + uint64_t(std::max<int64_t>(0, spare_));
            const uint64_t paid = choice.ordered ? std::min(credit / kPerReport, choice.keys / 2) : 0;
            look_again_ = paid < choice.keys / 2 ? credit_ + choice.keys / kQuarter : kAlways;
            uint64_t newer = share_of(choice);
            for (unsigned i = count_ - 1; i-- > 1;) {
                const Name name = line_[i];
                newer += keys_[name];
                if ((paid && newer > choice.keys - paid) || now - began_[name] >= kReportMs) break;
                silent |= bit(name);
                due_ms_ = std::min(due_ms_, began_[name] + kReportMs);
            }
        }
        // So far they can have been used without anybody noting it: here until `before`, elsewhere as
        // long as nothing had to be reported.
        const int64_t noted = std::min(now, TOMO_USE_RULE(UntilTheySay) ? std::max(before, until_) : before);
        if (TOMO_USE_RULE(LastWhenNoted))
            for (Names ends = silent_ & ~silent; ends; ends &= ends - 1) last_[std::countr_zero(ends)] = noted;
        silent_ = silent;
        until_ = choice.readers ? due_ms_ : std::numeric_limits<int64_t>::min();
    }

    // What a use touches, together: the keys that carry each name, and how many more the open step takes.
    // Those that have entered it since fill() are in `share_ - left_` and not in keys_ yet, so that a use
    // changes one number less. The difference is right also when more have left it than keys_ says.
    uint32_t keys_[kNames] = {};
    uint32_t left_ = kNever, share_ = kNever;
    uint32_t part_ = kNever;  // of the keys that the open step ends with; kNever: only by time
    unsigned count_ = 1;
    Name open_ = kUnrecorded;
    bool walking_ = false, starting_over_ = false;
    Names used_ = bit(kUnrecorded), silent_ = 0, away_ = 0, walked_ = 0;
    int64_t due_ms_ = std::numeric_limits<int64_t>::max(), until_ = std::numeric_limits<int64_t>::min();
    int64_t longest_;
    // What evictions have paid for, and time (reports only).
    uint64_t credit_ = 0, look_again_ = kAlways;
    int64_t spare_ = 0;
    uint64_t ordinal_ = 0, entered_ = 0, walk_from_ = 0;
    int64_t walk_since_ = 0;
    int walk_names_ = 1;
    Name line_[kNames] = {kUnrecorded};  // the names of the steps, the oldest first, the open one last
    Name to_[kNames];                    // what a name means: itself, unless it is away
    uint32_t seen_[kNames] = {};
    uint64_t order_[kNames] = {};
    int64_t began_[kNames] = {}, last_[kNames] = {};  // `last`: when one of its keys can last have been used
};

using UseSteps = UseStepsOf<5>;

}  // namespace tomo
