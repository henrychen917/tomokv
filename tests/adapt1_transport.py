#!/usr/bin/env python3
"""Finite TLS, Unix and epoll checks; outputs and temporary data live under build/."""
import atexit
import argparse
import contextlib
import json
from pathlib import Path
import socket
import ssl
import subprocess
from adapt1_functional import ROOT, Server, Conn, frame, info, require, metrics


def pipeline(c):
    values=[bytes([i])*size for size in (100,4096,65536) for i in range(1,17)]
    # Keep SSL operations on one thread. Each bounded write fits the ordinary
    # client send queue; replies are drained before sending the next eight frames.
    for start in range(0,len(values),4):
        batch=values[start:start+4]
        c.sock.sendall(b''.join(frame('SET','transport',v)+frame('GET','transport') for v in batch))
        for value in batch: require(c.read()==b'OK' and c.read()==value,'transport pipeline bytes')


def main():
    p=argparse.ArgumentParser(); p.add_argument('--binary',type=Path,required=True); p.add_argument('--output',type=Path,required=True)
    # recvstall: geometry options; defaults are the original fixed values.
    p.add_argument('--port',type=int,default=24111); p.add_argument('--tls-port',type=int,default=24112)
    p.add_argument('--modes',nargs='+',choices=['1s','2s'],default=['1s','2s']); p.add_argument('--cores',default='0-7')
    p.add_argument('--extra',nargs=argparse.REMAINDER,default=[])
    args=p.parse_args(); args.binary=args.binary.resolve(); args.output=args.output.resolve(); base_extra=list(args.extra)
    require(args.output.is_relative_to(ROOT/'build') and args.binary.is_relative_to(ROOT),'paths')
    args.output.mkdir(parents=True,exist_ok=False)
    data=args.output/'transport-data'; data.mkdir(parents=True,exist_ok=False)
    key=data/'key.pem'; cert=data/'cert.pem'; unix=data/'sock'
    atexit.register(lambda: key.unlink(missing_ok=True))
    atexit.register(lambda: cert.unlink(missing_ok=True))
    with (args.output/'openssl.log').open('w') as log:
        subprocess.run(['openssl','req','-x509','-newkey','rsa:2048','-nodes','-days','1','-subj','/CN=localhost',
                        '-keyout',str(key),'-out',str(cert)],check=True,stdout=log,stderr=log)
    results=[]
    for mode in args.modes:
        args.extra=base_extra+['--tls-port',str(args.tls_port),'--tls-cert-file',str(cert),'--tls-key-file',str(key),
                    '--tls-auth-clients','no','--unixsocket',str(unix),'--pass-requests','1']
        with Server(args,mode,'auto') as server:
            context=ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT); context.check_hostname=False; context.verify_mode=ssl.CERT_NONE
            c=Conn.__new__(Conn); c.sock=context.wrap_socket(socket.create_connection(('127.0.0.1',args.tls_port),timeout=30),server_hostname='localhost'); c.file=c.sock.makefile('rb')
            with c: pipeline(c)
            c=Conn.__new__(Conn); c.sock=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM); c.sock.settimeout(30); c.sock.connect(str(unix)); c.file=c.sock.makefile('rb')
            with c: pipeline(c)
            snap=info(args.port); require(int(snap['tls_handshakes_completed'])>0,'TLS path did not fire')
            (server.out/'info.json').write_text(json.dumps(snap,indent=2))
            results.append(dict(mode=mode,tls_pairs=48,unix_pairs=48,status='PASS'))
    for mode in args.modes:
        args.extra=base_extra+['--net-io','epoll','--pass-requests','-1']
        # The generic boot check deliberately requires uring; this small epoll arm
        # owns startup itself and asserts the requested engine before touching data.
        server=Server(args,mode,'ringauto')
        try:
            import time
            deadline=time.monotonic()+30
            while True:
                require(server.process.poll() is None,'epoll exited')
                try:
                    with Conn(args.port,.5) as c: require(c.call('PING')==b'PONG','epoll boot')
                    break
                except (OSError,EOFError):
                    require(time.monotonic()<deadline,'epoll boot timeout'); time.sleep(.05)
            with Conn(args.port,30) as c: pipeline(c)
            snap=info(args.port); require(snap['net_io']=='epoll','epoll selection')
            require(not metrics(snap,'recv_ring_thread_') and not metrics(snap,'pass_requests_thread_'),'epoll allocated controls')
            (server.out/'info.json').write_text(json.dumps(snap,indent=2)); results.append(dict(mode=mode,epoll_pairs=48,status='PASS'))
        finally: server.__exit__(None,None,None)
    (args.output/'summary.json').write_text(json.dumps(results,indent=2)+'\n')
    print(json.dumps(results),flush=True)
if __name__=='__main__': main()
