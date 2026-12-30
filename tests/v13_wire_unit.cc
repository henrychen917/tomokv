// Serverless counterparts to v13_wire_live.py. The local owner has no IO loop or listener.
// The 0.1 compact/expanded strings are the au13compat_values d2string/ld2string controls.
#include "src/core/io_loop.h"
#include "src/cmd/cmdmeta.h"
#include "src/cmd/t_stream.h"
#include "v13_local_fixture.h"
#include <limits>

namespace tomo {
struct CoreConcurrencyTest {
    static bool reset_fresh(Client& c) {
        IoLoop io;
        c.set_no_touch(true);
        data_test::require(c.no_touch() && !io.climon_conn_find(c.id()), "standalone NO-TOUCH");
        Op op;
        io.climon_reset_client(&c, op);
        return !c.no_touch();
    }
};
}  // namespace tomo

using namespace data_test;
using namespace std::string_literals;
int main() {
    require(command_registry_init(false), "command registry");
    Results results;
    Client client(-1);
    client.set_id(1);
    command_client_connected(&client, "unit", "unit", false, 1);
    command_set_local_context(&client, nullptr);
    Fixture owner;
    results.check(owner.call({"CLIENT", "SETNAME", "\xc3\xa9"}).starts_with("-ERR Client names"),
                  "R.C03 high bytes");
    results.check(owner.call({"CLIENT", "SETNAME", "n\0 "s}) == "+OK\r\n" &&
                      command_client_name(&client) == "n\0 "s, "R.C03 embedded NUL");
    results.check(CoreConcurrencyTest::reset_fresh(client), "R.C04 RESET");
    client.set_watch_dirty();
    results.check(command_client_info_line(client, 1).find(" flags=d ") != std::string::npos,
                  "R.C05 dirty WATCH");
    client.clear_watch_dirty();
    command_set_local_context(nullptr, nullptr);
    command_client_disconnected(&client);

    Server server;
    const Args negative{"XREAD", "BLOCK", "-1", "STREAMS", "s", "0"};
    Request block(negative);
    BlockingDispatch d;
    results.check(blocking_prepare(server, client, block.op, 0, d) == BlockingPrepare::Error &&
                      !d.state && block.reply() == "-ERR timeout is negative\r\n",
                  "E.B03 blocking_prepare");
    const Args count{"XREAD", "COUNT", "-1", "STREAMS", "s", "0"};
    Request read(count);
    StreamXreadArgs options;
    results.check(stream_parse_xread(read.op, options) && options.count == 0, "E.B03 signed COUNT");
    const Args group{"XREADGROUP", "BLOCK", "1", "GROUP", "streams", "c", "STREAMS", "s", ">"};
    Request g(group);
    StreamXreadGroupArgs parsed;
    results.check(stream_xread_has_block_option(g.op) && stream_parse_xreadgroup(g.op, parsed) &&
                      parsed.block && parsed.group_arg == 4 && parsed.key_arg == 7,
                  "R.C19 blocking routing and literal group");
    std::vector<CommandKeyMetadata> keys;
    command_metadata_collect_keys(g.op, 0, *command_metadata_for(*g.op.spec), keys);
    results.check(keys.size() == 1 && keys[0].argument == 7, "R.C19 metadata operand");
    // Check every entry, including ids beyond the reserved ordinal.
    for (uint32_t i = 0; i < command_registry_size(); ++i) {
        const auto* spec = command_registry_at(i);
        require(spec && command_lookup(Slice(spec->name)) == spec &&
                    command_metadata_for(*spec), "registry/metadata extent");
    }
    for (auto name : {"GEODIST", "ZPOPMIN", "ZPOPMAX", "BITPOS", "FLUSHDB", "FLUSHALL",
                      "MEMORY"}) {
        const auto* spec = command_lookup(Slice(name));
        require(spec, name);
        results.check(spec->max_arity < 0 && !command_arity_ok(*spec, spec->min_arity - 1),
                      (name == "MEMORY"s ? "R.C27 "s : "R.C16 "s) + name);
    }

    require(owner.call({"SET", "k", "\0"s}) == "+OK\r\n", "binary seed");
    for (bool resp3 : {false, true}) {
        auto call = [&](const Args& args) {
            Request r(args);
            if (resp3) r.op.mark_resp3();
            if (r.op.spec->flags & CmdFlags::SubcmdRoute)
                r.op.hash = FlatStore::hash_key(r.op.arg(2));
            r.run(owner.sh);
            return r.reply();
        };
        const std::string protocol = resp3 ? " RESP3" : " RESP2";
        const std::string nil = resp3 ? "_\r\n" : "$-1\r\n";
        results.check(call({"BITFIELD", "k", "OVERFLOW", "FAIL", "INCRBY", "u1", "0", "2",
                            "INCRBY", "i1", "0", "1"}) == "*2\r\n" + nil + nil &&
                          call({"GET", "k"}) == "$1\r\n\0\r\n"s, "R.C08" + protocol);
        results.check(call({"XRANGE", "missing", "-", "+", "COUNT", "0"}) == "*0\r\n" &&
                          call({"XREVRANGE", "k", "+", "-", "COUNT", "-1"}).starts_with("-WRONGTYPE"),
                      "R.C17" + protocol);
        results.check(call({"XAUTOCLAIM", "s", "g", "c", "0",
                            "(18446744073709551615-18446744073709551615"}) ==
                          "-ERR invalid start ID for the interval\r\n", "R.C20" + protocol);
        results.check(call({"MEMORY", "USAGE", "k", "SAMPLES", "01"}) ==
                          "-ERR value is not an integer or out of range\r\n" &&
                          call({"MEMORY", "USAGE", "k", "SAMPLES", "1", "SAMPLES", "0"}) ==
                              call({"MEMORY", "USAGE", "k"}), "R.C27" + protocol);
        const std::string z = "z" + protocol;
        require(call({"ZADD", z, "0.1", "x"}) == ":1\r\n", "ZADD");
        const Args scan{"ZSCAN", z, "0", "MATCH", "x", "COUNT", "100"};
        const std::string head = "*2\r\n$1\r\n0\r\n*2\r\n$1\r\nx\r\n";
        results.check(call(scan) == head + "$3\r\n0.1\r\n", "R.C33 compact" + protocol);
        require(call({"ZADD", z, "1", std::string(65, 'a')}) == ":1\r\n", "expand zset");
        results.check(call(scan) == head + "$19\r\n0.10000000000000001\r\n",
                      "R.C33 expanded" + protocol);
    }
    return results.finish();
}
