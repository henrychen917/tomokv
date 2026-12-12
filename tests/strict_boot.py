#!/usr/bin/env python3
"""Correctness-only strict boot contract of the one executable (strict6single).

--strict-order 1 selects the strict engine linked into tomokv, in the same process, after the
configuration file and command line are resolved: there is no tomokv-strict executable, no
re-exec and no recursion marker. Checks: every configuration source (flags, file, file
overridden by flags) in both database runtimes; the refusals (--atomic 1 required, fused mode
only, boot-only setting, CONFIG SET atomic 0 while strict) with their messages; the process is
the binary itself with no child and an unchanged environment; INFO names the engine
(tomokv_engine:strict) only in strict mode; the strict engine receives the exact argv (long,
empty and non-UTF-8 arguments, a symlinked argv[0]); an image linked without the engine refuses.
Own every boot PID and stop it.
"""
import argparse
import contextlib
import json
import os
from pathlib import Path
import subprocess
import time
import _lib

ROOT = Path(__file__).resolve().parents[1]


def refuse(binary, args, cores, output, expected, env=None):
    output.mkdir(parents=True, exist_ok=True)
    command = ['taskset', '-c', cores, str(binary), *map(str, args)]
    result = subprocess.run(command, cwd=output, env={**os.environ, **(env or {}), 'LC_ALL': 'C'},
                            text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
    (output/'server.log').write_text(result.stdout)
    assert result.returncode == 1, (command, result.returncode, result.stdout)
    assert expected in result.stdout, (expected, result.stdout)
    return dict(status='PASS', expected_error=expected, argv=command, returncode=result.returncode)


@contextlib.contextmanager
def launch(binary, args, cores, output, port, env=None):
    output.mkdir(parents=True, exist_ok=True)
    command = ['taskset', '-c', cores, str(binary), *map(str, args)]
    with (output/'server.log').open('w') as log:
        proc = subprocess.Popen(command, cwd=output, env={**os.environ, **(env or {}), 'LC_ALL': 'C'},
                                stdout=log, stderr=subprocess.STDOUT)
        (output/'boot.json').write_text(json.dumps(dict(argv=command, pid=proc.pid, LC_ALL='C'), indent=2))
        try:
            ready = _lib.wait_ready('127.0.0.1', port, process=proc, log_path=output/'server.log', timeout=30)
            ready.close()
            yield proc
            assert proc.poll() is None, 'server exited during test'
        finally:
            if proc.poll() is None: proc.terminate()
            try: proc.wait(timeout=30)
            except subprocess.TimeoutExpired: proc.kill(); proc.wait()
            (output/'exit.json').write_text(json.dumps(dict(pid=proc.pid, returncode=proc.returncode)))
    assert proc.returncode == 0, (output/'server.log').read_text()[-6000:]


@contextlib.contextmanager
def launch_auth(binary, args, cores, output, port, password):
    """launch() for a password-protected server: readiness is the listening banner plus AUTH/PING."""
    output.mkdir(parents=True, exist_ok=True)
    command = ['taskset', '-c', cores, str(binary), *map(str, args)]
    with (output/'server.log').open('w') as log:
        proc = subprocess.Popen(command, cwd=output, env={**os.environ, 'LC_ALL': 'C'},
                                stdout=log, stderr=subprocess.STDOUT)
        (output/'boot.json').write_text(json.dumps(dict(argv=command, pid=proc.pid, LC_ALL='C'), indent=2))
        try:
            banner = f'listening on 127.0.0.1:{port}'
            deadline = time.monotonic() + 30
            while banner not in (output/'server.log').read_text(errors='replace'):
                assert proc.poll() is None and time.monotonic() < deadline, (output/'server.log').read_text()[-3000:]
                time.sleep(0.05)
            c = _lib.Conn('127.0.0.1', port)
            assert c.must('AUTH', password) == b'OK' and c.must('PING') == b'PONG'
            assert _lib.info(c, 'server').get('process_id') == str(proc.pid)
            c.close()
            yield proc
            assert proc.poll() is None, 'server exited during test'
        finally:
            if proc.poll() is None: proc.terminate()
            try: proc.wait(timeout=30)
            except subprocess.TimeoutExpired: proc.kill(); proc.wait()
            (output/'exit.json').write_text(json.dumps(dict(pid=proc.pid, returncode=proc.returncode)))
    assert proc.returncode == 0, (output/'server.log').read_text()[-6000:]


def children(pid):
    found = []
    for task in Path(f'/proc/{pid}/task').iterdir():
        text = (task/'children').read_text().split() if (task/'children').exists() else []
        found += text
    return found


def one_process(proc, binary, env_marker_absent=True):
    """The engine runs in the launched process: same executable, no child, untouched environment."""
    exe = Path(f'/proc/{proc.pid}/exe').resolve()
    assert exe == binary, (exe, binary)
    assert children(proc.pid) == [], children(proc.pid)
    environ = Path(f'/proc/{proc.pid}/environ').read_bytes().split(b'\0')
    if env_marker_absent:
        assert not any(e.startswith(b'TOMOKV_STRICT_REEXEC=') for e in environ), 'unexpected re-exec marker'
    return dict(executable=str(exe), children=0)


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary',required=True); p.add_argument('--output',required=True)
    p.add_argument('--cores',default='0-7'); p.add_argument('--port',type=int,default=34000)
    a=p.parse_args(); binary=Path(a.binary).resolve()
    out=Path(a.output).resolve(); out.mkdir(parents=True,exist_ok=True); rows=[]
    def row(name, **fields):
        rows.append(dict(name=name,status='PASS',**fields)); print('PASS',name,flush=True)
    base=['--port',str(a.port),'--shards','16','--read-local','0',
          '--key-lb','0','--client-lb','0','--flip-auto','0','--save','']
    for mode in ('1s','2s'):
        for databases in (1,16):
            for source in ('flags','file','both'):
                name=f'{mode}-db{databases}-{source}'; cell=out/name;cell.mkdir(exist_ok=True)
                cfg=cell/'server.conf'
                cfg.write_text('strict-order 1\natomic 1\n')
                args=[*base,'--thread-mode',mode,'--databases',str(databases)]
                if mode=='2s': args+=['--ratio','6:2']
                if source=='flags': args+=['--strict-order','1','--atomic','1']
                elif source=='file': args=[str(cfg),*args]
                else:
                    cfg.write_text('strict-order 0\natomic 0\n')
                    args=[str(cfg),*args,'--strict-order','1','--atomic','1']
                if mode == '2s':
                    refuse(binary,args,a.cores,cell,'--thread-mode 2s is unavailable: tomokv is fused (1s) only');row(name)
                    continue
                with launch(binary,args,a.cores,cell,a.port) as proc:
                    process=one_process(proc,binary)
                    c=_lib.Conn('127.0.0.1',a.port)
                    assert c.must('CONFIG','GET','strict-order')==[b'strict-order',b'1']
                    assert c.must('CONFIG','GET','atomic')==[b'atomic',b'1']
                    info=_lib.info(c,'server')
                    assert info.get('tomokv_engine')=='strict', info.get('tomokv_engine')
                    assert info.get('strict_order')=='1' and 'tomokv_executable' not in info
                    assert Path(info['executable'])==binary, info['executable']
                    assert c.must('SET','strict-boot-key','value')==b'OK'
                    assert c.must('GET','strict-boot-key')==b'value'
                    before=c.must('CONFIG','GET','timeout')
                    for command in [('CONFIG','SET','atomic',0),
                                    ('CONFIG','SET','timeout',42,'AtOmIc',0)]:
                        error=c.cmd(*command)
                        assert isinstance(error,Exception) and 'strict order requires atomic 1' in str(error),error
                    assert c.must('CONFIG','GET','atomic')==[b'atomic',b'1']
                    assert c.must('CONFIG','GET','timeout')==before,'partial CONFIG update'
                    assert c.must('CONFIG','SET','atomic',1)==b'OK'
                    error=c.cmd('CONFIG','SET','strict-order',0)
                    assert isinstance(error,Exception) and 'immutable' in str(error).lower(),error
                    if databases>1: assert c.must('SELECT',15)==b'OK'
                    c.close()
                row(name,**process)
    # CLI strict=0 overrides a strict config file before the selection/refusal.
    # Relaxed atomic toggling retains the old contract; INFO names no engine.
    # splitout: tomokv's default mode is 1s (the split default's --ratio 6:2 is a tomokv-split boot).
    conf=out/'default-override.conf';conf.write_text('strict-order 1\natomic 0\n')
    with launch(binary,[str(conf),*base,'--strict-order','0','--atomic','0'],a.cores,out/'default',a.port) as proc:
        process=one_process(proc,binary)
        c=_lib.Conn('127.0.0.1',a.port)
        for value in (1,0,1):
            assert c.must('CONFIG','SET','atomic',value)==b'OK'
            assert c.must('CONFIG','GET','atomic')[1]==str(value).encode()
        info=_lib.info(c,'server')
        assert 'tomokv_engine' not in info and 'tomokv_executable' not in info and 'strict_order' not in info
        error=c.cmd('CONFIG','SET','strict-order',1)
        assert isinstance(error,Exception) and 'immutable' in str(error).lower(),error
        c.close()
    row('default-atomic-toggle',**process)
    refusals=[('flags-atomic-zero',['--strict-order','1','--atomic','0'],'--strict-order 1 requires --atomic 1')]
    for name,content,args in [('file-atomic-zero','strict-order 1\natomic 0\n',[]),
                              ('mixed-atomic-zero','strict-order 1\natomic 1\n',['--atomic','0']),
                              ('mixed-strict-one','strict-order 0\natomic 0\n',['--strict-order','1'])]:
        conf=out/(name+'.conf');conf.write_text(content)
        refusals.append((name,[str(conf),*args],'--strict-order 1 requires --atomic 1'))
    for name,args,error in refusals:
        refuse(binary,[*args,'--thread-mode','1s'],a.cores,out/name,error);row(name)
    # The former recursion marker is no longer read: a caller-set value changes nothing.
    with launch(binary,[*base,'--thread-mode','1s','--strict-order','1','--atomic','1'],a.cores,
                out/'stale-reexec-marker',a.port,env={'TOMOKV_STRICT_REEXEC':'1'}) as proc:
        one_process(proc,binary,env_marker_absent=False)
        c=_lib.Conn('127.0.0.1',a.port)
        assert _lib.info(c,'server').get('tomokv_engine')=='strict'; c.close()
    row('stale-reexec-marker-ignored')
    # The strict engine reads its argv from /proc/self/cmdline: cross the selector's first 4096-byte
    # read, keep an empty final argument and bytes that are not UTF-8, and invoke the executable
    # through a symlink in another directory (argv[0] is not the executable path; no sibling exists).
    cell=out/'argv';cell.mkdir(exist_ok=True)
    alias=cell/'server-alias'
    if alias.is_symlink() or alias.exists(): alias.unlink()
    alias.symlink_to(binary)
    secret=b'spaces $dollars `ticks` \xff\x80'
    args=[*base[:-2],'--thread-mode','1s','--strict-order','1','--atomic','1',
          '--requirepass',os.fsdecode(secret),*(['--timeout','0']*400),'--save','']
    assert len(b'\0'.join(os.fsencode(x) for x in [str(alias),*args])) > 4096
    with launch_auth(alias,args,a.cores,cell,a.port,secret) as proc:
        one_process(proc,binary)
        assert Path(f'/proc/{proc.pid}/cmdline').read_bytes().split(b'\0')[0]==os.fsencode(str(alias))
        c=_lib.Conn('127.0.0.1',a.port)
        assert c.must('AUTH',secret)==b'OK'
        assert c.must('CONFIG','GET','save')==[b'save',b'']
        assert _lib.info(c,'server').get('tomokv_engine')=='strict'; c.close()
    row('argv-long-empty-binary-symlink', argv_bytes=len(b'\0'.join(os.fsencode(x) for x in [str(alias),*args])))
    # An image linked without the strict engine (here the build's own default-only layout link,
    # when present) refuses --strict-order 1 after the configuration is resolved.
    reference=Path(str(binary).replace('/strict6single/bin/','/'))
    reference=reference.with_name(reference.name+'.default-layout')
    if reference.exists():
        refuse(reference,[*base,'--thread-mode','1s','--strict-order','1','--atomic','1'],a.cores,
               out/'engine-absent','this image was linked without the strict engine')
        row('engine-absent-image-refuses',image=str(reference))
    for args,token in [(['--version'],b'TomoKV'),(['-v'],b'TomoKV')]:
        result=subprocess.run(['taskset','-c',a.cores,str(binary),*args],env={**os.environ,'LC_ALL':'C'},capture_output=True,check=True,timeout=30)
        assert token in result.stdout and b'tomokv-strict' not in result.stdout
        (out/('version'+args[0]+'.txt')).write_bytes(result.stdout)
    row('version')
    (out/'result.json').write_text(json.dumps(rows,indent=2)+'\n')


if __name__=='__main__':main()
