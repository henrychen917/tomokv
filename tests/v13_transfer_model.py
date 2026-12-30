"""A connection moves from worker A to worker B while everything else goes on: EVERY order of the steps for one connection.

Steps (src/core/io_loop.h, client_transfer.inc). The kernel: a receive completes with what has arrived, or cancelled; a send
completes. An owner executes a command. The IO that serves the connection: handles a completion, parses one command, sends the
finished prefix of replies. The move: the gate closes (lb_pass_begin), the drain is over (drain_client_request), the receive is
taken back (service_client_migrations), the connection is posted to B (commit_client_transfer), B installs it
(drain_client_transfers); the deadline may end it at any time before the post. Meanwhile, each once and at any moment: the client
closes; CLIENT KILL walks both workers (client_scan_begin); a write to a tracked key posts a push to the worker that the directory
names; a shard is sealed, so that one command stays unread until it is released (the two moves share one stage word).

Nothing wrong: every command is executed once and answered once, in order; no completion reaches a worker that no longer has the
connection; a push is delivered once; a kill finds the connection; and a move that nobody disturbs is not given up.
Something right: from every reachable state the steps of the server and the kernel alone lead back to normal service (nothing is
gated, no move under way) with every command answered or the connection closed; and if a command never ends, the deadline
still opens the gate.
Then each rule is taken out: without it one of these must fail. The rules are read out of the source first.
"""
from collections import deque, namedtuple
import sys

io = open('src/core/io_loop.h').read()
server = open('src/core/server.h').read()
transfer = open('src/core/client_transfer.inc').read()
READ = {  # rule: what the source has to say for it
    'gate': (io, 'const uint64_t pause = lb_pause_id_;'),
    'window': (io, 'if (watch.draining && (!c.rob().quiesced() || c.serve_pending() ||'),
    'send': (io, 'c.send_inflight() || !c.nothing_to_write())) return 1;'),
    'receive': (io, 'if (!migration || !migration->catalog || client->recv_armed()) return false;'),
    'census': (io, 'if (!census || (deadline && now_ns() >= deadline)) {'),
    'deadline': (io, 'if (srv_->lb_timed_out()) return refuse(LbStallReason::PassLimit);'),
    'forward': (io, 'has answered its fence, goes on behind the transfer (ClientForwardRoute).'),
    'install': (io, 'if (!client_routing_install(transfer.routing, client, transfer.source)) std::abort();'),
}
for name, (text, line) in READ.items():
    assert " ".join(line.split()) in " ".join(text.split()), f'rule "{name}" is not in the source as modelled'
assert 'if (!watch.draining && (!c.rob().quiesced() || c.send_inflight())) {' in io, 'a busy connection is drained, not refused'

N = 3          # commands the client sends
HELD = 2       # the one that names the shard that is sealed
EOF = 0
S = namedtuple('S', 'sent sock home buf rob sending got armed cq stage gate cancel lifted closed eof push boxes delivered walks killed seal')
#  sock: arrived, not received.  home: A, B or T (posted to B, not installed).  rob: (command, done).  armed: on whose ring a
#  receive is outstanding.  cq: completions not handled yet, by ring.  stage: 0 idle, 1 drain, 2 the receive is being taken back.
START = S(0, (), 'A', (), (), (), (), 'A', ((), ()), 0, False, False, False, False, 0, 0, ((), ()), 0, (), 0, 0)


class Wrong(Exception):
    pass


def put(pair, w, item):
    i = 'AB'.index(w)
    return tuple(p + (item,) if j == i else p for j, p in enumerate(pair))


def drop(pair, w):
    i = 'AB'.index(w)
    return tuple(p[1:] if j == i else p for j, p in enumerate(pair))


def steps(s, on, stuck):
    """Every step that can come next: (name, state). `on`: the rules in force. `stuck`: command 1 never ends."""
    rule = on.__contains__
    out = []
    add = lambda name, **change: out.append((name, s._replace(**change)))
    dead = s.closed
    # --- the client and the kernel
    if s.sent < N and not s.eof: add('send', sent=s.sent + 1, sock=s.sock + (s.sent + 1,))
    if not s.eof and s.sent: add('client closes', eof=1)
    if s.armed and (s.sock or s.eof == 1) and not any(e[0] == 'recv' for e in s.cq['AB'.index(s.armed)]):
        data = s.sock + ((EOF,) if s.eof == 1 else ())
        add('receive completes', sock=(), eof=2 if s.eof else 0, cq=put(s.cq, s.armed, ('recv', data)))
    if s.armed and s.cancel and not any(e[0] == 'recv' for e in s.cq['AB'.index(s.armed)]):
        add('receive cancelled', cq=put(s.cq, s.armed, ('recv', ())))
    # --- owners
    for i, (cmd, done) in enumerate(s.rob):
        if not done and not (stuck and cmd == 1): add(f'execute {cmd}', rob=s.rob[:i] + ((cmd, True),) + s.rob[i+1:])
    # --- the worker that serves the connection, or whoever a completion reaches
    for w in 'AB':
        q = s.cq['AB'.index(w)]
        if q:
            kind, data = q[0]
            if s.home != w: raise Wrong('a completion reaches a worker that no longer has the connection')
            rest = drop(s.cq, w)
            if kind == 'recv':
                gone = EOF in data
                fresh = tuple(x for x in data if x != EOF)
                again = None if gone or s.stage == 2 or dead else w  # no new receive while the connection is leaving
                if dead: add('receive ends', cq=rest, armed=None)
                elif gone: add('sees the end', cq=rest, armed=None, buf=s.buf + fresh, eof=3)
                else: add('received', cq=rest, armed=again, buf=s.buf + fresh, cancel=False)
            else:
                add('sent', cq=rest, got=s.got + (() if dead else s.sending), sending=())
    w = s.home
    if w in 'AB' and not dead:
        gated = s.gate and w == 'A' and rule('gate')
        if s.buf and not gated and not (s.seal == 1 and s.buf[0] == HELD):
            if s.stage and s.gate and rule('gate'): raise Wrong('a command enters behind the gate')
            add('parse', buf=s.buf[1:], rob=s.rob + ((s.buf[0], False),))
        ready = 0
        while ready < len(s.rob) and s.rob[ready][1]: ready += 1
        if ready and not s.sending:
            add('reply', rob=s.rob[ready:], sending=tuple(c for c, _ in s.rob[:ready]), cq=put(s.cq, w, ('send', ())))
        # An end of stream behind everything that was read: answer it, then close.
        if s.eof == 3 and not s.buf and not s.rob and not s.sending:
            add('close', closed=True, stage=0 if w == 'A' and s.home == 'A' else s.stage, gate=False, cancel=False)
    # --- the move
    if s.home == 'A' and not dead:
        if s.stage == 0 and not s.lifted and s.seal != 1 and s.eof < 3: add('decide', stage=1)
        if s.stage == 1 and not s.gate: add('gate', gate=True)
        idle = (not s.rob or not rule('window')) and (not s.sending or not rule('send'))
        if s.stage == 1 and s.gate and idle and s.eof < 3: add('drained', stage=2, cancel=s.armed is not None)
        if s.stage == 2 and (s.armed is None or not rule('receive')):
            census = not s.walks or not rule('census')
            if idle and census and s.eof < 3:
                add('post', home='T', gate=False, cancel=False)
            elif not s.walks or s.eof == 3:
                # Something came in between: back to normal service, with a receive if none is out.
                if not s.eof and not s.lifted and s.killed != 1: raise Wrong('an undisturbed move is given up')
                add('give up', stage=0, gate=False, cancel=False, armed=s.armed or ('A' if s.eof < 3 else None), lifted=True)
        if s.stage and not s.lifted and rule('deadline'):
            add('deadline', stage=0, gate=False, lifted=True, cancel=s.cancel, armed=s.armed or ('A' if s.eof < 3 else None))
    if s.home == 'T': add('install', home='B', armed='B', stage=0)
    # --- a write to a tracked key: the directory names B once it has installed the connection
    if s.push == 0 and not dead:
        named = 'B' if s.home == 'B' or (s.home == 'T' and not rule('install')) else 'A'
        add('write', push=1, boxes=put(s.boxes, named, 'push'))
    for w in 'AB':
        box = s.boxes['AB'.index(w)]
        if not box: continue
        if w == 'B' and s.home == 'T' and rule('install'): continue  # B installs first, then it looks at its events
        rest = drop(s.boxes, w)
        if box[0] == 'push':
            if s.home == w or dead: add('push', boxes=rest, delivered=s.delivered + 1)
            elif w == 'A' and rule('forward'): add('push goes on', boxes=put(rest, 'B', 'push'))
            else: raise Wrong('a push is lost')
        else:  # a walk of CLIENT KILL
            walks = tuple(x for x in s.walks if x != w)
            hit = s.home == w and not dead
            change = dict(boxes=rest, walks=walks)
            if hit: change |= dict(closed=True, gate=False, stage=0 if w == 'A' else s.stage, cancel=s.armed is not None)
            if not walks and not (hit or dead): raise Wrong('a kill misses the connection')
            add('walk ' + w, **change)
    if not s.killed and not dead and (s.home != 'T' or rule('install')):
        add('kill', killed=1, walks=('A', 'B'), boxes=put(put(s.boxes, 'A', 'walk'), 'B', 'walk'))
    # --- a shard move: not while a connection moves, and the other way round
    if s.seal == 0 and s.stage == 0 and s.home != 'T': add('seal', seal=1)
    if s.seal == 1 and not any(c == HELD for c, _ in s.rob): add('unseal', seal=2)
    return out


def right(s, stuck):
    if s.got != tuple(range(1, len(s.got) + 1)): raise Wrong('replies out of order, lost or doubled')
    if s.delivered > 1: raise Wrong('a push is delivered twice')
    if s.home == 'T' or s.stage or s.gate: return False
    if s.closed: return True
    return True if stuck else len(s.got) == s.sent and not s.buf and not s.rob and s.armed == s.home


# What nobody owes the server: it may never happen, so nothing may depend on it.
OUTSIDE = {'send', 'client closes', 'kill', 'write', 'decide', 'seal'}


def explore(on, stuck=False, limit=4_000_000):
    seen, queue, back, good = {START: None}, deque([START]), {}, []
    try:
        while queue:
            s = queue.popleft()
            if right(s, stuck): good.append(s)
            for name, t in steps(s, on, stuck):
                if name not in OUTSIDE: back.setdefault(t, []).append(s)
                if t not in seen:
                    seen[t] = (s, name)
                    queue.append(t)
                    if len(seen) > limit: return 'INCOMPLETE', len(seen), []
    except Wrong as wrong:
        path = []
        while seen[s]: s, name = seen[s]; path.append(name)
        return str(wrong), len(seen), path[::-1]
    # Something right: every state can still reach a good one, by steps of the server and the kernel alone.
    reach, queue = set(good), deque(good)
    while queue:
        for p in back.get(queue.popleft(), ()):
            if p not in reach:
                reach.add(p)
                queue.append(p)
    lost = next((s for s in seen if s not in reach), None)
    if lost:
        path, s = [], lost
        while seen[s]: s, name = seen[s]; path.append(name)
        return 'held for ever', len(seen), path[::-1]
    return None, len(seen), []


def main():
    rules, bad = set(READ), 0
    for stuck in (False, True):
        wrong, states, path = explore(rules, stuck)
        print(f'{"FAIL " + wrong if wrong else "PASS"}: {states} states, every order of steps'
              f'{", a command that never ends" if stuck else ""} {" > ".join(path)}')
        bad += wrong is not None
    for rule in READ:
        results = [explore(rules - {rule}, stuck) for stuck in (False, True)]
        caught = next((r for r in results if r[0] and r[0] != 'INCOMPLETE'), None)
        print(f'caught without "{rule}": {caught[0]} after {" > ".join(caught[2])}' if caught else f'MISSED without "{rule}"')
        bad += caught is None
    return bad


sys.exit(main())
