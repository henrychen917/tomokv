"""The protocols of docs/design/keyspace-events.md, every order of steps, and each again with one rule removed.

A model is a few threads over one shared state (a dict). A thread is a list of steps, and a step runs
whole: that is one memory access where the order matters, or a stretch that only its own thread can
see. A step returns None (go on), a number (go there), WAIT (not ready), or raises Broken. Memory is
sequentially consistent; the note says for each model why the source may assume that."""
import copy
import sys

WAIT = object()


class Broken(Exception):
    pass


def need(ok, what):
    if not ok: raise Broken(what)


def explore(state, threads, final=lambda s: None):
    """All orders. Returns (number of states, None) or (states so far, what broke)."""
    def key(s, pcs): return repr((sorted(s.items(), key=lambda kv: kv[0]), pcs))
    start = (state, tuple(0 for _ in threads))
    todo, seen = [start], {key(*start)}
    while todo:
        s, pcs = todo.pop()
        ready = False
        for t, steps in enumerate(threads):
            if pcs[t] >= len(steps): continue
            n = copy.deepcopy(s)
            try:
                go = steps[pcs[t]](n)
            except Broken as e:
                return len(seen), str(e)
            if go is WAIT: continue
            ready = True
            new = pcs[:t] + (pcs[t] + 1 if go is None else go,) + pcs[t + 1:]
            k = key(n, new)
            if k not in seen:
                seen.add(k)
                todo.append((n, new))
        if not ready:
            try:
                need(all(p >= len(x) for p, x in zip(pcs, threads)), 'stuck')
                final(s)
            except Broken as e:
                return len(seen), str(e)
    return len(seen), None


failures = 0


def report(name, model, rules):
    global failures
    states, broken = explore(*model())
    print(f'{name}: ' + (f'PASS, {states} states' if not broken else f'FAIL {broken}'))
    failures += bool(broken)
    for rule in rules:
        _, broken = explore(*model(without=rule))
        print(f'  without "{rule}": ' + (broken if broken else 'nothing breaks, so the rule is not needed'))
        failures += not broken


# ---- 1. the held permission image ------------------------------------------------------------
# One writer publishes two changes. One worker checks commands with the image it holds.

def held(without=None, changes=2, checks=3):
    state = dict(perm=0, count=1, refs={i: 0 for i in range(changes + 1)} | {0: 1}, loading=False,
                 acked=0, events=[], held=None, seen=0, c=0, load=None, floor=0, n=0)

    def release(s, i):
        if i is None: return
        need(s['refs'][i] > 0, 'an image is freed twice')
        s['refs'][i] -= 1

    writer = []
    for v in range(1, changes + 1):
        def exchange(s, v=v): s['old'] = s['perm']; s['perm'] = v; s['refs'][v] = 1
        def note(s): s['count'] += 1
        def grace(s): return WAIT if s['loading'] and without != 'grace period' else None
        def retire(s): release(s, s['old'])
        def ack(s, v=v): s['acked'] = v; s['events'] = s['events'] + [v]
        writer += [note, exchange] if without == 'count after the exchange' else [exchange, note]
        writer += [grace, retire, ack]

    # check: 0 begin, 1 load, 2 sample the image, 3 pin it, 4 store, 5 use, 6 next
    def begin(s):
        s['floor'] = s['acked']
        if without != 'count before the image': s['c'] = s['count']
        same = s['seen'] == (s['count'] if without == 'count before the image' else s['c'])
        if same and s['held'] is not None: return 5
        s['loading'] = True
    def sample(s): s['load'] = s['perm']
    def pin(s):
        need(s['refs'][s['load']] > 0, 'an image is pinned after it was freed')
        if without != 'pin': s['refs'][s['load']] += 1
        s['loading'] = False
    def late(s):
        if without == 'count before the image': s['c'] = s['count']
    def store(s):
        if without != 'pin': release(s, s['held'])
        s['held'], s['seen'] = s['load'], s['c']
    def use(s):
        need(s['refs'][s['held']] > 0, 'a freed image is read')
        need(s['held'] >= s['floor'], 'a check after the reply to ACL SETUSER uses the old rules')
        s['n'] += 1
        return 0 if s['n'] < checks else None
    def event(s):
        if s['events']:
            s['events'] = s['events'][1:]
            if without != 'forget at the event':
                if without != 'pin': release(s, s['held'])
                s['held'], s['seen'] = None, 0
        return None if s['acked'] == changes and not s['events'] else (6 if s['events'] else WAIT)

    def final(s):
        for i in range(changes):
            need(s['refs'][i] == 0, 'a retired image stays although every worker handled its event')
    return state, [writer, [begin, sample, pin, late, store, use, event]], final


report('held permission image', held,
       ['count after the exchange', 'count before the image', 'pin', 'grace period',
        'forget at the event'])


# ---- 2. the claim of a tracked read -----------------------------------------------------------
# One client reads one key twice, both reads in flight together, the first with the key named twice.
# Two writes of the key go on meanwhile. The mailbox of the client's worker is a list in order.

def claims(without=None, writes=2):
    reads = 2
    state = dict(value=0, route=False, box=[], reads=0, receipt=None, invalidated=0, enrolled=None,
                 told=0, cached=None, seen=[None] * reads, done=0, pending=False, got=0)

    def leave(s):
        if not s['pending'] and s['enrolled'] is None: s['route'] = False

    def claim(s, r, names):
        for _ in range(names):
            if not s['pending']:
                s['pending'], s['reads'], s['receipt'], s['invalidated'] = True, 0, None, 0
                if without != 'claim before the read': s['route'] = True
            if s['receipt'] == r and without != 'once per receipt': continue
            if without == 'count of reads': s['reads'] = 0
            s['receipt'] = r
            s['reads'] += 1

    def settle(s, r):
        s['done'] += 1
        s['cached'] = s['seen'][r]           # the client has the reply and keeps the newest one
        if not s['pending']: return          # only without the count
        if s['seen'][r] < s['invalidated'] and without != 'compare with what was missed':
            s['told'] = s['invalidated']
        else:
            s['enrolled'] = s['seen'][r]
            s['route'] = True
        s['reads'] -= 1
        if not s['reads'] or without == 'count of reads':
            s['pending'] = False
            leave(s)

    def writer(v):
        def write(s): s['value'] = v
        def look(s):
            if s['route']: s['box'] = s['box'] + [v]
        return [write, look]

    def deliver(s):
        if not s['box']:
            return WAIT if s['got'] < 1 or s['done'] < reads else None
        v, s['box'] = s['box'][0], s['box'][1:]
        if s['enrolled'] is not None and s['enrolled'] < v:
            s['told'], s['enrolled'] = v, None
            leave(s)
        if s['pending']: s['invalidated'] = max(s['invalidated'], v)
        return 0

    # The worker handles registrations, mail and replies one at a time, the owner runs the reads.
    def start(s):
        claim(s, 0, 2)
        claim(s, 1, 1)
        s['started'] = True
    state['started'] = False
    def read(r):
        def run(s):
            if not s['started']: return WAIT
            s['seen'][r] = s['value']
        return run
    def end(s): s['got'] = 1
    client = [start, lambda s: WAIT if s['seen'][0] is None else settle(s, 0),
              lambda s: WAIT if s['seen'][1] is None else settle(s, 1)]
    writers = [step for v in range(1, writes + 1) for step in writer(v)] + [end]

    def final(s):
        need(s['cached'] == writes or s['told'] > s['cached'],
             'the client keeps an old value and is not told')
        need(not s['pending'], 'a claim stays although no read is in flight')
        need(s['route'] == (s['enrolled'] is not None), 'the route does not follow the enrollment')
    return state, [client, [read(0), read(1)], writers, [deliver]], final


report('claim of a tracked read', claims,
       ['claim before the read', 'once per receipt', 'count of reads', 'compare with what was missed'])


# ---- 3. the table of prefixes ------------------------------------------------------------------
# A worker enters and removes a prefix; two writers look their keys up. A lookup and a change of the
# table each take two steps, so that an overlap shows.

def prefixes(without=None):
    state = dict(lock=[None, None], table=False, torn=False, answered=False, box=0, members=0,
                 since=0, order=0, change=0, entry=True, listed=False, told=0, floor=0, ended=0)

    def take(i, who):
        def step(s):
            if s['lock'][i] is not None: return WAIT
            s['lock'][i] = who
        return step
    def give(i):
        def step(s): s['lock'][i] = None
        return step
    def change(on):
        locks = [0] if without == 'a change takes every lock' else [0, 1]
        def begin(s): s['torn'] = True
        def end(s): s['torn'], s['table'] = False, on
        return [take(i, 'c') for i in locks] + [begin, end] + [give(i) for i in locks]
    def answer(s): s['answered'] = True
    def join(s): s['members'], s['since'] = 1, s['order']
    enter = [join] + change(True)
    if without == 'enter before the answer': enter = [join, answer] + change(True)
    else: enter = enter + [answer]

    def writer(i):
        def write(s): s['must%d' % i] = s['answered']
        def look(s):
            need(not s['torn'], 'a lookup reads the table while it changes')
            s['found%d' % i] = s['table']
        def post(s):
            need(s['found%d' % i] or not s['must%d' % i],
                 'a write after the reply to CLIENT TRACKING is not sent')
            s['box'] += s['found%d' % i]
            s['ended'] += 1
        return [write, take(i, 'r'), look, give(i), post]
    return state, [enter, writer(0), writer(1)], lambda s: None


report('table of prefixes', prefixes, ['a change takes every lock', 'enter before the answer'])


# ---- 4. the batch of a prefix ------------------------------------------------------------------
# One worker, so whole events in any order: two changes of one key, a member that joins late, the
# first member leaving, and the flush at the end of a pass.

def batch(without=None):
    state = dict(members={1: 0}, order=0, changed=0, dirty=False, entry=True, got={1: [], 2: []},
                 joined=None, left=None, sent=0)

    def changed(s):
        if not s['entry']: return
        s['order'] += 1
        s['changed'] = s['order']
        s['dirty'] = True
    def joins(s):
        if not s['entry']: s['entry'], s['dirty'], s['changed'] = True, False, 0
        s['members'][2] = s['order']
        s['joined'] = s['order']
    def leaves(s):
        s['left'] = s['order']
        del s['members'][1]
        if not s['members'] and (not s['dirty'] or without == 'an entry waits for its batch'):
            s['entry'] = False
    def flush(s):
        if not s['dirty']: return
        need(s['entry'], 'the pass sends the batch of an entry that is gone')
        for m, since in s['members'].items():
            if s['changed'] > since or without == 'owed from the join on':
                s['got'][m] = s['got'][m] + [s['changed']]
        s['dirty'], s['changed'] = False, 0
        if not s['members']: s['entry'] = False

    def final(s):
        flush(s)
        late = s['got'][2]
        need(not late or late[0] > s['joined'], 'a member is told of a change before it joined')
        need(len(late) == len(set(late)), 'a member is told twice of one change')
        need(s['order'] == s['joined'] or (late and late[-1] == s['order']),
             'a member is not told of the last change')
    return state, [[changed, changed], [joins], [leaves], [flush, flush]], final


report('batch of a prefix', batch, ['owed from the join on', 'an entry waits for its batch'])


# ---- 5. the notification chains of a coordinator -----------------------------------------------
# Two chains of links for two homes. A home publishes what it gets in order, but its deliveries leave
# at a later flush, and the answer of a link follows them. One subscriber listens at both homes and
# its output holds two events.

def chains(without=None, plan=((0, 0, 0, 1), (1, 0)), limit=2):
    links = [(c, i, home) for c, chain in enumerate(plan) for i, home in enumerate(chain)]
    state = dict(next=0, under=0, group=0, home=None, box=[[], []], out=[[], []], back=[], got=[], placed=[],
                 ended=[])

    def send(s):
        while s['next'] < len(links):
            c, i, home = links[s['next']]
            if s['under'] and home != s['home'] and without != 'one home at a time': return
            if not s['under']: s['group'] = 0
            if s['group'] == limit and without != 'a group has a limit': return
            s['box'][home] = s['box'][home] + [s['next']]
            s['home'], s['under'], s['next'] = home, s['under'] + 1, s['next'] + 1
            s['group'] += 1
            need(s['under'] <= limit, 'more goes out together than a subscriber may hold')

    def coordinator(s):
        if len(s['placed']) == len(links): return None
        if s['next'] == 0 and not s['under']:
            send(s)
            return 0
        if not s['back']: return WAIT
        # Answers of one home may arrive in any order: here the last one first.
        s['placed'], s['back'] = s['placed'] + [s['back'][-1]], s['back'][:-1]
        s['under'] -= 1
        send(s)
        while len(s['ended']) < len(plan):
            c = len(s['ended'])
            whole = all(k in s['placed'] for k, l in enumerate(links) if l[0] == c)
            if not whole and without != 'a chain ends when all its links are placed': break
            need(whole, 'a chain ends while a delivery of it has no place')
            s['ended'] = s['ended'] + [c]
        return 0

    def publish(home):
        def step(s):
            if not s['box'][home]:
                return None if len(s['placed']) == len(links) else WAIT
            link, s['box'][home] = s['box'][home][0], s['box'][home][1:]
            s['out'][home] = s['out'][home] + [link]
            if without == 'the answer follows the deliveries': s['back'] = s['back'] + [link]
            return 0
        return step
    def flush(home):
        def step(s):
            if not s['out'][home]:
                return None if len(s['placed']) == len(links) else WAIT
            s['got'] = s['got'] + s['out'][home]
            if without != 'the answer follows the deliveries': s['back'] = s['back'] + s['out'][home]
            s['out'][home] = []
            return 0
        return step

    def final(s):
        need(s['got'] == sorted(s['got']), 'a subscriber gets the events in another order')
        need(len(s['got']) == len(links) and len(s['ended']) == len(plan), 'an event is lost')
    threads = [[coordinator]] + [[f(h)] for h in (0, 1) for f in (publish, flush)]
    return state, threads, final


report('notification chains', chains,
       ['one home at a time', 'a group has a limit', 'the answer follows the deliveries',
        'a chain ends when all its links are placed'])


# ---- 6. who listens to an event ----------------------------------------------------------------
# A subscriber enters at two homes, as a pattern does. A command starts at any time.

def interest(without=None):
    state = dict(count=0, homes=[False, False], acks=0, answered=False, left=0, recorded=None, must=None)

    def home(i):
        def enter(s):
            s['homes'][i] = True
            if without != 'count before the answer': s['count'] += 1
        def ack(s): s['acks'] += 1
        def late(s):
            if without == 'count before the answer': s['count'] += 1
        def leave(s):
            if not s['left']: return WAIT
            if i: return None  # somebody else holds the same pattern at this home
            s['homes'][i] = False
            s['count'] = 0 if without == 'count every home' else s['count'] - 1
        return [enter, ack, late, leave]
    def client(s):
        if s['acks'] < 2: return WAIT
        s['answered'] = True
    def begin(s): s['must'] = s['answered']
    def record(s): s['recorded'] = s['count'] > 0
    def publish(s):
        need(s['recorded'] or not s['must'] or s['left'],
             'an event after the reply to SUBSCRIBE is not published')
        need(s['count'] > 0 or not any(s['homes']) or not s['answered'],
             'a home still holds a subscriber that nobody counts')
        s['left'] = 1
    return state, [home(0), home(1), [client], [begin, record, publish]], lambda s: need(
        s['count'] == sum(s['homes']), 'the count is not the number of homes that hold the name')


report('who listens to an event', interest, ['count before the answer', 'count every home'])


# ---- 7. a subscriber leaves --------------------------------------------------------------------
# Its last SUBSCRIBE may still be on the way. Only the homes of the names it holds or asked for are told.

def leaving(without=None):
    state = dict(mail=[['sub'], ['sub']], entry=[False, False], known=[], left=0, gone=False)

    def client(s):   # may close before or after the answers of both homes
        names = [0, 1] if without != 'name what was asked for' else list(s['known'])
        if without == 'behind the request':
            for h in names: s['mail'][h] = ['clean'] + s['mail'][h]
        else:
            for h in names: s['mail'][h] = s['mail'][h] + ['clean']
        s['left'], s['gone'] = len(names), True
    def home(h):
        def step(s):
            if not s['mail'][h]: return None if s['gone'] else WAIT
            what, s['mail'][h] = s['mail'][h][0], s['mail'][h][1:]
            if what == 'sub':
                s['entry'][h] = True
                s['known'] = s['known'] + [h]
            else:
                s['entry'][h] = False
                s['left'] -= 1
            return 0
        return step
    def final(s):
        need(not s['left'], 'the connection waits for ever')
        need(not any(s['entry']), 'a home keeps an entry of a closed connection')
    return state, [[client], [home(0)], [home(1)]], final


report('a subscriber leaves', leaving, ['name what was asked for', 'behind the request'])


if __name__ == '__main__':
    print('failed: %d' % failures)
    sys.exit(bool(failures))
