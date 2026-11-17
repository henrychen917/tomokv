"""Owned correctness-server lifecycle; deliberately not used by chaos11.py."""
import os
from pathlib import Path
import signal
import subprocess
import time

from _chaos11_core import Wire

ROOT = Path(__file__).resolve().parents[1]
RUNS = ROOT / 'build' / 'chaos11'
ORACLE = os.environ.get('CHAOS_ORACLE', 'redis-server')
V11 = os.environ.get('CHAOS_CANDIDATE', str(ROOT / 'build' / 'tomokv'))
V10 = os.environ.get('CHAOS_V10', 'tomokv-1.0')


def cpu_list(text):
    result = []
    for part in text.split(','):
        ends = part.split('-')
        result.extend(range(int(ends[0]), int(ends[-1]) + 1))
    if len(result) != 16 or len(set(result)) != 16 or not set(result) <= os.sched_getaffinity(0):
        raise ValueError('select sixteen distinct CPUs within the invoking affinity mask')
    return result


def port_free(port):
    if not 1 <= port <= 65535:
        raise ValueError('port must be in 1-65535; select an assigned, unused port')
    return not subprocess.check_output(['ss', '-H', '-ltn', 'sport = :%d' % port], text=True).strip()


class Server:
    def __init__(self, binary, port, directory, cpus, extra=()):
        self.binary, self.port, self.directory, self.cpus = binary, port, Path(directory), cpus
        self.extra, self.process, self.log = list(extra), None, None

    def __enter__(self):
        if not self.directory.resolve().is_relative_to(RUNS.resolve()):
            raise ValueError('server directory must be under build/chaos11')
        if not port_free(self.port):
            raise RuntimeError('refusing occupied port %d' % self.port)
        self.directory.mkdir(parents=True, exist_ok=False)
        self.log = (self.directory / 'server.log').open('wb')
        self.command = ['taskset', '-c', ','.join(map(str, self.cpus[:8])), self.binary,
                        '--port', str(self.port), '--bind', '127.0.0.1', '--dir', str(self.directory),
                        '--save', '', '--appendonly', 'no', *self.extra]
        env = dict(os.environ, LC_ALL='C')
        self.process = subprocess.Popen(self.command, cwd=ROOT, stdout=self.log, stderr=subprocess.STDOUT, env=env)
        try:
            deadline = time.monotonic() + 30
            while time.monotonic() < deadline:
                if self.process.poll() is not None:
                    raise RuntimeError('server exited %s; see %s' % (self.process.returncode, self.directory / 'server.log'))
                try:
                    wire = Wire('127.0.0.1', self.port, .5, 'boot')
                    reply = wire.call([('PING',)])[0]
                    wire.close()
                    if reply == b'PONG':
                        return self
                except Exception:
                    pass
                time.sleep(.05)
            raise RuntimeError('server boot deadline expired')
        except BaseException:
            self.__exit__(None, None, None)
            raise

    def __exit__(self, *args):
        if self.process and self.process.poll() is None:
            self.process.send_signal(signal.SIGTERM)
            try:
                self.process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.process.kill()  # Exactly the owned Popen PID; never a name/port kill.
                self.process.wait(timeout=5)
        if self.log:
            self.log.close()
        if not port_free(self.port):
            raise RuntimeError('port %d is still occupied after stopping owned PID' % self.port)


def run_tool(port, out, cpus, arguments, timeout=180):
    command = ['taskset', '-c', ','.join(map(str, cpus[8:])), 'python3',
               str(ROOT / 'tests' / 'chaos11.py'), '--port', str(port), '--out', str(out), *arguments]
    completed = subprocess.run(command, cwd=ROOT, env=dict(os.environ, LC_ALL='C'),
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=timeout)
    return command, completed
