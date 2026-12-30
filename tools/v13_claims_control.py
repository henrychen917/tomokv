#!/usr/bin/env python3
"""Copy src/ and remove one claim rule, for the Claims card's negative controls."""
import pathlib
import shutil
import sys

# name: (file, exact text, replacement). The text must occur exactly once.
CONTROLS = {
    'watch-unplaced': (
        'src/cmd/multi.inc',
        '                if ((*state.database_map)[watched.key->db] != watched.ns) continue;\n'
        '                const auto mode =',
        '                continue;  // control: WATCHed keys never enter placement\n'
        '                const auto mode ='),
    'nx-overtaken': (
        'src/cmd/scatter_engine.inc',
        '    dispatch.barrier = state->barrier;\n',
        '    dispatch.barrier = state->barrier &&  // control: MSETNX is no dispatch barrier\n'
        '                       state->kind != Kind::Msetnx;\n'),
    'refusal-unlisted': (
        'src/cmd/multi.inc',
        '    if (listed()) return;\n'
        '    Listing* mine = nullptr;\n',
        '    if (!listed()) return;  // control: a refused unit never lists its keys\n'
        '    Listing* mine = nullptr;\n'),
    'held-marks': (
        'src/cmd/atomics_glue.inc',
        '    if (store.atomic_has_records()) {\n'
        '        bool own_undecided = false;\n',
        '    // control: the line of the keys is asked first\n'
        '    if ((op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) && shard.has_watches() &&\n'
        '        !multi_plain_write_probe(shard, op))\n'
        '        return step_wait_known = true;\n'
        '    if (store.atomic_has_records()) {\n'
        '        bool own_undecided = false;\n'),
    'oldest-only': (
        'src/core/ex_loop.h',
        '    static constexpr bool kParkedPass = true;\n',
        '    static constexpr bool kParkedPass = false;  // control: only the oldest parked command gets a look\n'),
    'idle-reads': (
        'src/cmd/multi.inc',
        'void multi_release_idle_reads(IoLoop& loop) {\n',
        'void multi_release_idle_reads(IoLoop& loop) {\n'
        '    if (loop.srv_) return;  // control: a read counts until it retires, save or no save\n'),
}


def main():
    name, out = sys.argv[1], pathlib.Path(sys.argv[2])
    path, old, new = CONTROLS[name]
    if (out / 'src').exists():
        shutil.rmtree(out / 'src')
    shutil.copytree('src', out / 'src')
    target = out / path
    text = target.read_text()
    if text.count(old) != 1:
        raise SystemExit('%s: expected one occurrence in %s, found %d' % (name, path, text.count(old)))
    target.write_text(text.replace(old, new))


if __name__ == '__main__':
    main()
