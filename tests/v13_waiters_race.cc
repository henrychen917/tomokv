// Waiters card, O.N06 on real threads. Two owners and one IO run a BLPOP over two keys again and
// again, while each owner may push to its key and the IO closes or unblocks the connection at any
// moment. Each round must have one outcome that everyone agrees on: the element or the end of the
// wait, never both and never neither. The IO reuses the command's slot at once, so with
// -fsanitize=thread every late access by an owner is reported as a race.
#include "tests/v13_loop.h"

#include <barrier>
#include <thread>

namespace tomo {
struct NetcmdRegression {
#include "v13_loop.inc"

    struct Race {
        T::Fixture<true> f{false, 8, 16, 1};
        Server& server = f.server;
        ThreadCtx& io = server.thread(f.io_id);
        Client client{-1};
        std::string key[2];
        int32_t shard[2];
        std::barrier<> start{3}, finish{3};
        std::atomic<bool> ended{false};
        bool over = false;
        bool only_closes = false;
        bool push[2];
        unsigned outcomes[3]{};  // the element, a close, CLIENT UNBLOCK
        uint64_t random_state = 88172645463325252ull;

        static unsigned random(uint64_t& state) {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            return static_cast<unsigned>(state >> 20);
        }
        // Turns before this thread acts: any scale from at once to long after the others.
        static unsigned delay(uint64_t& state, unsigned scales) {
            return random(state) % (1u << random(state) % scales);
        }
        static std::string text(const Op& op) { return {op.reply.data(), op.reply.size()}; }
        // A command for one key, on its owner's thread.
        std::string run(unsigned at, const std::vector<std::string>& args) {
            Op op;
            for (const auto& arg : args) require(op.push_arg(slice(arg)), "argument");
            op.spec = command_lookup(op.arg(0));
            op.hash = FlatStore::hash_key(op.arg(1));
            op.shard = shard[at];
            op.spec->handler(server.shard(shard[at]), op);
            return text(op);
        }
        static bool unblock(auto& server, ThreadCtx& self, Ring& ring, auto& client) {
            if constexpr (requires { blocking_unblock_client(server, self, ring, client, false); }) {
                return blocking_unblock_client(server, self, ring, client, false);
            } else {  // the base's CLIENT UNBLOCK
                if (!blocking_request_unblock(client, false)) return false;
                (void)blocking_cancel_client(server, self, ring, client);
                return true;
            }
        }

        Race() {
            command_bind_server(&server);
            std::string error;
            require(acl_initialize(server, server.cfg(), error), "default ACL");
            for (unsigned at = 0; at < 2; ++at) {
                shard[at] = server.thread(at).shards().front()->id();
                for (unsigned i = 0; key[at].empty(); ++i) {
                    const std::string name = "k" + std::to_string(i);
                    if (server.router().shard_of(FlatStore::hash_key(slice(name))) == shard[at]) key[at] = name;
                }
            }
            client.set_id(7);
            client.set_authenticated(true);
            client.set_acl_user_idx(kAclDefaultUser);
            client.set_ifid_thread(f.io_id);
            client.set_wb_slot(0);
        }

        void owner(unsigned me) {
            ThreadCtx& self = server.thread(me);
            Ring ring;
            uint64_t state = 0x9e3779b97f4a7c15ull * (me + 1);
            blocking_bind_executor(&server, &self, &ring);
            for (;;) {
                start.arrive_and_wait();
                if (over) return;
                const unsigned at = delay(state, 8);
                unsigned turn = 0;
                for (bool pushed = !push[me]; !pushed || !ended.load(std::memory_order_acquire); ++turn) {
                    self.drain_tasks([&](const Task& task) {
                        if (!blocking_execute_iofused(server, self, ring, task, server.shard(task.shard),
                                                      task.client->rob().at(task.op_id)))
                            ::_exit(3);  // no lane is ever full here
                    });
                    if (!pushed && turn >= at) {
                        (void)run(me, {"RPUSH", key[me], "v"});
                        pushed = true;
                    }
                    (void)blocking_owner_cycle(server, self, ring, 0, true);
                }
                (void)blocking_owner_cycle(server, self, ring, 0, true);  // drops the dead entry
                finish.arrive_and_wait();
            }
        }

        void round(unsigned number, Ring& ring) {
            const bool close = only_closes || random(random_state) & 1;
            for (bool& pushes : push) pushes = random(random_state) % 4 != 0;
            ended.store(false, std::memory_order_relaxed);
            auto& rob = client.rob();
            const uint64_t id = rob.dispatch_id();
            Op& op = *rob.acquire();
            const std::string words[] = {"BLPOP", key[0], key[1], "0"};
            for (const auto& word : words) require(op.push_arg(slice(word)), "argument");
            op.spec = command_lookup(op.arg(0));
            BlockingDispatch dispatch;
            // Race both registrations on every round. A previous hit would otherwise
            // start with a single probe or go straight to the IO claim path.
            client.set_pop_from(Client::PopFrom::Nowhere);
            require(blocking_prepare(server, client, op, id, dispatch) == BlockingPrepare::Ready && dispatch.nshards == 2,
                    "a command for two owners");
            client.set_blocked(true);
            client.barrier_acquire(BarrierOwner::Blocking);
            op.attach_blocking_state(dispatch.state);
            op.state.store(OpState::Issued, std::memory_order_relaxed);
            rob.publish();
            blocking_start(dispatch.state, dispatch.nshards);
            for (uint32_t i = 0; i < 2; ++i) {
                const int32_t sid = blocking_dispatch_shard(dispatch, i);
                ThreadCtx& to = server.thread(server.worker_of_shard(sid));
                require(to.post_task_quiet(f.io_id, Task{&client, id, sid, reinterpret_cast<ScatterState*>(dispatch.state)},
                                           io.sig()), "posted");
                to.flush_task_notify(f.io_id, ring, io.sig());
            }
            start.arrive_and_wait();

            const unsigned at = delay(random_state, 16);
            bool asked = false, won = false;
            const uint64_t limit = now_ns() + 10'000'000'000;
            for (unsigned turn = 0; op.state.load(std::memory_order_acquire) != OpState::Done; ++turn) {
                if (turn >= at) {
                    if (!close) {
                        won |= unblock(server, io, ring, client);
                    } else if (!asked) {
                        (void)blocking_cancel_client(server, io, ring, client);
                        asked = true;
                    }
                }
                if (!(turn & 0xfff) && now_ns() > limit) {
                    std::printf("  FAIL round %u: the command never ends\n", number);
                    std::fflush(stdout);
                    ::_exit(1);
                }
            }
            std::string reply;
            rob.drain([&](Op& done) {
                blocking_retire(server, client, done, io);
                reply = text(done);
            });
            for (unsigned i = 0; i < 256; ++i) {  // the next commands take every slot
                Op* next = rob.acquire();
                require(next && next->push_arg(Slice("PING", 4)), "the next command");
                next->state.store(OpState::Done, std::memory_order_relaxed);
                rob.publish();
                rob.drain([](Op&) {});
            }
            ended.store(true, std::memory_order_release);
            finish.arrive_and_wait();

            unsigned left = 0;
            for (unsigned i = 0; i < 2; ++i) {
                left += run(i, {"LLEN", key[i]}) == ":1\r\n";
                (void)run(i, {"DEL", key[i]});
            }
            const unsigned taken = push[0] + push[1] - left;
            const bool data = !reply.rfind("*2\r\n", 0);
            ++outcomes[data ? 0 : close ? 1 : 2];
            const std::string what = "round " + std::to_string(number) + (close ? ", closed" : ", unblocked") + ": ";
            check(taken == data, what + std::to_string(taken) + " taken, the reply is '" + reply + "'");
            check(close ? data || reply.empty() : won == (reply == "*-1\r\n") && won != data,
                  what + "UNBLOCK says " + std::to_string(won) + ", the reply is '" + reply + "'");
            check(!server.blocking_waiters() && !client.blocked(), what + "the wait has ended");
        }
    };
};
}  // namespace tomo

int main(int argc, char** argv) {
    using N = tomo::NetcmdRegression;
    const unsigned rounds = argc > 1 ? static_cast<unsigned>(std::atoi(argv[1])) : 3000;
    if (!tomo::command_registry_init(true)) return 2;
    auto race = std::make_unique<N::Race>();
    race->only_closes = argc > 2;  // the base's CLIENT UNBLOCK fails at once, so this shows its closes
    std::thread zero([&] { race->owner(0); }), one([&] { race->owner(1); });
    tomo::Ring ring;
    for (unsigned i = 0; i < rounds && N::failures < 5; ++i) race->round(i, ring);
    race->over = true;
    race->start.arrive_and_wait();
    zero.join();
    one.join();
    std::printf("v13_waiters_race: %s, %u elements, %u closes, %u unblocks\n", N::failures ? "FAIL" : "PASS",
                race->outcomes[0], race->outcomes[1], race->outcomes[2]);
    return N::failures != 0;
}
