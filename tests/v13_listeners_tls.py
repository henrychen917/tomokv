"""Compare boot, CONFIG SET and restart for every TLS client-auth mode."""
from contextlib import closing

import _netfix as net
from cfgfix2 import Server


def trial(args, certs, engine, ca, auth):
    label = f'{engine}-ca{int(ca)}-{auth}'
    directory = args.output / label
    directory.mkdir(parents=True)
    config = directory / 'server.conf'
    tls_port = args.port + 1
    prefix = (f'tls-port {tls_port}\n'
              f'tls-cert-file "{certs / "server.crt"}"\n'
              f'tls-key-file "{certs / "server.key"}"\n')
    if ca:
        prefix += f'tls-ca-cert-file "{certs / "ca.crt"}"\n'
    allowed = ca or auth == 'no'

    def child(stage):
        return Server(args, label + '-' + stage, '1s', engine,
                      config=config, directory=directory)

    config.write_text(prefix + f'tls-auth-clients {auth}\n')
    startup = child('boot')
    try:
        assert startup.ready(may_refuse=True) == allowed, label
    finally:
        startup.close()
    if not allowed:
        assert startup.p.returncode and 'requires tls-ca-cert-file' in startup.logpath.read_text()

    # Force a change whenever another valid initial state exists. Include
    # maxclients so a refusal must also leave its sibling parameter alone.
    initial = 'yes' if ca and auth == 'no' else 'no'
    config.write_text(prefix + f'tls-auth-clients {initial}\n')
    with child('set'), closing(net.connect(args.port)) as c:
        old = int(c.must('CONFIG', 'GET', 'maxclients')[1])
        reply = c.cmd('CONFIG', 'SET', 'maxclients', old - 1, 'tls-auth-clients', auth)
        assert reply == b'OK' if allowed else isinstance(reply, net._lib.RespError), (label, reply)
        current = (auth if allowed else initial).encode()
        limit = old - int(allowed)
        assert c.must('CONFIG', 'GET', 'tls-auth-clients')[1] == current
        assert int(c.must('CONFIG', 'GET', 'maxclients')[1]) == limit
        c.must('CONFIG', 'REWRITE')
    with child('restart'), closing(net.connect(args.port)) as c:
        assert c.must('CONFIG', 'GET', 'tls-auth-clients')[1] == current
        assert int(c.must('CONFIG', 'GET', 'maxclients')[1]) == limit
        with closing(net.connect(tls_port, certs)) as tls:
            assert tls.must('PING') == b'PONG'
    print('PASS', label, flush=True)


if __name__ == '__main__':
    args = net.arguments()
    args.output = args.output.resolve()
    certs = net.certificates(args)
    net.client_context(certs).load_cert_chain(certs / 'client.crt', certs / 'client.key')
    for engine in ('epoll', 'uring'):
        for ca in (False, True):
            for auth in ('yes', 'optional', 'no'):
                trial(args, certs, engine, ca, auth)
