#!/usr/bin/env python3
"""Is every rule of the database index needed? (docs/design/tables-and-collections.md)

`db-index-unit orders` tries every order of a few large steps on the real store and checks every
claim after each step. Here each rule is taken out of a copy of the sources in turn, and the same
run must then fail; with the sources as they are it must pass. A rule whose text is no longer found
fails too: the proof has then to be read again. So does a change that no compiled file contains. Run it
with `make db-index-rules`.
"""
import argparse
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

ROOT = Path(__file__).resolve().parents[1]
COUNTS, SLOTS, SWAPS = 'src/cmd/storesize.cc', 'src/store/flush_slots.inc', 'src/store/flatstore_impl.h'
RECLAIM = 'src/store/flush_reclaim.inc'
# Compiled anew for each rule: the unit and the files that hold the code out of line.
SOURCES = 'tests/db_index_unit.cc', COUNTS, 'src/store/flush.cc'
RULES = {
    'a key that comes into a slot that was not seen gets no entry': [
        (COUNTS, 'if (index && slot < index->seen[t]) {', 'if (index && (created || slot < index->seen[t])) {')],
    'a key that leaves is not seen by the pass it pays for': [
        (COUNTS, 'if (!o || o == leaving || o->key_namespace() != physical) continue;',
         'if (!o || o->key_namespace() != physical) continue;')],
    'a key that leaves a sparse database goes on with the pass': [
        (COUNTS, 'see_slots(db, kRehashSlotsPerOp, object);', ';')],
    'a move enters a key of a slot that was not seen': [
        (SWAPS, 'if (storesize_state()->index_partial) index_moved(h, o, slot);', ';')],
    'a new table hands what was seen over to the source': [
        (COUNTS, 'if (index && !by_copy) index->seen[1] = std::exchange(index->seen[0], DbIndex::kAll);',
         'if (index && !by_copy) index->seen[0] = DbIndex::kAll;')],
    'a new table opens an index for each database that is sparse in it': [
        (COUNTS, 'if (!index && keys && !table_fits(keys, cap))', 'if (false)')],
    'a copy enters the keys of the slots that it passes': [
        (COUNTS, 'if (index && index->seen[0] >= from && i >= index->seen[0] &&', 'if (false &&')],
    'the end of a migration completes what waited for it': [
        (SLOTS, 'if (storesize_state()->index_partial) index_source_gone();', ';')],
    'the first key of a database opens an index that has seen everything': [
        (COUNTS, 'if (!index && keys == 1) state.open(db, DbIndex::kAll, DbIndex::kAll);', ';')],
    'a flush takes the index out of use': [
        (COUNTS, 'if (state.where[db]) detached ? state.flush(db) : state.set_aside(state.where[db]);', '')],
    'the index of a flushed database leads to its keys': [
        (COUNTS, 'if (!index->complete() || !index->size()) return set_aside(index);', 'if (!index->size()) return set_aside(index);')],
    'the search for detached keys goes round': [
        (RECLAIM, 'if (at < first || at >= cap_[t]) at = first;', 'if (at < first) at = first; if (at >= cap_[t]) return nullptr;')],
    'the frozen image of a capture keeps its detached keys': [
        (RECLAIM, 'const bool frozen = snapshot_active_ && state.frozen_before_flush;', 'const bool frozen = false;')],
    'a key that is withdrawn leaves the index that led to it': [
        (RECLAIM, 'if (state.index_flushed) flushed_key_gone(object);', ';')],
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compile', required=True, help='the compiler with its flags')
    parser.add_argument('--link', required=True, help='what follows the objects')
    parser.add_argument('--objects', required=True, help='the other objects of the unit')
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--steps', type=int, default=4)
    parser.add_argument('--jobs', type=int, default=len(os.sched_getaffinity(0)) // 2 or 1)
    args = parser.parse_args()

    def run(number, name, edits):
        tree = args.work / f'rule{number}'
        shutil.rmtree(tree, ignore_errors=True)
        shutil.copytree(ROOT / 'src', tree / 'src', ignore=shutil.ignore_patterns('*.o'))
        (tree / 'tests').mkdir()
        for file in ('db_index_unit.cc', 'v13_local_fixture.h'):
            shutil.copy(ROOT / 'tests' / file, tree / 'tests')
        (tree / 'third_party').symlink_to(ROOT / 'third_party')
        for file, old, new in edits:
            text = (tree / file).read_text()
            if old not in text:
                return False, f'the source no longer says: {old}'
            (tree / file).write_text(text.replace(old, new))
        built, used = [], ''
        for source in SOURCES:
            built.append(str(tree / (Path(source).stem + '.o')))
            done = subprocess.run([*shlex.split(args.compile), '-MMD', '-I.', '-c', source, '-o', built[-1]], cwd=tree,
                                  capture_output=True, text=True)
            if done.returncode:
                return False, 'does not compile: ' + done.stderr[-600:]
            used += Path(built[-1]).with_suffix('.d').read_text()
        for file, _, _ in edits:
            if Path(file).name not in used:
                return False, f'the change is in none of the compiled files: {file}'
        # These come first: of an inline function the linker keeps the first copy.
        unit = str(tree / 'unit')
        done = subprocess.run([*shlex.split(args.compile), *built, *shlex.split(args.objects), '-o', unit,
                               *shlex.split(args.link)], cwd=ROOT, capture_output=True, text=True)
        if done.returncode:
            return False, 'does not link: ' + done.stderr[-600:]
        done = subprocess.run([unit, 'orders', str(args.steps)], capture_output=True, text=True, timeout=1800)
        said = (done.stdout + done.stderr).strip().split('\n')
        shutil.rmtree(tree, ignore_errors=True)
        if not edits:
            return done.returncode == 0, said[0]
        what = next((line for line in said if line.startswith('orders: after') or 'ssert' in line), said[-1])
        return done.returncode != 0, what[:200] if done.returncode else 'NOT NOTICED: the run still passes'

    jobs = [('the sources as they are', [])] + list(RULES.items())
    with ThreadPoolExecutor(args.jobs) as pool:
        results = list(pool.map(lambda job: run(job[0], *job[1]), enumerate(jobs)))
    bad = 0
    for (name, edits), (ok, said) in zip(jobs, results):
        bad += not ok
        print(('ok    ' if ok else 'WRONG ') + ('without: ' if edits else '') + name + '\n        ' + said)
    print(f'{len(jobs) - bad}/{len(jobs)} as the proof says')
    return bad != 0


if __name__ == '__main__':
    sys.exit(main())
