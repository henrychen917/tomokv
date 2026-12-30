#!/usr/bin/env python3
"""snapstall12 (int4v open item O8, chaos11): a background save must not wait for an
unpublished EXEC.

An EXEC is admitted on its IO thread, then publication refuses it because this IO's read-cut window
is full (eight cross-owner reads in flight) or an owner inbox is full. It waits unpublished, its
frame held back. A save (SAVE, BGSAVE, BGREWRITEAOF) then arms the snapshot barrier and its cut
drain waits for every open snapshot apply window. Before the fix the EXEC's window opened at
admission, and the frame that could publish (and later close) it is held back while the barrier
is armed: the drain could never finish. With snapstall11's drain bound the save fails after 10 s
("snapshot cut could not drain 1 in-flight atomic group(s)"); without it (the 1.1 release, v1.0)
the save never returns and every new atomic command on every IO waits behind it.

Each leg boots a fresh server and, through DEBUG IO-THREAD, places a reader R and the EXEC client E
on one IO thread (the saver S anywhere). DEBUG SHARDS picks two keys on two owners.
  1. DEBUG ATOMIC-FANOUT-DEFER parks eight pipelined cross-owner MGETs on R.
  2. E sends MULTI; GET k1; GET k2; EXEC. In default order the MGET batch fills the
     worker window. Require the EXEC to join the line and stay unpublished.
  3. S sends the save command.
A leg PASSES iff all hold:
  * the save replies its success text within --max-seconds and then completes with status ok;
  * the server log has no "could not drain";
  * every MGET and the EXEC answer the seeded values, and the server exits 0 on SIGTERM.
No leg is retried: each one is a verdict.

Strict readers keep their separate cut slots and can finish optimistically.
The serverless schedule forces a cut refusal independently of the live placement.
"""
import argparse
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _lib import Conn, RespError, encode, info, topology, wait_ready  # noqa: E402
from _gate_process import stop_process  # noqa: E402

SAVES = {
    'BGSAVE': (b'Background saving started', 'rdb_bgsave_in_progress', 'rdb_last_bgsave_status'),
    'SAVE': (b'OK', 'rdb_bgsave_in_progress', 'rdb_last_bgsave_status'),
    'BGREWRITEAOF': (b'Background append only file rewriting started', 'aof_rewrite_in_progress',
                     'aof_last_bgrewrite_status'),
}
READS = 8  # one pipeline, also the number of cut slots in strict order


def boot(a, label, atomic, databases, strict):
    out = a.output
    out.mkdir(parents=True, exist_ok=True)
    listening = subprocess.check_output(['ss', '-H', '-ltn', f'sport = :{a.port}'], text=True).strip()
    if listening:
        raise AssertionError(f'port {a.port} is already listening: {listening}')
    data = out / label
    data.mkdir(parents=True, exist_ok=True)
    argv = ['taskset', '-c', a.cores, str(a.binary.resolve()), '--bind', '127.0.0.1',
            '--port', str(a.port), '--save', '', '--appendonly', 'no', '--dir', str(data.resolve()),
            '--databases', str(databases), '--enable-debug-command', 'yes',
            '--thread-mode', a.mode, '--atomic', str(atomic), '--shards', '16', *(['--strict-order', '1'] if strict else [])]
    (out / f'{label}-argv.json').write_text(json.dumps(argv) + '\n')
    log_path = out / f'{label}-server.log'
    log = log_path.open('w')
    process = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT,
                               env=dict(os.environ, LC_ALL='C'))
    return process, log, log_path


def io_thread(conn):
    reply = conn.must('DEBUG', 'IO-THREAD')
    if not isinstance(reply, int):
        raise AssertionError(f'DEBUG IO-THREAD returned {reply!r}')
    return reply


def two_owner_keys(admin, prefix):
    names = [f'{prefix}:{i}' for i in range(128)]
    chosen = {}
    for name, (sid, owner) in zip(names, admin.must('DEBUG', 'SHARDS', *names)):
        chosen.setdefault(owner, (name, sid))
        if len(chosen) == 2:
            return [chosen[o][0] for o in sorted(chosen)]
    raise AssertionError(f'{prefix}: no two keys on two owners')


def leg(a, atomic, databases, save, strict):
    label = f'{a.mode}-a{atomic}-db{databases}-{save.lower()}' + ('-strict' if strict else '')
    result = dict(label=label, mode=a.mode, atomic=atomic, databases=databases, save=save,
                  passed=False, reasons=[])
    want_reply, progress_field, status_field = SAVES[save]
    process, log, log_path = boot(a, label, atomic, databases, strict)
    conns = []
    try:
        admin = wait_ready('127.0.0.1', a.port, process=process, timeout=60)
        conns.append(admin)
        server = info(admin, 'server')
        if server.get('thread_mode') != a.mode or server.get('atomic') != str(atomic):
            raise AssertionError(f"INFO server thread_mode={server.get('thread_mode')!r} "
                                 f"atomic={server.get('atomic')!r}")
        roles = topology(admin).roles
        ios = sorted(t for t, role in roles.items() if role == ('fused'))
        by_thread, pair = {}, None
        for _ in range(64 * max(1, len(ios))):
            conn = Conn('127.0.0.1', a.port, timeout=60)
            conns.append(conn)
            owner = io_thread(conn)
            by_thread.setdefault(owner, []).append(conn)
            if len(by_thread[owner]) == 2:
                pair = (owner, *by_thread[owner])
                break
        if not pair:
            raise AssertionError(f'no two connections on one IO thread (IO threads {ios})')
        io, reader, client = pair
        saver = admin
        k1, k2 = two_owner_keys(admin, f'snapstall12:{label}')
        admin.must('SET', k1, 'v1')
        admin.must('SET', k2, 'v2')
        result.update(io_thread=io, saver_io_thread=io_thread(saver), keys=[k1, k2])
        if not strict:
            # Without a first round trip, patience grants the EXEC room immediately.
            # Time a shorter read on this worker before holding the pipeline.
            admin.must('DEBUG', 'ATOMIC-FANOUT-DEFER', str(int(a.defer * 1e6 / 4)))
            assert reader.must('MGET', k1, k2) == [b'v1', b'v2']
            admin.must('DEBUG', 'ATOMIC-FANOUT-DEFER', '0')
        before = info(admin, 'everything')
        if 'atomic_cut_window_refusals' not in before:
            raise AssertionError('INFO has no atomic_cut_window_refusals')
        # 1. Hold the reads across the save.
        admin.must('DEBUG', 'ATOMIC-FANOUT-DEFER', str(int(a.defer * 1e6)))
        reader.raw(b''.join(encode('MGET', k1, k2) for _ in range(READS)))
        time.sleep(.2)
        admin.must('DEBUG', 'ATOMIC-FANOUT-DEFER', '0')
        # 2. Try to place the read-only cross-owner EXEC beside the held batch.
        client.raw(encode('MULTI') + encode('GET', k1) + encode('GET', k2) + encode('EXEC'))
        heads = [client.read() for _ in range(3)]
        if heads != [b'OK', b'QUEUED', b'QUEUED']:
            raise AssertionError(f'MULTI/GET/GET replied {heads!r}')
        time.sleep(.2)
        mid = info(admin, 'everything')
        refusals = int(mid['atomic_cut_window_refusals']) - int(before['atomic_cut_window_refusals'])
        inflight = int(mid.get('atomic_inflight', -1))
        client.sock.settimeout(0)
        try:
            early = client.sock.recv(1, socket.MSG_PEEK)
        except BlockingIOError:
            early = None
        client.sock.settimeout(60)
        result.update(cut_window_refusals=refusals, atomic_inflight_before_save=inflight,
                      exec_replied_before_save=bool(early))
        if not strict:
            held = dict(pair.split('=') for pair in mid[f'multikey_window_thread_{io}'].split(','))
            stalls = int(mid['atomic_window_stalls']) - int(before['atomic_window_stalls'])
            joins = int(mid['io_capacity_waits']) - int(before['io_capacity_waits'])
            result.update(open_reads=int(held['open_reads']), window_stalls=stalls, joins=joins)
            if (int(held['open_reads']) != READS or not (stalls and joins) or
                    refusals or inflight or early is not None):
                raise AssertionError(f'EXEC did not wait solely for the MGET batch: {result!r}')
        # 3. The save.
        saver.sock.settimeout(a.timeout)
        started = time.monotonic()
        saver.send(save)
        try:
            reply = saver.read()
        except (socket.timeout, TimeoutError, OSError) as error:
            reply = f'no reply within {a.timeout} s ({error!r})'
        took = time.monotonic() - started
        saver.sock.settimeout(60)
        result.update(save_reply=reply.decode() if isinstance(reply, bytes) else repr(reply),
                      save_seconds=round(took, 3))
        if reply != want_reply:
            result['reasons'].append(f'{save} replied {result["save_reply"]!r} after {took:.2f} s')
        elif took > a.max_seconds:
            result['reasons'].append(f'{save} took {took:.2f} s > {a.max_seconds} s')
        if isinstance(reply, bytes) or isinstance(reply, RespError):
            deadline = time.monotonic() + 30
            persistence = info(admin, 'persistence')
            while persistence.get(progress_field) != '0' and time.monotonic() < deadline:
                time.sleep(.05)
                persistence = info(admin, 'persistence')
            result['status'] = persistence.get(status_field)
            if reply == want_reply and persistence.get(status_field) != 'ok':
                result['reasons'].append(f'{status_field}={persistence.get(status_field)!r}')
            # 4. Every command answers the seeded values.
            reader.sock.settimeout(30)
            client.sock.settimeout(30)
            mgets = [reader.read() for _ in range(READS)]
            exec_reply = client.read()
            result.update(mget_ok=all(m == [b'v1', b'v2'] for m in mgets), exec_reply=repr(exec_reply))
            if not result['mget_ok']:
                result['reasons'].append(f'MGET replies {mgets!r}')
            if exec_reply != [b'v1', b'v2']:
                result['reasons'].append(f'EXEC replied {exec_reply!r}')
        drain_logged = 'could not drain' in log_path.read_text(errors='replace')
        result['drain_failure_logged'] = drain_logged
        if drain_logged:
            result['reasons'].append('server log: snapshot cut could not drain')
    except BaseException as error:
        result['reasons'].append(f'error: {error!r}')
    finally:
        for conn in conns:
            conn.close()
        forced = stop_process(process)
        log.close()
        result['server_exit'] = dict(rc=process.returncode, forced=forced)
        if forced or process.returncode != 0:
            result['reasons'].append(f'server exit rc={process.returncode} forced={forced}')
    result['passed'] = not result['reasons']
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', type=Path, required=True)
    p.add_argument('--cores', required=True, help='server CPUs')
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--mode', choices=('1s',), required=True)
    p.add_argument('--defer', type=float, default=1.5, help='seconds the eight reads hold their cuts')
    p.add_argument('--max-seconds', type=float, default=3.0)
    p.add_argument('--timeout', type=float, default=15.0, help='save reply deadline')
    p.add_argument('--output', type=Path, required=True)
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=True)
    os.environ['LC_ALL'] = 'C'
    plan = [(0, 1, 'BGSAVE', False), (1, 16, 'BGREWRITEAOF', False), (1, 1, 'SAVE', True), (1, 16, 'BGSAVE', True), (1, 16, 'BGREWRITEAOF', True)]
    legs = []
    for atomic, databases, save, strict in plan:
        row = leg(a, atomic, databases, save, strict)
        legs.append(row)
        print(json.dumps({k: row.get(k) for k in (
            'label', 'passed', 'cut_window_refusals', 'open_reads', 'window_stalls', 'joins',
            'atomic_inflight_before_save', 'save_reply',
            'save_seconds', 'status', 'exec_reply', 'reasons')}), flush=True)
    passed = bool(legs) and all(row['passed'] for row in legs)
    document = dict(mode=a.mode, binary=str(a.binary), defer=a.defer,
                    max_seconds=a.max_seconds, passed=passed, legs=legs)
    (a.output / 'result.json').write_text(json.dumps(document, indent=2) + '\n')
    print(json.dumps(dict(mode=a.mode, passed=passed,
                          failed=[row['label'] for row in legs if not row['passed']])), flush=True)
    return 0 if passed else 1


if __name__ == '__main__':
    sys.exit(main())
