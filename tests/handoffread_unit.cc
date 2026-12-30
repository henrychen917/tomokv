// handoffread unit template. tests/handoffread_unit.py pastes the production hand-off blocks
// of src/cmd/*.inc into site_N() functions below; this file holds only the stub context.
// Every stub consumer acts at the instant of publication, the strongest schedule the
// protocol allows: a read of the state after that instant is a read of freed or poisoned
// memory, which AddressSanitizer reports.
#include <sanitizer/asan_interface.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>

namespace tomo {

constexpr uint32_t kIo = 7;  // the connection's IO thread: the retry lane's consumer
unsigned destroyed = 0, wakes = 0, posted = 0, expected_posts = 0;
bool poison_on_completion = false;

[[noreturn]] void fail(const char* what) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    std::abort();
}

struct Client {};
struct Sig {
    unsigned wakes_sent = 0;
};
struct Node {
    uint32_t io = kIo;
    void* unit = nullptr;
};
struct Group {
    int32_t shard = -1;
};
// One stand-in for MultiExecState and ScatterState: the blocks name only these members.
struct State {
    uint32_t owner_io = kIo;
    Node retry;
    uint32_t nsub = 0;
    Group groups[8];
    Client* commit_client = nullptr;
    uint64_t commit_op_id = 0;
    bool published = false;
    int32_t shards[8] = {};
    uint32_t count = 0;
    State* group_attempt() { return this; }
    struct Server* server = nullptr;
};
using MultiExecState = State;
using ScatterState = State;
using MultiRetryNode = Node;
State* live = nullptr;

struct Task {
    Client* client;
    uint64_t op_id;
    int32_t shard;
    State* scatter;
};

enum class UrKind { Wake };
inline int ur_tag(UrKind, void*) { return 0; }

struct Ring {
    uint32_t id;
    void msg_to(Ring& target, int) {
        if (target.id != kIo) fail("wake sent to the wrong thread");
        if (destroyed != 1) fail("wake before the hand-off");
        ++wakes;
    }
};

// The consumer of the state, run inside the publication that hands it off.
void destroy_now() {
    delete live;
    live = nullptr;
    ++destroyed;
}
void on_post(const Task& task) {
    if (task.scatter != live) fail("task names another state");
    if (++posted > expected_posts) fail("task posted after the wave completed");
    if (posted != expected_posts) return;
    // The wave's last task: it may complete at once.
    if (poison_on_completion)
        ASAN_POISON_MEMORY_REGION(live, sizeof(State));
    else
        destroy_now();
}

struct ThreadCtx {
    uint32_t tid;
    Ring ring_{tid};
    Sig sig_;
    Ring* ring() { return &ring_; }
    Sig& sig() { return sig_; }
    uint32_t id() const { return tid; }
    void tell(ThreadCtx&, Ring&) {
        if (tid != kIo) fail("wake sent to the wrong thread");
        if (destroyed != 1) fail("wake before the hand-off");
        ++wakes;
    }
    void flush_task_notify(uint32_t, Ring&, Sig&) {}
    bool post_task(uint32_t, const Task& task, Ring&, Sig&) {
        on_post(task);
        return true;
    }
    bool post_iofused_task(uint32_t, const Task& task, Ring&, Sig&) {
        on_post(task);
        return true;
    }
};

struct Server {
    ThreadCtx threads[8] = {{0}, {1}, {2}, {3}, {4}, {5}, {6}, {7}};
    ThreadCtx& thread(uint32_t id) {
        if (id >= 8) fail("thread id out of range");
        return threads[id];
    }
    uint32_t worker_of_shard(int32_t sid) { return static_cast<uint32_t>(sid) % 4; }
};

void multi_enqueue_node(Server&, uint32_t io, Node&) {
    if (io != kIo) fail("enqueued on the wrong lane");
    destroy_now();
}
template <bool>
bool scatter_post_task_quiet(ThreadCtx&, uint32_t, const Task& task, Sig&) {
    on_post(task);
    return true;
}
template <bool>
bool scatter_post_tasks_quiet(ThreadCtx&, uint32_t, const Task* tasks, uint32_t count, Sig&) {
    for (uint32_t i = 0; i < count; ++i) on_post(tasks[i]);
    return true;
}
int32_t multi_dispatch_shard(const State* state, uint32_t index) { return state->shards[index]; }
Task multi_make_task(Client* client, uint64_t op_id, int32_t shard, State* state) {
    return Task{client, op_id, shard, state};
}

// Production text (src/cmd/multi.inc), pasted by the generator.
// HANDOFF_PUBLISH_FUNCTION

struct Loop {
    Server* srv_;
    ThreadCtx* self_;
    Ring ring_;
    std::deque<State*> pending_multi_cleanups_;
};

// Retry-lane hand-off followed by a wake of the lane's thread.
#define HANDOFF_PRE_WAKE                                                       \
    Server server;                                                             \
    live = new State;                                                          \
    State& state = *live;                                                      \
    state.server = &server;                                                    \
    [[maybe_unused]] ThreadCtx& self = server.thread(1);                       \
    [[maybe_unused]] Ring& ring = *self.ring();                                \
    [[maybe_unused]] const uint32_t owner_thread_id = 1;
#define HANDOFF_POST_WAKE \
    if (destroyed != 1 || wakes != 1) fail("hand-off or wake missing");

// Ownerless EXEC cleanup: its last owner task destroys the state.
#define HANDOFF_PRE_CLEANUP                                                    \
    Server server;                                                             \
    State* state = live = new State;                                           \
    const uint32_t count = 3;                                                  \
    for (uint32_t i = 0; i < count; ++i) state->shards[i] = static_cast<int32_t>(i); \
    expected_posts = count;                                                    \
    Loop loop{&server, &server.thread(kIo), Ring{kIo}, {}};                    \
    loop.pending_multi_cleanups_.push_back(state);                             \
    constexpr bool IofusedPrivateQueue = false;
#define HANDOFF_POST_CLEANUP                                                   \
    if (destroyed != 1 || posted != count || !loop.pending_multi_cleanups_.empty()) \
        fail("cleanup dispatch incomplete");

// Wave publication without a poster reference: the last post may complete the wave.
#define HANDOFF_PRE_NSUB                                                       \
    Server server;                                                             \
    poison_on_completion = true;                                               \
    live = new State;                                                          \
    live->nsub = 3;                                                            \
    for (uint32_t i = 0; i < live->nsub; ++i) live->groups[i].shard = static_cast<int32_t>(i); \
    expected_posts = live->nsub;                                               \
    [[maybe_unused]] State* next = live;                                       \
    [[maybe_unused]] State& state = *live;                                     \
    Client client;                                                             \
    [[maybe_unused]] const uint64_t op_id = 1;                                 \
    state.commit_client = &client;                                             \
    ThreadCtx& self = server.thread(kIo);                                      \
    [[maybe_unused]] Ring& ring = *self.ring();                                \
    constexpr bool IofusedPrivateQueue = false;
#define HANDOFF_POST_NSUB                                                      \
    ASAN_UNPOISON_MEMORY_REGION(live, sizeof(State));                          \
    if (posted != 3) fail("wave publication incomplete");                      \
    delete live;

// HANDOFF_SITES

struct Site {
    const char* name;
    void (*run)();
};
const Site kSites[] = {
// HANDOFF_TABLE
};

}  // namespace tomo

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const bool all = std::strcmp(argv[1], "all") == 0;
    unsigned ran = 0;
    for (const auto& site : tomo::kSites) {
        if (!all && std::strcmp(site.name, argv[1]) != 0) continue;
        tomo::destroyed = tomo::wakes = tomo::posted = tomo::expected_posts = 0;
        tomo::poison_on_completion = false;
        tomo::live = nullptr;
        site.run();
        std::printf("%s: hand-off then nothing of the state touched: ok\n", site.name);
        ++ran;
    }
    if (!ran) {
        std::fprintf(stderr, "FAIL: no site named %s\n", argv[1]);
        return 1;
    }
    std::printf("handoffread: %u sites ok\n", ran);
    return 0;
}
