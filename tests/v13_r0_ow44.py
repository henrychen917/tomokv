#!/usr/bin/env python3
"""Serverless ow44 schedule and reply oracles. This module never certifies a live window."""
from contextlib import redirect_stdout
from io import StringIO
from itertools import permutations, product
from types import SimpleNamespace
from unittest.mock import Mock, patch

import subprocess
from types import ModuleType


def require(ok, message):
    if not ok:
        raise ValueError(message)


def cases(workers, atomic):
    """Producer lanes followed by key homes. Keep baseline and extra cases separate."""
    require(sorted(workers) == list(range(8)) and atomic in (0, 1), 'ow44 geometry')
    lo, mid, a, b, *_, hi = sorted(workers)
    baseline = []
    for other in (lo, mid):
        baseline.append(('park-set', lo, mid, hi, other))
        if atomic:
            baseline.append(('park-mset', lo, mid, hi, other))
    baseline.extend(('exec-eval-set', lo, mid, other, hi) for other in (lo, mid))
    extra = [('eval-eval-set', lo, mid, a, b), ('eval-eval-set', lo, mid, b, a),
             ('between-place', lo, mid, hi, hi)]
    return baseline, extra


def serial_finals(kind):
    """Enumerate committed values. C1's predecessor G must precede its own EXEC E."""
    if kind.startswith('park-'):
        actions = {'g': {'ga': b'g'}, 'e': {'ex': b'e', 'eb': b'e'},
                   'u': {'ga': b'u', 'ex': b'u'}}
        keys = ('ga', 'ex', 'eb')
        if kind == 'park-mset':
            actions['g']['gb'] = b'g'
            keys += ('gb',)
    elif kind in ('exec-eval-set', 'eval-eval-set'):
        actions = {'x': {'a': b'x', 'b': b'x'}, 'u': {'a': b'u', 'b': b'u'},
                   'w': {'b': b'w'}}
        keys = ('a', 'b')
    else:
        raise ValueError('placement-gate results need their own witness')
    outcomes = set()
    for sequence in permutations(actions):
        if 'g' in sequence and sequence.index('g') > sequence.index('e'):
            continue
        values = {}
        for step in sequence:
            values.update(actions[step])
        outcomes.add(tuple(values[k] for k in keys))
    return outcomes


def expect(kind, replies, final):
    if kind.startswith('park-'):
        expected = {'c1': [b'OK', b'OK', b'QUEUED', b'QUEUED', [b'OK', b'OK']], 'c2': [b'u']}
    else:
        x = [b'OK', b'QUEUED', b'QUEUED', [b'OK', b'OK']] if kind == 'exec-eval-set' else [b'x']
        expected = {'x': x, 'u': [b'u'], 'w': [b'OK']}
    require(replies == expected, (kind, 'replies', replies))
    require(tuple(final) in serial_finals(kind), (kind, 'unserialized', final))


def c1_callbacks(atomic):
    """Intercept c1's actual fused driver before any connection or setup callback."""
    onewave11 = ModuleType('c1_onewave11')
    contents = subprocess.check_output(['git', 'show', 'f0d4c16f28:tests/onewave11.py'])
    exec(compile(contents, 'c1/onewave11.py', 'exec'), vars(onewave11))
    workers = list(range(8))
    g = SimpleNamespace(mode='1s', exs=lambda: workers, host='unused', port=0, ctl=Mock(),
                        topo=SimpleNamespace(owners=workers, roles=dict.fromkeys(workers, 'fused')))
    g.ctl.cmd.return_value = [b'atomic', str(atomic).encode()]
    captured = []

    def intercept(case, fn, *args):
        with patch.object(onewave11, 'run_schedule') as run:
            fn(*args)
            run.assert_called_once()
            captured.append((case, run.call_args.args[-2], g.ctl))

    def park(geometry, rep, variant, lanes):
        intercept(('park-' + variant, *lanes), park_fn, geometry, rep, variant, lanes)

    def three(geometry, rep, *lanes):
        intercept(('exec-eval-set', *lanes), three_fn, geometry, rep, *lanes)

    park_fn = onewave11.park_schedule
    three_fn = onewave11.three_party
    with (patch.object(onewave11._lib, 'host_port', return_value=('unused', 0)),
          patch.object(onewave11._lib, 'Report'),
          patch.object(onewave11, 'Geometry', return_value=g),
          patch.object(onewave11, 'park_schedule', park),
          patch.object(onewave11, 'three_party', three),
          patch.object(onewave11.exec_dispatch, 'control'),
          patch('socket.create_connection', side_effect=AssertionError('live connection')),
          redirect_stdout(StringIO())):
        onewave11.main()
    return captured


def rejects(fn, *args):
    try:
        fn(*args)
    except ValueError:
        return
    raise AssertionError(('control survived', args))


def early_sort_control():
    """An already delivered reply cannot count as a busy-owner overlap."""
    import onewave11 as live
    import socket
    server, peer = socket.socketpair()
    with server, peer, patch.object(live, 'counters', return_value={}):
        busy = Mock(sock=peer)
        busy.read.return_value = [b'3']
        g = SimpleNamespace(ctl=None, sort_min={'busy': b'3'})
        report = Mock()
        setup = lambda: dict(busy=busy, busy_key='busy')
        def send(_):
            server.sendall(b'*1\r\n$1\r\n3\r\n')
            return []
        require(not live.run_schedule(g, report, 'early', setup, send,
                                      lambda *_: None, lambda _: None), 'early reply passed')
        report.bad.assert_called_once()
        require('already readable' in report.bad.call_args.args[1], report.bad.call_args)
        report.ok.assert_not_called()
    print('early SORT reply rejected before witness credit')


def self_test():
    early_sort_control()
    rejects(cases, range(7), 0)
    for atomic in (0, 1):
        baseline, extra = cases(range(8), atomic)
        callbacks = c1_callbacks(atomic)
        require([case for case, *_ in callbacks] == baseline, 'fused baseline drift')
        require(len(set(baseline + extra)) == (9 if atomic else 7), 'case collision')
        print('atomic', atomic, 'c1', baseline, 'extra', extra)
        for case, original, ctl in callbacks:
            kind = case[0]
            park = kind.startswith('park-')
            keys = ['ga', 'ex', 'eb'] if park else ['a', 'b']
            context = dict(zip(keys, keys))
            replies = ({'c1': [b'OK', b'OK', b'QUEUED', b'QUEUED', [b'OK', b'OK']], 'c2': [b'u']}
                       if park else {'x': [b'OK', b'QUEUED', b'QUEUED', [b'OK', b'OK']],
                                     'u': [b'u'], 'w': [b'OK']})
            if park:
                choices = [(b'g', b'u'), (b'e', b'u'), (b'e',)]
                if kind == 'park-mset':
                    choices.append((b'g',))
            else:
                choices = [(b'x', b'u'), (b'x', b'u', b'w')]
            loose = []
            for final in product(*choices):
                ctl.cmd.side_effect = iter(final[:len(keys)])
                error = original(context, replies)
                if final in serial_finals(kind):
                    require(error is None, (kind, error))
                    expect(kind, replies, final)
                    rejects(expect, kind, dict.fromkeys(replies, [b'OK']), final)
                else:
                    rejects(expect, kind, replies, final)
                    if error is None:
                        loose.append(final)
            print(case, 'additional final states accepted by c1 callback', loose)
    evals = {'x': [b'x'], 'u': [b'u'], 'w': [b'OK']}
    for final in serial_finals('eval-eval-set'):
        expect('eval-eval-set', evals, final)
    rejects(expect, 'eval-eval-set', evals, (b'u', b'x'))
    rejects(expect, 'eval-eval-set', {**evals, 'u': [b'x']}, (b'x', b'w'))
    print('offline schedules and serialization controls passed, live boots credited 0')


if __name__ == '__main__':
    self_test()
