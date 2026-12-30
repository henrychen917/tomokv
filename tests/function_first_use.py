#!/usr/bin/env python3
"""A library that FUNCTION LOAD accepted can be called on every worker.

A worker runs the body of a library when one of its functions is first called there. That run had
LOAD's deadline of 500 ms again, measured on the worker: a body that had loaded in most of that
time answered `Error materializing library ...: ERR FUNCTION LOAD timeout` wherever the worker was
slower than the thread that loaded it, and went on answering it for a pause that doubled.

The test loads a body that takes about two thirds of the deadline on an idle server. Then it
keeps every CPU of the server busy with a process of its own, so that a worker gets half of its
CPU, and calls the function on a key of each worker. Every first call must answer the function's
result, as Redis does (it runs the body once, at LOAD). A body that does not end still fails
FUNCTION LOAD with the timeout: the deadline of LOAD itself stands."""
import argparse
import itertools
import os
from pathlib import Path
import subprocess
import sys
import threading
import time
import traceback

from authfix import Run, Server, is_error

ENDLESS = "#!lua name=endless\nwhile true do end"
TIMEOUT = 'ERR Error registering functions: ERR FUNCTION LOAD timeout'


def body(name, iterations):
    return (f"#!lua name={name}\nlocal x = 0\nfor i = 1, {iterations} do x = x + i % 7 end\n"
            f"redis.register_function('{name}_incr', function(keys, args) return redis.call('incr', keys[1]) end)\n")


def cpus(spec):
    for part in spec.split(','):
        low, _, high = part.partition('-')
        yield from range(int(low), int(high or low) + 1)


def iterations_for(c, seconds):
    """Iterations of the body's loop that take `seconds` on an idle worker."""
    count = 2_000_000
    began = time.monotonic()
    assert isinstance(c.cmd('EVAL', f'local x = 0 for i = 1, {count} do x = x + i % 7 end return x', 0), int)
    return int(count * seconds / max(time.monotonic() - began, 1e-3))


def keys_of_workers(c):
    """One key on a shard of each worker that owns shards."""
    names = [f'ffu:{i}' for i in range(512)]
    by_owner = {}
    for name, (shard, owner) in zip(names, c.cmd('DEBUG', 'SHARDS', *names)):
        by_owner.setdefault(owner, name)
    return [by_owner[owner] for owner in sorted(by_owner)]


def first_calls(server, name, keys):
    replies = [None] * len(keys)

    def call(i):
        with server.client() as c:
            c.sock.settimeout(30)
            replies[i] = c.cmd('FCALL', f'{name}_incr', 1, keys[i])
    threads = [threading.Thread(target=call, args=(i,)) for i in range(len(keys))]
    for t in threads: t.start()
    for t in threads: t.join(60)
    return replies


def probe(run, label, extra, cores):
    with Server(run, label, '1s', extra=extra + ['--enable-debug-command', 'yes']) as server, server.client() as c:
        c.sock.settimeout(30)
        candidate = not run.oracle
        keys = keys_of_workers(c) if candidate else [f'ffu:{i}' for i in range(4)]
        if candidate:
            run.check(f'{label}: keys on at least two workers', len(keys) >= min(2, len(set(cpus(cores)))), True)
        # About two thirds of LOAD's deadline when nothing else runs.
        source = body('slow', iterations_for(c, 0.33))
        began = time.monotonic()
        run.check(f'{label}: the library loads', c.cmd('FUNCTION', 'LOAD', source), b'slow')
        loaded = time.monotonic() - began
        burners = [subprocess.Popen(['taskset', '-c', str(cpu), sys.executable, '-c', 'while True: pass'])
                   for cpu in sorted(set(cpus(cores)))] if candidate else []
        try:
            time.sleep(.2)
            began = time.monotonic()
            first = first_calls(server, 'slow', keys)
            took = time.monotonic() - began
        finally:
            for burner in burners: burner.kill()
            for burner in burners: burner.wait()
        print(f'{label}: LOAD {loaded:.3f} s, first calls on {len(keys)} workers {took:.3f} s: {first}', flush=True)
        run.check(f'{label}: every first call answers the function', first, [1] * len(keys))
        run.check(f'{label}: and so does the second', [c.cmd('FCALL', 'slow_incr', 1, k) for k in keys], [2] * len(keys))
        run.check(f'{label}: a body without an end still fails LOAD', c.cmd('FUNCTION', 'LOAD', ENDLESS),
                  lambda v: is_error(v, TIMEOUT))
        run.check(f'{label}: and enters nothing', c.cmd('FCALL', 'endless', 0), lambda v: is_error(v, 'ERR Function not found'))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    failures = 0
    for binary, oracle in [(args.oracle, True), (args.binary, False)]:
        run = Run(args, binary, oracle)
        legs = [None] if oracle else itertools.product(('uring', 'epoll'), (0, 1), (1, 16))
        for leg in legs:
            if oracle:
                label, extra = 'redis', []
            else:
                engine, strict, databases = leg
                args.databases = databases
                label = f'{engine}-strict{strict}-db{databases}'
                extra = ['--net-io', engine, '--strict-order', str(strict)]
            try:
                probe(run, label, extra, args.cores)
            except Exception:
                traceback.print_exc()
                run.check(label + ': completed every case', False, True)
        failures += run.finish()
    print(f'function_first_use: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
