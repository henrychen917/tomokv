#!/usr/bin/env python3
"""Every order of steps of a worker that goes round its connections, on the real lists of
src/core/walk.h, and then once more with each rule taken out: every one of those has to break
(docs/design/worker-scheduling.md). The rules that stand around the lists are looked up in the source."""
from concurrent.futures import ThreadPoolExecutor
from itertools import product
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
WALK, LOOP, CLIMON, CONN = 'src/core/walk.h', 'src/core/io_loop.h', 'src/cmd/climon.cc', 'src/net/conn.h'
IN_LISTS = [   # name, then pairs: text of the rule, what stands there without it
    ('the line comes before the list', 'while (waiting) {', 'while (next >= captured && waiting) {',
     'return nullptr;\n    }\n    // False', 'return waiting ? step(offer) : nullptr;\n    }\n    // False'),
    ('who comes in during a round waits for the next one', 'while (next < captured)', 'while (next < list.size())'),
    ('the visit at its turn is the only one of the round', 'if (c->in_active()) list.erase(c);', ''),
    ('it keeps its place, whatever happens', 'bool join(Client* c) {\n        if (c->turn_due()) return true;',
     'bool join(Client* c) {\n        if (c->turn_due()) leave(c);'),
    ('no place in the list changes during a round', 'if (walking) return leave_gap(static_cast<size_t>(at - v.begin()));', ''),
    ('its place in line is given up', '*std::find(v.begin() + static_cast<ptrdiff_t>(head), v.end(), c) = nullptr;', ''),
    ('the end of a round closes the gaps', 'list.close_gaps();', ''),
    ('nobody leaves the line without a turn', 'if (!offer()) {', 'if (false) {'),
    ('who was held comes before the line', 'v.insert(v.begin() + static_cast<ptrdiff_t>(head), held', 'v.insert(v.end(), held'),
]
IN_LOOP = [    # name, flag of the model, file, text that carries it
    ('what happens to one in line brings it back at once', 'EVENT_COMES_BACK', LOOP,
     'if (c->in_active()) return;  // one load, not a scan of the whole set\n'
     '        c->set_in_active(true);\n        active_.insert(c);'),
    ('a finished command brings back whom something holds up', 'FINISHED_COMES_BACK', LOOP,
     'if (c->held_up() || (tls_context_ && c->is_tls())) mark_active(c);'),
    ('whoever is forgotten leaves the line', 'CLOSED_LEAVES_LINE', LOOP, 'active_.erase(c);\n        }\n        turns_.leave(c);'),
    ('a closed connection is forgotten', 'CLOSED_LEAVES_LINE', LOOP, 'walk_forget(c);\n        capacity_wait_forget(c);'),
    ('one that moves away is forgotten when it leaves', 'MOVED_LEAVES_LINE', LOOP,
     'walk_forget(client);\n\n        const ClientTransfer transfer{client, catalog, routing, self_->id()};'),
    ('the worker stays awake for the line', 'AWAKE_FOR_LINE', LOOP, 'receive_work_pending_ || turn_ready() || !script_busy_epoll_.empty()'),
    ('who is refused stands in line', 'REFUSED_JOINS', LOOP, 'if (!turns_.join(c)) receive_work_pending_ = true;'),
    ('who stands in line needs no visit', 'REFUSED_LEAVES', LOOP,
     'else if (!tls || (c->nothing_to_write() && !tls_output)) round.leave(c);'),
    ('the end of a pause brings everybody back', 'PAUSE_END_COMES_BACK', CLIMON,
     'for (Client* client : self_->clients()) if (client && !client->dead()) mark_active(client); climon_release_held();'),
    ('who was held has not used up its turn', 'HELD_KEEPS_ITS_TURN', LOOP,
     'if (rob.dispatch_id() == visit.begin && held_at_gate(c)) result = DispatchResult::Held;'),
    ('who waits for its own events takes no place', 'OWN_GATE_TAKES_NO_PLACE', LOOP,
     'return (c->events_ahead() && c->events_ahead()->held) || turns_.hold(c);'),
    ('nobody goes past those that are held', 'SHUT_WHILE_SOMEBODY_IS_HELD', CLIMON,
     '(armed & Server::kClimonMonitor) && (monitor_held_ || climon_monitor_full())'),
    ('who was served stands in line no longer', 'SERVED_LEAVES_LINE', LOOP,
     'if (dispatch_result != DispatchResult::Held) turns_.leave(c);'),
    ('a connection that is gone is left alone', 'GONE_IS_LEFT_ALONE', LOOP, 'if (!round.here(c)) continue;'),
]

WHO_STAYS = [  # who may leave the list and who is brought back; name, letter in visits(), text that carries it
    ('who can read on stays', 'r', LOOP, 'if (!c.recv_armed() && (paused ? c.receive_room() != 0 : !held)) return false;'),
    ('input in the buffer behind finished replies stays', 'b', LOOP, 'c.serve_pending() && (tls || c.has_input() ||'),
    ('input in the socket behind finished replies stays', 's', LOOP, 'c.has_input() || !c.recv_armed())))\n            return false;'),
    ('a finished command brings back whose buffer holds input', 'B', CONN, 'return has_input() || msr_held() ||'),
    ('a finished command brings back whose receive is not armed', 'S', CONN, 'msr_held() || !recv_armed_ ||'),
]


def visits(without=''):
    """One connection under epoll, its input counted in halves of a window. Every order of: the peer sends, a visit
    (it receives what the credit allows and parses until the window is full; a command ends at once or runs), a running
    command ends, the replies at the head are served. Returns the way to a state in which it could go on but is not in
    the list, so that nobody looks at it; None: there is no such state."""
    def after_visit(sock, buf, armed, win):
        takes = [(sock, buf, True)] if armed else [
            (sock - n, buf + n, short) for n in range(0 if buf else min(sock, 1), sock + 1) for short in {False, n == sock}]
        for sock, buf, armed in takes:
            room = min(buf, 2 - len(win))
            for new in product('fr', repeat=room):             # finished at once, or running
                w, rest = win + ''.join(new), buf - room
                full, serve = len(w) == 2, w[:1] == 'f'
                if not armed and not full and 'r' not in without: stays = True
                elif serve and (rest and 'b' not in without or not armed and 's' not in without): stays = True
                else: stays = bool(rest) and not full
                yield sock, rest, armed, w, serve, stays
    start = (4, 0, 0, True, '', False, False)                   # to come, socket, buffer, armed, window, serve, in the list
    came, todo = {start: None}, [start]
    for state in todo:
        more, sock, buf, armed, win, serve, listed = state
        own = []
        if listed: own += [('visit', (more, *x)) for x in after_visit(sock, buf, armed, win)]
        if serve: own.append(('serve', (more, sock, buf, armed, win.lstrip('f'), False, listed)))
        for i in (i for i, c in enumerate(win) if c == 'r'):
            w = win[:i] + 'f' + win[i + 1:]
            back = buf and 'B' not in without or not armed and 'S' not in without
            own.append(('a command ends', (more, sock, buf, armed, w, w[0] == 'f', listed or bool(back))))
        if not listed and len(win) < 2 and (buf or sock and not armed):
            way = [str(state)]
            while came[state]: state, step = came[state]; way.append(step)
            return ', '.join(reversed(way))
        for n in range(1, more + 1): own.append((f'{n} arrive', (more - n, sock + n, buf, False, win, serve, True)))
        for step, new in own:
            if new not in came: came[new] = state, step; todo.append(new)
    return None


def run(job):
    """Without one rule: its name, whether a claim broke, and what the model said."""
    name, changes, flag = job
    with tempfile.TemporaryDirectory() as d:
        tree = Path(d)
        for part in (WALK, 'tests/v13_walk_model.cc'):
            (tree / part).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy(ROOT / part, tree / part)
        text = (tree / WALK).read_text()
        for old, new in zip(changes[::2], changes[1::2]):
            assert text.count(old) == 1, f'{name}: the rule is not in {WALK} as it is written here'
            text = text.replace(old, new)
        (tree / WALK).write_text(text)
        subprocess.run([os.environ.get('CXX', 'g++'), '-std=c++20', '-O2', '-w', *([f'-D{flag}=false'] if flag else []),
                        '-I.', 'tests/v13_walk_model.cc', '-o', 'model'], cwd=tree, check=True)
        done = subprocess.run(['./model'], cwd=tree, capture_output=True, text=True)
    assert done.returncode != -9, f'{name}: killed, there is no memory for so many at a time'
    return name, done.returncode, (done.stdout.strip() or f'died of signal {-done.returncode}').splitlines()[-1]


def main():
    failures = 0
    for name, _, path, text in IN_LOOP + WHO_STAYS:
        if " ".join(text.split()) not in " ".join((ROOT / path).read_text().split()):
            print(f'"{name}" is not in {path} as it is written here')
            failures += 1
    jobs = [('the rules', (), None), *((name, changes, None) for name, *changes in IN_LISTS),
            *((name, (), flag) for name, flag, *_ in IN_LOOP)]
    with ThreadPoolExecutor(len(os.sched_getaffinity(0))) as pool:
        for n, (name, code, line) in enumerate(pool.map(run, jobs)):
            print(f'without "{name}": {line}' if n else f'{name}: {line}', flush=True)
            failures += code == 0 if n else code != 0
    for name, letter in [('all rules on who stays', ''), *((f'without "{name}"', letter) for name, letter, *_ in WHO_STAYS)]:
        way = visits(letter)
        print(f'{name}: {"forgotten after: " + way if way else "whoever can go on is in the list"}')
        failures += bool(way) != bool(letter)
    print(f'v13_walk_model: {failures} failed checks')
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
