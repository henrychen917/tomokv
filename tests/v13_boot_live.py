"""Directed startup cases. Fresh files under build/, no gate or load phase."""
import argparse
from contextlib import closing, contextmanager
import os
from pathlib import Path
import re
import socket
import struct
import subprocess
import tempfile
import time
import traceback

import _netfix as net
from _lib import RespError, info

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('image', type=Path)
parser.add_argument('--port', type=int, required=True)
parser.add_argument('--observer', type=Path, default=Path('build/v13-boot-observe'))
parser.add_argument('--seed', type=Path, help='use the pre-change executable to create the data')
parser.add_argument('--only', default='.')
args = parser.parse_args()
cpus = sorted(os.sched_getaffinity(0))
assert len(cpus) >= 8
failures, passed = [], []


def trial(name, fn, *values):
    if not re.search(args.only, name):
        return
    with tempfile.TemporaryDirectory(dir='build') as d:
        try:
            fn(Path(d).resolve(), *values)
            print('PASS', name, flush=True)
            passed.append(name)
        except Exception as e:
            print('FAIL', name, repr(e), flush=True)
            traceback.print_exc()
            log = Path(d)/'log'
            if log.exists():
                print(log.read_text()[:1200], flush=True)
            failures.append(name)


@contextmanager
def start(d, extra=(), *, image=None, hook='', conf=False, workers=8, strict=0,
          reorder=0, dbs=16, engine='epoll', unix=False, certs=None, refuse=False,
          ring_fail=0):
    log = d / 'log'
    binary = args.observer if hook else (image or args.image)
    command = ['taskset', '-c', ','.join(map(str, cpus[:workers])), str(binary.resolve())]
    if hook.startswith('project'):
        command += ['--no-pin']
    if conf:
        command += [str(d / 'server.conf')]
    command += ['--port', str(0 if unix or certs else args.port), '--dir', str(d),
                '--databases', str(dbs), '--net-io', engine, '--reorder', str(reorder),
                '--strict-order', str(strict), '--shutdown-on-sigterm', 'nosave', '--supervised', 'systemd']
    if not conf:
        command += ['--save', '']
    if unix:
        command += ['--unixsocket', str(d / 's')]
    if certs:
        command += ['--tls-port', str(args.port), '--tls-cert-file', str(certs/'server.crt'),
                    '--tls-key-file', str(certs/'server.key'), '--tls-auth-clients', 'no']
    command += list(extra)
    if ring_fail and '--enable-debug-command' not in command:
        command += ['--enable-debug-command', 'yes']  # TOMO_TEST_URING_FAIL needs it
    with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as supervisor, log.open('w') as output:
        notify = d / 'notify'
        notify.unlink(missing_ok=True)
        supervisor.bind(str(notify))
        supervisor.settimeout(.05)
        p = subprocess.Popen(command, stdout=output, stderr=subprocess.STDOUT,
                             env=dict(os.environ, NOTIFY_SOCKET=str(notify), BOOT_TEST=hook,
                                      TOMO_TEST_URING_FAIL=str(ring_fail)))
        try:
            deadline = time.monotonic() + 15
            ready = False
            while time.monotonic() < deadline:
                try:
                    if b'READY=1' in supervisor.recv(4096):
                        ready = True
                        break
                except TimeoutError:
                    if p.poll() is not None:
                        break
            if refuse:
                assert not ready and p.wait(timeout=2) == 1, ('unexpected readiness/exit', p.poll())
                yield log.read_text()
            else:
                assert ready, log.read_text()[:512]
                masks = [os.sched_getaffinity(int(t.name)) for t in Path(f'/proc/{p.pid}/task').iterdir()]
                if hook.startswith('project'):
                    assert all(mask <= set(cpus[:workers]) for mask in masks), masks
                else:
                    assert all({cpu} in masks for cpu in cpus[:workers]), masks
                with closing(net.connect(args.port, certs, d/'s' if unix else None)) as c:
                    assert c.must('PING') == b'PONG'
                    yield c
        finally:
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait()
                    raise
            if ready and not refuse:
                assert p.returncode == 0, (p.returncode, log.read_text()[-300:])


def all_off(d):
    with start(d, ['--port', '0', '--appendonly', 'yes'], refuse=True) as log:
        assert 'listener' in log and not (d/'appendonlydir').exists(), log[:250]


def tls(d):
    subprocess.run(['python3', 'tests/tls.py', '--generate', str(d/'certs')], check=True,
                   stdout=subprocess.DEVNULL)
    with start(d, certs=d/'certs'):
        pass


def unix_only(d):
    (d/'server.conf').write_text('save ""\n')
    with start(d, unix=True, conf=True) as c:
        assert isinstance(c.cmd('CONFIG', 'SET', 'bind', 'invalid'), RespError)
        assert c.must('CONFIG', 'GET', 'bind')[1] == b'127.0.0.1'
        c.must('CONFIG', 'SET', 'bind', '127.0.0.2')
        c.must('CONFIG', 'REWRITE')
    with start(d, unix=True, conf=True) as c:
        assert c.must('CONFIG', 'GET', 'bind')[1] == b'127.0.0.2'


def startup_error(d, hook, reorder, engine):
    with start(d, hook=hook, engine=engine, reorder=reorder, refuse=True) as log:
        marker, code = {'pin': ('pin error', 22), 'listener': ('bind error', 98),
                        'ring': ('ring error', 12), 'reserve': ('pin error', 22),
                        'readback': ('pin success without affinity change', 22)}[hook]
        assert f'injected {marker}' in log and f'errno={code}' in log, log[-300:]
        if hook in ('pin', 'reserve', 'readback'):
            phase = 'ring reservation' if hook == 'reserve' else 'worker pin'
            assert re.search(phase + r' t\d+ cpu=\d+.*errno=22', log), log[-300:]
        if hook == 'listener':
            assert str(args.port) in log
        assert 'persistence load failed' not in log


def ring_capacity(d, fail):
    with start(d, ['--shards', '16'], engine='uring', ring_fail=fail) as c:
        status = info(c, 'server')
        log = (d/'log').read_text()
        assert int(status['uring_boot_fallback']) == (fail < 0)
        assert int(status['uring_boot_reduced_rings']) == (fail == 1)
        if fail == 1:
            assert status['net_io'] == 'uring' and log.count('reduced capacity on 1 ') == 1, log
        else:
            assert status['net_io'] == 'epoll' and 'errno=12' in log, log


def rewrite(d, hook):
    path = d/'server.conf'
    old = 'SaVe 60 1\n'
    path.write_text(old)
    with start(d, conf=True, hook=hook) as c:
        c.must('CONFIG', 'SET', 'save', '300 10')
        result = c.cmd('CONFIG', 'REWRITE')
        assert isinstance(result, RespError) and 'injected sync error' in (d/'log').read_text(), result
        assert not list(d.glob('*.rewrite.*'))
        assert (path.read_text() == old) == (hook == 'temporary')
        if hook == 'parent':
            assert 'uncertain' in str(result), str(result)


def schedule(d):
    path = d/'server.conf'
    path.write_text('SaVe 60 1\n')
    for before, after in [('60 1', '300 10'), ('300 10', ''), ('', '60 1')]:
        with start(d, conf=True) as c:
            actual = c.must('CONFIG', 'GET', 'save')[1]
            assert actual == before.encode(), actual
            c.must('CONFIG', 'SET', 'save', after)
            c.must('CONFIG', 'REWRITE')
    with start(d, conf=True) as c:
        assert c.must('CONFIG', 'GET', 'save')[1] == b'60 1'


def notification(d, flags):
    (d/'server.conf').write_text('save ""\n')
    for restart in range(2):
        with start(d, conf=True) as c, closing(net.connect(args.port)) as sub:
            if not restart:
                c.must('CONFIG', 'SET', 'notify-keyspace-events', flags)
                c.must('CONFIG', 'REWRITE')
            assert c.must('CONFIG', 'GET', 'notify-keyspace-events')[1] == b'AKE'
            sub.must('SUBSCRIBE', '__keyevent@0__:new', '__keyevent@0__:set')
            sub.read()
            c.must('SET', 'fresh', 'yes')
            assert sub.read()[1:] == [b'__keyevent@0__:new', b'fresh'], ('missing new', restart)


def remove_live(d):
    with start(d) as c:
        c.must('CONFIG', 'SET', 'port', '0')
        assert c.must('PING') == b'PONG'
        assert 'last listener' in (d/'log').read_text()


def checksum(data):
    h = 1469598103934665603
    for byte in data:
        h = ((h ^ byte) * 1099511628211) % 2**64
    return h


AOF = ['--appendonly', 'yes', '--appendfsync', 'always']
LIB = "#!lua name=boot\nredis.register_function('bootget', function() return 'alive' end)"


def seed(d, kind, count=64):
    seed_args = [] if count == 64 else ['--shards', str(count)]
    with start(d, seed_args + (AOF if kind == 'flat' else []), image=args.seed) as c:
        assert int(info(c, 'server')['shards']) == count
        c.must('FUNCTION', 'LOAD', LIB)
        c.must('MSET', 'left', '1', 'right', '2')
        c.must('SET', 'key', 'old' if kind == 'multi' else 'latest')
        if kind != 'flat':
            c.must('SAVE')
    if kind == 'multi':
        with start(d, seed_args + AOF, image=args.seed) as c:
            assert c.must('GET', 'key') == b'old'
            c.must('SET', 'key', 'obsolete')
            c.must('SET', 'key', 'latest')
    logs = d/'appendonlydir'
    if kind == 'snapshot':
        return d/'dump.tomo'
    assert (logs/'appendonly.aof.manifest').exists() == (kind == 'multi')
    return next(logs.glob('*.incr.tomo'))


def recovery(d, kind, count, workers, strict=0, reorder=0, engine='epoll', observer=False):
    seed(d, kind, count)
    for n in (workers, 8):
        with start(d, [] if kind == 'snapshot' else AOF, workers=n, strict=strict, reorder=reorder,
                   engine=engine, hook='plans' if observer else '') as c:
            assert int(info(c, 'server')['shards']) == count
            assert c.must('MGET', 'key', 'left', 'right') == [b'latest', b'1', b'2']
            assert c.must('FCALL', 'bootget', '0') == b'alive'
            if observer:
                text = (d/'log').read_text()
                assert 'plans held=1/1 freed=1/1' in text, re.findall('plans held=.*', text)
            c.must('MSET', 'left', '1', 'right', '2')


def bad_input(d, fault):
    inc = seed(d, 'multi')
    manifest = inc.parent/'appendonly.aof.manifest'
    original = inc.read_bytes()
    extra = AOF.copy()
    if fault == 'hash':
        data = bytearray(original)
        data[32] ^= 1
        struct.pack_into('<Q', data, 64, checksum(data[:64]))
        original = bytes(data)
    if fault == 'vector':
        text = manifest.read_text()
        changed = re.sub(r'( start [^\n]*),\d+', r'\1', text)
        assert text != changed, text
        manifest.write_text(changed)
    if fault == 'orphan':
        (d/'dump.tomo').unlink()
        manifest.unlink()
    if fault == 'epoch':
        manifest.write_text(re.sub(r'epoch (\d+)', lambda m: 'epoch ' + str(int(m[1]) + 1),
                                   manifest.read_text()))
    if fault in ('zero', 'wide'):
        data = bytearray(original)
        struct.pack_into('<I', data, 16, 0 if fault == 'zero' else 257)
        struct.pack_into('<Q', data, 64, checksum(data[:64]))
        original = bytes(data)
    if fault == 'comma':
        manifest.write_text(re.sub(r'( start [^\n]+)', r'\1,', manifest.read_text()))
    if fault == 'nul':
        # A C-string conversion of the final sequence can ignore this suffix.
        text = manifest.read_bytes()
        changed, matches = re.subn(rb'( start [0-9,]+)\n', lambda m: m[1] + b'\0extra\n', text)
        assert matches == 1
        manifest.write_bytes(changed)
    if fault == 'generation':
        manifest.write_text(manifest.read_text().replace('seq 2 type i', 'seq 3 type i'))
    if fault == 'map':
        base = next(inc.parent.glob('*.base.tomo'))
        data = bytearray(base.read_bytes())
        end, = struct.unpack_from('<I', data, 12)
        assert end >= 80 + 256
        data[80], data[80 + 16] = data[80 + 16], data[80]
        struct.pack_into('<Q', data, 72, checksum(data[80:end]))
        base.write_bytes(data)
    if fault == 'home':
        extra += ['--shard-home', '0:0']
    if fault == 'override':
        extra += ['--shards', '16']
    inc.write_bytes(original + b'bad')
    if fault == 'missing':
        inc.unlink()
    before = {p: p.read_bytes() for p in inc.parent.iterdir()}
    with start(d, extra, refuse=True) as text:
        assert before == {p: p.read_bytes() for p in inc.parent.iterdir()}, 'mutated before validation'
        if fault == 'nul':
            assert 'invalid NUL in AOF manifest' in text
        if fault == 'override':
            assert 'shard count' in text
    if fault == 'home':
        with start(d, AOF) as c:
            assert c.must('GET', 'key') == b'latest' and inc.read_bytes() == original


def projected(d, kind, count):
    # Use real owners and loaders, with only the K0 placement input changed.
    # All 16 inherit the leased mask. No kernel operation uses a virtual ID.
    seed(d, kind, count)
    for n in (16, 8):
        with start(d, [] if kind == 'snapshot' else AOF, workers=n,
                   hook='project16' if n == 16 else '') as c:
            server = info(c, 'server')
            assert int(server['fused_threads']) == n, server
            assert int(server['shards']) == count
            assert c.must('MGET', 'key', 'left', 'right') == [b'latest', b'1', b'2']
            assert c.must('FCALL', 'bootget', '0') == b'alive'
            if n == 16:
                c.must('MSET', 'change1', 'a', 'change2', 'b')
                if kind == 'snapshot':
                    c.must('SAVE')
            else:
                assert c.must('MGET', 'change1', 'change2') == [b'a', b'b']


def last_owner(d):
    # Make an arbitrary script key execute at the highest dense owner.
    homes = ','.join(f'{sid}:127' for sid in range(256))
    with start(d, ['--shard-home', homes, '--key-lb', '0', '--client-lb', '0'],
               workers=len(cpus), hook='project129') as c:
        server = info(c, 'server')
        assert int(server['fused_threads']) == 128 and int(server['shards']) == 256, server
        assert server['shard_owners'] == homes, server
        assert c.must('EVAL', 'return redis.call("SET",KEYS[1],"v")', 1, 'k') == b'OK'
        assert c.must('GET', 'k') == b'v'
        assert '128 workers for 129 CPUs' in (d/'log').read_text()


def replace_file(d):
    inc = seed(d, 'flat')
    old = inc.read_bytes() + b'bad'
    inc.write_bytes(old)
    with start(d, AOF, hook='replace', refuse=True) as log:
        assert 'replaced increment during replay' in log and 'changed' in log, log
        assert inc.read_bytes() == old


def failed_import(d, hook):
    path = seed(d, 'snapshot')
    old = path.read_bytes()
    extra = [] if hook else ['--shard-home', '0:0']
    with start(d, AOF + extra, hook=hook, refuse=True) as log:
        assert path.read_bytes() == old and not (d/'appendonlydir').exists()
        if hook:
            assert 'injected pin error' in log


def geometry(d, dbs, strict, engine):
    with start(d, ['--shards', '16'], dbs=dbs, strict=strict, engine=engine) as c:
        data = info(c, 'server')
        assert int(data['shards']) == 16 and data['net_io'] == engine
        assert c.must('SET', 'hello', 'world') == b'OK' and c.must('GET', 'hello') == b'world'


trial('B01-all-off', all_off)
trial('B01-TLS', tls)
trial('C05-Unix', unix_only)
trial('B01-live', remove_live)
for hook in ('temporary', 'parent'):
    trial('C02-' + hook, rewrite, hook)
trial('C01-save', schedule)
for flags in ('AKEn','g$lshzxetdnKE'):
    trial('C07-' + flags, notification, flags)
trial('R01-reduced', ring_capacity, 1)
trial('R01-exhausted', ring_capacity, -1)
trial('R01-reserve', startup_error, 'reserve', 0, 'uring')
for order in (0,1):
    for hook, engine in (('pin','epoll'),('listener','epoll'),('ring','uring')):
        trial(f'R01-{hook}-{order}', startup_error, hook, order, engine)
    trial(f'R01-after-reservation-{order}', startup_error, 'pin', order, 'uring')
    trial(f'R01-readback-{order}', startup_error, 'readback', order, 'epoll')
    trial(f'M15-{order}', recovery, 'multi', 64, 8, 0, order, 'epoll', True)
for kind in ('snapshot', 'flat', 'multi'):
    for count, workers in ((64,4), (16,8)):
        trial(f'B08-{kind}-{count}', recovery, kind, count, workers)
        trial(f'B08-projected-{kind}-{count}', projected, kind, count)
    trial(f'B08-strict-{kind}', recovery, kind, 64, min(16, len(cpus)), 1, 1, 'uring')
trial('H2-last-owner', last_owner)
trial('B08-replace', replace_file)
trial('B07-import', failed_import, '')
trial('B07-import-pin', failed_import, 'pin')
# A first increment that ends inside its header is an empty one: tests/persist13_header.py.
for fault in ('orphan', 'zero', 'wide', 'epoch', 'generation', 'comma', 'nul', 'map', 'home', 'hash', 'vector', 'override', 'missing'):
    trial('B07-' + fault, bad_input, fault)
for dbs in (1,16):
    for strict in (0,1):
        for engine in ('epoll','uring'):
            trial(f'geometry-{dbs}-{strict}-{engine}', geometry, dbs, strict, engine)
print(len(passed), 'passed', len(failures), 'failed')
raise SystemExit(bool(failures))
