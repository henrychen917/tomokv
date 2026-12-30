#pragma once
// Another client's write while an EXEC that only reads is open. The EXEC reads every key of the
// command twice, with a read on both owners in between, and must see neither the write nor a part
// of it. The write must answer, and leave behind, exactly what it does without an EXEC. The
// commands are those of v13_expirycut_twin.h. Included by v13_expirycut_unit.cc.
namespace {
enum class Write { Plain, Local, Versioned, ExecOneOwner, ExecTwoOwners, Bare };
const char* const kWrites[] = {"plain", "one-owner multi-key", "versioned", "EXEC one owner",
                               "EXEC two owners", "bare fan-out"};
const TwinKey kBetweenKeys[] = {
    {"SET K 41", false},       {"SET K 41 PX 100000", false}, {"HSET K f v keep v", false},
    {"HSET K f v keep v", true}, {"RPUSH K x y", false},      {"SADD K m n", false},
    {"ZADD K 1 m 2 n", false}, {"XADD K 1-0 f v", false},     {"DEL K", false},
};

struct Between : Twin {
    const std::string p0 = key_on(s, 0, "fence"), p1 = key_on(s, 1, "fence");
    unsigned torn = 0, changed = 0, visible = 0;
    bool random = false;  // the command answers by chance, so two runs of it may differ
    std::vector<std::shared_ptr<void>> finished;  // units that versions may still name
    explicit Between(bool armed) : Twin(armed) {}
    template <class Unit, class... Of>
    Unit& unit(Of&&... of) {
        auto made = std::make_shared<Unit>(s, std::forward<Of>(of)...);
        finished.push_back(made);
        return *made;
    }
    std::string seen() { return unit<PublishedExec>(reads()).finish(false); }

    std::vector<Args> reads() const {
        std::vector<Args> all;
        for (int block = 0; block < 2; ++block) {
            if (block) all.push_back({"MGET", p0, p1});
            for (const auto& key : {k, other, target}) {
                for (const char* verb : {"TYPE", "PEXPIRETIME", "DUMP"}) all.push_back({verb, key});
                all.push_back({"HPEXPIRETIME", key, "FIELDS", "1", "f"});
            }
        }
        return all;
    }
    void settle() {
        if (tidy(s)) return finished.clear();
        std::printf("  %s: a version or a kept read is left\n", running);
        std::fflush(stdout);
        require(false, "nothing is left once all units have finished");
    }
    // Everything up to the EXEC or the write.
    void prepare(const TwinKey& key, const char* make) {
        settle();
        for (uint32_t io : {0u, 6u}) ExpiryCuts::settle(io);
        instant = start;
        for (unsigned i = 0; i < s.nshards(); ++i) s.shard(i).set_cached_now_ms(instant);
        for (const auto& name : {k, other, target}) local(s, {"DEL", name});
        local(s, words(make));
        local(s, words(key.make));
        if (key.field)
            local(s, {"HPEXPIREAT", k, std::to_string(instant + 100000), "FIELDS", "1", "f"});
    }
    // Several keys on one owner, outside EXEC: one plain step. The first argument need not be a key.
    std::string together(const Args& args) {
        Request r(args);
        auto& shard = s.shard(1);
        r.op.shard = 1;
        r.op.hash = hash_of(k);
        r.op.mark_local_xshard();
        PlainForeignReadScope scope;
        require(xshard_plain_prepare(s, shard, r.op, 91, scope), "plain preparation");
        r.op.spec->handler(shard, r.op);
        xshard_plain_finish(shard, scope);
        return r.reply();
    }
    std::string execute(const std::string& line, Write route) {
        switch (route) {
            case Write::Plain: return local(s, words(line));
            case Write::Local: return together(words(line));
            case Write::Versioned: {
                require(bed.late->atomic_script_pin(hash_of(k), slice(k)), "reserve the key");
                const auto out = local(s, words(line));
                bed.late->atomic_script_unpin(hash_of(k), slice(k));
                return out;
            }
            case Write::ExecOneOwner:
            case Write::ExecTwoOwners:
                return unit<PublishedExec>(std::vector<Args>{words(line)}).finish(false);
            case Write::Bare: break;
        }
        auto& op = unit<Fanout>(words(line));
        op.run([](const Task&, ScriptPhase) {});
        return op.retire(false);
    }
    void around(const TwinKey& key, const char* make, const std::string& line, Write route) {
        const int beside = route == Write::ExecOneOwner || route == Write::Local ? 1 : 0;
        other = key_on(s, beside, "other");
        target = key_on(s, beside, "target");
        std::snprintf(running, sizeof(running), "%s, %s after %s%s", line.c_str(),
                      kWrites[static_cast<int>(route)], key.make, key.field ? " (field f)" : "");
        prepare(key, make);
        auto alone = execute(line, route);
        alone += image();
        const auto later = seen();
        // One owner has read all it can when the write comes, and the other one nothing yet.
        for (int first : {1, 0}) {
            prepare(key, make);
            const auto before = seen();
            changed += first && before != later;
            auto& exec = unit<PublishedExec>(reads());
            lead(exec, first);
            exec.step();
            exec.step();
            auto left = execute(line, route);
            const auto reply = exec.finish(false);
            left += image();
            ++cases;
            if (reply != before) {
                ++torn;
                show("the EXEC saw it", before, reply);
            }
            if (left != alone && !random) {
                ++visible;
                show("the write differs", alone, left);
            }
        }
    }
    void show(const char* what, const std::string& want, const std::string& got) {
        size_t at = 0;
        while (at < want.size() && at < got.size() && want[at] == got[at]) ++at;
        at = at > 60 ? at - 60 : 0;
        if (torn + visible > 20) return;
        std::printf("  %s: %s\n    want %s\n    got  %s\n", running, what,
                    printable(want.substr(at, 160)).c_str(),
                    printable(got.substr(at, 160)).c_str());
    }
    void sweep() {
        for (const auto& family : kTwinFamilies) {
            std::istringstream lines(family.commands);
            for (std::string line; std::getline(lines, line);) {
                if (line.front() == '~' || line.front() == '!') line.erase(0, 1);
                const std::string padded = line + ' ';
                const bool several = padded.find(" O ") != std::string::npos ||
                                     padded.find(" D ") != std::string::npos;
                const std::string verb = line.substr(0, line.find(' '));
                const auto* spec = command_lookup(slice(verb));
                require(spec, "known command");
                random = verb.find("RAND") != std::string::npos || verb == "SPOP";
                const bool plain = !several && line.compare(verb.size(), 2, " K") == 0;
                const bool together =
                    several && (spec->flags & (CmdFlags::MultiShard | CmdFlags::ScriptRoute));
                for (const auto& key : kBetweenKeys) {
                    if (plain)
                        for (Write route : {Write::Plain, Write::Versioned})
                            around(key, family.other, line, route);
                    if (together) around(key, family.other, line, Write::Local);
                    around(key, family.other, line, Write::ExecOneOwner);
                    if (!several) continue;
                    around(key, family.other, line, Write::ExecTwoOwners);
                    around(key, family.other, line, Write::Bare);
                }
            }
        }
        settle();
    }
};
bool between(bool armed) {
    name_crashes();
    Between pair(armed);
    pair.sweep();
    std::printf("between %s: %u commands in the middle of an EXEC, %u of them change what it "
                "reads: %u seen by the EXEC, %u with another result\n",
                armed ? "armed" : "plain store", pair.cases, 2 * pair.changed, pair.torn,
                pair.visible);
    return pair.changed && !pair.torn && !pair.visible;
}
}  // namespace
