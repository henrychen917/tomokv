"""Clients that wait at one key: who is served, who is asked, and who wakes whom (docs/design/tables-and-collections.md).

One line of three clients at a key that gets two elements, in every order of steps of the owner of
the key, the connections' workers, another owner and a client that takes an element away. A client
waits with a pop at this key alone, with a pop at a key of another owner too, or with a move.

  in line    an element goes to the first client that waits, never past one that is about to be served
  no loss    when nothing is under way any more, nobody waits beside an element
  no residue and no ended wait has kept its place
  one look   a wake asks one client that stays, at most

Each rule is read out of src/cmd/blocking.inc first. Then each is taken out in turn, and every
removal must break one of the four.
"""
from itertools import product
from pathlib import Path
import re
import sys

SRC = re.sub(r'//[^\n]*', '', (Path(__file__).resolve().parents[1] / 'src/cmd/blocking.inc').read_text())
PARKED, SERVING, MOVING, RETURNED, ENDED = 'PSMRE'
POP, SHARED, MOVE = 'pop', 'shared', 'move'


def body(start, end='\n    }\n'):
    assert SRC.count(start) == 1, (SRC.count(start), start)
    return SRC.split(start)[1].split(end, 1)[0]


def ordered(text, *parts):
    """Whether the parts stand in the text in this order."""
    at = 0
    for part in parts:
        at = text.find(part, at)
        if at < 0: return False
        at += len(part)
    return True


def rules():
    ask = body('Answer ask(Shard& shard, BlockingEntry& entry, bool closed, ThreadCtx& self, Ring& ring) {')
    note = body('void read_note(Shard& shard, ThreadCtx& self, Ring& ring) {')
    leave = body('void blocking_note(Server& server, BlockingState& state, BlockingKey& key, ThreadCtx& from,', '\n}\n')
    publish = body('uint32_t publish(Shard& shard, uint64_t hash, Slice key, int64_t, ThreadCtx& self, Ring& ring) {')
    resume = body('bool blocking_resume_move(Server& server, ThreadCtx& self, Ring& ring, Client& client,', '\n}\n')
    assert ordered(note, 'noted).exchange(false', 'standing(state')
    assert ordered(leave, 'exchange(true', 'return;', 'blocking_state_retain', 'compare_exchange_weak', 'fence_beside_rmw()', '.tell(from, *ring)')
    settled = all('blocking_release_queues(server, client, *' in body(start, '\n}\n') for start in (
        'bool blocking_cancel_client(Server& server, ThreadCtx& self, Ring& ring, Client& client) {',
        'bool blocking_unblock_client(Server& server, ThreadCtx& self, Ring& ring, Client& client,',
        'void blocking_retire(Server& server, Client& client, Op& op, ThreadCtx& thread) {',
        'void blocking_scatter_retire(Server& server, Client& client, ScatterState& state) {'))
    return {
        # Owed keeps its place like Stays and also asks for another turn.
        'a walk ends at the first client that stays': ordered(
            publish, 'Answer::Leaves', 'unlink(shard, *entry)', 'continue;',
            'if (answer == Answer::Owed) passed_over(shard, *line->queue);', 'if (!line->each) break;'),
        'a move under way holds the clients behind it': ordered(
            ask, 'if (holds_queue(state, phase)) {', 'state.owed.store(true, std::memory_order_seq_cst);',
            'if (state.phase.load(std::memory_order_seq_cst) == BlockingPhase::Parked)',
            'wake(queue);', 'return Answer::Owed;', 'if (standing(state, entry.key_index)'),
        'a client that another owner is about to serve holds them too, and the key gets another turn':
            ordered(ask, 'Standing::Ended) return Answer::Leaves;', 'wake(queue);', 'return Answer::Owed;', 'if (closed)'),
        'whoever ends a wait leaves a note': settled,
        'a move that goes back to waiting leaves a note': ordered(
            resume, 'if (phase == BlockingPhase::MoveReturned) {', 'BlockingPhase::Parked', 'blocking_release_queues('),
        'the key gets a turn when the first of a line leaves by note, or a wait goes on': ordered(
            note, 'if (ended) unlink(shard, *entry);', 'if (ended ? first && !alone : true) wake(queue);'),
    }


RULES = list(rules())


def walk(state, on):
    """The owner asks the line from its head. Returns the state, or a string that says what broke."""
    room, pushes, thief, line, phase, noted, notes, reading, woken = state
    line, phase, stayed = list(line), list(phase), 0
    for who, kind in list(line):
        p = phase[who]
        holds = p in (MOVING, RETURNED) and on[RULES[1]] or p == SERVING and on[RULES[2]]
        if p == ENDED or (p != PARKED and not holds):
            line.remove((who, kind))  # nothing comes here any more, or so the owner thinks
            continue
        if p == PARKED and room:
            if any(phase[w] != ENDED for w in range(who)): return 'in line'
            if kind == MOVE:
                phase[who] = MOVING
            else:
                room -= 1
                phase[who] = ENDED
                line.remove((who, kind))
                continue
        elif p == SERVING:
            woken = True
        stayed += 1
        if on[RULES[0]]: break
    if stayed > 1: return 'one look'
    return room, pushes, thief, tuple(line), tuple(phase), noted, notes, reading, woken


def steps(state, on):
    """Every step that somebody can take: (is it up to the clients, the state after it)."""
    room, pushes, thief, line, phase, noted, notes, reading, woken = state
    at = dict(line)

    def put(who, new):
        return tuple(new if i == who else p for i, p in enumerate(phase))

    if pushes: yield True, walk((room + 1, pushes - 1) + state[2:], on)
    if thief and room: yield True, (room - 1, pushes, thief - 1) + state[3:]
    for who, p in enumerate(phase):
        # What the worker of the connection still owes: a note about the change it made.
        if noted[who] == 'owed':
            mark = tuple('on list' if i == who else n for i, n in enumerate(noted))
            yield False, (room, pushes, thief, line, phase, mark, notes + (who,), reading, woken)
        # A change while the last note is still on the list needs no second one.
        def owe(new, needed=True):
            flag = noted if noted[who] != 'no' or not needed else tuple('owed' if i == who else n for i, n in enumerate(noted))
            return room, pushes, thief, line, put(who, new), flag, notes, reading, woken
        if noted[who] == 'owed': continue  # the same worker, one thing after the other
        if p in (PARKED, RETURNED): yield True, owe(ENDED, on[RULES[3]])       # timeout elsewhere, kill, UNBLOCK
        if p == PARKED and KINDS[who] == SHARED: yield True, (room, pushes, thief, line, put(who, SERVING)) + state[5:]
        if p == SERVING:
            yield False, owe(ENDED, on[RULES[3]])                              # served there
            yield False, (room, pushes, thief, line, put(who, PARKED)) + state[5:]  # or given back
        if p == MOVING:
            if room: yield False, (room - 1,) + owe(ENDED, on[RULES[3]])[1:]   # it takes its element
            else: yield False, (room, pushes, thief, line, put(who, RETURNED)) + state[5:]
            yield False, owe(ENDED, on[RULES[3]])                              # refused at the destination
        if p == RETURNED: yield False, owe(PARKED, on[RULES[4]])
    if reading is not None:  # the owner's second half of a note
        who = reading
        kept, wake = line, woken
        if who in at:
            if phase[who] == ENDED:
                if on[RULES[5]] and line[0][0] == who and len(line) > 1: wake = True
                kept = tuple(x for x in line if x[0] != who)
            elif on[RULES[5]]:
                wake = True
        yield False, (room, pushes, thief, kept, phase, noted, notes, None, wake)
        return
    if notes:
        who = notes[0]
        flag = tuple('no' if i == who else n for i, n in enumerate(noted))
        yield False, (room, pushes, thief, line, phase, flag, notes[1:], who, woken)
    if woken: yield False, walk(state[:-1] + (False,), on)


def explore(on):
    global KINDS
    states = 0
    for KINDS in product((POP, SHARED, MOVE), repeat=3):
        n = len(KINDS)
        start = (0, 2, 1, tuple(enumerate(KINDS)), (PARKED,) * n, ('no',) * n, (), None, False)
        seen, todo = {start}, [start]
        while todo:
            state = todo.pop()
            quiet = True
            for theirs, after in steps(state, on):
                if isinstance(after, str): return after, states + len(seen)
                quiet &= theirs
                if after not in seen:
                    seen.add(after)
                    todo.append(after)
            if quiet:
                room, _, _, line, phase, *_ = state
                if room and any(phase[w] == PARKED for w, _ in line): return 'no loss', states + len(seen)
                if any(phase[w] == ENDED for w, _ in line): return 'no residue', states + len(seen)
        states += len(seen)
    return None, states


def main():
    on = rules()
    failed = 0
    for name, there in on.items():
        if not there:
            print('FAIL not in the source:', name)
            failed += 1
    broken, states = explore({name: True for name in on})
    print('%s %d states, 27 lines of three clients: %s' % (
        'FAIL' if broken else 'PASS', states, 'broken: ' + broken if broken else 'in line, no loss, no residue, one look'))
    failed += broken is not None
    for name in on:
        broken, states = explore({other: other != name for other in on})
        failed += broken is None
        print('%s taken out: %s -> %s' % ('PASS' if broken else 'FAIL', name, broken or 'nothing broke'))
    print('lines model: %s' % ('ok' if not failed else '%d failed' % failed))
    return failed != 0


if __name__ == '__main__':
    sys.exit(main())
