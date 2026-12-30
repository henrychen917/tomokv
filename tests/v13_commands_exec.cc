// Run cross-owner EXEC children through the real transaction phases. No listeners.
#define main atomic_survivors_main
#include "tests/atomic_survivors_unit.cc"
#undef main

using namespace std::string_literals;
namespace {
unsigned checks, failures;
void check(bool ok, const char* label) {
    ++checks;
    failures += !ok;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", label);
}
using Args = std::vector<std::string>;
std::string exec(Server& server, std::initializer_list<Args> commands) {
    Client client{-1};
    client.set_id(87);
    require(multi_io(server, client, {"MULTI"}) == "+OK\r\n", "MULTI");
    for (const auto& args : commands)
        require(multi_io(server, client, args) == "+QUEUED\r\n", "queue child");
    return multi_io(server, client, {"EXEC"});
}

void commands(Server& server) {
    const auto src = key_on(server, 0, "source");
    const auto dst = key_on(server, 1, "destination");
    require(server.worker_of_shard(0) != server.worker_of_shard(1), "distinct owners");
    require(local(server, {"RPUSH", src, "b", "a"}) == ":2\r\n" &&
                local(server, {"SET", dst, "keep"}) == "+OK\r\n", "EXEC seeds");
    const auto rows = "*2\r\n$1\r\nb\r\n$1\r\na\r\n"s;
    const auto reverse = "*2\r\n$1\r\na\r\n$1\r\nb\r\n"s;
    const auto error = "-ERR One or more scores can't be converted into double\r\n"s;
    const auto by = exec(server, {{"SET", "w:b", "2"}, {"SET", "w:a", "1\0x"s},
                                  {"SORT", src, "BY", "w:*", "STORE", dst},
                                  {"GET", dst}, {"LRANGE", src, "0", "-1"}});
    check(by == "*5\r\n+OK\r\n+OK\r\n" + error + "$4\r\nkeep\r\n" + rows &&
              local(server, {"GET", dst}) == "$4\r\nkeep\r\n", "R.C13 EXEC BY preserves keys");
    const auto latch = exec(server, {{"SET", "w:a", "1"}, {"SORT_RO", src, "BY", "w:*"},
                                     {"SORT", src, "BY", "no", "BY", "w:*", "STORE", dst},
                                     {"LRANGE", dst, "0", "-1"}});
    check(latch == "*4\r\n+OK\r\n" + reverse + ":2\r\n" + rows, "R.C14 EXEC latch and real gather");
    const auto self = exec(server, {{"SORT", src, "BY", "p\0*"s, "GET", "#\0*"s, "STORE", dst},
                                    {"LRANGE", dst, "0", "-1"}});
    check(self == "*2\r\n:2\r\n" + rows, "R.C32 EXEC hidden star and self");
    const auto key = "p" + "b\0->f"s;
    const auto binary = exec(server, {{"SET", key, "x\0y"s},
                                      {"SORT_RO", src, "BY", "unsorted", "GET", "p*\0->f"s}});
    check(binary == "*2\r\n+OK\r\n*2\r\n$3\r\nx\0y\r\n$-1\r\n"s, "R.C32 EXEC binary GET");
    const auto geo = key_on(server, 0, "geo");
    require(local(server, {"GEOADD", geo, "180", "-85.05112878", "p"}) == ":1\r\n", "east");
    const auto stored = exec(server, {{"GEOSEARCHSTORE", dst, geo, "FROMMEMBER", "p",
                                       "BYRADIUS", "1", "km"},
                                      {"ZSCORE", dst, "p"}});
    check(stored == "*2\r\n:1\r\n$16\r\n9007199254740992\r\n" &&
              local(server, {"ZSCORE", dst, "p"}) == "$16\r\n9007199254740992\r\n",
          "R.C21 EXEC high-score STORE");
}
}  // namespace

int main() {
    require(command_registry_init(false), "registry");
    Config cfg;
    cfg.shards = 16;
    cfg.databases = kSingleDatabase ? 1 : 16;
    cfg.key_lb = cfg.client_lb = 0;
    Server server;
    require(server.prepare_boot(cfg) && server.init(cfg), "owners");
    command_bind_server(&server);
    std::string error;
    require(acl_initialize(server, cfg, error), "ACL");
    commands(server);
    command_bind_server(nullptr);
    std::printf("%u/%u passed\n", checks - failures, checks);
    return failures != 0;
}
