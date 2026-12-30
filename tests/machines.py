#!/usr/bin/env python3
"""The server as other machines would run it: machines.py IMAGE [MACHINE...] (docs/PORTABILITY.md).

tests/machine_shim.c is preloaded into the ordinary image. It gives the process another machine's /proc
and /sys (a tree that this script writes) and virtual CPUs, which run on the real ones in SRV. So every
rule that reads a fact is asked in the image that people use, and nothing is compiled for it.
For each machine: does it start, what does it derive, how much memory does the empty server take, does a
round of ordinary commands give the right answers, and is it silent when nobody asks for anything.
Speed is not looked at: 128 workers share the few CPUs of the test.

SRV: real CPUs of the servers ("56-63"), PORT, WORK (a directory), ARGS (more options for every server).
"""
import dataclasses, math, os, re, shutil, signal, socket, subprocess, sys, tempfile, time
from pathlib import Path
from idle_times import settle, woken

HERE = Path(__file__).resolve().parent
KB, MB, GB = 1024, 1024 ** 2, 1024 ** 3


def cpus(text):
    return [c for part in text.split(',') for c in range(int(part.split('-')[0]), int(part.split('-')[-1]) + 1)]


def listed(ids):
    return ','.join(map(str, sorted(ids)))


@dataclasses.dataclass
class Machine:
    name: str
    what: str
    cpus: int
    memory: int                      # of the machine
    free: int                        # MemAvailable
    core: object = lambda c: [c]     # CPU -> the CPUs of its core
    caches: object = lambda c: []    # CPU -> (level, type, bytes, CPUs that share it)
    capacity: object = None          # CPU -> cpu_capacity, None: the kernel does not say
    nodes: tuple = ()                # CPUs of each node, (): one node
    quota: float = 0                 # CPUs of the control group, 0: no limit
    limit: int = 0                   # bytes of the control group, 0: no limit
    used: int = 60 * MB              # what the group uses already
    workers: tuple = (0, 0)          # least and most that may come out
    automatic: tuple = ()            # on the memory boundary with read-local off and on
    silent: bool = False             # neither /proc nor /sys says anything


def level1(core):
    return [(1, 'Data', 32 * KB, core), (1, 'Instruction', 32 * KB, core)]


def epyc(threads, own, shared, per):
    cores = threads // 2
    core = lambda c: [c % cores, c % cores + cores]
    def caches(c):
        first = c % cores // per * per
        group = [x for k in range(first, first + per) for x in core(k)]
        return level1(core(c)) + [(2, 'Unified', own, core(c)), (3, 'Unified', shared, group)]
    return dict(cpus=threads, core=core, caches=caches)


def flat(cores, own, shared, own_group=1, l3_group=None):
    group = l3_group or cores
    def caches(c):
        first = c // own_group * own_group
        rows = level1([c]) + [(2, 'Unified', own, list(range(first, first + own_group)))]
        third = c // group * group
        return rows + ([(3, 'Unified', shared, list(range(third, third + group)))] if shared else [])
    return dict(cpus=cores, caches=caches)


def laptop():
    fast = 12  # 6 cores with two threads, then 8 slow ones
    core = lambda c: [c // 2 * 2, c // 2 * 2 + 1] if c < fast else [c]
    def caches(c):
        four = (c - fast) // 4 * 4 + fast
        own = (2, 'Unified', 2 * MB, core(c)) if c < fast else (2, 'Unified', 4 * MB, list(range(four, four + 4)))
        return level1(core(c)) + [own, (3, 'Unified', 24 * MB, list(range(20)))]
    return dict(cpus=20, core=core, caches=caches, capacity=lambda c: 1024 if c < fast else 620)


def board():
    return dict(cpus=4, caches=lambda c: level1([c]) + [(2, 'Unified', 512 * KB, [0, 1, 2, 3])])


def cache_room(machine, workers):
    # One outer data cache per sharing set. At most one such cache per worker.
    outer = {}
    for cpu in range(machine.cpus):
        data = [row for row in machine.caches(cpu) if row[1] != 'Instruction']
        if data:
            level, _, size, shared = max(data, key=lambda row: row[0])
            outer[level, tuple(sorted(shared))] = size
    return sum(sorted(outer.values(), reverse=True)[:workers])


# docs/CONSTANTS.md, M1 to M9, and what else a cloud offers.
MACHINES = [
    Machine('M1', 'EPYC 9754, 128 cores', memory=125 * GB, free=100 * GB, workers=(128, 128), **epyc(256, MB, 16 * MB, 8)),
    Machine('M2', 'desktop, 8 cores', memory=32 * GB, free=24 * GB, workers=(16, 16), **epyc(16, MB, 32 * MB, 8)),
    Machine('M3', 'laptop, 6 fast and 8 slow cores', memory=16 * GB, free=8 * GB, workers=(20, 20), **laptop()),
    Machine('M4', 'old server, 2 x 14 cores', memory=128 * GB, free=100 * GB, workers=(28, 28),
            nodes=(range(14), range(14, 28)), **flat(28, 256 * KB, 35 * MB, l3_group=14)),
    Machine('M5', 'cloud server, 64 cores without second threads', memory=128 * GB, free=110 * GB, workers=(64, 64),
            **flat(64, MB, 32 * MB)),
    Machine('M6', 'virtual machine, 4 CPUs, caches not named', cpus=4, memory=8 * GB, free=5 * GB, workers=(4, 4)),
    Machine('M7', 'container on M1: 1.5 CPUs, 512 MB', memory=125 * GB, free=100 * GB, quota=1.5, limit=512 * MB,
            workers=(2, 2), **epyc(256, MB, 16 * MB, 8)),
    Machine('M8', 'small board, 4 cores, no third level', memory=4 * GB, free=2 * GB, workers=(4, 4), **board()),
    Machine('M9', 'largest: 192 cores, 384 threads', memory=768 * GB, free=700 * GB, workers=(128, 128),
            **epyc(384, 2 * MB, 32 * MB, 8)),
    Machine('C1', 'container: one CPU, 256 MB', memory=125 * GB, free=100 * GB, quota=1, limit=256 * MB, workers=(1, 1),
            **epyc(256, MB, 16 * MB, 8)),
    Machine('C2', 'container: a tenth of a CPU, 64 MB', memory=125 * GB, free=100 * GB, quota=.1, limit=64 * MB,
            used=8 * MB, workers=(1, 1), **epyc(256, MB, 16 * MB, 8)),
    Machine('C3', 'container on M1: 512 MB, no CPU quota', memory=125 * GB, free=100 * GB, limit=512 * MB,
            workers=(8, 20), automatic=(13, 8), **epyc(256, MB, 16 * MB, 8)),
    Machine('C4', 'container on M5: 4 GB, no CPU quota', memory=128 * GB, free=110 * GB, limit=4 * GB, workers=(48, 64),
            automatic=(63, 52), **flat(64, MB, 32 * MB)),
    Machine('N1', 'nobody says anything: no /proc, no /sys', cpus=4, memory=0, free=0, workers=(4, 4), silent=True),
    Machine('V1', 'virtual machine, one CPU, caches not named, 1 GB', cpus=1, memory=GB, free=600 * MB, workers=(1, 1)),
]


def write_tree(root, m):
    root.mkdir(parents=True, exist_ok=True)
    if m.silent: return
    def put(path, text):
        file = root / path.lstrip('/')
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text(f'{text}\n')
    for c in range(m.cpus):
        base = f'/sys/devices/system/cpu/cpu{c}'
        put(f'{base}/topology/thread_siblings_list', listed(m.core(c)))
        if m.capacity: put(f'{base}/cpu_capacity', m.capacity(c))
        for i, (level, kind, size, shared) in enumerate(m.caches(c)):
            at = f'{base}/cache/index{i}'
            put(f'{at}/level', level); put(f'{at}/type', kind); put(f'{at}/size', f'{size // KB}K')
            put(f'{at}/coherency_line_size', 64); put(f'{at}/shared_cpu_list', listed(shared))
    nodes = m.nodes or (range(m.cpus),)
    for i, node in enumerate(nodes):
        put(f'/sys/devices/system/node/node{i}/cpulist', listed(node))
        put(f'/sys/devices/system/node/node{i}/distance', ' '.join('10' if j == i else '21' for j in range(len(nodes))))
    put('/proc/meminfo', f'MemTotal: {m.memory // KB} kB\nMemFree: {m.free // KB // 8} kB\nMemAvailable: {m.free // KB} kB')
    put('/proc/self/mountinfo', '30 23 0:26 / /sys/fs/cgroup rw - cgroup2 cgroup2 rw')
    put('/proc/self/cgroup', '0::/box')
    group = '/sys/fs/cgroup/box'
    put(f'{group}/cpu.max', f'{int(m.quota * 100000)} 100000' if m.quota else 'max 100000')
    put(f'{group}/memory.max', m.limit or 'max')
    put(f'{group}/memory.current', m.used)
    put(f'{group}/memory.stat', 'anon 0\ninactive_file 0\nactive_file 0')
    put(f'{group}/cpuset.cpus.effective', listed(range(m.cpus)))


class Client:
    def __init__(self, port):
        self.s = socket.create_connection(('127.0.0.1', port), timeout=30)
        self.f = self.s.makefile('rb')
    def read(self):
        line = self.f.readline()
        kind, rest = line[:1], line[1:-2]
        if kind == b'$': return None if int(rest) < 0 else self.f.read(int(rest) + 2)[:-2]
        if kind == b'*': return None if int(rest) < 0 else [self.read() for _ in range(int(rest))]
        if kind == b':': return int(rest)
        if kind == b'-': raise RuntimeError(rest.decode())
        if not kind: raise EOFError('the server closed the connection')
        return rest
    def many(self, commands):
        out = b''
        for words in commands:
            words = [w if isinstance(w, bytes) else str(w).encode() for w in words]
            out += b'*%d\r\n' % len(words) + b''.join(b'$%d\r\n%s\r\n' % (len(w), w) for w in words)
        self.s.sendall(out)
        return [self.read() for _ in commands]
    def __call__(self, *words): return self.many([words])[0]


class Server:
    """The image on machine `m`. The memory of its control group follows the process, as the kernel's would."""
    def __init__(self, image, m, port, real, work, args=()):
        self.m, self.port = m, port
        self.dir = Path(tempfile.mkdtemp(prefix=f'{m.name}-', dir=work))
        self.root = self.dir / 'root'
        write_tree(self.root, m)
        (self.dir / 'data').mkdir()
        fake = dict(LD_PRELOAD=shim(work), MACHINE_ROOT=self.root, MACHINE_CPUS=m.cpus, MACHINE_REAL=listed(real), LC_ALL='C',
                    MALLOC_CONF='dirty_decay_ms:1000')  # it sleeps when its freed pages are back: ten seconds, one here
        self.log = self.dir / 'log'
        began = time.time()
        self.p = subprocess.Popen(
            ['taskset', '-c', listed(real), 'env', *(f'{k}={v}' for k, v in fake.items()), image, '--port', str(port), '--bind', '127.0.0.1', '--dir', str(self.dir / 'data'),
             '--save', '', '--protected-mode', 'no', '--enable-debug-command', 'yes', *args],
            stdout=self.log.open('w'), stderr=subprocess.STDOUT)
        try:
            while True:
                try:
                    self.client = Client(port)
                    assert self.client('PING') == b'PONG'
                    break
                except (OSError, EOFError):
                    if self.p.poll() is not None or time.time() - began > 60:
                        raise RuntimeError(f'{m.name} did not start: {self.log.read_text()[-600:]}')
                    time.sleep(.02)
        except BaseException:
            self.stop()
            raise
        self.seconds = time.time() - began
    def follow(self):
        if self.m.silent: return
        (self.root / 'sys/fs/cgroup/box/memory.current').write_text(f'{self.m.used + self.rss()}\n')
    def rss(self):
        return int(re.search(r'VmRSS:\s+(\d+)', Path(f'/proc/{self.p.pid}/status').read_text())[1]) * KB
    def own(self):
        """Without the unchanged pages of the program file and its libraries. The kernel can drop those, and how many it maps
        depends on how the file happens to lie in the page cache: 13 to 19 MB for the same program."""
        total, of_a_file = 0, False
        for row in Path(f'/proc/{self.p.pid}/smaps').read_text().splitlines():
            head = re.match(r'[0-9a-f]+-[0-9a-f]+ \S+ \S+ \S+ \d+\s*(.*)', row)
            if head: of_a_file = head[1].startswith('/') and not head[1].startswith('/dev/')
            elif row.startswith('Rss:'): total += int(row.split()[1])
            elif of_a_file and row.startswith(('Shared_Clean:', 'Private_Clean:')): total -= int(row.split()[1])
        return total * KB
    def info(self):
        rows = self.client('INFO', 'everything').decode(errors='replace').split('\r\n')
        return dict(r.split(':', 1) for r in rows if ':' in r)
    def worker_masks(self):
        # Ask the real kernel outside the shim. INFO names the planned CPUs even when the workers float.
        return [os.sched_getaffinity(int(t.name)) for t in Path(f'/proc/{self.p.pid}/task').iterdir()
                if int(t.name) != self.p.pid and not (t / 'comm').read_text().startswith('iou-')]
    def stop(self):
        self.p.send_signal(signal.SIGTERM)
        try: code = self.p.wait(30)
        except subprocess.TimeoutExpired:
            self.p.kill()
            self.p.wait()
            code = 'did not end'
        if hasattr(self, 'client'):
            self.client.f.close()
            self.client.s.close()
        shutil.rmtree(self.dir, ignore_errors=True)
        return code


_shim = None
def shim(work):
    global _shim
    if not _shim:
        _shim = Path(work) / 'machine_shim.so'
        subprocess.run(['gcc', '-O2', '-shared', '-fPIC', str(HERE / 'machine_shim.c'), '-o', str(_shim), '-ldl'], check=True)
    return _shim


def ordinary(c):
    """Every kind of path once: the hot ones, those over several shards, blocking, scripts, streams. Returns what is wrong."""
    wrong = []
    def want(what, got, expected):
        if got != expected: wrong.append(f'{what}: {str(got)[:80]} instead of {str(expected)[:80]}')
    for size in (1, 16, 200, 4096, 65536, 1 << 20):
        value = bytes(97 + i % 23 for i in range(min(size, 5000))) * (size // min(size, 5000) + 1)
        value = value[:size]
        want(f'SET {size}', c('SET', f'v{size}', value), b'OK')
        want(f'GET {size}', c('GET', f'v{size}'), value)
    n = 2000
    want('SETs in a pipeline', set(c.many([('SET', f'k{i}', i) for i in range(n)])), {b'OK'})
    want('GETs in a pipeline', c.many([('GET', f'k{i}') for i in range(n)]), [str(i).encode() for i in range(n)])
    want('MSET', c('MSET', *[x for i in range(500) for x in (f'm{i}', i)]), b'OK')
    want('MGET', c('MGET', *[f'm{i}' for i in range(500)]), [str(i).encode() for i in range(500)])
    want('EXEC', c.many([('MULTI',), ('INCR', 'n'), ('INCR', 'k7'), ('EXEC',)])[-1], [1, 8])
    want('EVAL', c('EVAL', "return redis.call('INCRBY',KEYS[1],5)", 1, 'n'), 6)
    want('HSET', c('HSET', 'h', *[x for i in range(1000) for x in (f'f{i}', i)]), 1000)
    want('HGETALL', len(c('HGETALL', 'h')), 2000)
    want('ZADD', c('ZADD', 'z', *[x for i in range(1000) for x in (i, f'm{i}')]), 1000)
    want('ZRANGE', c('ZRANGE', 'z', 0, 1), [b'm0', b'm1'])
    want('RPUSH', c('RPUSH', 'l', *range(1000)), 1000)
    want('LRANGE', len(c('LRANGE', 'l', 0, -1)), 1000)
    want('BLPOP', c('BLPOP', 'l', 1), [b'l', b'0'])
    want('BLPOP in vain', c('BLPOP', 'nothing', '0.05'), None)
    c('XADD', 's', '*', 'a', 1)
    want('XLEN', c('XLEN', 's'), 1)
    want('PEXPIRE', c('PEXPIRE', 'k1', 40), 1)
    time.sleep(.06)
    want('GET after its time', c('GET', 'k1'), None)
    seen, cursor = 0, b'0'
    while True:
        cursor, keys = c('SCAN', cursor, 'COUNT', 500)
        seen += len(keys)
        if cursor == b'0': break
    want('SCAN', seen, c('DBSIZE'))
    want('KEYS', len(c('KEYS', '*')), c('DBSIZE'))
    want('FLUSHALL', c('FLUSHALL'), b'OK')
    want('DBSIZE', c('DBSIZE'), 0)
    return wrong


def check_rings(info, workers, wrong):
    # Even epoll has INFO records for both issuers. A boot fallback can
    # describe earlier allocation attempts, but cannot retain a live ring.
    native = info['net_io'] == 'uring'
    fallback = int(info['uring_boot_fallback'])
    expected = {f'uring_ring_{w}_{role}' for w in range(workers) for role in ('io', 'ex')}
    if {k for k in info if k.startswith('uring_ring_')} != expected:
        wrong.append('missing or unexpected ring records')
        return
    q = min(int(info['maxclients']), max(64, workers * 32))
    for key in sorted(expected):
        row = dict(field.split('=', 1) for field in info[key].split(','))
        if native:
            needed = workers + (3 if key.endswith('_ex') else 2 * q)
            request = 1 << (needed - 1).bit_length()
            ok = (int(row['requested_entries']) == request and 0 < int(row['allocated_entries']) <= request
                  and int(row['enabled']) and int(row['sq_cq_bytes']) > 0)
        else:
            ok = (row['fallback'] == ('epoll' if fallback else 'explicit') and row['fd'] == '-1'
                  and int(row['enabled']) == int(row['sq_cq_bytes']) == 0)
        if not ok:
            wrong.append(f'{key}: {info[key]}')
            return


def main():
    image = os.path.abspath(sys.argv[1])
    wanted = sys.argv[2:]
    unknown = set(wanted) - {m.name for m in MACHINES}
    if unknown: raise SystemExit(f'unknown machines: {sorted(unknown)}')
    real = cpus(os.environ['SRV']) if 'SRV' in os.environ else sorted(os.sched_getaffinity(0))
    port = int(os.environ.get('PORT', '29200'))
    work = os.environ.get('WORK') or tempfile.mkdtemp(prefix='machines-')
    args = os.environ.get('ARGS', '').split()
    failed = 0
    print(f'{"":4}{"workers":>8}{"shards":>7}{"ready":>7}{"empty":>8}{"after":>8}{"lane":>6}{"ring":>6}{"replies":>9}'
          f'{"views":>7}{"idle/s":>8}  ')
    for m in MACHINES:
        if wanted and m.name not in wanted: continue
        try:
            s = Server(image, m, port, real, work, args)
        except RuntimeError as error:
            failed += 1
            print(f'{m.name:4}{error}')
            continue
        try:
            empty, i = s.own(), s.info()
            workers = int(i['fused_threads'])
            masks = s.worker_masks()
            wrong = ordinary(s.client)
            s.follow()
            if not m.workers[0] <= workers <= m.workers[1]: wrong.append(f'{workers} workers, expected {m.workers}')
            local = '--read-local' in args and args[args.index('--read-local') + 1] == '1'
            if m.automatic and args in ([], ['--read-local', '1'], ['--read-local', '0']):
                if workers != m.automatic[local]:
                    wrong.append(f'memory fits {m.automatic[local]} workers, got {workers}')
            # Pinned, unless a quota or the memory leaves CPUs without a worker: then the kernel knows which are free.
            shared = m.quota and math.ceil(m.quota) < m.cpus or workers < min(m.cpus, 128)
            pinned = not shared and '--no-pin' not in args
            if (i['pin_threads'] == '1') != pinned: wrong.append(f'pin_threads:{i["pin_threads"]}')
            if len(masks) < workers or sum(len(mask) == 1 if pinned else mask == set(real) for mask in masks) < workers:
                wrong.append(f'worker affinity: {masks[:workers]}')
            if '--shards' not in args and int(i['shards']) != min(8 * workers, 256):
                wrong.append(f'shards:{i["shards"]}')
            if '--maxmemory' not in args and '--shards' not in args:
                expected = cache_room(m, workers) if local else 0
                if int(i.get('hash_view_limit', -1 if local else 0)) != expected:
                    wrong.append(f'hash views: {i.get("hash_view_limit")}, expected {expected}')
            check_rings(i, workers, wrong)
            # The program's own data, and what all workers together may take of the memory (src/core/worker_budget.h).
            most = 8 * MB + min(m.limit or m.memory, m.memory) // 24
            if empty > most and not m.silent: wrong.append(f'the empty server takes {empty // MB} MB of {(m.limit or m.memory) // MB}')
            # No commands while settling. Count running ticks as well as wakes so a spinning worker fails too.
            if settle(s.p.pid) is None: wrong.append('did not come to rest')
            switches = woken(s.p.pid, 3) / 3
            if switches: wrong.append(f'{switches:.1f} wakes or running ticks per second while idle')
            ring = re.search(r'allocated_entries=(\d+)', i.get('uring_ring_0_io', '')) or [0, '-']
            size = lambda n: f'{n / GB:.0f}G' if n >= 10 * GB else f'{n / MB:.0f}M' if n >= 10 * MB else f'{n / KB:.0f}K'
            print(f'{m.name:4}{workers:8}{i["shards"]:>7}{s.seconds:6.2f}s{size(empty):>8}{size(s.rss()):>8}{i["task_lane_slots"]:>6}'
                  f'{ring[1]:>6} {size(int(i["mem_client_replies_limit"])):>8}{size(int(i.get("hash_view_limit", 0))):>7}{switches:8.1f}  '
                  f'{m.what}', flush=True)
            for text in wrong: print(f'    FAIL {text}')
            failed += len(wrong)
        except (OSError, EOFError, RuntimeError, AssertionError) as error:
            failed += 1
            print(f'{m.name:4}FAIL {type(error).__name__}: {error}; log: {s.log.read_text()[-400:]}')
        finally:
            code = s.stop()
            if code not in (0, -signal.SIGTERM):
                failed += 1
                print(f'    FAIL ended with {code}')
    print(f'{failed} failed')
    if not os.environ.get('WORK'): shutil.rmtree(work, ignore_errors=True)
    return failed != 0


if __name__ == '__main__':
    sys.exit(main())
