#!/usr/bin/env python3
"""Stream commands read their arguments, and look for the key and the group, as Redis 7.4 does.

Each command had its own idea of that. XACK and XDEL looked at their IDs before they looked for
the key: a malformed ID was an error where Redis answers 0 because there is no key or no group.
XCLAIM with options but no ID was a syntax error; in Redis it claims nothing, answers an empty
array, and still sees (and creates) the consumer and applies LASTID. IDs with a blank or a plus
sign in front, negative times and counts, options in another order and repeated options were
refused, and XCLAIM and XPENDING named another error when several things were wrong. An XREADGROUP
history read counted a delivery, and reset the idle time, for a pending entry whose record had
been deleted; Redis reports such an entry with its ID alone and leaves its row as it was.

Three parts go to Redis 7.4 and to the candidate, and every reply (also the text of an error) and
the state after it must be equal: directed cases; every stream command with every argument
replaced by each of sixteen odd words, on a missing key, a key of another type and a stream; and
seeded streams of group commands in which entries are deleted while pending and histories are
read afterwards. Idle times are masked, and delivery or seen times within an hour of now."""
import argparse
import itertools
from pathlib import Path
import random
import sys
import traceback

from authfix import Resp, Run, Server
from consumer_pending import mask


def state(c, rows, when, key='s'):
    for command in (('XINFO', 'STREAM', key, 'FULL', 'COUNT', 0), ('XINFO', 'CONSUMERS', key, 'g'),
                    ('XINFO', 'GROUPS', key), ('XPENDING', key, 'g'), ('XPENDING', key, 'g', '-', '+', 1000),
                    ('XLEN', key), ('TYPE', key), ('EXISTS', key)):
        rows.append((when, command, mask(command, c.cmd(*command))))


def directed():
    """(what the case is about, commands)."""
    seed = [('DEL', 's', 'none', 'str'), ('SET', 'str', 'v'),
            *(('XADD', 's', f'{i}-0', 'f', f'v{i}') for i in range(1, 9)),
            ('XGROUP', 'CREATE', 's', 'g', '0'),
            ('XREADGROUP', 'GROUP', 'g', 'a', 'COUNT', 4, 'STREAMS', 's', '>'),
            ('XREADGROUP', 'GROUP', 'g', 'b', 'COUNT', 3, 'STREAMS', 's', '>')]
    bad = ('x', '1-', '-1', '1-1-1', '', '1-x', '18446744073709551616-0')
    cases = []
    for id_ in bad:
        cases += [('XACK without a key', [('XACK', 'none', 'g', id_), ('XACK', 'none', 'g', '1-0', id_)]),
                  ('XACK without a group', [('XACK', 's', 'nogroup', id_), ('XACK', 's', 'nogroup', '1-0', id_)]),
                  ('XACK of another type', [('XACK', 'str', 'g', id_)]),
                  ('XACK with a key and a group', [('XACK', 's', 'g', id_), ('XACK', 's', 'g', '1-0', id_)]),
                  ('XDEL without a key', [('XDEL', 'none', id_), ('XDEL', 'none', '1-0', id_)]),
                  ('XDEL of another type', [('XDEL', 'str', id_)]),
                  ('XDEL with a key', [('XDEL', 's', id_), ('XDEL', 's', '8-0', id_)])]
    cases += [('XACK that acknowledges', [('XACK', 's', 'g', '1-0', '1-0', '9-0')]),
              ('XDEL that deletes', [('XDEL', 's', '8-0', '8-0', '99-0')])]
    for options in (('JUSTID',), ('FORCE',), ('JUSTID', 'FORCE'), ('IDLE', 5), ('TIME', 1500), ('RETRYCOUNT', 3),
                    ('LASTID', '6-0'), ('LASTID', '2-0'), ('LASTID', '99-0', 'JUSTID'), ('justid',)):
        cases += [(f'XCLAIM without an ID, {options}', [('XCLAIM', 's', 'g', who, 0, *options)])
                  for who in ('a', 'fresh')]
    cases += [('XCLAIM without an ID, no key', [('XCLAIM', 'none', 'g', 'a', 0, 'JUSTID')]),
              ('XCLAIM without an ID, no group', [('XCLAIM', 's', 'nogroup', 'a', 0, 'JUSTID')]),
              ('XCLAIM without an ID, another type', [('XCLAIM', 'str', 'g', 'a', 0, 'JUSTID')]),
              ('XCLAIM with an ID still claims', [('XCLAIM', 's', 'g', 'fresh', 0, '5-0', 'JUSTID')])]
    history = [('XREADGROUP', 'GROUP', 'g', 'a', 'STREAMS', 's', '0'),
               ('XREADGROUP', 'GROUP', 'g', 'a', 'COUNT', 2, 'STREAMS', 's', '1-0'),
               ('XREADGROUP', 'GROUP', 'g', 'b', 'STREAMS', 's', '0')]
    cases += [('history of entries that are gone', [('XDEL', 's', '2-0', '3-0', '6-0'), *history, *history]),
              ('history after a trim', [('XTRIM', 's', 'MINID', '4-0'), *history]),
              ('history of entries that are all gone', [('XDEL', 's', *(f'{i}-0' for i in range(1, 9))), *history]),
              ('a claim after such a history', [('XDEL', 's', '2-0'), *history,
                                               ('XCLAIM', 's', 'g', 'b', 0, '1-0', '2-0'),
                                               ('XAUTOCLAIM', 's', 'g', 'b', 0, '0', 'COUNT', 10)])]
    return seed, cases


def workload(seed, steps):
    """Entries are deleted and trimmed while they are pending, and histories are read after that."""
    r = random.Random(seed)
    commands, next_id = [('DEL', 's')], 1

    def who():
        return f'c{r.randrange(5)}'

    def some():
        return f'{r.randrange(1, next_id + 2)}-0'

    for _ in range(60):
        commands.append(('XADD', 's', f'{next_id}-0', 'f', f'v{next_id}'))
        next_id += 1
    commands.append(('XGROUP', 'CREATE', 's', 'g', '0'))
    for _ in range(steps):
        kind = r.random()
        if kind < .20:
            commands.append(('XREADGROUP', 'GROUP', 'g', who(), 'COUNT', r.randrange(1, 7), 'STREAMS', 's', '>'))
        elif kind < .40:
            commands.append(('XREADGROUP', 'GROUP', 'g', who(), *(('COUNT', r.randrange(1, 9)) if r.random() < .7 else ()),
                             'STREAMS', 's', r.choice(('0', some()))))
        elif kind < .52:
            commands.append(('XDEL', 's', *(some() for _ in range(r.randrange(1, 4)))))
        elif kind < .57:
            commands.append(('XTRIM', 's', r.choice(('MINID', 'MAXLEN')), r.choice((some(), r.randrange(0, 40)))))
        elif kind < .66:
            commands.append(('XACK', 's', 'g', *(some() for _ in range(r.randrange(1, 4)))))
        elif kind < .76:
            commands.append(('XCLAIM', 's', 'g', who(), 0, *(some() for _ in range(r.randrange(0, 4))),
                             *r.choice(((), ('JUSTID',), ('FORCE',), ('LASTID', some())))))
        elif kind < .82:
            commands.append(('XAUTOCLAIM', 's', 'g', who(), 0, r.choice(('0', some())), 'COUNT', r.randrange(1, 8)))
        elif kind < .90:
            commands.append(r.choice((('XPENDING', 's', 'g'), ('XPENDING', 's', 'g', '-', '+', 20, who()),
                                      ('XINFO', 'STREAM', 's', 'FULL', 'COUNT', 0), ('XINFO', 'CONSUMERS', 's', 'g'))))
        else:
            for _ in range(r.randrange(1, 5)):
                commands.append(('XADD', 's', f'{next_id}-0', 'f', f'v{next_id}'))
                next_id += 1
    return commands


WORDS = ('', 'x', '0', '-1', '+1', ' 1', '01', '1-', '-', '+', '(1', '(', '1-01', '*', '18446744073709551615', '1' * 128)
FORMS = [line.split() for line in """
XADD K 9-9 f v|XADD K * f v|XADD K MAXLEN 10 9-9 f v|XADD K MAXLEN ~ 10 LIMIT 5 9-9 f v|XADD K LIMIT 5 MINID ~ 1 9-9 f v
XADD K NOMKSTREAM 9-9 f v|XTRIM K MAXLEN 1|XTRIM K MAXLEN = 1|XTRIM K MINID ~ 1 LIMIT 3|XTRIM K LIMIT 3 MAXLEN ~ 1
XRANGE K 0 9|XRANGE K - + COUNT 1|XREVRANGE K + - COUNT 1|XDEL K 1-1|XACK K g 1-1|XLEN K
XPENDING K g|XPENDING K g - + 1|XPENDING K g - + 1 c|XPENDING K g IDLE 600000 - + 1|XPENDING K g IDLE 0 - + 1 c|XPENDING K g IDLE 0 -
XCLAIM K g c 0 1-1|XCLAIM K g c 0 1-1 IDLE 1 RETRYCOUNT 1|XCLAIM K g c 0 1-1 TIME 5 FORCE JUSTID LASTID 1|XCLAIM K g c 0 JUSTID 1-1
XAUTOCLAIM K g c 0 0 COUNT 1|XAUTOCLAIM K g c 0 0 JUSTID|XSETID K 9-9|XSETID K 9-9 ENTRIESADDED 9 MAXDELETEDID 1
XGROUP CREATE K g2 0|XGROUP CREATE K g2 $ ENTRIESREAD 1|XGROUP SETID K g 0|XGROUP CREATECONSUMER K g c|XGROUP DELCONSUMER K g c
XINFO STREAM K FULL COUNT 1|XINFO CONSUMERS K g|XINFO GROUPS K|XREAD COUNT 1 STREAMS K 0
XREADGROUP GROUP g c COUNT 1 STREAMS K 0|XREADGROUP GROUP g c COUNT 1 NOACK STREAMS K >|XREADGROUP COUNT 1 STREAMS K >
XREADGROUP GROUP g c STREAMS K 18446744073709551615-18446744073709551615|XREADGROUP GROUP g c STREAMS K
""".replace('\n', '|').split('|') if line.strip()]
# Two things about one difference that is documented: Redis looks for the keys of a cross-shard XREAD
# before it reads the IDs; here the IDs are read where the command arrives, before a shard is asked.
KNOWN = {('XREAD', 'another type')}


def grid(c, rows):
    """Every form with every argument replaced by every word. The key is made anew for each reply
    that can change it, so one difference does not make others."""
    def fresh():
        assert not any(isinstance(r, dict) for r in pipeline(c, [
            ('FLUSHALL',), ('RPUSH', 'list', 'a'), ('XADD', 'stream', '1-1', 'f', 'v'), ('XADD', 'stream', '2-0', 'f', 'v'),
            ('XADD', 'stream', '3-5', 'f', 'v'), ('XGROUP', 'CREATE', 'stream', 'g', '0'),
            ('XREADGROUP', 'GROUP', 'g', 'c', 'COUNT', 2, 'STREAMS', 'stream', '>')]))
    fresh()
    for form in FORMS:
        for place in range(1, len(form)):
            if form[place] == 'K': continue
            for word in WORDS:
                for what, key in (('no key', 'none'), ('another type', 'list'), ('a stream', 'stream')):
                    command = tuple(key if w == 'K' else w for w in form[:place]) + (word,) + \
                        tuple(key if w == 'K' else w for w in form[place + 1:])
                    reply = c.cmd(*command)
                    if (command[0], what) in KNOWN: continue
                    rows.append((f'grid, {what}', command, mask(command, reply) if '*' not in command else type(reply).__name__))
                    # Always a second row, so that the rows of the two servers stay side by side.
                    after = 'refused'
                    if not isinstance(reply, dict):
                        after = c.cmd('XLEN', key) if '*' in command else \
                            mask(('XINFO', 'STREAM'), c.cmd('XINFO', 'STREAM', key, 'FULL'))
                        fresh()
                    rows.append((f'grid, {what}, after', command, after))


def pipeline(c, commands):
    c.sock.sendall(b''.join(b'*%d\r\n' % len(a) + b''.join(b'$%d\r\n%s\r\n' % (len(x), x) for x in a)
                            for a in ([str(x).encode() for x in command] for command in commands)))
    return [c.read() for _ in commands]


def probe(c, with_grid):
    """(the rows of the grid, all others)."""
    odd = []
    if with_grid: grid(c, odd)
    rows = []
    seed, cases = directed()
    for what, commands in cases:
        assert c.cmd('FLUSHALL') == b'OK'
        for command in seed:
            reply = c.cmd(*command)
            assert not isinstance(reply, dict), (command, reply)
        for command in commands:
            rows.append((what, command, mask(command, c.cmd(*command))))
        state(c, rows, what)
        state(c, rows, what, 'none')
    for seed in (1, 2, 3):
        assert c.cmd('FLUSHALL') == b'OK'
        for command in workload(seed, 1200):
            rows.append((f'seed {seed}', command, mask(command, c.cmd(*command))))
        state(c, rows, f'seed {seed}')
    return odd, rows


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    failures, reference = 0, ([], [])
    for binary, oracle in [(args.oracle, True), (args.binary, False)]:
        run = Run(args, binary, oracle)
        legs = [('redis', 0, 16, 0)] if oracle else \
            list(itertools.product(('uring', 'epoll'), (0, 1), (1, 16), (0,))) + [('uring', 0, 16, 1)]
        for engine, strict, databases, read_local in legs:
            args.databases = databases
            label = 'redis' if oracle else f'{engine}-strict{strict}-db{databases}-rl{read_local}'
            extra = [] if oracle else ['--net-io', engine, '--strict-order', str(strict), '--read-local', str(read_local)]
            try:
                with Server(run, label, '1s', extra=extra) as server, Resp(server.port) as c:
                    # The arguments are read by the same code on every boot: three of them do.
                    odd, rows = probe(c, oracle or (engine, strict, databases) in (('uring', 0, 16), ('epoll', 1, 1)))
                if oracle:
                    reference = odd, rows
                    # The cases must reach what they are about on Redis itself.
                    run.check('redis answers 0 to XACK and XDEL of a missing key with a bad ID',
                              all(r == 0 for what, command, r in rows if command[0] in ('XACK', 'XDEL')
                                  and what in ('XACK without a key', 'XDEL without a key')), True)
                    run.check('redis answers an empty array to XCLAIM without an ID',
                              all(r == [] for what, command, r in rows
                                  if what.startswith('XCLAIM without an ID, (') and command[0] == 'XCLAIM'), True)
                    continue
                pairs = list(zip(odd, reference[0])) + list(zip(rows, reference[1]))
                different = [(what, command, got, want) for (what, command, got), (_, _, want) in pairs if got != want]
                for what, command, got, want in different[:4]:
                    print(f'{label}: {what}: {command}\n   here : {got!r:.500}\n   redis: {want!r:.500}', flush=True)
                kinds = sorted({what for what, _, _, _ in different})
                run.check(f'{label}: replies and states that differ from Redis of {len(pairs)}: {kinds[:6]}',
                          len(different), 0)
            except Exception:
                traceback.print_exc()
                run.check(label + ': completed every case', False, True)
        failures += run.finish()
    print(f'stream_compat: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
