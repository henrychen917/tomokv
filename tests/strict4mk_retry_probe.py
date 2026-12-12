#!/usr/bin/env python3
"""Functional retry-count probe (not a throughput measurement): boot one strict
server, run a short pipelined MGET:MSET 1:1 load with 8 keys per command, read
INFO counters. Server on the given cores, memtier on the given client cores."""
import argparse, json, os, re, socket, subprocess, sys, time
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
from strict_boot import launch

def info(port):
    s = socket.create_connection(('127.0.0.1', port)); s.sendall(b'*1\r\n$4\r\nINFO\r\n')
    data = b''
    while True:
        chunk = s.recv(1 << 20); data += chunk
        m = re.match(rb'\$(\d+)\r\n', data)
        if m and len(data) >= m.end() + int(m.group(1)) + 2: break
    s.close(); text = data.decode(errors='replace')
    return dict(re.findall(r'^([a-z0-9_]+):([^\r\n]*)', text, re.M))

p = argparse.ArgumentParser()
p.add_argument('--binary', required=True); p.add_argument('--output', required=True)
p.add_argument('--cores', default='0-15'); p.add_argument('--client-cores', default='136-151')
p.add_argument('--port', type=int, default=22100); p.add_argument('--seconds', type=int, default=5)
p.add_argument('--read-local', type=int, default=0)
a = p.parse_args(); out = Path(a.output); out.mkdir(parents=True, exist_ok=True)
args = ['--port', a.port, '--shards', 16, '--thread-mode', '1s', '--strict-order', 1, '--atomic', 1,
        '--read-local', a.read_local, '--reorder', 0, '--net-io', 'epoll', '--net-incoming-cpu', 0,
        '--key-lb', 0, '--client-lb', 0, '--save', '']
keys8 = ' '.join(['__key__'] * 8)
kv8 = ' '.join(['__key__ __data__'] * 8)
with launch(Path(a.binary).resolve(), args, a.cores, out, a.port) as proc:
    before = info(a.port)
    cmd = ['taskset', '-c', a.client_cores, 'memtier_benchmark', '-s', '127.0.0.1', '-p', str(a.port),
           '--protocol=redis', '-t', '4', '-c', '16', '--pipeline=16', '--test-time', str(a.seconds),
           '--key-maximum=1000000', '-d', '16', '--hide-histogram',
           '--command=MGET ' + keys8, '--command-ratio=1', '--command-key-pattern=R',
           '--command=MSET ' + kv8, '--command-ratio=1', '--command-key-pattern=R']
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=a.seconds + 120)
    (out / 'memtier.log').write_text(r.stdout + r.stderr)
    after = info(a.port)
    keys = [k for k in after if k.startswith('strict_mkread') or k.startswith('atomic_txn_') or k.startswith('cmdstat_mget') or k.startswith('cmdstat_mset')]
    stats = {k: after.get(k) for k in sorted(set(keys))}
    m = re.search(r'cmdstat_mget:calls=(\d+)', '\n'.join(f'{k}:{v}' for k, v in after.items()))
    result = dict(binary=str(Path(a.binary).resolve()), memtier_rc=r.returncode, counters=stats)
    (out / 'result.json').write_text(json.dumps(result, indent=1) + '\n'); print(json.dumps(result, indent=1))
