"""Join a boot's two cold captures without contacting the server.

Input is JSON, one object per boot. 'before' and 'after' each contain the
raw 'server' (INFO SERVER), 'napi' (INFO NAPI), 'lb' (DEBUG LBSIGNALS) strings
and 'rx' (queue -> packets from the rig). Each 'hot' entry is [stable key ID,
shard from DEBUG SHARDS, type e.g. list, offered work]. 'topology_k' is the
measured cost ratio or null. Optional 'service_ns' is C2's interval by shard.
Archive the raw input too. Operation count isn't a service time estimate.
"""
import json
import math
import sys


def check(condition, message):
    if not condition:
        raise ValueError(message)


def snapshot(capture):
    info = dict(line.split(':', 1) for line in capture['server'].splitlines() if ':' in line)
    threads, shards = {}, {}
    for line in capture['lb'].splitlines():
        row = line.split()
        if not row:
            continue
        if row[0] == 'thread':
            tid = int(row[1])
            check(tid not in threads, 'duplicate thread')
            threads[tid] = dict(domain=int(row[3]), clients=int(row[4]), cpu_ns=int(row[9]),
                                ops=int(row[6]), inflight=int(row[-1].split('=')[1]))
        elif row[0] == 'shard':
            sid = int(row[1])
            check(sid not in shards, 'duplicate shard')
            shards[sid] = dict(owner=int(row[2]), ops=int(row[4]), moves=int(row[6]), keys=int(row[7]))
    for line in capture['napi'].splitlines():
        if not line.startswith('net_napi_thread_'):
            continue
        label, value = line.split(':', 1)
        tid = int(label.rsplit('_', 1)[1])
        fields = dict(item.split('=') for item in value.split(','))
        check(tid in threads, 'missing load row')
        check('cpu' not in threads[tid], 'duplicate NAPI thread')
        for key in ('cpu', 'placed_same_cpu', 'placed_same_l3', 'placed_other', 'with_napi',
                    'last_incoming_cpu', 'last_napi_id', 'registered', 'busy_poll_us',
                    'prefer_busy_poll', 'errno'):
            threads[tid][key] = int(fields[key])
    check(threads and all('cpu' in t for t in threads.values()), 'missing worker')
    check(shards and set(shards) == set(range(int(info['placement_shards']))), 'incomplete shards')
    check(all(s['owner'] in threads for s in shards.values()), 'missing owner')
    return (info['placement_seed_id'], info['process_id']), threads, shards


def delta(a, b):
    check(b >= a >= 0, 'reversed counter or stale capture')
    return b - a


def census(boot):
    identity, start, old = snapshot(boot['before'])
    current, end, new = snapshot(boot['after'])
    check(identity == current and old.keys() == new.keys() and start.keys() == end.keys(),
          'crossed boot or geometry')
    before, after = boot['before']['rx'], boot['after']['rx']
    check(before and before.keys() == after.keys(), 'packet queue coverage')
    rx = {q: delta(before[q], after[q]) for q in before}
    k = boot['topology_k']
    check(k is None or (k > 0 and math.isfinite(k)), 'invalid topology cost')
    hot = {i: dict(hot=0, lists=0, offered=0) for i in old}
    seen = set()
    for key, sid, kind, offered in boot['hot']:
        check(key not in seen and math.isfinite(offered) and offered >= 0, 'invalid hot set')
        seen.add(key)
        hot[sid]['hot'] += 1
        hot[sid]['lists'] += kind == 'list'
        hot[sid]['offered'] += offered
    service = boot.get('service_ns')
    if service is not None:
        check(set(service) == set(map(str, new)), 'incomplete service census')
    for sid, s in new.items():
        s['ops'] = delta(old[sid]['ops'], s['ops'])
        s['moves'] = delta(old[sid]['moves'], s['moves'])
        s['initial_owner'] = old[sid]['owner']
        s['initial_keys'] = old[sid]['keys']
        s.update(hot[sid])
        if service is not None:
            s['service_ns'] = delta(0, service[str(sid)])
    for tid, t in end.items():
        check(t['cpu'] == start[tid]['cpu'], 'worker CPU changed')
        t['initial_clients'] = start[tid]['clients']
        for name in ('cpu_ns', 'ops', 'placed_same_cpu', 'placed_same_l3', 'placed_other', 'with_napi'):
            t[name] = delta(start[tid][name], t[name])
        for phase, where in [('initial', old), ('final', new)]:
            owners = [i for i in where if where[i]['owner'] == tid]
            t[phase] = dict(shards=owners, keys=sum(where[i]['keys'] for i in owners),
                            **{field: sum(hot[i][field] for i in owners) for field in ('hot', 'lists', 'offered')})
    busiest = {}
    for metric in ('ops', 'offered', 'hot', 'lists', 'keys', 'service_ns'):
        if metric == 'service_ns' and service is None:
            busiest[metric] = None
            continue
        total = sum(s[metric] for s in new.values())
        sid = max(sorted(new), key=lambda i: new[i][metric])
        busiest[metric] = dict(id=sid, share=new[sid][metric]/total, **new[sid]) if total else None
    check(busiest['ops'], 'no observed work')
    busiest_worker = max(end, key=lambda i: end[i]['cpu_ns'])
    return dict(boot=boot['boot'], seed=identity[0], pid=identity[1], topology_k=k,
                packets=rx, busiest=busiest, busiest_worker=busiest_worker, threads=end, shards=new)


if __name__ == '__main__':
    for raw in sys.stdin:
        print(json.dumps(census(json.loads(raw)), allow_nan=False), flush=True)
