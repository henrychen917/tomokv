#!/usr/bin/env python3
"""A log writer that pauses makes writers wait. It does not close the log (PERSIST.1).

The log has one writer, the last worker. While that worker runs a long script it takes no frame
from the others, and they go on writing. Each pass of an owner used to seal a frame for every
shard it had touched, and every frame was charged 147,624 bytes against a third of the memory that
was free at boot: 97,776 small SETs at 40 GB used the budget up, the log closed itself (`AOF
staging exceeds storage headroom`), and every later write was refused with MISCONF; under
`appendfsync always` the process ended.

Now a frame is charged what it holds, the frame of a shard stays open while the channel has no
room, the budget is what the machine has at the time, and an owner that finds the budget used up
behind a full channel takes no new work until the writer has taken frames and woken it.

Arms:
  pause   the budget of the machine; the writer worker is busy for --pause seconds. No reply is an
          error, the log stays open, a restart has every acknowledged value.
  budget  a machine with 3 MB of free memory (TOMO_STORAGE_ROOM, honoured only with
          --enable-debug-command), a third of it for the log, so the wait itself is met: the clients of the other workers
          stop getting replies while the writer is away and get all of them afterwards, a PING on
          a waiting worker is answered at once, and no waiting thread burns a core.
  slow    a device of 10 MB/s (persist13_slowdisk.c, syscall engine) and 96 MB of free memory, with
          values of 16 bytes, and of 1 MB: the clients go at the pace of the device, all of them,
          and memory does not grow beyond the budget and what was under way."""
import argparse
from pathlib import Path
import subprocess
import sys
import time
import traceback

import _lib
from persist13_lib import LEGS, Busy, Load, Run, Server, restart_holds


def arm(run, label, extra, pause, env, values, expect_wait):
    args = ['--appendonly', 'yes', '--appendfsync', 'no', '--key-lb', '0', '--client-lb', '0',
            '--busy-reply-threshold', '600000'] + extra
    factory = lambda: Server(run, label, args, env=env)
    with factory() as server:
        table = server.owners()
        writer = max(table)
        monitor = server.on(0)
        busy = Busy(server, next(iter(table[writer].values()))[0], pause)
        loads = []
        for owner in sorted(table):
            if owner == writer:
                continue
            for slot, conn in enumerate(server.on(owner, timeout=pause * 20 + 120, count=2)):
                loads.append(Load(conn, table[owner], slot, 2, values))
        probe = server.on(0, timeout=pause * 20 + 120)
        busy.start()
        begin = time.monotonic()
        for load in loads:
            load.start()
        # In the middle of the pause: who answers, and who burns a core.
        time.sleep(pause * .45)
        before = server.cpu_ticks()
        ping_at = time.monotonic()
        pong = probe.cmd('PING')
        ping = time.monotonic() - ping_at
        time.sleep(max(.5 - ping, .05))
        after = server.cpu_ticks()
        window = time.monotonic() - ping_at
        still_busy = busy.running()
        spinning = sorted(t for t in after if after[t] - before.get(t, 0) > 50 * window)
        held = busy.join()
        end = time.monotonic()
        time.sleep(1.0)  # what waited is answered now, and the loop goes on
        for load in loads:
            load.stop.set()
        for load in loads:
            load.join(timeout=60)
        errors = [e for load in loads for e in load.errors]
        text = server.text()
        status = _lib.info(monitor, 'persistence').get('aof_last_write_status')
        oks = sum(load.ok for load in loads)
        print('%s: writer t%d busy %.2f s, %d SETs acknowledged, %d error replies, ping %.3f s, '
              'threads above half a core: %d, gaps %s' %
              (label, writer, held or -1, oks, len(errors), ping, len(spinning),
               ['%.2f' % load.gap(begin, end) for load in loads]), flush=True)
        run.check(label + ': the script kept the writer busy through the probe', still_busy and
                  held is not None and held >= pause * .6, True)
        run.check(label + ': no write was refused or left uncertain', errors[:3], [])
        run.check(label + ': no load connection died', [load.dead for load in loads if load.dead], [])
        run.check(label + ': the log did not close itself',
                  [line for line in text.splitlines() if 'AOF error' in line or 'refused post' in line], [])
        run.check(label + ': INFO reports the log healthy', status, 'ok')
        run.check(label + ': every load connection is served again after the pause',
                  min(load.since(end) for load in loads), lambda n: n > 0)
        run.check(label + ': PING on a worker whose writers wait is answered at once',
                  (pong, ping < .2), (b'PONG', True))
        if expect_wait:
            # Behind the budget nobody gets a reply until the writer is back. The first replies
            # leave before the budget is reached, hence the factor.
            run.check(label + ': the writers of every worker waited for the log',
                      min(load.gap(begin, end) for load in loads), lambda gap: gap >= held * .5)
            run.check(label + ': at most the busy writer uses more than half a core meanwhile',
                      len(spinning), lambda n: n <= 1)
        monitor.close()
        probe.close()
        for load in loads:
            load.conn.close()
        code = server.stop()
        run.check(label + ': clean stop', code, 0)
    restart_holds(lambda: Server(run, label, args, env=env), loads, run, label)


RATE, BUDGET = 10e6, 32 << 20


def slow(run, label, extra, size, seconds):
    shim = run.path / 'slowdisk.so'
    if not shim.exists():
        subprocess.run(['cc', '-O1', '-shared', '-fPIC', '-o', shim,
                        Path(__file__).with_name('persist13_slowdisk.c')], check=True)
    args = ['--appendonly', 'yes', '--appendfsync', 'no', '--key-lb', '0', '--client-lb', '0'] + extra
    env = {'LD_PRELOAD': str(shim), 'PERSIST13_RATE': str(RATE), 'TOMO_STORAGE_ROOM': str(3 * BUDGET)}
    with Server(run, label, args, env=env) as server:
        table = server.owners(candidates=2000)
        monitor = server.on(0, timeout=60)
        # The writer's own worker is left out: with this engine it sits in the write itself.
        # Few keys, so that memory grows for the log only; one long value at a time.
        loads = [Load(conn, {sid: keys[:4] for sid, keys in list(table[owner].items())[:1 if size > 65536 else None]},
                      slot, 2, size)
                 for owner in sorted(table) if owner != max(table)
                 for slot, conn in enumerate(server.on(owner, timeout=seconds * 20, count=2))]
        empty, begin = server.rss(), time.monotonic()
        for load in loads: load.start()
        # The budget fills at the speed of memory. Look at the time after that.
        time.sleep(seconds / 3)
        settled, peaks = time.monotonic(), []
        while time.monotonic() < begin + seconds:
            peaks.append(server.rss())
            time.sleep(.05)
        end = time.monotonic()
        for load in loads: load.stop.set()
        for load in loads: load.join(timeout=120)
        record = size + 40 + 6  # header and a key of this test; a value has its counters in front
        pipelines = [sum(1 for t in load.done if settled <= t <= end) for load in loads]
        pace = sum(n * len(load.shards) for n, load in zip(pipelines, loads)) * record / (end - settled)
        gap = max(load.gap(begin, end) for load in loads)
        errors = [e for load in loads for e in load.errors]
        p = _lib.info(monitor, 'persistence')
        print('%s: %d SETs of %d bytes in %.0f s; behind the budget %.1f MB/s are acknowledged; pipelines per '
              'connection %d..%d; longest wait %.2f s; memory %d MB before, at most %d MB' %
              (label, sum(load.ok for load in loads), size, end - begin, pace / 1e6, min(pipelines),
               max(pipelines), gap, empty >> 20, max(peaks) >> 20), flush=True)
        run.check(label + ': no write was refused or left uncertain',
                  (errors[:3], [load.dead for load in loads if load.dead]), ([], []))
        run.check(label + ': the log is open', (p['aof_enabled'], p['aof_last_write_status']), ('1', 'ok'))
        run.check(label + ': clients go at the pace of the device (MB/s)', round(pace / 1e6, 1),
                  lambda rate: .6 * RATE / 1e6 <= rate <= 1.5 * RATE / 1e6)
        run.check(label + ': nobody is passed for ever (pipelines per connection)', sorted(pipelines),
                  lambda n: n[0] > 0 and n[-1] <= 2 * n[0] + 2)
        # The values and the queries on their way, the budget, and as much again for what the allocator keeps.
        # Writers that nobody holds would add hundreds of MB a second.
        values = sum(min(len(keys), 2) for load in loads for keys in load.shards.values()) * size
        run.check(label + ': memory stays within the budget and what is under way', (max(peaks) - empty) >> 20,
                  lambda grown: grown < (2 * values + 3 * BUDGET) >> 20)
        monitor.close()
        for load in loads: load.conn.close()
        # The clean stop writes what is staged, at the pace of the device.
        run.check(label + ': clean stop', server.stop(), 0)
    restart_holds(lambda: Server(run, label, args), loads, run, label)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--pause', type=float, default=10.0, help='seconds the writer worker is busy')
    p.add_argument('--legs', default=','.join(LEGS))
    p.add_argument('--arms', default='pause,budget,slow')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args)
    for leg in args.legs.split(','):
        for name in args.arms.split(','):
            label = '%s-%s' % (leg, name)
            # The whole pause on the two IO engines; the wait itself on every engine.
            if name == 'pause' and leg not in ('uring', 'epoll') or name == 'slow' and leg != 'epoll':
                continue
            try:
                if name == 'slow':
                    slow(run, label + '-16', LEGS[leg], 16, 9.0)
                    slow(run, label + '-1M', LEGS[leg], 1 << 20, 15.0)
                elif name == 'pause':
                    arm(run, label, LEGS[leg], args.pause, None, 16, False)
                else:
                    # 1 KiB values: the third of 3 MiB is met within the first hundredth of a
                    # second. The strict engine holds every write reply for the log anyway.
                    arm(run, label, LEGS[leg], 3.0, {'TOMO_STORAGE_ROOM': str(3 << 20)}, 1024, True)
            except Exception:
                traceback.print_exc()
                run.check(label + ': completed', False, True)
    return bool(run.finish('persist13_room'))


if __name__ == '__main__':
    sys.exit(main())
