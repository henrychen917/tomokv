#!/usr/bin/env python3
"""FLUSH publication witnesses. Each leg owns its server and records observations.

The original snapfix witnesses are imported unchanged. Namespace witnesses rearm
only while the observer is parked; FLUSH is the sole mutation in its window.
"""
import argparse
import contextlib
import json
import os
from pathlib import Path
import queue
import threading
import time
import traceback

import snapfix as s
import snapfix2_flush as original
from _lib import Conn, RespError, encode


# A hinted writer now reruns under claims without validating the speculative run (de5a6035c2).
# Hold a known writer at APPLY to show FLUSH waits. Hold a hinted reader across FLUSH to
# expose a missing cut directly, then a hinted writer to check the new run and its writes.
CLAIM_HOLD_US = 1000000
HINTED_WRITE = ("if ARGV[1] == 'w' then "
                "return {redis.call('INCR',KEYS[1]),redis.call('INCR',KEYS[2])} end "
                "return {redis.call('GET',KEYS[1]),redis.call('GET',KEYS[2])}")


def flush_db(args):
    return 7 if args.command == 'FLUSHDB' and args.databases > 1 else 0


def plain(value):
    """A JSON-safe copy of a reply/record (bytes as text, errors as their repr)."""
    if isinstance(value, bytes):
        return value.decode(errors='replace')
    if isinstance(value, (list, tuple)):
        return [plain(item) for item in value]
    if isinstance(value, dict):
        return {key: plain(item) for key, item in value.items()}
    if isinstance(value, (str, int, float, bool)) or value is None:
        return value
    return repr(value)


def held_claim_first(c, before, timeout):
    """Snapshot once one claim-first activation is claimed and run but has not retired, else None."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        now = s.stats(c)
        if (now['script_claim_first_starts'] > before['script_claim_first_starts'] and
                now['script_run_attempts'] > before['script_run_attempts'] and
                now['atomic_txn_intents_live'] > 0 and now['atomic_inflight'] > 0 and
                now['script_claim_first_commits'] == before['script_claim_first_commits']):
            return now
        time.sleep(.002)
    return None


def falsify_claim_first(b, args):
    c = b.c
    db = flush_db(args)
    c.must('SELECT', db)
    history = []
    for attempt in range(4):
        pair, _ = s.keys_for(c, f'flushfix2:claim:{attempt}', False, 2)
        with contextlib.closing(Conn('127.0.0.1', b.port, timeout=args.stall)) as script, \
             contextlib.closing(Conn('127.0.0.1', b.port, timeout=args.stall)) as flush, \
             contextlib.closing(Conn('127.0.0.1', b.port, timeout=args.stall)) as reader:
            for conn in (script, flush, reader):
                conn.must('SELECT', db)
            # Warm metadata and interpreter on this connection, as the hinted calls do.
            sha = script.must('SCRIPT', 'LOAD', s.WRITE)
            c.must('MSET', pair[0], 5, pair[1], 5)
            warm = [script.must('EVALSHA', sha, 2, *pair), script.must('EVALSHA', sha, 2, *pair)]
            assert warm == [[6, 6], [7, 7]], ('warm-up replies', warm)
            c.must('MSET', pair[0], 5, pair[1], 5)
            before = s.stats(c)
            c.must('DEBUG', 'SCRIPT-APPLY-DEFER', CLAIM_HOLD_US)
            try:
                script.raw(encode('EVALSHA', sha, 2, *pair))
                held = held_claim_first(c, before, args.stall)
            finally:
                c.must('DEBUG', 'SCRIPT-APPLY-DEFER', 0)  # later activations only
            waiting = observed = read_in_window = None
            if held is not None:
                flush.raw(encode(args.command, args.flush_mode))
                deadline = time.monotonic() + CLAIM_HOLD_US / 2e6
                while time.monotonic() < deadline:
                    now = s.stats(c)
                    if now['atomic_txn_place_waits'] > held['atomic_txn_place_waits']:
                        waiting = now
                        break
                    time.sleep(.002)
                observed = reader.must('MGET', *pair)
                # Reads are never obstructed by writes: the reader must have been answered while
                # the claims were still held and the FLUSH still waiting.
                after_read = s.stats(c)
                read_in_window = (
                    after_read['script_claim_first_commits'] == before['script_claim_first_commits']
                    and after_read['atomic_flush_units'] == before['atomic_flush_units'])
            reply = script.read()
            flushed = None
            if held is not None:
                flushed = flush.read()
                s.wait(lambda: s.stats(c)['atomic_flush_units'] > before['atomic_flush_units'],
                       'flush never decided after the claim window', args.stall)
            final = c.must('MGET', *pair)
            s.wait(lambda: s.stats(c)['atomic_txn_intents_live'] == 0,
                   'claims never returned to zero', args.stall)
            after = s.stats(c)

            def moved(name, upto=after):
                return upto.get(name, 0) - before.get(name, 0)
            window = None if waiting is None else {
                name: moved(name, waiting) for name in (
                    'atomic_txn_place_waits', 'atomic_flush_units', 'script_claim_first_commits')}
            record = dict(attempt=attempt, pair=pair, held=held is not None, window=window,
                          observed=observed, read_in_window=read_in_window, script_reply=reply,
                          flush_reply=flushed, final=final,
                          delta={name: moved(name) for name in (
                              'script_claim_first_starts', 'script_claim_first_commits',
                              'script_run_attempts', 'atomic_txn_place_waits',
                              'atomic_flush_units', 'script_onewave_wounds')})
            record = plain(record)
            history.append(record)
            # The window is open only when the FLUSH met the live claims before it could decide.
            if window and window['atomic_flush_units'] == 0 and \
                    window['script_claim_first_commits'] == 0:
                assert read_in_window and observed == [b'5', b'5'], \
                    ('reader inside the claim window must get the pre-script pair at once', record)
                assert reply == [6, 6], ('script first, then FLUSH: script reply', record)
                assert flushed == b'OK', ('FLUSH reply', record)
                assert final == [None, None], ('FLUSH after the script must leave nil', record)
                assert record['delta']['script_claim_first_starts'] == 1 and \
                    record['delta']['script_claim_first_commits'] == 1 and \
                    record['delta']['atomic_flush_units'] == 1, ('claim-first accounting', record)
                return history
    raise AssertionError(('claim-first FLUSH window did not open on fresh attempts', history))


def falsify_hinted(b, args, action):
    """FLUSH must decide after PIN and before Lua sees the gathered keys."""
    c = b.c
    db = flush_db(args)
    c.must('SELECT', db)
    history = []
    writing = action == 'w'
    for attempt in range(4):
        pair, _ = s.keys_for(c, f'flushfix2:{action}:{attempt}', False, 2)
        with contextlib.closing(Conn('127.0.0.1', b.port, timeout=args.stall)) as script, \
             contextlib.closing(Conn('127.0.0.1', b.port, timeout=args.stall)) as flush:
            script.must('SELECT', db)
            flush.must('SELECT', db)
            # Seed this IO's read-only hint and reuse the compiled chunk on the same connection.
            c.must('MSET', pair[0], 5, pair[1], 5)
            sha = script.must('SCRIPT', 'LOAD', HINTED_WRITE)
            seeded = [script.must('EVALSHA', sha, 2, *pair, 'r') for _ in range(2)]
            assert seeded == [[b'5', b'5'], [b'5', b'5']], ('hint seed replies', seeded)
            c.must('MSET', pair[0], 5, pair[1], 5)
            before = s.stats(c)
            c.must('DEBUG', 'SCRIPT-STAGE-DEFER', 500000)
            try:
                c.must('DEBUG', 'SCRIPT-STAGE-WATCH', script.must('CLIENT', 'ID'))
                script.raw(encode('EVALSHA', sha, 2, *pair, action))
                def first_owner_read():
                    now = s.stats(c)
                    return (now['script_stage_watch_tasks'] > 0 and
                            now['script_stage_owner_tasks'] > before['script_stage_owner_tasks'])
                s.wait(first_owner_read, 'script never gathered', args.stall)
                pinned = s.stats(c)
                dispatch = [pinned[k] - before[k] for k in
                            ('script_readonly_hint_uses', 'script_claim_first_starts')]
                assert dispatch == [1, 0], ('expected a hinted call', dispatch)
                flush.raw(encode(args.command, args.flush_mode))
                s.wait(lambda: s.stats(c)['atomic_flush_units'] > before['atomic_flush_units'],
                       'flush never decided', args.stall)
                decided = s.stats(c)
            finally:
                c.must('DEBUG', 'SCRIPT-STAGE-DEFER', 0)
                c.must('DEBUG', 'SCRIPT-STAGE-WATCH', 0)
            # The first owner read before FLUSH, and the delayed owner must still owe its read.
            staged = decided['script_stage_owner_tasks'] - before['script_stage_owner_tasks']
            if staged != 1 or decided['script_run_attempts'] != before['script_run_attempts']:
                # The delay ended too early to establish the order. Drain both replies before rearming.
                early = script.read()
                assert early in ([[6, 6], [1, 1]] if writing else [[b'5', b'5']]), early
                assert flush.read() == b'OK'
                history.append(plain(dict(early=early, dispatch=dispatch, staged=staged)))
                continue

            if writing:
                # A separate key probes admission and preservation of a post-FLUSH write.
                key = f'flushfix2:post:{attempt}'
                assert c.must('GET', key) is None
                c.must('CONFIG', 'SET', 'maxmemory', 1,
                       'maxmemory-policy', 'noeviction', 'maxmemory-samples', 7)
                denied = c.cmd('SET', key, 'must-not-exist')
                assert isinstance(denied, RespError) and denied.message.startswith(b'OOM'), denied
                c.must('CONFIG', 'SET', 'maxmemory', 0,
                       'maxmemory-policy', 'allkeys-lru', 'maxmemory-samples', 9)
                assert c.must('SET', key, 'post') == b'OK'
            else:
                # A new reader sees the empty namespace while the delayed owner owes the old pair.
                assert c.must('MGET', *pair) == [None, None], 'FLUSH invisible to a new reader'

            reply = script.read()
            assert flush.read() == b'OK'
            if writing:
                c.must('CONFIG', 'SET', 'maxmemory-policy', 'noeviction', 'maxmemory-samples', 5)
                assert reply == [1, 1], ('claimed rerun used pre-FLUSH values', reply)
                assert c.must('MGET', *pair) == [b'1', b'1'], 'claimed writes did not survive'
                assert c.must('GET', key) == b'post', 'collapse discarded a post-FLUSH write'
            else:
                assert reply == [b'5', b'5'], ('pinned reader lost its pre-FLUSH cut', reply)
                assert c.must('MGET', *pair) == [None, None], 'old values reappeared after FLUSH'

            after = s.stats(c)
            expected = dict(atomic_flush_units=1, script_run_attempts=1 + writing,
                            script_group_occ_retries=int(writing), script_escalations=int(writing),
                            script_escalated_commits=int(writing))
            witnesses = ['atomic_flush_range_reads', 'script_chunk_cache_hits']
            if writing:
                witnesses += ['atomic_flush_post_versions', 'atomic_flush_slow_collapses']
            delta = {k: after[k] - before[k] for k in [*expected, *witnesses]}
            history.append(plain(dict(delta, script_reply=reply, dispatch=dispatch, staged=staged)))
            assert all(delta[k] == v for k, v in expected.items()), ('script runs', history)
            if all(delta[k] > 0 for k in witnesses):
                return history
    raise AssertionError(('flush window did not fire on fresh attempts', history))


def falsify(b, args, record=None):
    """Record all windows, even if an earlier one failed."""
    record = {} if record is None else record
    failures = []
    for name, leg in (('claim_first', falsify_claim_first),
                      ('pinned_read', lambda b, args: falsify_hinted(b, args, 'r')),
                      ('optimistic', lambda b, args: falsify_hinted(b, args, 'w'))):
        try:
            record[name] = leg(b, args)
        except Exception as error:  # noqa: BLE001 -- recorded, then re-raised below
            record[name] = dict(error=traceback.format_exc())
            failures.append(f'{name}: {error!r}')
    if failures:
        raise AssertionError(('flushfix2 falsifier', failures))
    return record


class VerifiedBoot(s.Boot):
    def __init__(self, args, *a, **kw):
        self.args = args
        super().__init__(args, *a, **kw)

    def __exit__(self, kind, value, tb):
        try:
            if kind is None and not self.oracle and self.args.require_counters:
                result = {}
                try:
                    falsify(self, self.args, result)
                finally:
                    (self.directory / 'falsifiers.json').write_text(
                        json.dumps(result, indent=2) + '\n')
        finally:
            super().__exit__(kind, value, tb)


def namespace_only(args, directory, mode, engine, atomic, oracle):
    db = 7 if args.databases > 1 and args.command == 'FLUSHDB' else 0
    control_db = 11
    with s.Boot(args, directory, mode, engine, atomic, oracle) as b:
        b.c.must('SELECT', db)
        pair, owners = s.keys_for(b.c, 'flushfix2:pair', oracle, 2)
        work = queue.Queue()
        counts = dict(cycles=0, observations=0, torn=0, controls=0)
        examples = []
        if db:
            b.c.must('SELECT', control_db)
            b.c.must('MSET', pair[0], 'control', pair[1], 'control')
            b.c.must('SELECT', db)

        def mutate(stop):
            try:
                with contextlib.closing(Conn('127.0.0.1', b.port, timeout=args.stall)) as c:
                    c.must('SELECT', db)
                    while not stop.is_set():
                        for key in pair:
                            assert c.must('SET', key, 1) == b'OK'
                        active, ready, done = (threading.Event() for _ in range(3))
                        active.set()
                        work.put((active, ready, done))
                        assert ready.wait(args.stall), 'observer never armed'
                        try:
                            assert c.must(args.command, args.flush_mode) == b'OK'
                        finally:
                            active.clear()
                        assert done.wait(args.stall), 'observer never parked'
                        counts['cycles'] += 1
            finally:
                work.put(None)

        def observe(stop):
            with contextlib.closing(Conn('127.0.0.1', b.port, timeout=args.stall)) as c:
                c.must('SELECT', db)
                while True:
                    request = work.get(timeout=args.stall)
                    if request is None:
                        break
                    active, ready, done = request
                    try:
                        while active.is_set():
                            values = c.must('MGET', *pair)
                            counts['observations'] += 1
                            ready.set()
                            if values not in ([None, None], [b'1', b'1']):
                                counts['torn'] += 1
                                if len(examples) < 20:
                                    examples.append([None if v is None else int(v) for v in values])
                    finally:
                        done.set()

        def control(stop):
            with contextlib.closing(Conn('127.0.0.1', b.port, timeout=args.stall)) as c:
                c.must('SELECT', control_db)
                while not stop.is_set():
                    assert c.must('MGET', *pair) == [b'control', b'control']
                    counts['controls'] += 1

        errors = s.run_storm(args.seconds, [mutate, observe] + ([control] if db else []), args.stall)
        control_final = True
        if db:
            b.c.must('SELECT', control_db)
            control_final = b.c.must('MGET', *pair) == [b'control', b'control']
            b.c.must('SELECT', db)
        result = dict(**counts, pair=pair, owners=owners, db=db,
                      control_db=control_db if db else None, examples=examples,
                      control_final=control_final,
                      errors=errors, counters={} if oracle else s.stats(b.c))
        (directory / 'observations.json').write_text(json.dumps(result, indent=2) + '\n')
        assert not errors and counts['cycles'] > 0 and counts['observations'] > 0, result
        assert not db or counts['controls'] > 0, result
        assert control_final, result
        assert counts['torn'] == 0, result
        return result


CASES = {'flush-pair': original.case_flush_pair,
         'flush-script': lambda *a: original.case_flush_pair(*a, script=True),
         'flush-only': original.case_flush_only, 'namespace': namespace_only}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--case', choices=sorted(CASES), required=True)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', required=True)
    p.add_argument('--cores', default='0-7')
    p.add_argument('--port', type=int, default=20100)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--modes', nargs='+', default=['1s'])
    p.add_argument('--engines', nargs='+', default=['uring', 'epoll'])
    p.add_argument('--atomics', nargs='+', type=int, default=[0, 1])
    p.add_argument('--databases', type=int, choices=[1, 16], default=16)
    p.add_argument('--command', choices=['FLUSHALL', 'FLUSHDB'], default='FLUSHALL')
    p.add_argument('--flush-mode', choices=['SYNC', 'ASYNC'], default='SYNC')
    p.add_argument('--seconds', type=float, default=6)
    p.add_argument('--stall', type=float, default=10)
    p.add_argument('--no-oracle', action='store_true')
    p.add_argument('--require-counters', type=int, choices=[0, 1], default=0)
    p.add_argument('--fresh-attempts', type=int, default=1,
                   help='bounded fresh boots after a clean observation (PRE reproduction only)')
    args = p.parse_args()
    # Gate slots may be allocated to another integration lane. Keep both the
    # candidate and its adjacent oracle below the ephemeral-port boundary.
    assert 1024 <= args.port < 32767
    assert 1 <= args.fresh_attempts <= 8
    assert args.fresh_attempts == 1 or not args.require_counters
    os.environ['LC_ALL'] = 'C'
    s.Boot = VerifiedBoot
    legs = ([] if args.no_oracle else [('redis', 'redis', 0, True)]) + [
        (m, e, a, False) for m in args.modes for e in args.engines for a in args.atomics]
    results = []
    args.output.mkdir(parents=True, exist_ok=True)
    for mode, engine, atomic, oracle in legs:
        label = f'{mode}-{engine}-{atomic}'
        row = dict(case=args.case, leg=label, databases=args.databases,
                   command=args.command, flush_mode=args.flush_mode)
        began = time.monotonic()
        attempts = []
        for attempt in range(1 if oracle else args.fresh_attempts):
            directory = args.output / label
            if args.fresh_attempts > 1:
                directory /= f'attempt-{attempt}'
            try:
                value = CASES[args.case](args, directory, mode, engine, atomic, oracle)
                attempts.append(dict(value=value, passed=True))
                row.update(value=value, **{'pass': True})
            except Exception:
                error = traceback.format_exc()
                attempts.append(dict(passed=False, error=error))
                row.update(error=error, **{'pass': False})
                break
        row['attempts'] = attempts
        row['seconds'] = round(time.monotonic() - began, 3)
        results.append(row)
        print(json.dumps(row), flush=True)
        (args.output / 'results.json').write_text(json.dumps(results, indent=2) + '\n')
    return int(any(not r.get('pass') for r in results))


if __name__ == '__main__':
    raise SystemExit(main())
