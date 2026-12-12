#!/usr/bin/env python3
"""splitout boot contract: tomokv is fused (1s) only; split mode (2s) and FLIP live in tomokv-split.

  tomokv:        refuses --thread-mode 2s|split and --flip-auto 1 (command line and configuration
                 file, with or without strict order) with a message naming tomokv-split; accepts
                 --thread-mode 1s|fused and --flip-auto 0 as no-ops; boots fused by default; INFO
                 carries none of the FLIP maneuver or split fields (the fused boot's FLIP witnesses
                 stay); FLIP replies with the refusal.
  tomokv-split:  boots split mode by default and on request; FLIP (manual and automatic) works;
                 refuses strict order (fused-only, in tomokv).
  build:         make install installs tomokv only; tomokv-split is not part of `make all`.

Every server is LC_ALL=C, pinned to --cores, and stopped by the PID Popen returned.

  python3 tests/splitout_boot.py --binary TOMOKV --split-binary TOMOKV_SPLIT --output DIR \
      [--cores 0-7] [--port 22100] [--case default|split|build|all]
"""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import _lib  # noqa: E402

# Compiled out of tomokv. The fused boot's FLIP witnesses stay (flip_auto:0,
# flip_fingerprint_window:0, flip_available:0, the "unavailable" Flipctl section).
FIELDS = ('flip_target_io', 'flip_target_ex', 'io_threads', 'ex_threads', 'flip_completed',
          'flip_refused', 'flip_clients_transferred', 'split_drains_bounded', 'split_drain_max_tasks',
          'lb_flip_bucket_weight_spread_before')
WITNESSES = {'flip_auto': '0', 'flip_fingerprint_window': '0', 'flip_available': '0',
             'flip_unavailable_reason': 'threads_are_fused'}
SPLIT_REFUSAL = 'live in the tomokv-split test build'


def run(binary, args, cores, cwd, timeout=30):
    command = ['taskset', '-c', cores, str(binary), *map(str, args)]
    result = subprocess.run(command, cwd=cwd, env={**os.environ, 'LC_ALL': 'C'}, text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
    return command, result


def refuse(binary, args, cores, cwd, expected):
    command, result = run(binary, args, cores, cwd)
    assert result.returncode == 1, (command, result.returncode, result.stdout[-2000:])
    assert expected in result.stdout, (command, expected, result.stdout[-2000:])
    return dict(argv=command, returncode=result.returncode, expected=expected)


class Server:
    def __init__(self, binary, args, cores, port, cwd):
        self.port = port
        self.log = open(Path(cwd) / f'server-{port}-{time.monotonic_ns()}.log', 'w')
        data = tempfile.mkdtemp(prefix='data.', dir=cwd)
        self.argv = ['taskset', '-c', cores, str(binary), '--port', str(port), '--bind', '127.0.0.1',
                     '--save', '', '--dir', data, *map(str, args)]
        self.proc = subprocess.Popen(self.argv, cwd=cwd, env={**os.environ, 'LC_ALL': 'C'},
                                     stdout=self.log, stderr=subprocess.STDOUT)
        deadline = time.monotonic() + 30
        while True:
            assert self.proc.poll() is None, ('server exited before it listened', self.argv)
            try:
                self.conn = _lib.Conn('127.0.0.1', port)
                break
            except OSError:
                assert time.monotonic() < deadline, ('server never listened', self.argv)
                time.sleep(0.1)

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        try:
            self.conn.close()
        except Exception:
            pass
        if self.proc.poll() is None:
            self.proc.terminate()  # by the PID Popen returned
            try:
                self.proc.wait(timeout=30)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self.log.close()


def info(conn, section=None):
    return _lib.info(conn, section) if section else _lib.info(conn)


def default_case(binary, cores, port, out):
    rows = []
    conf = out / 'conf'
    conf.mkdir(exist_ok=True)
    refusals = [
        (['--thread-mode', '2s'], '--thread-mode 2s is unavailable: tomokv is fused (1s) only; '
         'split mode (2s) and FLIP live in the tomokv-split test build'),
        (['--thread-mode', 'split'], '--thread-mode split is unavailable: tomokv is fused (1s) only'),
        (['--flip-auto', '1'], '--flip-auto 1 is unavailable: tomokv is fused (1s) only; FLIP and '
         'split mode (2s) live in the tomokv-split test build'),
        (['--thread-mode', '2s', '--ratio', '6:2', '--flip-auto', '1'], SPLIT_REFUSAL),
        (['--strict-order', '1', '--atomic', '1', '--thread-mode', '2s'], SPLIT_REFUSAL),
        (['--thread-mode', '1s', '--flip-auto', '1'], SPLIT_REFUSAL),
    ]
    for args, expected in refusals:
        rows.append(dict(case='refuse-cli', **refuse(binary, ['--port', port, *args], cores, out, expected)))
    for text, expected in (('thread-mode 2s\n', '--thread-mode 2s is unavailable'),
                           ('thread-mode split\n', '--thread-mode split is unavailable'),
                           ('flip-auto 1\n', '--flip-auto 1 is unavailable')):
        path = conf / f'refuse-{len(rows)}.conf'
        path.write_text(text)
        rows.append(dict(case='refuse-conf', **refuse(binary, [str(path), '--port', port], cores, out,
                                                      expected)))
    accepted = conf / 'accepted.conf'
    accepted.write_text('thread-mode fused\nflip-auto 0\n')
    for label, args in (('default', []), ('cli-off-values', ['--thread-mode', '1s', '--flip-auto', '0']),
                        ('conf-off-values', [str(accepted)]),
                        ('fused-alias', ['--thread-mode', 'fused', '--flip-auto', '0'])):
        config_file = args[:1] if args and not args[0].startswith('--') else []
        rest = args[len(config_file):]
        with Server(binary, [*rest], cores, port, out) if not config_file else \
                ServerConf(binary, config_file[0], cores, port, out) as server:
            server_info = info(server.conn)
            assert server_info.get('thread_mode') == '1s', server_info.get('thread_mode')
            leaked = [field for field in FIELDS if field in server_info]
            assert not leaked, ('split/FLIP INFO fields in tomokv', leaked)
            witnesses = {k: server_info.get(k) for k in WITNESSES}
            assert witnesses == WITNESSES, ('fused FLIP witnesses changed', witnesses)
            flipctl = info(server.conn, 'FLIPCTL')
            assert flipctl.get('flipctl_state') == 'unavailable' and 'flipctl_triggers' not in flipctl, flipctl
            reply = server.conn.cmd('FLIP')
            assert isinstance(reply, _lib.RespError) and SPLIT_REFUSAL.encode() in reply.message, reply
            reply = server.conn.cmd('FLIP', '6', '2')
            assert isinstance(reply, _lib.RespError) and SPLIT_REFUSAL.encode() in reply.message, reply
            assert server.conn.must('CONFIG', 'GET', 'thread-mode') == [b'thread-mode', b'1s']
            assert server.conn.must('CONFIG', 'GET', 'flip-auto') == [b'flip-auto', b'0']
            assert server.conn.must('SET', 'splitout', 'fused') == b'OK'
            assert server.conn.must('GET', 'splitout') == b'fused'
            rows.append(dict(case='accept', label=label, argv=server.argv, thread_mode='1s',
                             flip_fields_absent=list(FIELDS), fused_witnesses=WITNESSES,
                             flipctl_state='unavailable', flip_reply='refusal naming tomokv-split'))
    command, result = run(binary, ['--help'], cores, out)
    assert result.returncode == 0 and 'tomokv-split' in result.stdout, result.stdout[-2000:]
    rows.append(dict(case='help', argv=command, mentions='tomokv-split'))
    return rows


class ServerConf(Server):
    def __init__(self, binary, conf, cores, port, cwd):
        self.port = port
        self.log = open(Path(cwd) / f'server-{port}-{time.monotonic_ns()}.log', 'w')
        data = tempfile.mkdtemp(prefix='data.', dir=cwd)
        self.argv = ['taskset', '-c', cores, str(binary), conf, '--port', str(port), '--bind',
                     '127.0.0.1', '--save', '', '--dir', data]
        self.proc = subprocess.Popen(self.argv, cwd=cwd, env={**os.environ, 'LC_ALL': 'C'},
                                     stdout=self.log, stderr=subprocess.STDOUT)
        deadline = time.monotonic() + 30
        while True:
            assert self.proc.poll() is None, ('server exited before it listened', self.argv)
            try:
                self.conn = _lib.Conn('127.0.0.1', port)
                break
            except OSError:
                assert time.monotonic() < deadline, ('server never listened', self.argv)
                time.sleep(0.1)


def split_case(binary, cores, port, out):
    rows = []
    rows.append(dict(case='refuse-strict', **refuse(
        binary, ['--port', port, '--strict-order', '1', '--atomic', '1', '--thread-mode', '1s'], cores, out,
        '--strict-order 1 is unavailable in tomokv-split')))
    with Server(binary, [], cores, port, out) as server:
        server_info = info(server.conn)
        assert server_info.get('thread_mode') == '2s', server_info.get('thread_mode')
        assert server_info.get('flip_auto') == '0', server_info.get('flip_auto')
        rows.append(dict(case='default-boot', argv=server.argv, thread_mode='2s'))
    with Server(binary, ['--thread-mode', '2s', '--ratio', '4:4', '--flip-auto', '1',
                         '--enable-debug-command', 'yes'], cores, port, out) as server:
        server_info = info(server.conn)
        assert server_info.get('thread_mode') == '2s' and server_info.get('flip_auto') == '1', server_info
        assert server_info.get('io_threads') == '4' and server_info.get('ex_threads') == '4', server_info
        flipctl = info(server.conn, 'FLIPCTL')
        assert 'flipctl_state' in flipctl, flipctl
        assert server.conn.must('FLIP', '6', '2') == b'OK'
        deadline = time.monotonic() + 30
        while True:
            server_info = info(server.conn)
            if server_info.get('io_threads') == '6' and server_info.get('ex_threads') == '2':
                break
            assert time.monotonic() < deadline, ('FLIP 6:2 did not settle', server_info)
            time.sleep(0.1)
        assert server.conn.must('SET', 'splitout', 'split') == b'OK'
        assert server.conn.must('GET', 'splitout') == b'split'
        rows.append(dict(case='flip', argv=server.argv, flipped_to='6:2', flipctl_state=flipctl['flipctl_state']))
    with Server(binary, ['--thread-mode', '1s', '--flip-auto', '0'], cores, port, out) as server:
        assert info(server.conn).get('thread_mode') == '1s'
        reply = server.conn.cmd('FLIP')
        assert isinstance(reply, _lib.RespError) and b'threads are fused' in reply.message, reply
        rows.append(dict(case='fused-in-split-build', argv=server.argv))
    return rows


def build_case(out):
    rows = []
    with tempfile.TemporaryDirectory(dir=out) as dest:
        dry = subprocess.run(['make', '-C', str(ROOT), '-n', 'install', f'DESTDIR={dest}', 'PREFIX=/usr'],
                             text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             env={**os.environ, 'LC_ALL': 'C'}, timeout=120)
    installs = [line for line in dry.stdout.splitlines() if line.startswith('install ')]
    assert dry.returncode == 0 and installs, dry.stdout[-2000:]
    assert any('build/tomokv ' in line for line in installs), installs
    assert not any('tomokv-split' in line for line in installs), installs
    rows.append(dict(case='install', installs=installs))
    plan = subprocess.run(['make', '-C', str(ROOT), '-n', '-p', 'all'], text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          env={**os.environ, 'LC_ALL': 'C'}, timeout=300)
    all_rule = [line for line in plan.stdout.splitlines() if line.startswith('all:')]
    assert all_rule and not any('tomokv-split' in line for line in all_rule), all_rule
    rows.append(dict(case='all-excludes-split', all=all_rule))
    return rows


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--split-binary', required=True)
    p.add_argument('--output', required=True)
    p.add_argument('--cores', default='0-7')
    p.add_argument('--port', type=int, default=22100)
    p.add_argument('--case', choices=('default', 'split', 'build', 'all'), default='all')
    a = p.parse_args()
    out = Path(a.output).resolve()
    out.mkdir(parents=True, exist_ok=True)
    binary, split = Path(a.binary).resolve(), Path(a.split_binary).resolve()
    result = dict(binary=str(binary), split_binary=str(split), cases={})
    status = 0
    for case, function in (('default', lambda: default_case(binary, a.cores, a.port, out)),
                           ('split', lambda: split_case(split, a.cores, a.port, out)),
                           ('build', lambda: build_case(out))):
        if a.case not in (case, 'all'):
            continue
        try:
            rows = function()
            result['cases'][case] = dict(status='PASS', rows=rows)
            print(f'PASS splitout boot contract: {case} ({len(rows)} checks)', flush=True)
        except Exception as error:  # report the failing check, keep the evidence
            import traceback
            result['cases'][case] = dict(status='FAIL', error=repr(error), trace=traceback.format_exc())
            print(f'FAIL splitout boot contract: {case}: {error!r}', flush=True)
            status = 1
    (out / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    return status


if __name__ == '__main__':
    raise SystemExit(main())
