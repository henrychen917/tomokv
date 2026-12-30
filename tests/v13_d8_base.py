"""Build a comparison counter from the two original B.B23 owner loops.

Read only the named base in this worktree. The stub inputs are the same
single-shard argument arrays as the repaired index test, with all hashes equal.
"""
from pathlib import Path
from subprocess import check_output
import sys


def original(file, start, end):
    text = check_output(['git', 'show', 'fb19aafc50:src/cmd/' + file], text=True)
    assert text.count(start) == 1
    return text[text.index(start):text.index(end, text.index(start))]


delete = original('scatter_engine.inc', 'bool duplicate = false;', 'state.status[pos]')
local = original('multi.inc', 'for (size_t i = 0; i < command.key_args.size(); i++) {\n'
                 '        if (command.key_shards[i] != shard.id()) continue;\n'
                 '        const uint32_t arg = command.key_args[i];\n'
                 '        bool duplicate = false;', 'const uint32_t* unique =')
assert delete.count('duplicate = state.keys') == local.count('duplicate |=') == 1
delete = delete.replace('duplicate = state.keys', '++compared; duplicate = state.keys')
local = local.replace('duplicate |=', '++compared, duplicate |=')
Path(sys.argv[1]).write_text('''
struct OldInput {
    const std::vector<Slice>& keys;
    Slice arg(uint32_t i) const { return keys[i]; }
    int id() const { return 0; }
};
void old_filter(bool exec, const std::vector<Slice>& input, std::vector<uint32_t>& storage,
                uint64_t& compared) {
    OldInput op{input}, shard{input};
    struct Key { uint32_t arg, hash; };
    struct { std::vector<Key> keys; std::vector<uint32_t> key_order; } state;
    struct { uint32_t begin; } group{0};
    struct { OldInput* op; std::vector<uint32_t> key_args; std::vector<int> key_shards; }
        command{&op, {}, {}};
    for (uint32_t i = 0; i < input.size(); ++i) {
        state.keys.push_back({i, 0});
        state.key_order.push_back(i);
        command.key_args.push_back(i);
        command.key_shards.push_back(0);
    }
    if (exec) {
''' + local + '''
    } else for (uint32_t i = 0; i < input.size(); ++i) {
        const auto key = state.keys[i];
        const auto key_slice = op.arg(i);
''' + delete + '''
        if (!duplicate) storage.push_back(i);
    }
}
''')
