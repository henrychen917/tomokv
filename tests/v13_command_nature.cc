// What the registry stamps into a row must agree with Redis's own description of the command:
// no list of names in the server may fall behind when a command is added.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "src/cmd/cmdmeta.h"
#include "src/cmd/command.h"
#include "src/exec/op.h"

using namespace tomo;
namespace {
int failures = 0;
void check(bool ok, const char* what, const char* name) {
    if (ok) return;
    std::fprintf(stderr, "FAIL %s: %s\n", name, what);
    ++failures;
}
uint16_t flag(const char* name) {
    for (uint32_t i = 0; i < command_metadata_key_flag_count(); ++i)
        if (!std::strcmp(command_metadata_key_flag_name(i), name)) return uint16_t(1u << i);
    std::abort();
}
struct Args {
    std::vector<std::string> values;
    void fill(Op& op) const {
        for (const auto& v : values) op.push_arg(Slice(v.data(), static_cast<uint32_t>(v.size())));
    }
};
}  // namespace

int main() {
    if (!command_registry_init(false)) return 2;
    std::map<CommandVerb, std::string> verbs;
    const uint16_t reads = flag("RO"), overwrites = flag("OW");
    // COPY names its events itself: it does not look its source up again after the change.
    // SORT's destination has no place in its key specifications.
    const std::set<std::string> plain{"COPY"}, unspecified{"SORT"};
    unsigned fixed = 0, compared = 0;
    for (uint32_t i = 0; i < command_registry_size(); ++i) {
        const CommandSpec& row = *command_registry_at(i);
        if (row.verb() != CommandVerb::Other)
            check(verbs.emplace(row.verb(), row.name).second, "shares its verb", row.name);

        // Longest useful shape: a key at every place, a count of one where a count may stand.
        bool read = false, overwritten = false;
        for (uint32_t argc = 1; argc <= 9; ++argc)
            for (const char* word : {"1", "2", "STORE"}) {
                Args args;
                args.values.assign(argc, word);
                args.values[0] = row.name;
                Op op;
                op.spec = &row;
                args.fill(op);
                const auto* metadata = command_metadata_resolve(op, 0);
                if (!metadata) continue;
                std::vector<CommandKeyMetadata> keys;
                command_metadata_collect_keys(op, 0, *metadata, keys);
                for (const auto& key : keys) {
                    read |= (key.flags & reads) != 0;
                    overwritten |= (key.flags & overwrites) != 0;
                }
                std::vector<uint32_t> seen;
                if (command_metadata_visit_fixed_keys(row, argc, &seen, [](void* out, uint32_t arg) {
                        static_cast<std::vector<uint32_t>*>(out)->push_back(arg);
                        return true;
                    })) {
                    ++fixed;
                    check(std::equal(seen.begin(), seen.end(), keys.begin(), keys.end(),
                                     [](uint32_t a, const auto& b) { return a == b.argument; }),
                          "the direct visit names other keys", row.name);
                } else {
                    check(seen.empty(), "a refused visit names keys", row.name);
                }
                ++compared;
            }
        const bool stores = row.flags & CmdFlags::StoreResult;
        if (read && overwritten)
            check(stores != plain.contains(row.name), "reads keys to overwrite another", row.name);
        else if (stores)
            check(unspecified.contains(row.name) || overwritten || (row.flags & CmdFlags::Write),
                  "stores nothing", row.name);
        if (row.flags & CmdFlags::ReapsFirst)
            check(row.flags & CmdFlags::Write, "reaps first but does not write", row.name);
        if (row.flags & (CmdFlags::MovesKey | CmdFlags::MovesElement))
            check(row.flags & CmdFlags::Write, "moves something but does not write", row.name);
    }
    check(verbs.size() + 1 == static_cast<size_t>(CommandVerb::Count), "a verb has no row", "verbs");
    std::printf("rows=%u verbs=%zu shapes=%u visited directly=%u failures=%d\n",
                command_registry_size(), verbs.size(), compared, fixed, failures);
    return failures ? 1 : 0;
}
