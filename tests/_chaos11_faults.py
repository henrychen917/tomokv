"""Seeded, separately scheduled fault process; only published tool client IDs."""
import collections
import random
import time
import traceback

from _chaos11_core import Error, Violation, Wire, compact


def persistence_idle(w):
    deadline = time.monotonic() + w.timeout
    while time.monotonic() < deadline:
        reply = w.call([('INFO', 'persistence')])[0]
        if not isinstance(reply, bytes):
            w.fail('reply', 'INFO text', reply)
        info = dict(line.split(b':', 1) for line in reply.splitlines() if b':' in line)
        if info.get(b'rdb_bgsave_in_progress', b'0') == b'0' and info.get(b'aof_rewrite_in_progress', b'0') == b'0':
            return
        time.sleep(.02)
    w.fail('hang', 'persistence probe completes before deadline')


def fixtures(o, w):
    base = o.prefix + 'fault:slow:'
    keys = {name: (base + name).encode() for name in ('list', 's1', 's2', 'sd', 'z1', 'z2', 'zd', 'script')}
    w.call([('RPUSH', keys['list'], *range(2000))])
    for name, start in (('s1', 0), ('s2', 1000)):
        w.call([('SADD', keys[name], *range(start, start + 2000))])
    for name, start in (('z1', 0), ('z2', 1000)):
        w.call([('ZADD', keys[name], *[x for i in range(start, start + 2000) for x in (i, i)])])
    w.call([('SET', keys['script'], '1')])
    return keys


def slow_commands(o, w, keys, counts):
    reply = w.call([('KEYS', '*')])[0]
    if not isinstance(reply, list) or any(not isinstance(k, bytes) for k in reply):
        w.fail('reply', 'KEYS array', reply)
    counts['slowcmd:keys'] += 1
    cursor, end = b'0', time.monotonic() + o.reply_timeout
    while True:
        reply = w.call([('SCAN', cursor, 'COUNT', 1000)])[0]
        if not isinstance(reply, list) or len(reply) != 2 or not isinstance(reply[1], list):
            w.fail('reply', 'SCAN [cursor, keys]', reply)
        cursor = reply[0]
        if cursor == b'0':
            break
        if time.monotonic() > end:
            w.fail('hang', 'full SCAN completes before deadline')
    counts['slowcmd:scan'] += 1
    want = [str(i).encode() for i in range(2000)]
    w.check(w.call([('SORT', keys['list'])])[0], want)
    counts['slowcmd:sort'] += 1
    w.check(w.call([('SUNIONSTORE', keys['sd'], keys['s1'], keys['s2'])])[0], 3000)
    counts['slowcmd:sunionstore'] += 1
    w.check(w.call([('ZUNIONSTORE', keys['zd'], 2, keys['z1'], keys['z2'])])[0], 3000)
    counts['slowcmd:zunionstore'] += 1
    w.check(w.call([('LRANGE', keys['list'], 0, -1)])[0], want)
    counts['slowcmd:lrange'] += 1
    script = "for i=1,4000 do redis.call('GET',KEYS[1]) end; return 4000"
    w.check(w.call([('EVAL', script, 1, keys['script'])])[0], 4000)
    counts['slowcmd:script'] += 1


def fault_process(o, registry, killmarks, jobs, events, stop, finished):
    rng = random.Random((o.seed << 32) ^ 0xFA017)
    counts, skipped, persist = collections.Counter(), {}, []
    w = None
    try:
        w = Wire(o.host, o.port, o.reply_timeout, 'fault')
        w.scenario = 'fault'
        if 'pause' in o.fault_names:
            reply = w.call([('CLIENT', 'PAUSE', 50, 'WRITE')], allowed=(b'',))[0]
            if isinstance(reply, Error):
                skipped['pause'] = reply.message.decode('utf8', 'replace')
            else:
                w.check(reply, b'OK')
                counts['pause'] += 1
        if 'persist' in o.fault_names:
            for command in ('BGSAVE', 'BGREWRITEAOF', 'SAVE'):
                persistence_idle(w)
                reply = w.call([(command,)], allowed=(b'',))[0]
                if isinstance(reply, Error):
                    skipped['persist:' + command] = reply.message.decode('utf8', 'replace')
                else:
                    persist.append(command)
                    counts['persist'] += 1
                    counts['persist:' + command] += 1
        keys = fixtures(o, w) if 'slowcmd' in o.fault_names else None
        schedule = list(o.fault_names)
        rng.shuffle(schedule)
        turn = 0
        while not stop.is_set() and time.monotonic() < o.deadline:
            kind = schedule[turn % len(schedule)]
            if kind == 'kill':
                candidates = sorted(registry.items())
                if candidates:
                    name, client_id = rng.choice(candidates)
                    # A busy worker has not seen an earlier kill's EOF yet, so its registry entry
                    # can name an ID that an earlier CLIENT KILL already killed (reply 1). This
                    # kill then answers 0 and must leave that kill's mark in place.
                    marked = client_id in killmarks
                    killmarks[client_id] = True  # Publish intent before the peer can see EOF.
                    reply = w.call([('CLIENT', 'KILL', 'ID', client_id)])[0]
                    if type(reply) is not int or reply not in (0, 1):
                        w.fail('reply', 'CLIENT KILL 0 or 1', reply)
                    counts['kill'] += reply
                    if not reply and not marked:
                        killmarks.pop(client_id, None)
            elif kind in ('drop', 'partial', 'bigpipe'):
                worker = rng.randrange(o.workers)
                slot = rng.randrange(o.conns_per_worker)
                jobs[worker].put((slot, kind))
            elif kind == 'pause' and kind not in skipped:
                w.check(w.call([('CLIENT', 'PAUSE', rng.randint(50, 200), 'WRITE')])[0], b'OK')
                counts['pause'] += 1
            elif kind == 'persist' and persist:
                command = rng.choice(persist)
                # Serialize only the fault process's saves. Worker traffic remains active.
                persistence_idle(w)
                reply = w.call([(command,)])[0]
                if not isinstance(reply, bytes):
                    w.fail('reply', 'persistence acknowledgement', reply)
                counts['persist'] += 1
                counts['persist:' + command] += 1
            elif kind == 'slowcmd':
                slow_commands(o, w, keys, counts)
                counts['slowcmd'] += 1
            turn += 1
            stop.wait(rng.uniform(.03, .06) if turn < len(schedule) else rng.uniform(.15, .35))
    except Violation as exc:
        events.put(('violation', exc.witness))
        stop.set()
    except Exception:
        events.put(('tool_error', traceback.format_exc()))
        stop.set()
    finally:
        if w:
            w.close()
        events.put(('fault_done', {'counts': dict(counts), 'skipped': skipped}))
        finished.set()
