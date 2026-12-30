// Real owner dispatch and ROB retirement. The fixture runs without a listener.
#define main s2_native_main
#include "v13_s2_native.cc"
#undef main
#include "src/cmd/command_keys.h"
#include "src/core/scan_spread.h"
#include "src/core/broad_order.h"

namespace tomo {
struct CoreConcurrencyTest {
    using F = FusedDrainTest;
    static unsigned failures;
    static void check(bool ok, const char* label) {
        std::printf("%s %s\n", ok ? "ok" : "FAIL", label);
        failures += !ok;
    }
    static std::string bytes(const Op& op) {
        return std::string(op.reply.data(),op.reply.size());
    }
    static void drain(F& f, unsigned n) {
        f.loop.self_->flush_task_notify(0, f.loop.ring_, f.loop.self_->sig());
        auto actual = f.srv->cfg().reorder ? f.loop.r7_drain_tasks<>() : f.loop.drain_tasks<>();
        F::require(actual == n,"frozen prefix");
    }
    static void held(bool same, bool hazard) {
        F f(true);
        auto& q = *f.srv->held_owner(0);
        auto& rob = f.client.rob();
        f.key.reserve(kRobWindow); // keep borrowed argv stable through the younger dispatch
        Op lpos, get;
        f.init(lpos,"LPOS");
        F::require(lpos.push_arg(Slice("x")), "needle");
        f.prove(0,lpos);
        const auto slow = f.post("LPOS","x");
        drain(f,1);
        F::require(!f.done && q.size == 1 && q.entry(0).task.op_id == slow.op_id,"hold opened");
        std::string saved;
        if (!same) { saved.swap(f.key); f.fresh_key(); }
        f.init(get,"GET");
        f.train(0,get,false);
        const auto fast = f.post("GET");
        if (hazard) rob.at(fast.op_id).mark_atomic_hazard();
        drain(f,1);
        const auto finished = [&](const Task& t) {
            return rob.at(t.op_id).state.load(std::memory_order_acquire) == OpState::Done;
        };
        if (same) {
            check(!q.size && finished(slow) && finished(fast) && q.counts[r7::ForcedAdmissions] == 1,
                  hazard ? "unholdable read forces conflict" : "same-key read first forces predecessor");
        } else {
            check(q.size == 1 && !finished(slow) && finished(fast) && !q.counts[r7::ForcedAdmissions] &&
                  rob.drain([](Op&) {}) == 0, "same-client independent GET overtakes, ROB waits");
        }
        f.loop.held_admit_all<false>(r7::BarrierAdmissions);
        F::require(rob.drain([](Op& op) { F::require(bytes(op) == "$-1\r\n", "nil"); }) == 2,
                   "retired exactly twice");
    }
    static void growth() {
        // 1,025 live connections with 64 distinct slots each. A fixed 65,536
        // entry spill cap must not truncate this window. No synthetic duplicates.
        auto held = std::make_unique<r7::HeldOwner>();
        std::vector<std::unique_ptr<Client>> clients;
        const auto total = uint32_t(UINT16_MAX) + 2;
        for (unsigned i = 0; i < total; ++i) {
            if (!(i % kRobWindow)) clients.emplace_back(new Client(-1));
            auto& c = *clients.back();
            if (!held->make_room()) break;
            auto& rob = c.rob();
            auto* op = rob.acquire<false>();
            F::require(op,"real ROB");
            op->state.store(OpState::Issued);
            auto id = rob.dispatch_id();
            rob.publish();
            held->push(Task{&c,id,0,nullptr}, i);
        }
        check(held->size == total,"live slots beyond former 16-bit spill cap");
        while (held->size) {
            auto entry = held->take(0);
            auto& rob = entry.task.client->rob();
            F::require(rob.flush_id()==entry.task.op_id,"FIFO during growth");
            rob.at(entry.task.op_id).state.store(OpState::Done);
            F::require(rob.drain([](Op&) {}) == 1,"no duplicated slot");
        }
        held->release_empty();
    }
    static void write(F& f, const char* cmd, std::initializer_list<Slice> args) {
        Op op;
        f.init(op,cmd);
        for (auto a : args) F::require(op.push_arg(a),"setup args");
        op.spec->handler(f.srv->shard(f.shard()),op);
        F::require(op.reply.size() && op.reply.data()[0]!='-',"setup reply");
    }
    static void finish(F& f, const std::string& expected, const char* label) {
        const bool suspended = !f.done && f.loop.long_yield_pending_ &&
                               !f.loop.long_yield_pending_->empty();
        check(suspended,label);
        unsigned slices = 1;
        while (!f.done && slices <= expected.size()+1) {
            F::require(f.loop.long_yield_rotation(false,true)==1,"slice progress");
            ++slices;
        }
        F::require(f.done==1 && f.client.rob().drain([&](Op& op) {
            F::require(bytes(op)==expected,"snapshot-equivalent wire bytes");
        })==1,"one Done and retirement");
        f.loop.long_yield_rotation(true);
        std::printf("ok %s slices=%u wire=%zu\n",label,slices,expected.size());
    }
    static void bitcount() {
        F f(false);
        std::string data(4096,'x');
        write(f,"SET",{Slice(data)});
        f.post("BITCOUNT");
        drain(f,1);
        write(f,"SET",{Slice("replaced")});
        finish(f,":"+std::to_string(data.size()*4)+"\r\n","cold BITCOUNT starts one vector");
    }
    static void negative(const char* verb, const char* put) {
        F f(false);
        if (!std::strcmp(put,"SADD")) write(f,put,{Slice("a")});
        else if (!std::strcmp(put,"ZADD")) write(f,put,{Slice("1"),Slice("a")});
        else write(f,put,{Slice("a"),Slice("v")});
        slices::targets = {};  // what the case before has taught must not make this one short
        f.post(verb,"-1024");
        drain(f,1);
        write(f,"SET",{Slice("replaced")});
        std::string repeated = "*1024\r\n";
        for (unsigned i=0; i<1024; ++i) repeated += "$1\r\na\r\n";
        finish(f,repeated,verb);
    }
    static void hash(unsigned count) {
        F f(false);
        for (unsigned i=0; i<count; ++i) {
            const auto field = std::to_string(i);
            write(f,"HSET",{Slice(field),Slice("value")});
        }
        Op oracle;
        f.init(oracle,"HGETALL");
        oracle.spec->handler(f.srv->shard(f.shard()),oracle);
        auto expected = bytes(oracle);
        F::require(expected.starts_with("*"+std::to_string(2*count)+"\r\n"),"hash populated");
        f.post("HGETALL");
        drain(f,1);
        write(f,"HSET",{Slice("9"),Slice("changed")});
        write(f,"HDEL",{Slice("7")});
        write(f,"SET",{Slice("replaced")});
        finish(f,expected,"expanded HGETALL across update/delete/replacement");
    }
    static void scan() {
        F f(false);
        write(f,"SET",{Slice("x")});
        auto& rob = f.client.rob();
        auto init = [&](Op& op, const char* count) {
            op.spec = command_lookup(Slice("SCAN"));
            for (auto arg : {"SCAN","0","COUNT",count}) F::require(op.push_arg(Slice(arg)),"SCAN args");
            op.shard = f.shard();
            const auto sid = uint32_t(op.shard);
            op.hash = ScanCursor{sid,sid,0,true}.encode();
        };
        // Slices go on until COUNT keys were seen, however many homes that takes, and here is one
        // key. The handler does all in one step and bounds the homes by its COUNT.
        Op oracle;
        init(oracle,"1000000");
        oracle.spec->handler(f.srv->shard(f.shard()),oracle);
        F::require(bytes(oracle).starts_with("*2\r\n$"),"valid spread cursor");
        // In the strict engine the handler walks page by page and has trained the slice of a SCAN
        // meanwhile. The check below is about a cold owner: one cursor step per slice.
        slices::targets[slices::Scan] = {};
        auto* op = rob.acquire<false>();
        init(*op,"32");
        op->state.store(OpState::Issued);
        Task task{&f.client, rob.dispatch_id(), op->shard, nullptr};
        rob.publish();
        F::require(f.loop.self_->post_task_quiet(0,task,f.loop.self_->sig()),"SCAN post");
        drain(f,1);
        finish(f,bytes(oracle),"fused SCAN within old constant");
    }
    // Nobody waits in the parser for a read that an owner may hold. The owner knows what it holds: who
    // names the key of a held read, or may touch any key, runs behind it, and everybody else passes. That
    // needs no list of the kinds that are never held. So here is every kind, and none makes another wait.
    static void scatter_is_no_hold() {
        F f(true);
        auto& rob = f.client.rob();
        auto& q = *f.srv->held_owner(0);
        // Two held reads, of A and of H, in this order.
        std::string names[2];
        for (auto& name : names) {
            auto* op = rob.acquire<false>();
            F::require(op,"hold slot");
            f.fresh_key();
            name = f.key;
            f.init(*op,"LPOS");
            F::require(op->push_arg(Slice("x")),"needle");
            op->state.store(OpState::Issued);
            const Task t{&f.client,rob.dispatch_id(),op->shard,nullptr};
            rob.publish();
            q.push(t,f.loop.held_clock());
        }
        for (unsigned i = 0; i < 2; ++i) rob.at(i).replace_arg(1,Slice(names[i]));
        const auto second = q.queue[q.head].next;
        enum Rule { Passes, Behind, BehindAll, Queues };
        struct Row { std::vector<std::string> args; Rule rule; };
        const std::vector<Row> rows = {
            {{"GET","x"},Passes}, {{"GET","H"},Behind}, {{"SET","x","1"},Passes}, {{"SET","H","1"},Behind},
            {{"LPOS","H","x"},Queues},
            {{"MGET","x","y"},Passes}, {{"MGET","x","H"},Behind},
            {{"MSET","x","1","y","2"},Passes}, {{"MSET","x","1","H","2"},Behind}, {{"MSET","x","H","y","H"},Passes},
            {{"MSETNX","x","1","H","2"},Behind}, {{"DEL","x","y"},Passes}, {{"DEL","x","H"},Behind},
            {{"UNLINK","H","x"},Behind}, {{"EXISTS","x","H"},Behind}, {{"TOUCH","x","y"},Passes},
            {{"RENAME","x","y"},Passes}, {{"RENAME","x","H"},Behind}, {{"RENAMENX","H","x"},Behind},
            {{"COPY","x","H"},Behind}, {{"COPY","x","y"},Passes}, {{"SMOVE","x","H","m"},Behind},
            {{"LMOVE","x","H","LEFT","LEFT"},Behind}, {{"LMOVE","x","y","LEFT","LEFT"},Passes},
            {{"SINTER","x","H"},Behind}, {{"SDIFF","x","y"},Passes}, {{"SINTERCARD","2","x","H"},Behind},
            {{"SUNIONSTORE","H","x"},Behind}, {{"SUNIONSTORE","y","x"},Passes},
            {{"ZUNIONSTORE","H","1","x"},Behind}, {{"ZINTER","2","x","H"},Behind}, {{"ZDIFF","2","x","y"},Passes},
            {{"LCS","x","H"},Behind}, {{"PFCOUNT","x","H"},Behind}, {{"PFMERGE","H","x"},Behind},
            {{"BITOP","AND","H","x"},Behind}, {{"SORT","x","STORE","H"},Behind},
            {{"SORT","x","BY","w_*"},BehindAll}, {{"EVAL","return 1","1","x"},BehindAll},
            {{"FCALL","f","1","x"},BehindAll}, {{"SCAN","0"},BehindAll}, {{"RANDOMKEY"},BehindAll},
            {{"XREAD","STREAMS","x","0"},BehindAll}, {{"OBJECT","ENCODING","x"},BehindAll},
            {{"BLPOP","x","0"},BehindAll}, {{"EXEC"},BehindAll}, {{"DBSIZE"},BehindAll}, {{"FLUSHALL"},BehindAll},
        };
        for (const auto& row : rows) {
            Op* op = rob.acquire<false>();
            F::require(op,"follower");
            op->spec = command_lookup(Slice(row.args[0]));
            F::require(op->spec,row.args[0].c_str());
            for (const auto& arg : row.args) F::require(op->push_arg(Slice(arg == "H" ? names[1] : arg)),"args");
            // The value of an MSET may spell the key. It is no key.
            if (op->spec->first_key > 0 && uint32_t(op->spec->first_key) < op->argc()) {
                op->hash = FlatStore::hash_key(op->arg(op->spec->first_key));
                op->shard = f.srv->router().shard_of(op->hash);
            }
            // GET is known as short, LPOS as long. What nobody has timed yet counts as long.
            if (row.args[0] == "GET") f.train(0,*op,false);
            else if (row.args[0] == "LPOS") f.prove(0,*op);
            r7::HeldCounter why{};
            const auto at = f.loop.held_dependency(Task{&f.client,rob.dispatch_id(),op->shard,nullptr},why);
            std::string label = row.rule == Queues ? "is held itself, behind the held read of its key:" :
                                row.rule == Passes ? "passes held reads of other keys:" :
                                row.rule == Behind ? "runs behind the held read of its key:" :
                                                     "may touch any key, runs behind all:";
            for (const auto& arg : row.args) label += ' ' + arg;
            check(row.rule == Passes || row.rule == Queues ? at == r7::kHeldNil :
                  row.rule == Behind ? at == second && why == r7::ForcedAdmissions :
                                       at == q.head && why == r7::BarrierAdmissions, label.c_str());
        }
        if constexpr (!kSingleDatabase) {
            // MOVE names its destination by a number: the key of the same name in that database.
            rob.at(1).set_arg_namespace(1,5);
            for (unsigned db : {5u, 6u}) {
                Op* op = rob.acquire<false>();
                op->spec = command_lookup(Slice("MOVE"));
                const auto number = std::to_string(db);
                F::require(op->push_arg(Slice("MOVE")) && op->push_arg(Slice(names[1])) &&
                           op->push_arg(Slice(number)),"MOVE");
                op->secondary_db = db;
                op->shard = 0;
                r7::HeldCounter why{};
                const auto at = f.loop.held_dependency(Task{&f.client,rob.dispatch_id(),0,nullptr},why);
                check(at == (db == 5 ? second : r7::kHeldNil),"MOVE meets the read in the database it writes to");
            }
            rob.at(1).set_arg_namespace(1,0);
        }
        // One part of a real command over two owners: it names the keys of its shard.
        ScatterArenaPool pool;
        std::string far;
        for (unsigned i = 0; far.empty() || !f.srv->worker_of_shard(
                 f.srv->router().shard_of(FlatStore::hash_key(Slice(far)))); ++i) far = "far:" + std::to_string(i);
        std::string near;
        const auto shard = f.srv->router().shard_of(FlatStore::hash_key(Slice(names[1])));
        for (unsigned i = 0; near.empty() ||
                 f.srv->router().shard_of(FlatStore::hash_key(Slice(near))) != shard; ++i) near = "near:" + std::to_string(i);
        for (bool meets : {false,true}) {
            Op* op = rob.acquire<false>();
            op->spec = command_lookup(Slice("MGET"));
            F::require(op->push_arg(Slice("MGET")) && op->push_arg(Slice(meets ? names[1] : near)) &&
                       op->push_arg(Slice(far)),"MGET");
            ScatterDispatch dispatch;
            F::require(xshard_prepare(*f.srv,*op,pool,0,f.client.id(),dispatch,false,&f.client) == ScatterPrepare::Ready &&
                       dispatch.nshards == 2,"two owners");
            op->attach_scatter_state(dispatch.state);
            r7::HeldCounter why{};
            const auto at = f.loop.held_dependency(Task{&f.client,rob.dispatch_id(),int32_t(shard),dispatch.state},why);
            check(at == (meets ? second : r7::kHeldNil),
                  meets ? "a part with the key runs behind the held read" : "a part without it passes");
            xshard_abandon_unpublished(dispatch.state,pool,0);
            op->attach_scatter_state(nullptr);
        }
        f.loop.held_admit_all<false>(r7::BarrierAdmissions);
        check(rob.drain([](Op&) {}) == 2,"held reads retire in order");
    }
    static void barriers() {
        F f(true);
        auto& rob = f.client.rob();
        auto& q = *f.srv->held_owner(0);
        const auto hold = [&](std::string& key) {
            auto* op = rob.acquire<false>();
            F::require(op,"hold slot");
            f.init(*op,"LPOS");
            F::require(op->push_arg(Slice("x")),"LPOS needle");
            op->state.store(OpState::Issued);
            rob.extend_current_read_local_owner();
            const Task t{&f.client,rob.dispatch_id(),op->shard,nullptr};
            rob.publish();
            q.push(t,f.loop.held_clock());
            key.swap(f.key);
        };
        f.key.reserve(kRobWindow);
        std::string first, second;
        hold(first);
        f.fresh_key();
        f.key.reserve(kRobWindow);
        hold(second);
        f.key = "independent";
        check(rob.read_local_owner_conflicts_before(
            rob.dispatch_id(),[&](const Op& op) {
                return read_local_owner_command_touches_hash(op,FlatStore::hash_key(Slice(first)));
            }),"a local read waits for its owner predecessor");
        f.fresh_key();
        for (auto verb : {"MGET","MSET","DEL","EXEC","EVAL","SCAN"}) {
            Op* op = rob.acquire<false>();
            F::require(op,"follower");
            f.init(*op,verb);
            if (op->cmd_name().eq_icase("mset")) F::require(op->push_arg(Slice("value")),"value");
            F::require(op->push_arg(Slice(second)),"second key");
            if (op->cmd_name().eq_icase("mset")) F::require(op->push_arg(Slice("value")),"value");
            Task t{&f.client,rob.dispatch_id(),op->shard,nullptr};
            r7::HeldCounter why{};
            const bool named = !(op->spec->flags & (r7::kExReorderSpecial | CmdFlags::AlwaysBroad));
            check(f.loop.held_dependency(t,why)==(named ? q.queue[q.head].next : q.head) &&
                  why==(named ? r7::ForcedAdmissions : r7::BarrierAdmissions),verb);
        }
        Op* op = rob.acquire<false>();
        f.init(*op,"GET");
        Task t{&f.client,rob.dispatch_id(),op->shard,nullptr};
        r7::HeldCounter why{};
        check(f.loop.held_dependency(t,why)==r7::kHeldNil,"independent read behind chain");
        op->reset();
        f.key.swap(second);
        f.init(*op,"GET");
        f.train(0,*op,false);  // known as short: a long read would be held behind it
        if constexpr (!kSingleDatabase) {
            op->set_arg_namespace(1,1);
            check(f.loop.held_dependency(t,why)==r7::kHeldNil,"namespace qualifies same bytes");
            op->set_arg_namespace(1,0);
        }
        check(f.loop.force_held_head(t) && q.size==1 && q.entry(0).task.op_id==0 &&
              !f.loop.force_held_head(t),"force only matching predecessor from chain");
        f.loop.held_admit_all<false>(r7::BarrierAdmissions,&f.client);
        check(f.done==2 && rob.drain([](Op&) {})==2,
              "connection barrier retires remaining prefix");
    }
    static void service(bool ordered) {
        F f(ordered);
        auto& rob = f.client.rob();
        slices::targets[slices::Bits] = {};
        // A rate is known, so both commands count as of one size. (The very first of a kind is judged without.)
        slices::targets[slices::Bits].best_ns = slices::targets[slices::Bits].best_units = 1;
        // Long enough for some slices each: no slice is shorter than a gather, and here a gather is long.
        const std::string data(1 << 20,'x');
        write(f,"SET",{Slice(data)});
        const auto a = f.post("BITCOUNT");
        const auto b = f.post("BITCOUNT");
        drain(f,2);
        // The ordered engine never begins a read inside a sweep that it knows as long.
        while (ordered && f.srv->held_owner(0)->size) f.loop.held_admit_unit(f.loop.held_clock());
        auto* list = f.loop.long_yield_pending_;
        F::require(list && list->size()==2,"two captured continuations");
        auto busy = [](void*) { return true; };
        auto quiet = [](void*) { return false; };
        auto turn = [&](bool competing) {
            auto* ready = competing ? +busy : +quiet;
            // A busy turn is due when the others have had the time of a slice (LongYieldAccount). In the
            // seconds of this fixture that would be never: here anything owed is enough.
            if (competing) {
                slices::threshold = slices::piece = 0;
                f.loop.long_yield_idle_ = false;
                f.loop.long_yield_account_.owed = 1;
            }
            return ordered ? f.loop.held_owner_service(ready) :
                             f.loop.long_yield_owner_service(ready);
        };
        if (ordered) {
            // This service measures a gather of its own, so the number of slices in a turn is not fixed
            // here. What counts: with work waiting all the time both commands go forward.
            f.sweep().cost.seed(1,0);
            const auto at = [&](uint64_t id) {
                if (f.loop.long_yield_pending_)
                    for (auto& p : *f.loop.long_yield_pending_) if (p.task.op_id==id) return p.pos;
                return UINT64_MAX;
            };
            const auto from_a = at(a.op_id), from_b = at(b.op_id);
            unsigned turns = 0;
            while ((at(a.op_id)==from_a || at(b.op_id)==from_b) && ++turns<100000) turn(true);
            check(turns<100000,"both go forward while peer is busy, in the reordering engine");
            while (f.done<2 && ++turns<1000000) turn(false);
            check(f.done==2 && rob.drain([](Op&) {})==2,"and complete when it is quiet");
            f.loop.long_yield_rotation(true);
            return;
        }
        // Peer readiness ends a turn after one slice. Of two alike one is finished after the other.
        const auto a_pos = list->front().pos, b_pos = list->back().pos;
        F::require(turn(true) && list->size()==2,"busy grant");
        check(list->front().task.op_id==a.op_id && list->front().pos>a_pos && list->back().pos==b_pos,
              "a turn is for one of the paused commands");
        F::require(turn(true) && list->size()==2,"second busy grant");
        check(list->front().task.op_id==a.op_id && list->back().task.op_id==b.op_id && list->back().pos==b_pos,
              "and the next one too, until it is finished");
        f.post("GET");
        drain(f,1);
        check(f.done==1 && rob.drain([](Op&) {})==0,"GET completes while slices retain FIFO");
        unsigned rounds = 0;
        while (f.done<3 && ++rounds<=data.size()) F::require(turn(false),"quiet service");
        check(f.done==3 && rob.drain([](Op&) {})==3,"quiet continuation-only drain");
        f.loop.long_yield_rotation(true);
    }
    static void expanded(const char* verb, const char* put) {
        F f(false);
        const std::string member(1024,'p');
        const auto value = Slice(member);
        const bool set = !std::strcmp(put,"SADD"), zset = !std::strcmp(put,"ZADD");
        if (set) write(f,put,{value});
        else if (zset) write(f,put,{Slice("1"),value});
        else write(f,put,{value,Slice("v")});
        slices::targets = {};
        const auto request = f.post(verb,"-64");
        auto& op = f.client.rob().at(request.op_id);
        if (!set) F::require(op.push_arg(Slice(zset ? "WITHSCORES" : "WITHVALUES")),"option");
        op.mark_resp3();
        drain(f,1);
        if (set) {
            write(f,put,{Slice("other")});
            write(f,"SREM",{value});
        } else if (zset) {
            write(f,put,{Slice("2"),value,Slice("-2"),Slice("other")});
            write(f,"ZREM",{value});
        } else write(f,put,{value,Slice("updated")});
        write(f,"SET",{Slice("replaced")});
        std::string expected = "*64\r\n";
        for (unsigned i=0; i<64; ++i) {
            if (!set) expected+="*2\r\n";
            expected+="$1024\r\n"+member+"\r\n";
            if (!set) expected+=zset ? ",1\r\n" : "$1\r\nv\r\n";
        }
        finish(f,expected,verb);
    }
    static unsigned run() {
        std::setvbuf(stdout,nullptr,_IONBF,0);
        held(false,false);
        held(true,false);
        held(true,true);
        growth();
        barriers();
        scatter_is_no_hold();
        bitcount();
        scan();
        negative("SRANDMEMBER","SADD");
        negative("HRANDFIELD","HSET");
        negative("ZRANDMEMBER","ZADD");
        hash(1000000);
        expanded("SRANDMEMBER","SADD");
        expanded("HRANDFIELD","HSET");
        expanded("ZRANDMEMBER","ZADD");
        service(false);
        service(true);
        return failures;
    }
};
unsigned CoreConcurrencyTest::failures = 0;
}
int main() {
    tomo::FusedDrainTest::require(tomo::command_registry_init(false),"registry");
    return tomo::CoreConcurrencyTest::run() ? 1 : 0;
}
