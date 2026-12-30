#pragma once
#include "../base/slice.h"
#include <atomic>

namespace tomo {
class Shard;
class Op;
class Client;
// Lua's staging shard has no WATCH registrations. Capture command effects there
// and carry the bit with each installed key to its real owner.
class WatchEffectScope {
    friend void watch_record_modified(Shard&, Slice);
    Shard* shard_;
    bool* modified_;
    WatchEffectScope* previous_;

public:
    WatchEffectScope(Shard&, bool&);
    ~WatchEffectScope();
};
// Owner-local mutation reporting. Claims order a unit before it executes;
// only successful command effects mark those claims as mutating. Who watches the key is told when others
// can see the effect: at the unit's decision, or at once if there is no `epoch` to wait for. `token` is the
// writer: claims that it holds itself never keep its own effect from being told.
class WatchMutationScope {
    friend void watch_record_modified(Shard&, Slice);
    Shard* shard_ = nullptr;
    WatchMutationScope* previous_ = nullptr;
    const void* token_ = nullptr;
    std::atomic<uint64_t>* epoch_ = nullptr;
    std::atomic<bool>* aborted_ = nullptr;
    std::atomic<uint32_t>* refs_ = nullptr;
    Client* writer_ = nullptr;

public:
    explicit WatchMutationScope(Shard& shard, const void* token = nullptr,
                                std::atomic<uint64_t>* epoch = nullptr,
                                std::atomic<bool>* aborted = nullptr,
                                std::atomic<uint32_t>* refs = nullptr, Client* writer = nullptr);
    ~WatchMutationScope();
};
void watch_record_modified(Shard& shard, Slice key);
void watch_execute_handler(Shard& shard, Op& op);

// What the log wants to know of a command is less, and more: has it changed anything? Less, because the
// record holds the whole value and does not ask what it was. More, because groups and consumers of a stream
// count too, which WATCH does not see. Expiry and eviction do not count: they are no effect of the command,
// and a record carries its deadline.
void log_record_effect();
bool log_effect_wanted();
// Sets *changed for every effect that is recorded in its lifetime. Null: nobody asks.
class LogEffectScope {
    bool* previous_;

public:
    explicit LogEffectScope(bool* changed);
    ~LogEffectScope();
};
// The log is on: runs the command and says whether the log has to hear of it.
struct AofOwnerContext;
bool aof_execute_handler(Shard& shard, Op& op, AofOwnerContext& context);
struct Task;
enum class ScatterTaskResult : uint8_t;
ScatterTaskResult watch_execute_scatter(const Task&, Shard&, Op&, uint32_t);
}  // namespace tomo
