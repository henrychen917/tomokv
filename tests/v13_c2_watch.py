"""Audit a stable C2 interval against a B4 boot and independent exact service.

JSON lines use the v13_b4_census format. Supply service_ns by shard and
cuts_ns by worker, each [start, end] pair from the exact diagnostic. Optional
client_ns maps each worker to its {connection_id: exact_ns} table. Include
zero-hit rows. DEBUG returns a previous request's worker cuts, so wall times
of the DEBUG calls themselves cannot identify the diagnostic interval.
"""
import json
import struct
import sys

from v13_b4_census import census, check, delta

# Same cardinality as rounds::width, the number of bits in a uint32_t mask.
WIDTH = struct.calcsize('=I') * 8


def capture(text, threads, shards):
    results = {tid: {'shard_service': {}, 'client_service': {}} for tid in threads}
    for line in text.splitlines():
        fields = line.split()
        if not fields or fields[0] not in ('account', 'owner_service', 'io_service',
                                           'shard_service', 'client_service'):
            continue
        name, worker, *fields = fields
        row = results[int(worker)]
        if name in ('client_service', 'shard_service'):
            key, *values = map(int, fields)
            check(key not in row[name], 'duplicate service id')
            check(len(values) == (3 if name == 'shard_service' else 2), 'service columns')
            row[name][key] = values
        else:
            check(name not in row, 'duplicate cut')
            row[name] = {}
            for field in fields:
                key, value = field.split('=')
                check(key not in row[name], 'duplicate counter')
                row[name][key] = int(value)
    for row in results.values():
        check(row['shard_service'].keys() == shards.keys(), 'missing shard service')
        check(row['account']['valid'] == 1, 'invalid clock')
        for name, count in [('owner_service', 'starts'), ('io_service', 'visits')]:
            stream = row[name]
            full, partial = divmod(stream[count], WIDTH)
            tickets = stream['tickets']
            check(partial == stream['partial'] and full <= tickets <= full + bool(partial),
                  'block exposure')
            check(0 <= stream['censored'] <= tickets and 0 <= stream['clocks'] <= 2*tickets,
                  'ticket budget')
    return results


def service(truth, direct, sample, hits, residual):
    lower = direct + sample
    estimate = direct + WIDTH * sample
    check(lower <= truth <= lower + residual, 'diagnostic outside service bounds')
    return dict(hits=hits, direct_ns=direct, sample_ns=sample, estimate_ns=estimate,
                lower_ns=lower, upper_ns=lower + residual, error_ns=estimate - truth,
                relative_error=(estimate - truth)/truth if truth else None)


def audit(boot):
    result = census(boot)
    threads, shards = result['threads'], result['shards']
    check(boot.get('service_ns') is not None, 'missing exact service')
    check(all(not s['moves'] and s['initial_owner'] == s['owner'] for s in shards.values()),
          'split captures at transfers')
    check(set(boot['cuts_ns']) == set(map(str, threads)), 'unmatched worker cuts')
    if 'client_ns' in boot:
        check(set(boot['client_ns']) == set(boot['cuts_ns']), 'incomplete client census')
    before, after = (capture(boot[p]['lb'], threads, shards) for p in ('before', 'after'))
    for tid, thread in threads.items():
        x, y = before[tid], after[tid]
        a, b = x['account'], y['account']
        check(a['route'] == b['route'], 'ownership generation changed')
        check([a['stamp_ns'], b['stamp_ns']] == boot['cuts_ns'][str(tid)] and
              a['stamp_ns'] < b['stamp_ns'], 'stale or unmatched cut')

        def diff(section, field):
            return delta(x[section][field], y[section][field])

        totals = {k: diff('account', k) for k in
                  ('busy_ns', 'idle_ns', 'park_ns', 'owner_ns', 'io_ns', 'control_ns')}
        check(totals['busy_ns'] == totals['owner_ns'] + totals['io_ns'] + totals['control_ns']
              and totals['busy_ns'] + totals['idle_ns'] == b['stamp_ns'] - a['stamp_ns']
              and totals['park_ns'] <= totals['idle_ns'], 'wall time does not close')
        totals['idle_edges'] = diff('account', 'generation')
        check(diff('owner_service', 'publications') > 0, 'same publication')
        direct, mixed, sample, unknown = (diff('owner_service', k + '_ns')
                                           for k in ('exact', 'mixed', 'sampled', 'unknown'))
        check(direct + mixed + unknown == totals['owner_ns'] and sample <= mixed, 'owner split')
        residual = totals['owner_ns'] - direct - sample
        seen_direct = seen_sample = truth = 0
        for sid, shard in shards.items():
            exact, raw, hits = (delta(i, j) for i, j in
                                zip(x['shard_service'][sid], y['shard_service'][sid], strict=True))
            if shard['owner'] != tid:
                check(not (exact or raw or hits), 'service on a different owner')
                continue
            seen_direct += exact
            seen_sample += raw
            truth += shard['service_ns']
            shard['c2'] = service(shard['service_ns'], exact, raw, hits, residual)
        check((seen_direct, seen_sample) == (direct, sample) and truth <= totals['owner_ns'],
              'inconsistent owner census')
        totals.update(service_ns=truth, unobserved_ns=residual, unknown_ns=unknown,
                      mixed_residual_ns=mixed-WIDTH*sample,
                      error_ns=direct+WIDTH*sample-truth)
        io_sample = diff('io_service', 'sampled_ns')
        check(io_sample <= totals['io_ns'], 'IO split')
        totals['io_residual_ns'] = totals['io_ns'] - WIDTH*io_sample
        if 'client_ns' in boot:
            old, new = x['client_service'], y['client_service']
            check(old.keys() <= new.keys(), 'lost connection history')
            diagnostics = boot['client_ns'][str(tid)]
            check(set(map(str, new)) <= diagnostics.keys(), 'missing connection')
            clients = {}
            for key, ns in diagnostics.items():
                cid = int(key)
                raw, hits = (delta(i, j) for i, j in
                             zip(old.get(cid, (0, 0)), new.get(cid, (0, 0)), strict=True))
                clients[key] = service(ns, 0, raw, hits, totals['io_ns']-io_sample)
            check(sum(v['sample_ns'] for v in clients.values()) == io_sample and
                  sum(diagnostics.values()) <= totals['io_ns'], 'inconsistent IO census')
            totals['clients'] = clients
        thread['c2'] = totals
    result['busiest_service_worker'] = max(threads, key=lambda t: threads[t]['c2']['service_ns'])
    return result


if __name__ == '__main__':
    for line in sys.stdin:
        print(json.dumps(audit(json.loads(line)), allow_nan=False), flush=True)
