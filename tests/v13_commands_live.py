"""Commands compatibility receipts and directed suites on private test ports."""
import argparse
from contextlib import closing
from pathlib import Path
import subprocess
import sys

import _netfix
from _lib import Conn, RespError


def compare(c, legacy):
    """Keep the 7.4 SORT delta explicit. Every other case has a common oracle."""
    failures = []
    checks = 0

    def check(label, actual, expected):
        nonlocal checks
        checks += 1
        if actual != expected:
            failures.append(f'{label} got {actual!r}, expected {expected!r}')

    c.must('FLUSHALL')
    c.must('SET', 's', 'x')
    c.must('RPUSH', 'l', 'b', 'a')
    for options, want in [((), {b's', b'l'}), (('TYPE', ''), set()), (('TYPE', 'list'), {b'l'})]:
        seen, cursors = set(), set()
        cursor = b'0'
        while True:
            if cursor in cursors:
                raise AssertionError('SCAN cursor repeated')
            cursors.add(cursor)
            cursor, keys = c.must('SCAN', cursor, 'COUNT', 1, *options)
            seen.update(keys)
            if cursor == b'0':
                break
        check(f'R.C12 {options}', seen, want)

    err = RespError("ERR One or more scores can't be converted into double")
    # Redis 7.4 can retain ERANGE from the last call. Check ordinary numbers first.
    for weight, old, new in [(b'', True, False), (b' 5', True, False),
                             (b'1\0x', True, False), (b'0x10', True, True),
                             (b'5e-324', False, True), (b'1e400', False, False)]:
        good = old if legacy else new
        for by in (False, True):
            item = b'a' if by else weight
            c.must('DEL', 'numbers')
            c.must('RPUSH', 'numbers', item)
            c.must('SET', 'w:a', weight)
            c.must('SET', 'd', 'keep')
            args = ('numbers', 'BY', 'w:*') if by else ('numbers',)
            ro = c.cmd('SORT_RO', *args)
            stored = c.cmd('SORT', *args, 'STORE', 'd')
            destination = c.cmd('LRANGE', 'd', 0, -1) if good else c.cmd('GET', 'd')
            check(f'R.C13 {weight!r} by={by}', (ro, stored, destination),
                  ([item], 1, [item]) if good else (err, err, b'keep'))
            check('source', c.must('LRANGE', 'numbers', 0, -1), [item])

    c.must('MSET', 'w:a', '1', 'w:b', '2')
    rows = [b'b', b'a']
    for member in rows:
        c.must('SET', b'p' + member + b'\0->f', member)
        c.must('SET', b'p\0' + member, member)
        c.must('HSET', b'h' + member, b'f\0x', member)
    for args, expected in [(('BY', 'w:*'), rows[::-1]),
                           (('BY', 'nosort', 'BY', 'w:*'), rows),
                           (('BY', b'p\0*'), rows),
                           (('BY', 'nosort', 'GET', b'#\0x'), rows),
                           (('BY', 'nosort', 'GET', b'p*\0->f'), rows),
                           (('BY', 'nosort', 'GET', b'h*->f\0x'), rows),
                           (('BY', 'nosort', 'GET', b'p\0*'), [None, None])]:
        check(f'R.C14/C32 {args}', c.cmd('SORT_RO', 'l', *args), expected)
        check('STORE count', c.cmd('SORT', 'l', *args, 'STORE', 'd'), len(expected))
        check(f'STORE {args}', c.cmd('LRANGE', 'd', 0, -1), [v or b'' for v in expected])

    c.must('ACL', 'SETUSER', 'sort-only', 'on', 'nopass', '~l', '+sort_ro')
    with closing(Conn(c.host, c.port)) as restricted:
        restricted.must('AUTH', 'sort-only', 'x')
        check('R.C32 constant BY', restricted.cmd('SORT_RO', 'l', 'BY', b'p\0*'), rows)
        for option, pattern in [('BY', b'p*\0suffix'), ('GET', b'#\0x')]:
            check('restricted ' + option, restricted.cmd('SORT_RO', 'l', option, pattern),
                  RespError(f'ERR {option} option of SORT denied due to insufficient ACL permissions.'))
    c.must('ACL', 'DELUSER', 'sort-only')

    for x, y, score in [('180', '-85.05112878', b'9007199254740992'),
                        ('-180', '85.05112878', b'4503599627370496'),
                        ('180', '85.05112878', b'13510798882111488'),
                        ('180', '-85.051125', b'9007199254740992'),
                        ('179.999999', '-85.05112878', b'3002399751580330')]:
        c.must('GEOADD', 'geo', x, y, 'p')
        check(f'R.C21 {x} {y}', c.cmd('ZSCORE', 'geo', 'p'), score)
        search = ('geo', 'FROMMEMBER', 'p', 'BYRADIUS', '1', 'km')
        check(f'R.C21 search {x} {y}', c.cmd('GEOSEARCH', *search, 'WITHHASH'), [[b'p', int(score)]])
        check('GEOSEARCHSTORE', c.cmd('GEOSEARCHSTORE', 'dst', *search), 1)
        check('stored GEO score', c.cmd('ZSCORE', 'dst', 'p'), score)
    print(f'{checks - len(failures)}/{checks} passed', flush=True)
    for failure in failures:
        print('FAIL', failure, flush=True)
    return len(failures)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', type=Path, required=True)
    p.add_argument('--oracle', type=Path, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--port', type=int, required=True, help='first of two ports')
    p.add_argument('--engine', choices=('uring', 'epoll'), default='uring')
    p.add_argument('--strict', action='store_true')
    p.add_argument('--suites', action='store_true', help='run card suites against 7.4')
    a = p.parse_args()
    a.binary, a.oracle = str(a.binary.resolve()), str(a.oracle.resolve())
    host = '127.0.0.1'
    oracle = argparse.Namespace(**vars(a))
    oracle.port += 1
    failures = 0
    with _netfix.server(oracle, 'oracle', oracle=True, extra=('--enable-debug-command', 'yes')):
        with closing(Conn(host, oracle.port)) as c:
            info = c.must('INFO', 'server')
            version = next(s for s in info.splitlines() if s.startswith(b'redis_version:'))
            print(version, flush=True)
            assert version in (b'redis_version:7.4.10', b'redis_version:8.8.1')
            legacy = version.endswith(b'7.4.10')
            if not a.suites:
                failures += compare(c, legacy)
        with _netfix.server(a, 'candidate', mode='1s', engine=a.engine,
                            extra=('--key-lb', '0', '--databases', '16', '--strict-order', str(int(a.strict)))):
            if not a.suites:
                print('candidate', a.binary, flush=True)
                with closing(Conn(host, a.port)) as c:
                    failures += compare(c, False)
            else:
                assert legacy
                rows = [('sort', '17', '1s'), ('sortstore', '--oracle-port', str(oracle.port)),
                        ('geo',), ('zsetops',)]
                rows.extend(('differ', host, str(oracle.port), suite, '7', *protocol)
                            for suite in ('scan', 'sort', 'geo', 'zsetops', 'doubles')
                            for protocol in ((), ('-3',)))
                for name, *args in rows:
                    argv = [sys.executable, f'tests/{name}.py', host, str(a.port), *args]
                    print('RUN', *argv, flush=True)
                    result = subprocess.run(argv, timeout=240)
                    print('FAIL' if result.returncode else 'PASS', name, *args, flush=True)
                    failures += result.returncode != 0
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
