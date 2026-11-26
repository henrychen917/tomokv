#!/usr/bin/env python3
"""FLIP under eight independent connect/PING/close producers; correctness only.

Assertions:
  - ZERO "ERR FLIP connection ownership count is not conserved" refusals (the accept
    handoff defect fixed in 1.1.1);
  - every other FLIP reply is OK or a refusal kind that also occurs in the knob-0
    control of the same invocation (for example the intended pinned-close refusal);
    the count of every kind per arm is recorded as a statistic;
  - churn really ran (completed connections per producer) and FLIP really worked (at
    least one successful FLIP in each direction per run);
  - connection counts conserved, every accept reservation zero, SHUTDOWN exits 0.
--observe records the unfixed candidate without turning its refusals into passes.
"""
import argparse
from collections import Counter
import json
import multiprocessing as mp
from pathlib import Path
import time
import traceback

import _lib
from acceptbalance import connect, cpus, drained, server, snapshot

OWNERSHIP = 'ERR FLIP connection ownership count is not conserved'
# Refusal kinds that do not depend on the accept-balance knob by design. They count as
# explained in the knob-1 arm whether or not this invocation's knob-0 control happened to
# see them. "a pinned connection closed" is the designed rollback when a close races the FLIP
# between IoDrain and ClientCommit (src/core/server.h flip_note_session_refusal, since
# 31 October 2026). It is rare, so a 2-run knob-0 control is the wrong instrument for it.
# Measured with --attempts 2 --seconds 30 --flips 20, uring, 26 November 2026 (lane rlgate),
# refusals per 30 s run:
#   1.1.2 release:  knob0 [0,1] [4,0]  knob1 [3,1] [1,0]
#   v1.1.1fix:      knob0 [1,2] [1,0]  knob1 [2,2] [0,2]
#   two gate runs (1.1.2 frozen binary, then built from source): knob0 [0,0] [0,0], knob1 [1,0] [1,0]
# So 7 of 12 knob-0 runs saw none, and both gate runs failed only on this kind.
KNOB_INDEPENDENT_REFUSALS = ('ERR FLIP refused: a pinned connection closed',)


def churn(port, start, stop, pipe):
    completed = 0
    try:
        start.wait(30)
        while not stop.is_set():
            c = connect(port)
            try:
                assert c.must('PING') == b'PONG'
                completed += 1
            finally:
                c.close()
        pipe.send(dict(completed=completed))
    except BaseException:
        pipe.send(dict(completed=completed, error=traceback.format_exc()))
    finally:
        pipe.close()


def reservations(control):
    rows = [line.split() for line in control.must('DEBUG', 'LBSIGNALS').decode().splitlines()
            if line.startswith('thread ')]
    values = {}
    for row in rows:
        fields = dict(token.split('=', 1) for token in row if '=' in token)
        assert 'accept_inflight' in fields, ('missing reservation readout', row)
        values[int(row[1])] = int(fields['accept_inflight'])
    assert values and not any(values.values()), ('reservations remain', values)
    return values


def run(a, knob, attempt):
    label = f'flip-{a.net_io}-{knob}-{attempt}'
    result = dict(knob=knob, backend=a.net_io, attempt=attempt, replies=[], workers=[])
    try:
        with server(a, label, knob) as (control, proc):
            context = mp.get_context('spawn')
            start, stop = context.Barrier(9), context.Event()
            workers, pipes = [], []
            try:
                for _ in range(8):
                    parent, child = context.Pipe()
                    worker = context.Process(target=churn, args=(a.port, start, stop, child))
                    worker.start()
                    child.close()
                    workers.append(worker)
                    pipes.append(parent)
                start.wait(30)
                began = time.monotonic()
                total = len(cpus(a.cores))
                for index in range(a.flips):
                    target = total // 2 if index % 2 == 0 else total * 3 // 4
                    reply = control.cmd('FLIP', target, total - target)
                    result['replies'].append(str(reply) if isinstance(reply, _lib.RespError)
                                             else reply.decode())
                    result.setdefault('directions', []).append(f'{target}:{total - target}')
                    print(label, index, repr(reply), flush=True)
                    remaining = began + (index + 1) * a.seconds / a.flips - time.monotonic()
                    if remaining > 0:
                        time.sleep(remaining)
            finally:
                stop.set()
                for pipe in pipes:
                    assert pipe.poll(30), 'churn producer did not finish'
                    result['workers'].append(pipe.recv())
                    pipe.close()
                for worker in workers:
                    worker.join(5)
                    if worker.is_alive():
                        worker.kill()
                        worker.join()
                    assert worker.exitcode == 0, ('churn exit', worker.pid, worker.exitcode)
            assert all(w.get('completed', 0) > 0 and 'error' not in w
                       for w in result['workers']), result['workers']
            result['residuals'] = drained(control)
            result['counts'] = snapshot(control)
            assert sum(result['counts'].values()) == 1, result['counts']
            if not a.observe:
                result['reservations'] = reservations(control)
            result['refusals'] = dict(Counter(r for r in result['replies'] if r != 'OK'))
            result['successes'] = dict(Counter(d for d, r in zip(result['directions'],
                                                                 result['replies']) if r == 'OK'))
            try:
                reply = control.cmd('SHUTDOWN', 'NOSAVE')
                assert reply == b'OK', reply
            except (EOFError, ConnectionError):
                pass
            proc.wait(30)
            result['exit'] = proc.returncode
            assert proc.returncode == 0, ('SHUTDOWN exit', proc.returncode)
            if not a.observe:
                assert OWNERSHIP not in result['refusals'], result['refusals']
                assert len(result['successes']) == 2, ('a FLIP direction never succeeded',
                                                       result['successes'])
    except BaseException:
        result['error'] = traceback.format_exc()
    finally:
        (a.output / (label + '.json')).write_text(json.dumps(result, indent=2) + '\n')
    return result


def refusal_kinds(results):
    """(kinds seen in the knob-0 control, knob-1 kinds explained by neither the control nor
    KNOB_INDEPENDENT_REFUSALS)."""
    control = set()
    for result in results:
        if result['knob'] == 0:
            control.update(result.get('refusals', {}))
    unexplained = sorted({kind for result in results if result['knob'] != 0
                          for kind in result.get('refusals', {})
                          if kind not in control and kind not in KNOB_INDEPENDENT_REFUSALS})
    return control, unexplained


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', required=True)
    parser.add_argument('--cores', required=True)
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--net-io', choices=('uring', 'epoll'), required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--attempts', type=int, default=3)
    parser.add_argument('--seconds', type=float, default=60)
    parser.add_argument('--flips', type=int, default=20)
    parser.add_argument('--knobs', nargs='+', type=int, choices=(0, 1), default=[0, 1])
    parser.add_argument('--observe', action='store_true')
    a = parser.parse_args()
    a.mode = '2s'
    a.binary = str(Path(a.binary).resolve())
    a.output = a.output.resolve()
    assert a.output.is_relative_to(Path('build').resolve())
    # The gate gives each job its own port block and server CPUs; the FLIP ratios below
    # (half and three quarters of the given CPUs) derive from --cores.
    assert 1 <= a.port < 65535 and len(cpus(a.cores)) >= 4, (a.port, a.cores)
    a.output.mkdir(parents=True, exist_ok=True)
    results = [run(a, knob, attempt) for knob in a.knobs for attempt in range(a.attempts)]
    control, unexplained = refusal_kinds(results)
    statistic = {f"knob{knob}": [result.get('refusals') for result in results
                                 if result['knob'] == knob] for knob in a.knobs}
    summary = dict(backend=a.net_io, refusals_per_run=statistic,
                   knob0_kinds=sorted(control),
                   knob_independent_kinds=list(KNOB_INDEPENDENT_REFUSALS),
                   unexplained_knob1_kinds=unexplained,
                   completed_per_worker=[[w.get('completed') for w in result['workers']]
                                         for result in results])
    (a.output / 'results.json').write_text(json.dumps(dict(runs=results, summary=summary),
                                                      indent=2) + '\n')
    print(json.dumps(summary), flush=True)
    assert not any('error' in result for result in results), 'see results.json'
    if not a.observe:
        assert 0 in a.knobs, 'the knob-0 control arm is required'
        assert not unexplained, ('knob-1 refusal kinds absent from the knob-0 control', unexplained)


if __name__ == '__main__':
    main()
