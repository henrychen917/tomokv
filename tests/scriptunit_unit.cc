// Real owner preparation and Lua, without sockets or worker threads.
#define main survivors_unused_main
#include "tests/atomic_survivors_unit.cc"
#undef main

static std::string value_at(FlatStore& store, const std::string& key, uint64_t cut) {
    auto* obj = store.atomic_resolve(FlatStore::hash_key(slice(key)), slice(key), cut);
    require(obj, "cut value exists");
    if (obj->is_int()) return std::to_string(obj->int_value());
    KvObjRawReadBuffer raw;
    auto value = kvobj_string_value(obj, raw);
    return std::string(value.p, value.n);
}

int main() {
    require(command_registry_init(false), "registry");
    Config cfg;
    cfg.databases = 1;
    cfg.enable_debug_command = DebugCommandMode::Yes;
    cfg.shards = 16;
    cfg.even_ifid = 6;
    cfg.even_ex = 2;
    cfg.key_lb = cfg.client_lb = cfg.flip_auto = 0;
    Server server;
    require(server.prepare_boot(cfg) && server.init(cfg), "serverless owner setup");
    command_bind_server(&server);
    std::string error;
    require(acl_initialize(server, cfg, error), "ACL");
    auto& shard = server.shard(0);
    auto& store = shard.store();
    const auto a = key_on(server, 0, "scriptunit-a"), b = key_on(server, 0, "scriptunit-b");
    const std::string body = "redis.call('SET',KEYS[1],'9'); redis.call('SET',KEYS[2],'11'); return 1";
    // FCALL shares script_execute, but exercises its separate route/parser and VM.
    require(local(server, {"FUNCTION", "LOAD", "#!lua name=scriptunit\nredis.register_function('transfer', function(keys,args) redis.call('SET',keys[1],'9'); redis.call('SET',keys[2],'11'); return 1 end)"}).starts_with("$"), "load function");
    for (unsigned atomic : {0u, 1u}) {
        server.set_atomic_enabled(atomic);
        for (const std::string kind : {"EVAL", "FCALL", "MSET"}) {
            require(local(server, {"SET", a, "10"}) == "+OK\r\n", "seed a");
            require(local(server, {"SET", b, "10"}) == "+OK\r\n", "seed b");
            auto ha = FlatStore::hash_key(slice(a)), hb = FlatStore::hash_key(slice(b));
            require(store.atomic_script_pin(ha, slice(a)) && store.atomic_script_pin(hb, slice(b)), "staged script reservations");
            const auto before = server.atomic_snapshot();
            const auto count = xshard_script_unit_prepares();
            Request request(kind == "EVAL" ? std::vector<std::string>{kind, body, "2", a, b}
                            : kind == "FCALL" ? std::vector<std::string>{kind, "transfer", "2", a, b}
                                              : std::vector<std::string>{kind, a, "9", b, "11"});
            ScatterArenaPool pool;
            ScatterDispatch dispatch;
            require(xshard_prepare(server, request.op, pool, 0, 91, dispatch, false) == ScatterPrepare::NotScatter, "real local route");
            PlainForeignReadScope scope;
            require(xshard_plain_prepare(server, shard, request.op, 91, scope), "prepare declared keys");
            request.op.spec->handler(shard, request.op);
            xshard_plain_finish(shard, scope);
            require(request.reply() == (kind == "MSET" ? "+OK\r\n" : ":1\r\n"), "handler completed");
            const auto ta = store.atomic_tripwire_ticket(ha, slice(a));
            const auto tb = store.atomic_tripwire_ticket(hb, slice(b));
            std::printf("%s mode=%u tickets=%llu,%llu\n", kind.c_str(), atomic, (unsigned long long)ta, (unsigned long long)tb);
            // Check readers before asserting ticket identity, so the negative control
            // demonstrates the actual torn pair as well as a ticket difference.
            bool whole = true;
            for (auto cut = before; cut <= server.atomic_snapshot() + 1; ++cut) {
                const auto va = value_at(store, a, cut), vb = value_at(store, b, cut);
                std::printf(" cut=%llu values=%s,%s\n", (unsigned long long)cut, va.c_str(), vb.c_str());
                whole &= (va == "10" && vb == "10") || (va == "9" && vb == "11");
            }
            require(ta > before && ta == tb && whole, "one unit: tickets and every reader cut");
            require(xshard_script_unit_prepares() == count + (kind != "MSET"), "script preparation evidence");
            store.atomic_script_unpin(ha, slice(a));
            store.atomic_script_unpin(hb, slice(b));
            release_records(server);
        }
    }
    // EXEC installs through one undecided transaction epoch, including local children.
    require(local(server, {"SET", a, "10"}) == "+OK\r\n", "EXEC seed a");
    require(local(server, {"SET", b, "10"}) == "+OK\r\n", "EXEC seed b");
    Client client(-1);
    client.set_id(92);
    require(multi_io(server, client, {"MULTI"}) == "+OK\r\n", "MULTI");
    require(multi_io(server, client, {"SET", a, "9"}) == "+QUEUED\r\n", "queue a");
    require(multi_io(server, client, {"SET", b, "11"}) == "+QUEUED\r\n", "queue b");
    Request exec({"EXEC"});
    MultiExecState* transaction = nullptr;
    require(multi_handle_io(server, client, exec.op, 0, transaction) == MultiIoAction::Dispatch && transaction, "EXEC dispatch");
    transaction->now_cut_ms = now_realtime_ms();
    initialize_multi_owner_record_refs(*transaction);
    multi_dispatch_started(client, transaction);
    auto* carrier = client.rob().acquire();
    require(carrier, "EXEC carrier");
    carrier->spec = exec.op.spec;
    const auto before_exec = server.atomic_snapshot();
    bool completed = false;
    for (unsigned pass = 0; !completed && pass < 16; ++pass) {
        const auto result = multi_execute_task(server, multi_make_task(&client, 0, 0, transaction), shard,
                                              server.worker_of_shard(0), 0, nullptr);
        completed = !multi_task_retry(result);
    }
    require(completed, "EXEC completed");
    const auto ea = store.atomic_tripwire_ticket(FlatStore::hash_key(slice(a)), slice(a));
    const auto eb = store.atomic_tripwire_ticket(FlatStore::hash_key(slice(b)), slice(b));
    require(ea > before_exec && ea == eb, "EXEC one decision ticket");
    for (auto cut = before_exec; cut <= server.atomic_snapshot() + 1; ++cut) {
        const auto va = value_at(store, a, cut), vb = value_at(store, b, cut);
        require((va == "10" && vb == "10") || (va == "9" && vb == "11"), "EXEC whole at every cut");
    }
    release_records(server);
    destroy_multi_state(transaction);
    // Mixed history closes the unit's declared set without arming a control.
    require(local(server, {"SCRIPT", "LOAD", body}).starts_with("$40"), "cache body");
    const auto sha = local(server, {"SCRIPT", "LOAD", body}).substr(5, 40);
    const std::string readonly_body = "#!lua flags=no-writes\nreturn 1";
    const auto readonly_sha = local(server, {"SCRIPT", "LOAD", readonly_body}).substr(5, 40);
    require(local(server, {"FUNCTION", "LOAD", "#!lua name=readonlyunit\nredis.register_function{function_name='unitread', callback=function(keys,args) return 1 end, flags={'no-writes'}}"}).starts_with("$"), "load read-only function");
    for (unsigned atomic : {0u, 1u}) {
        server.set_atomic_enabled(atomic);
        {
            for (const std::string kind : {"EVAL", "EVALSHA", "FCALL", "MSET", "EVAL_RO", "NOWRITES", "EVALSHA_RO", "FCALL_RO", "FCALL_NOWRITES"}) {
                require(local(server, {"SET", a, "10"}) == "+OK\r\n", "mixed seed a");
                require(local(server, {"SET", b, "10"}) == "+OK\r\n", "mixed seed b");
                const auto ha = FlatStore::hash_key(slice(a)), hb = FlatStore::hash_key(slice(b));
                const auto cut = server.atomic_snapshot();
                server.publish_atomic_read_floor(0, cut + 1);
                const auto count = server.unit_history_keys();
                require(store.atomic_script_pin(ha, slice(a)), "mixed reservation");
                const bool ro = kind == "EVAL_RO" || kind == "NOWRITES" || kind == "EVALSHA_RO" ||
                                kind == "FCALL_RO" || kind == "FCALL_NOWRITES";
                Request mixed(kind == "MSET" ? std::vector<std::string>{kind, a, "9", b, "11"}
                              : kind == "FCALL" ? std::vector<std::string>{kind, "transfer", "2", a, b}
                              : kind == "FCALL_RO" || kind == "FCALL_NOWRITES" ? std::vector<std::string>{kind == "FCALL_RO" ? kind : "FCALL", "unitread", "2", a, b}
                              : kind == "EVALSHA_RO" ? std::vector<std::string>{kind, readonly_sha, "2", a, b}
                              : kind == "NOWRITES" ? std::vector<std::string>{"EVAL", readonly_body, "2", a, b}
                              : std::vector<std::string>{kind, ro ? "return 1" : kind == "EVALSHA" ? sha : body, "2", a, b});
                ScatterArenaPool pool;
                ScatterDispatch dispatch;
                require(xshard_prepare(server, mixed.op, pool, 0, 91, dispatch, false) == ScatterPrepare::NotScatter,
                        "mixed local route");
                PlainForeignReadScope scope;
                require(xshard_plain_prepare(server, shard, mixed.op, 91, scope), "mixed prepare");
                mixed.op.spec->handler(shard, mixed.op);
                xshard_plain_finish(shard, scope);
                require(mixed.reply() == (kind == "MSET" ? "+OK\r\n" : ":1\r\n"), "mixed handler");
                if (ro) {
                    require(server.unit_history_keys() == count && !store.atomic_has_record(hb, slice(b)),
                            "read-only keys left alone");
                    require(!store.atomic_has_record(ha, slice(a)), "no-writes creates no history");
                } else {
                    bool whole = true;
                    for (auto c = cut; c <= server.atomic_snapshot() + 1; ++c) {
                        const auto va = value_at(store, a, c), vb = value_at(store, b, c);
                        whole &= (va == "10" && vb == "10") || (va == "9" && vb == "11");
                    }
                    require(whole, "unit history: every cut is whole");
                    require(store.atomic_tripwire_ticket(ha, slice(a)) > cut &&
                            store.atomic_tripwire_ticket(ha, slice(a)) == store.atomic_tripwire_ticket(hb, slice(b)),
                            "mixed one ticket");
                    std::printf("mixed %s mode=%u added=%llu expected=1\n", kind.c_str(), atomic,
                                (unsigned long long)(server.unit_history_keys() - count));
                    require(server.unit_history_keys() == count + 1, "one additional history key");
                }
                if (!ro) {
                    // A later unit must see the added record and keep both histories.
                    Request later({"MSET", a, "8", b, "12"});
                    later.op.mark_local_xshard();
                    PlainForeignReadScope later_scope;
                    require(xshard_plain_prepare(server, shard, later.op, 91, later_scope), "later unit prepare");
                    later.op.spec->handler(shard, later.op);
                    xshard_plain_finish(shard, later_scope);
                    for (auto c = cut; c <= server.atomic_snapshot() + 1; ++c) {
                        const auto va = value_at(store, a, c), vb = value_at(store, b, c);
                        require((va == "10" && vb == "10") || (va == "9" && vb == "11") ||
                                (va == "8" && vb == "12"), "later unit preserves complete pairs");
                    }
                }
                store.atomic_script_unpin(ha, slice(a));
                server.publish_atomic_read_floor(0, UINT64_MAX);
                release_records(server);
            }
        }
    }
    // No history anywhere: the enabled rule must leave the entire unit in place.
    const auto count = server.unit_history_keys();
    const auto ticket = server.atomic_snapshot();
    Request inplace({"MSET", a, "12", b, "8"});
    inplace.op.mark_local_xshard();
    PlainForeignReadScope scope;
    require(xshard_plain_prepare(server, shard, inplace.op, 91, scope), "in-place prepare");
    inplace.op.spec->handler(shard, inplace.op);
    xshard_plain_finish(shard, scope);
    require(server.atomic_snapshot() == ticket && server.unit_history_keys() == count,
            "unrecorded unit stays in place");
    command_bind_server(nullptr);
    std::puts("PASS script unit");
}
