// No server or clock race. Exercise the real MULTI phases and version-copy
// path with room for a replacement, but too little for a second full image.
#define main atomic_survivors_main
#include "tests/atomic_survivors_unit.cc"
#undef main

namespace {
void budget(Server& server, FlatStore& store, uint64_t bytes) {
    server.set_maxmemory_config(bytes * server.nshards(), MaxmemoryPolicy::NoEviction, 1);
    require(store.configure_maxmemory(true, bytes, MaxmemoryPolicy::NoEviction, 1), "quota");
}

bool replace(Server& server) {
    const auto key = key_on(server, 0, "replace");
    auto& shard = server.shard(0);
    auto& store = shard.store();
    budget(server, store, SIZE_MAX / server.nshards());
    const std::string value(4096, 'x');
    require(local(server, {"SET", key, value}) == "+OK\r\n", "original");
    const auto bytes = store.accounted_bytes();
    const auto limit = bytes + FlatStore::kSlotOverheadPerKey;
    budget(server, store, limit);
    require(store.budget_admit(slice(key)), "fits ordinary admission");
    const std::string first(value.size(), 'a'), second(value.size(), 'b');
    require(local(server, {"SET", key, first}) == "+OK\r\n", "direct replacement");
    shard.publish_size();
    Client client{-1};
    client.set_id(81);
    require(multi_io(server, client, {"MULTI"}) == "+OK\r\n", "MULTI");
    require(multi_io(server, client, {"SET", key, second}) == "+QUEUED\r\n", "SET queued");
    const auto result = multi_io(server, client, {"EXEC"});
    const auto* current = store.find_no_touch(FlatStore::hash_key(slice(key)), slice(key));
    const bool success = result == "*1\r\n+OK\r\n";
    const bool intact = current && current->is_type(Type::String) &&
                        current->str_value() == slice(success ? second : first);
    std::printf("%s E.E01/C.C23 charge=%zu limit=%zu intact=%d direct=OK queued=QUEUED EXEC=%s",
                success && intact ? "PASS" : "FAIL", bytes, limit, intact, result.c_str());
    return success && intact;
}

bool version(Server& server) {
    const auto key = key_on(server, 1, "history");
    const auto hash = FlatStore::hash_key(slice(key));
    auto& shard = server.shard(1);
    auto& store = shard.store();
    budget(server, store, SIZE_MAX / server.nshards());
    const std::string value(4096, 'x');
    require(local(server, {"SET", key, value}) == "+OK\r\n", "version seed");
    require(store.atomic_script_pin(hash, slice(key)), "force version");
    const auto cut = server.atomic_snapshot();
    const auto ticket = server.atomic_commit_reserve();
    require(ticket > cut, "hold floor");
    require(local(server, {"SET", key, value}, 101) == "+OK\r\n", "install version");
    store.atomic_script_unpin(hash, slice(key));
    require(server.atomic_snapshot() == cut && store.atomic_has_record(hash, slice(key)),
            "version above held cut");
    budget(server, store, store.accounted_bytes() + FlatStore::kSlotOverheadPerKey);
    require(store.budget_admit(slice(key)), "DENYOOM gate passes");
    Request r({"SET", key, "z"});
    r.op.hash = hash;
    r.op.shard = 1;
    PlainForeignReadScope scope;
    const bool ready = xshard_plain_prepare(server, shard, r.op, 102, scope);
    if (ready) xshard_plain_finish(shard, scope);
    const auto result = r.reply();
    // The predecessor stays as a version above the held cut. Those do not count against the limit.
    const bool ok = ready && result.empty();
    std::printf("%s E.X06 ready=%d reply=%s", ok ? "PASS" : "FAIL", ready, result.c_str());
#if TOMO_STRICT_BUILD
    server.atomic_commit_publish(ticket);
#else
    server.atomic_commit_publish();
#endif
    release_records(server);
    return ok;
}
}  // namespace

int main() {
    require(command_registry_init(false), "registry");
    Config cfg;
    cfg.shards = 16;
    cfg.databases = 1;
    cfg.key_lb = cfg.client_lb = 0;
    Server server;
    require(server.prepare_boot(cfg) && server.init(cfg), "private owners");
    command_bind_server(&server);
    std::string err;
    require(acl_initialize(server, cfg, err), "ACL");
    const bool updated = replace(server);
    const bool classified = version(server);
    command_bind_server(nullptr);
    return !updated || !classified;
}
