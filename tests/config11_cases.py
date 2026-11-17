"""config11 additions to SV4.6; every reply is checked against the live oracle."""
from _serverfix import Server, is_error

# Redis 7.4.10 numeric bounds. Each value is outside its grammar or range.
NUMERIC_INVALID = {'cluster-replica-validity-factor': ['-1', '2147483648', '1kb', '01'],
 'cluster-slave-validity-factor': ['-1', '2147483648', '1kb', '01'],
 'cluster-migration-barrier': ['-1', '2147483648', '1kb', '01'],
 'active-defrag-cycle-min': ['0', '100', '1kb', '01'],
 'active-defrag-cycle-max': ['0', '100', '1kb', '01'],
 'active-defrag-threshold-lower': ['-1', '1001', '1kb', '01'],
 'active-defrag-threshold-upper': ['-1', '1001', '1kb', '01'],
 'lfu-log-factor': ['-1', '2147483648', '1kb', '01'],
 'lfu-decay-time': ['-1', '2147483648', '1kb', '01'],
 'replica-priority': ['-1', '2147483648', '1kb', '01'],
 'slave-priority': ['-1', '2147483648', '1kb', '01'],
 'repl-diskless-sync-delay': ['-1', '2147483648', '1kb', '01'],
 'maxmemory-eviction-tenacity': ['-1', '101', '1kb', '01'],
 'replica-announce-port': ['-1', '65536', '1kb', '01'],
 'slave-announce-port': ['-1', '65536', '1kb', '01'],
 'cluster-announce-bus-port': ['-1', '65536', '1kb', '01'],
 'cluster-announce-port': ['-1', '65536', '1kb', '01'],
 'cluster-announce-tls-port': ['-1', '65536', '1kb', '01'],
 'repl-timeout': ['0', '2147483648', '1kb', '01'],
 'repl-ping-replica-period': ['0', '2147483648', '1kb', '01'],
 'repl-ping-slave-period': ['0', '2147483648', '1kb', '01'],
 'list-compress-depth': ['-1', '2147483648', '1kb', '01'],
 'rdb-key-save-delay': ['-2147483649', '2147483648', '1kb', '01'],
 'active-expire-effort': ['0', '11', '1kb', '01'],
 'min-replicas-to-write': ['-1', '2147483648', '1kb', '01'],
 'min-slaves-to-write': ['-1', '2147483648', '1kb', '01'],
 'min-replicas-max-lag': ['-1', '2147483648', '1kb', '01'],
 'min-slaves-max-lag': ['-1', '2147483648', '1kb', '01'],
 'watchdog-period': ['-1', '2147483648', '1kb', '01'],
 'shutdown-timeout': ['-1', '2147483648', '1kb', '01'],
 'repl-diskless-sync-max-replicas': ['-1', '2147483648', '1kb', '01'],
 'max-new-connections-per-cycle': ['0', '1001', '1kb', '01'],
 'max-new-tls-connections-per-cycle': ['0', '1001', '1kb', '01'],
 'active-defrag-max-scan-fields': ['0', '9223372036854775808', '1kb', '01'],
 'busy-reply-threshold': ['-1', '9223372036854775808', '1kb', '01'],
 'lua-time-limit': ['-1', '9223372036854775808', '1kb', '01'],
 'cluster-node-timeout': ['-1', '9223372036854775808', '1kb', '01'],
 'cluster-ping-interval': ['-1', '9223372036854775808', '1kb', '01'],
 'repl-backlog-size': ['0', '-1'],
 'cluster-link-sendbuf-limit': ['-1'],
 'active-defrag-ignore-bytes': ['0', '-1'],
 'maxmemory-clients': ['-1', '101%', '01%'],
 'repl-backlog-ttl': ['-1', '9223372036854775808', '1kb', '01'],
 'loading-process-events-interval-bytes': ['1023', '2147483648', '1kb', '01'],
 'tls-session-cache-size': ['-1', '2147483648', '1kb', '01'],
 'tls-session-cache-timeout': ['-1', '2147483648', '1kb', '01']}


def numeric_checks(run, label, c):
    for name, values in NUMERIC_INVALID.items():
        for bad in values:
            key = 'config11-numeric:' + name + ':' + bad
            before = c.cmd('CONFIG', 'GET', name)
            witness = c.cmd('CONFIG', 'GET', 'slowlog-max-len')
            reply = c.cmd('CONFIG', 'SET', 'slowlog-max-len', str(int(witness[1]) + 1), name, bad)
            run.rows[key] = reply
            expected = (lambda r: is_error(r, 'ERR')) if run.oracle else run.reference[key]
            run.check(label + ' ' + key, reply, expected)
            run.check(label + ' retained ' + key, c.cmd('CONFIG', 'GET', name), before)
            run.check(label + ' witness ' + key, c.cmd('CONFIG', 'GET', 'slowlog-max-len'), witness)
            # Restore after a broken PRE accepts an invalid value; do not let one
            # failure contaminate subsequent probes or skip the retention checks.
            c.cmd('CONFIG', 'SET', name, before[1], 'slowlog-max-len', witness[1])
    for name in ('busy-reply-threshold', 'lua-time-limit'):
        old = c.cmd('CONFIG', 'GET', name)
        for value in ('0', '3000000000', '9223372036854775807'):
            key = 'config11-busy:' + name + ':' + value
            run.check(label + ' ' + key, c.cmd('CONFIG', 'SET', name, value), b'OK')
            for alias in ('busy-reply-threshold', 'lua-time-limit'):
                run.check(label + ' alias ' + alias + ' ' + key, c.cmd('CONFIG', 'GET', alias),
                          [alias.encode(), value.encode()])
        run.check(label + ' restore ' + name, c.cmd('CONFIG', 'SET', name, old[1]), b'OK')


def boot_checks(run, mode, label, extra):
    for name, value, expected in (
            ('oom-score-adj-values', '0 200 800', '0 200 800'),
            ('replicaof', 'no one', ''), ('slaveof', 'no one', '')):
        for form in ('file', 'cli-single', 'cli-words'):
            tag = label + '-config11-' + name + '-' + form
            conf = run.conf(tag, name + ' "' + value + '"\n') if form == 'file' else None
            options = [] if form == 'file' else ['--' + name] + (
                [value] if form == 'cli-single' else value.split())
            options += ['--port', str(run.args.port)]
            with Server(run, tag, mode, conf=conf, extra=[*extra, *options], refusal=True) as server:
                run.check(tag + ' boots', server.booted, True)
                if server.booted:
                    with server.client() as c:
                        run.check(tag + ' stored value', c.cmd('CONFIG', 'GET', name),
                                  [name.encode(), expected.encode()])
                        run.check(tag + ' following port', c.cmd('CONFIG', 'GET', 'port'),
                                  [b'port', str(run.args.port).encode()])
    # The legacy spelling and canonical spelling must share one value at boot.
    aliases = ('server-cpulist', 'bio-cpulist', 'aof-rewrite-cpulist', 'bgsave-cpulist')
    # Every affinity value stays inside the gate's assigned server CPUs.
    cpu = run.args.cores.split(',')[0].split('-')[0]
    for reverse in (False, True):
        tag = label + '-config11-cpu-alias-' + str(int(reverse))
        lines = []
        for canonical in aliases:
            pair = [canonical, canonical.replace('-', '_')]
            if reverse:
                pair.reverse()
            lines.extend([pair[0] + ' ""', pair[1] + ' "' + cpu + '"'])
        conf = run.conf(tag, '\n'.join(lines) + '\n')
        with Server(run, tag, mode, conf=conf, extra=extra) as server, server.client() as c:
            for canonical in aliases:
                for name in (canonical, canonical.replace('-', '_')):
                    run.check(tag + ' ' + name, c.cmd('CONFIG', 'GET', name),
                              [name.encode(), cpu.encode()])


def extension_checks(run, label, c):
    # These LOG_REQ_RES entries are absent from the release oracle. Keep that
    # absence visible in the default matrix and verify both servers' SET replies.
    for name, value in (('client-default-resp', '2'), ('req-res-logfile', '')):
        for submitted in (value, 'not-a-value'):
            expected = ("ERR Unknown option or number of arguments for CONFIG SET - '" + name + "'"
                        if run.oracle else "ERR CONFIG SET failed (possibly related to argument '" +
                        name + "') - can't set immutable config")
            run.check(label + ' config11 extension ' + name + ':' + submitted,
                      c.cmd('CONFIG', 'SET', name, submitted), {'error': expected})
