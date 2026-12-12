#!/usr/bin/env python3
"""SV4.6: inventory-driven CONFIG type, duplicate and transaction validation."""
import re
import source_tokens as cpp
from pathlib import Path
from _serverfix import main, Server, is_error
from known_difference import expect
from config11_cases import numeric_checks, boot_checks, extension_checks


def process_rows():
    root = Path(__file__).resolve().parents[1]
    path = root / 'src/core/config.h'
    process = cpp.read(path).split('process_configs[] = {')[1].split('};')[0]

    def expand(text, parent, seen):
        def include(match):
            path = (parent / match[1]).resolve()
            if path in seen:
                raise ValueError('recursive CONFIG inventory include: ' + str(path))
            return expand(cpp.read(path), path.parent, seen | {path})
        return re.sub(r'^\s*#include\s+"([^"]+)"', include, str(text), flags=re.M)

    process = expand(process, path.parent, {path})
    rows = cpp.findall(r'\{"([^"]+)", "[^"]*", (nullptr|"[^"]*"), '
                       r'(true|false)(?:, (true|false))?', process)
    if not rows or len({row[0] for row in rows}) != len(rows):
        raise ValueError('empty or duplicate CONFIG process inventory')
    return rows


def inventory():
    root = Path(__file__).resolve().parents[1]
    source = cpp.read(root / 'src/cmd/t_server.cc').split('void init_config(')[1].split('ConfigValue* find_config')[0]
    table = dict(cpp.findall(r'(?:add_config\(|g_config\.push_back\(\{)"([^"]+)", ConfigKind::(\w+)', source))
    enc = cpp.read(root / 'src/core/config.h').split('settings[Count] = {')[1].split('};')[0]
    for name in cpp.findall(r'"([^"]+)"', enc):
        table[name] = 'Encoding'
    for name, choices, _, _ in process_rows():
        table[name] = 'String' if choices == 'nullptr' else 'Process'
    if not table or not enc:
        raise ValueError("empty CONFIG source inventory")
    return table


# Deliberate existing lifetime/representation differences, exercised and recorded.
IMMUTABLE = set('strict-order hll-sparse-max-bytes unixsocket unixsocketperm dir dbfilename '
                'net-io net-incoming-cpu net-busy-poll-us net-prefer-busy-poll thread-mode read-local zc-min-read-local reorder wb-policy wb-small-pipe wb-complete-visits wb-complete-wait-us '
                'key-lb key-lb-damping client-lb accept-balance flip-auto appendfilename appenddirname tls-port '
                'tls-cert-file tls-key-file tls-ca-cert-file tls-ca-cert-dir '
                'tls-protocols tls-ciphers tls-ciphersuites tls-prefer-server-ciphers '
                'tracking-table-max-keys databases aclfile enable-debug-command tcp-backlog '
                'daemonize logfile syslog-enabled syslog-ident syslog-facility pidfile supervised'.split())
# Also cover compatibility entries absent from this Redis build. Entries present
# in Redis still use the exact oracle reply below, regardless of this metadata.
IMMUTABLE |= {name for name, _, immutable, _ in process_rows() if immutable == 'true'}

# These controls are boot-only in TomoKV but mutable in Redis. All other
# oracle-backed immutable/protected replies must match exactly, too.
LIFETIME_DIFFERENCES = set('hll-sparse-max-bytes '
                           'tls-ca-cert-dir tls-ca-cert-file tls-cert-file tls-ciphers '
                           'tls-ciphersuites tls-key-file tls-port tls-prefer-server-ciphers '
                           'tls-protocols tracking-table-max-keys'.split())
NATIVE_IMMUTABLE = set('strict-order net-io net-incoming-cpu net-busy-poll-us net-prefer-busy-poll thread-mode read-local reorder wb-policy wb-small-pipe '
                       'wb-complete-visits wb-complete-wait-us key-lb key-lb-damping client-lb flip-auto accept-balance'.split())


def probe(run, mode, label, extra):
    table = inventory()
    process = process_rows()
    hidden = {name for name, _, _, hidden in process if hidden == 'true'}
    added = set(cpp.findall(r'\{"([^"]+)"', cpp.read(
        Path(__file__).resolve().parents[1] / 'src/core/redis_config_compat.inc')))
    with Server(run, label, mode, extra=extra) as server, server.client() as c:
        if not run.oracle:
            values = c.cmd('CONFIG', 'GET', '*')
            run.check(label + ' every parameter has a type row', sorted(v.decode() for v in values[::2]),
                      sorted(set(table) - hidden))
        for name, kind in sorted(table.items()):
            old = c.cmd('CONFIG', 'GET', name)
            if name in added:
                key = name + ':get-default'
                run.rows[key] = old
                if not run.oracle:
                    # RELEASE-1.1 / CONFIGURATION document these exact default
                    # differences; keep them visible, excluded from parity.
                    defaults = {'client-default-resp': b'2', 'req-res-logfile': b'',
                                'shutdown-timeout': b'0'}
                    if name in defaults:
                        expect(old, run.reference[key], root='CONFIG-DOCUMENTED-DEFAULT / ' + name,
                               known=[name.encode(), defaults[name]])
                    else:
                        run.check(label + ' oracle ' + key, old, run.reference[key])
            if not old:
                run.check(label + ' oracle-only absence ' + name, run.oracle, True)
                continue
            value = old[1]
            bad = 'not-a-value'
            # A distinct valid update makes partial application observable. A
            # current-value-only transaction would pass even if applied early.
            witness = 'acllog-max-len' if name == 'slowlog-max-len' else 'slowlog-max-len'
            witness_old = c.cmd('CONFIG', 'GET', witness)
            witness_new = str(int(witness_old[1]) + 1)
            # Strings accept arbitrary bytes; use the second parameter to force a
            # failure without installing a password, path or notification policy.
            cases = [('valid', ('CONFIG', 'SET', name, value)),
                     ('invalid', ('CONFIG', 'SET', name, bad) if kind != 'String' else
                      ('CONFIG', 'SET', name, value, 'timeout', bad)),
                     ('invalid-uppercase', ('CONFIG', 'SET', name.upper(), bad) if kind != 'String' else
                      ('CONFIG', 'SET', name.upper(), value, 'TIMEOUT', bad)),
                     ('duplicate', ('CONFIG', 'SET', name, value, name.upper(), value)),
                     ('atomic-tail', ('CONFIG', 'SET', witness, witness_new, name, value, 'timeout', bad)),
                     ('atomic-head', ('CONFIG', 'SET', 'timeout', bad, witness, witness_new, name, value))]
            for case, command in cases:
                key = name + ':' + case
                result = c.cmd(*command)
                run.rows[key] = result
                if run.oracle:
                    run.check(label + ' oracle transaction retained ' + key,
                              c.cmd('CONFIG', 'GET', witness), witness_old)
                    continue
                expected = run.reference.get(key)
                if name in IMMUTABLE and (expected is None or name in LIFETIME_DIFFERENCES):
                    spelling = next(command[i] for i in range(2, len(command), 2)
                                    if command[i].lower() == name)
                    immutable = {'error': ('ERR parameter is immutable at runtime'
                                 if name in NATIVE_IMMUTABLE else
                                 "ERR CONFIG SET failed (possibly related to argument '" +
                                 spelling + "') - can't set immutable config")}
                    if expected is None:
                        run.check(label + ' native immutable ' + key, result, immutable)
                    else:
                        root = ('TRACK-MAXKEYS-IMMUTABLE / D15' if name == 'tracking-table-max-keys'
                                else 'CONFIG-RUNTIME-IMMUTABLE / 68d-4')
                        compatible = expect(result, expected, root=root, known=immutable)
                        run.rows[key] = dict(target=result, redis=expected,
                                             known_difference=None if compatible else root)
                elif expected is not None:
                    run.check(label + ' oracle ' + key, result, expected)
                else:  # Tomo-only spellings retain their own type, but reject duplicates too.
                    run.check(label + ' native ' + key, result,
                              b'OK' if case == 'valid' else lambda r: is_error(r, 'ERR'))
                run.check(label + ' atomic retained ' + key, c.cmd('CONFIG', 'GET', name), old)
                run.check(label + ' transaction witness retained ' + key,
                          c.cmd('CONFIG', 'GET', witness), witness_old)
        # Each generic scalar family must reject noncanonical forms atomically.
        for name, bad in [('timeout', '01'), ('protected-mode', '0'),
                          ('aof-timestamp-enabled', '1'), ('tcp-keepalive', '01')]:
            before = c.cmd('CONFIG', 'GET', name, 'slowlog-max-len')
            reply = c.cmd('CONFIG', 'SET', 'slowlog-max-len', '17', name, bad)
            key = name + ':multi-invalid'
            run.rows[key] = reply
            if not run.oracle:
                run.check(label + ' ' + key, reply, run.reference[key])
                run.check(label + ' all values retained ' + name,
                          c.cmd('CONFIG', 'GET', name, 'slowlog-max-len'), before)


        # Exact oracle witnesses for notify.py's legacy invalid-flag assertions.
        notify_before = c.cmd('CONFIG', 'GET', 'notify-keyspace-events')
        run.check(label + ' notify error setup', c.cmd('CONFIG', 'SET', 'notify-keyspace-events', 'gKE'), b'OK')
        for bad in ('Qz', 'o', 'c', 'a', 'S', 'T', 'I', 'V', 'r'):
            key = 'notify-invalid-flag:' + bad
            reply = c.cmd('CONFIG', 'SET', 'notify-keyspace-events', bad)
            run.rows[key] = reply
            expected = {'error': "ERR CONFIG SET failed (possibly related to argument 'notify-keyspace-events') - Invalid event class character. Use 'Ag$lshzxeKEtmdn'."}
            run.check(label + ' exact ' + key, reply, expected if run.oracle else run.reference[key])
            run.check(label + ' retained ' + key, c.cmd('CONFIG', 'GET', 'notify-keyspace-events'),
                      [b'notify-keyspace-events', b'gKE'])
        run.check(label + ' notify error restore',
                  c.cmd('CONFIG', 'SET', 'notify-keyspace-events', notify_before[1]), b'OK')
        numeric_checks(run, label, c)
        extension_checks(run, label, c)
    boot_checks(run, mode, label, extra)


if __name__ == '__main__':
    raise SystemExit(main(probe))
