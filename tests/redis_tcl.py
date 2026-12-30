#!/usr/bin/env python3
"""Run Redis's Tcl tests in a private external-server checkout."""
import argparse, base64, copy, hashlib, json, os, shutil, signal, socket, subprocess, sys, time
from collections import Counter
from pathlib import Path
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT/'tests'))
from _lib import Conn

HOOK = r'''
# unit/acl's first block only uses live command APIs. Admit that block on our
# owned external listener; later blocks requiring config files/restarts retain
# upstream's external:skip. Test bodies and assertions remain byte-identical.
if {[info exists ::env(TOMO_TCL_ACL_FIRST_BLOCK)] && $::env(TOMO_TCL_ACL_FIRST_BLOCK) eq "1"} {
    set ::cmdfix2_acl_first_block 1
    rename start_server cmdfix2_start_server
    proc start_server {options {code undefined}} {
        if {$::cmdfix2_acl_first_block} {
            set ::cmdfix2_acl_first_block 0
            if {$options ne {tags {"acl external:skip"}}} {
                error "unit/acl first-block setup changed"
            }
            dict set options tags {acl}
        }
        return [uplevel 1 [list cmdfix2_start_server $options $code]]
    }
}
# Upstream's empty-channel helpers send the unsubscribe but consume zero replies.
# These assertions then publish from another connection. Require all three
# actual removal acknowledgments before their unchanged zero-recipient checks.
if {[info exists ::env(TOMO_TCL_PUBSUB_FENCES)] && $::env(TOMO_TCL_PUBSUB_FENCES) eq "1"} {
    foreach {helper test channels} {
        unsubscribe "PUBLISH/SUBSCRIBE after UNSUBSCRIBE without arguments in tests/unit/pubsub.tcl" {chan1 chan2 chan3}
        punsubscribe "PUBLISH/PSUBSCRIBE after PUNSUBSCRIBE without arguments in tests/unit/pubsub.tcl" {chan1.* chan2.* chan3.*}
        sunsubscribe "SPUBLISH/SSUBSCRIBE after UNSUBSCRIBE without arguments in tests/unit/pubsubshard.tcl" {chan1 chan2 chan3}
    } {
        rename $helper cmdfix2_$helper
        proc $helper {client {channels {}}} [string map [list @HELPER $helper @TEST [list $test] @CHANNELS [list $channels]] {
            set result [uplevel 1 [list cmdfix2_@HELPER $client $channels]]
            if {$channels eq {} && $::cur_test eq @TEST} {
                set counts [consume_subscribe_messages $client @HELPER @CHANNELS]
                assert_equal 0 [lindex $counts end]
                puts "CMDFIX2-PUBSUB-FENCE acknowledged=3 remaining=0"
            }
            return $result
        }]
    }
}
# Receipt observer only: forwards every original packet unchanged.
rename send_data_packet harness5_send_data_packet
proc send_data_packet {fd status data {elapsed 0}} {
    if {$::client} {
        set out [open $::env(HARNESS5_TCL_EVENTS) a]
        set fields [list $status $::curfile $::cur_test $data $elapsed]
        set encoded {}
        foreach value $fields {
            lappend encoded [binary encode base64 -maxlen 0 [encoding convertto utf-8 $value]]
        }
        puts $out [join $encoded "\t"]
        close $out
    }
    harness5_send_data_packet $fd $status $data $elapsed
}
# Buffer a selected assertion's already-consumed replies. Emit them only when
# that assertion ends, so diagnostic output cannot pace its protocol steps.
if {[info exists ::env(GATE_TCL_REPLY_DIAGNOSTIC)]} {
    set ::wave14_reply_receipts {}
    rename ::redis::redis_read_reply ::redis::wave14_original_read_reply
    proc ::redis::redis_read_reply {id fd} {
        set code [catch {uplevel 1 [list ::redis::wave14_original_read_reply $id $fd]} result options]
        if {$::cur_test eq $::env(GATE_TCL_REPLY_DIAGNOSTIC)} {
            set command {}
            if {[info exists ::redis::curr_argv($id)]} {set command $::redis::curr_argv($id)}
            lappend ::wave14_reply_receipts [list $id $command $code $result]
        }
        return -options $options $result
    }
    rename send_data_packet wave14_reply_send_data_packet
    proc send_data_packet {fd status data {elapsed 0}} {
        if {$::cur_test eq $::env(GATE_TCL_REPLY_DIAGNOSTIC) && $status in {ok err exception}} {
            puts "REPLY-DIAGNOSTIC $::wave14_reply_receipts"
            set ::wave14_reply_receipts {}
        }
        wave14_reply_send_data_packet $fd $status $data $elapsed
    }
}
# Optional failure receipt: query state only after the original bounded wait
# has failed, then propagate its exact Tcl return options. Never retry it.
if {[info exists ::env(GATE_TCL_BLOCKED_DIAGNOSTIC)] &&
    $::env(GATE_TCL_BLOCKED_DIAGNOSTIC) eq "1"} {
    rename wait_for_blocked_clients_count harness5_wait_for_blocked_clients_count
    proc wait_for_blocked_clients_count {count {maxtries 100} {delay 10} {idx 0}} {
        set code [catch {
            uplevel 1 [list harness5_wait_for_blocked_clients_count $count $maxtries $delay $idx]
        } result options]
        if {$code != 0} {
            puts "BLOCKED-DIAGNOSTIC test=$::cur_test expected=$count result=$result"
            foreach query {{INFO clients} {CLIENT LIST} {LLEN mylist} {LLEN l1{t}} {LLEN l2{t}} {LLEN l3{t}}} {
                catch {r $idx {*}$query} observed
                puts "BLOCKED-DIAGNOSTIC query=$query observed=$observed"
            }
        }
        return -options $options $result
    }
}
'''

def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()

def stop(process):
    if process is None: return
    if process.poll() is None:
        os.killpg(process.pid, signal.SIGTERM)
        try: process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            os.killpg(process.pid, signal.SIGKILL); process.wait(timeout=5)
    # runtest can exit before its Tcl child after an exception.
    try: os.killpg(process.pid, signal.SIGKILL)
    except ProcessLookupError: pass

def slot_port_probe(source):
    # Upstream also reserves port+10000 for a cluster bus. External single-node
    # tests have no cluster bus; probing it leaves the ports of the slot
    # and collides with unrelated ephemeral connections in the 24000 range.
    paired = ('[catch {set fd1 [socket -server dummy_accept -myaddr 127.0.0.1 $port]}] ||\n'
              '            [catch {set fd2 [socket -server dummy_accept -myaddr 127.0.0.1 [expr $port+10000]]}]')
    single = '[catch {set fd1 [socket -server dummy_accept -myaddr 127.0.0.1 $port]}]'
    assert source.count(paired) == 1 and source.count('            close $fd2\n') == 1, 'upstream port probe changed'
    return source.replace(paired, single).replace('            close $fd2\n', '')


def prepare(source, dest, *, controller_port=None):
    if dest.exists(): shutil.rmtree(dest)
    dest.mkdir(parents=True)
    shutil.copytree(source/'tests', dest/'tests', ignore=shutil.ignore_patterns('tmp','*.so','*.o'))
    shutil.copy2(source/'runtest',dest/'runtest')
    shutil.copy2(source/'redis.conf',dest/'redis.conf')
    (dest/'src').mkdir()
    for name in ('redis-server','redis-cli','redis-check-rdb','redis-check-aof'):
        if (source/'src'/name).exists(): shutil.copy2(source/'src'/name,dest/'src'/name)
    helper=dest/'tests/test_helper.tcl'
    text=helper.read_text()
    # Upstream's default discovery omits moduleapi; include the supplied files.
    text=text.replace('    unit/type\n', '    unit/type\n    unit/moduleapi\n',1)
    marker='if {$::client} {\n    if {[catch { test_client_main'
    assert marker in text
    if controller_port is not None:
        # The gate gives a slot a few ports of its own. Do not scan into another job's slot.
        text = text.replace('find_available_port [expr {$::baseport - 32}] 32',
                            f'find_available_port {controller_port} 1', 1)
        util = dest/'tests/support/util.tcl'
        util.write_text(slot_port_probe(util.read_text()))
    helper.write_text(text.replace(marker,HOOK+'\n'+marker,1))
    (dest/'tests/tmp').mkdir(exist_ok=True)

def stream_errors(source, modern):
    # E.B03 changes only the error on an odd XREAD tail. Keep the neighboring
    # XREADGROUP assertion and every test in the upstream file.
    old = """assert_error "ERR Unbalanced 'xread' list of streams: for each stream key an ID or '$' must be specified." {r XREAD COUNT 1 STREAMS mystream }"""
    new = old.replace("ID or", "ID, '+', or")
    if source.count(old) + source.count(new) != 1:
        raise ValueError("expected one upstream XREAD odd-tail assertion")
    return source.replace(old, new) if modern else source.replace(new, old)

def info_replication_section(source):
    # The single-node server dropped its constant replication offset. Use the
    # live replication ID in both inclusion checks and the exclusion check.
    match = '[string match "*master_repl_offset*" $info]'
    if source.count('master_repl_offset') != 3 or source.count('assert { !'+match+' }') != 1 or \
            source.count('assert { '+match+' }') != 2:
        raise ValueError("expected the three upstream INFO replication section assertions")
    return source.replace(match, '[string match "*master_replid:*" $info]')

def tracking_default(source):
    # tracking-table-max-keys is fixed at the start here. The common cleanup sets it to its
    # default, which it still has: every test that sets another value is a named exclusion.
    line = "            r config set tracking-table-max-keys 1000000\n"
    if source.count(line) != 1: raise ValueError("expected one upstream reset of tracking-table-max-keys")
    return source.replace(line, "")

def admit_external(source, lines):
    """Drop external:skip in the named lines: blocks that need no more than an empty server.

    Upstream keeps them off external servers because they change its settings, and starts a
    private one. Here every file has its own server. Test bodies stay as they are."""
    text = source.split("\n")
    for number in lines:
        if not 0 < number <= len(text) or text[number - 1].count("external:skip") != 1:
            raise ValueError(f"no external:skip in line {number}")
        text[number - 1] = text[number - 1].replace("external:skip", "")
    return "\n".join(text)


def events(path):
    result=[]
    if path.exists():
        for line in path.read_text().splitlines():
            values=[base64.b64decode(v).decode('utf-8','replace') for v in line.split('\t')]
            if len(values)!=5: raise ValueError('incomplete Tcl event')
            result.append(dict(zip(('status','file','test','data','milliseconds'),values)))
    return result

def counts(observed, unit):
    result = dict(passed=0, failed=0, skipped=0, teardown_exceptions=0)
    complete = False
    for event in observed:
        status = event['status']
        if status == 'done' and event['data'] == unit:
            complete = True
        # Upstream closes the controller socket after done; its client reports
        # this EOF exception even on Redis itself. Preserve it, do not count it
        # as a failed assertion. Any exception before done still fails the file.
        elif (complete and status == 'exception' and
              'expected non-negative integer but got ""' in event['data'] and
              'read $::test_server_fd $bytes' in event['data']):
            result['teardown_exceptions'] += 1
        elif status in ('err', 'exception'):
            result['failed'] += 1
        elif status == 'ok': result['passed'] += 1
        elif status in ('skip', 'ignore'): result['skipped'] += 1
    return result, complete

def run_file(args, tree, unit, only=None, extra=(), server_args=()):
    folder=args.output/unit
    folder.mkdir(parents=True,exist_ok=True)
    event_path=folder/'events.tsv'
    event_path.unlink(missing_ok=True)
    data=folder/'data';data.mkdir(exist_ok=True)
    port=args.port
    command=['taskset','-c',args.cores,str(args.binary),'--port',str(port),'--bind','127.0.0.1',
             '--save','','--appendonly','no','--dir',str(data),'--enable-debug-command','yes']
    if args.mode!='redis':
        command+=['--thread-mode',args.mode,'--shards','16','--databases','16']
        command+=['--net-io',os.environ.get('GATE_NET_IO', 'uring')]
    else: command+=['--enable-module-command','yes']
    command += list(server_args)
    client=['taskset','-c',args.cores,'./runtest','--host','127.0.0.1','--port',str(port),
            '--singledb','--clients','1','--baseport',str(args.baseport),'--portcount','1',
            '--single',unit,'--durable','--timeout',str(args.idle_timeout),
            '--dont-clean','--dont-pre-clean']
    if only:
        for name in only: client+=['--only',name]
    client+=list(extra)
    start=time.monotonic();server=None;test=None;failure=None;rc=None;layout_attempts=[]
    with (folder/'server.log').open('w') as sl, (folder/'suite.log').open('w') as tl:
        try:
            with socket.socket() as probe:
                probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                probe.bind(('127.0.0.1',port))
            # The unchanged SMOVE assertion names fixed keys. TomoKV randomizes
            # their placement at boot; only its same-shard branch exposed this
            # WATCH regression. Reroll fresh boots, never skip an unarmed test.
            arm_smove = (getattr(args, 'arm_smove', False) and
                         args.mode != 'redis' and unit == 'unit/type/set')
            for attempt in range(128 if arm_smove else 1):
                server=subprocess.Popen(command,stdout=sl,stderr=subprocess.STDOUT,start_new_session=True)
                for _ in range(150):
                    if server.poll() is not None: raise RuntimeError('server exited during boot')
                    try:
                        c=Conn('127.0.0.1',port); reply=c.cmd('PING')
                        if reply=='PONG' or reply==b'PONG': break
                        c.close()
                    except (OSError,RuntimeError): pass
                    time.sleep(.05)
                else: raise RuntimeError('server not ready')
                armed=True
                try:
                    if arm_smove:
                        shards=[c.cmd('DEBUG','SHARD',key) for key in ('srcset{t}','dstset{t}')]
                        assert all(isinstance(s,int) and 0 <= s < 16 for s in shards), shards
                        armed=shards[0]==shards[1]
                        layout_attempts.append(dict(attempt=attempt+1,shards=shards,armed=armed))
                finally: c.close()
                if armed: break
                stop(server);server=None
            else: raise RuntimeError('SMOVE same-shard arming failed after 128 fresh boots')
            # gate.sh uses LC_ALL=C. Upstream files contain UTF-8 test names;
            # bind their decoding so the same assertion inventory survives it.
            test=subprocess.Popen(client,cwd=tree,env=dict(os.environ,HARNESS5_TCL_EVENTS=str(event_path),
                                  TOMO_TCL_ACL_FIRST_BLOCK='1' if unit == 'unit/acl' else '0',
                                  TOMO_TCL_PUBSUB_FENCES='1' if unit in PUBSUB_FENCED else '0',
                                  LANG='C.UTF-8', LC_ALL='C.UTF-8'),
                                  stdout=tl,stderr=subprocess.STDOUT,start_new_session=True)
            try: rc=test.wait(timeout=args.file_timeout)
            except subprocess.TimeoutExpired: failure='file deadline exceeded';rc=124
        except Exception as exc: failure=f'{type(exc).__name__}: {exc}'
        finally:
            stop(test);stop(server)
    observed=events(event_path)
    totals, complete = counts(observed, unit)
    row=dict(file=unit,mode=args.mode,**totals,complete=complete,exit_code=rc,error=failure,
             seconds=time.monotonic()-start,server_argv=command,suite_argv=client,
             server_exit=server.returncode if server else None,smove_layout_attempts=layout_attempts,events=observed,
             pubsub_fences=(folder/"suite.log").read_text(errors="replace").count(
                 "CMDFIX2-PUBSUB-FENCE acknowledged=3 remaining=0\n"),
             setup_stdout=(folder/"suite.log").read_text(errors="replace") if unit == "unit/printver" else "")
    (folder/'result.json').write_text(json.dumps(row,indent=2)+'\n')
    return row

# The assertions that HOOK fences, per file.
PUBSUB_FENCED = {
    'unit/pubsub': (
        'PUBLISH/SUBSCRIBE after UNSUBSCRIBE without arguments in tests/unit/pubsub.tcl',
        'PUBLISH/PSUBSCRIBE after PUNSUBSCRIBE without arguments in tests/unit/pubsub.tcl'),
    'unit/pubsubshard': (
        'SPUBLISH/SSUBSCRIBE after UNSUBSCRIBE without arguments in tests/unit/pubsubshard.tcl',)}

def setup_signature(data):
    """(command, reply) of an err raised by start_server-block code outside any test.

    --durable reports it as an unnamed err and abandons that block. It cannot be
    skipped by name, so the manifest names it exactly: the failing Tcl command
    and the server's reply line."""
    lines = [line.strip() for line in data.split('\n')]
    commands = []
    for index, line in enumerate(lines[:-1]):
        if line in ('while executing', 'invoked from within'):
            command = lines[index + 1]
            if len(command) > 1 and command[0] == command[-1] == '"':
                command = command[1:-1]
            if not command.startswith(('[srv', 'error ', 'uplevel')):
                commands.append(command)
    reply = next((line for line in lines[1:] if line.startswith(('ERR ', 'WRONGTYPE', 'NOSCRIPT', 'BUSY', 'OOM'))),
                 lines[0])
    return (commands[0] if commands else '', reply)

def setup_errors(row):
    return Counter(setup_signature(e['data']) for e in row['events']
                   if e['status'] == 'err' and not e['test'].split(' in tests/')[0])

def validate_passing(row, expected, known_setup_errors=(), setup_only=False):
    actual = [e['test'] for e in row['events'] if e['status'] == 'ok']
    known = Counter({(k['command'], k['reply']): k['count'] for k in known_setup_errors})
    observed = setup_errors(row)
    # Exactly the named block-setup errors, no other failure of any kind. runtest
    # exits 1 whenever it recorded any failure, including a named setup error.
    expected_rc = 1 if observed else 0
    fenced = sum(name in PUBSUB_FENCED.get(row.get('file'), ()) for name in expected)
    if fenced and row.get('pubsub_fences') != fenced:
        raise ValueError('unsubscribe completion fence missing or duplicated')
    if setup_only:
        # printver has no test{} block. Require its successful body output;
        # an empty or skipped file may never satisfy this explicit witness.
        import re
        if (row.get('file') != 'unit/printver' or expected or actual or
                len(re.findall(r'^Testing Redis version 7\.4\.10 \([0-9a-f]{8}\)$',
                               row.get('setup_stdout', ''), re.M)) != 1):
            raise ValueError('printver setup witness missing or duplicated')
    if ((not setup_only and (not expected or not actual)) or Counter(actual) != Counter(expected) or observed != known or
            row['failed'] != sum(observed.values()) or row['error'] or not row['complete'] or
            row['exit_code'] != expected_rc):
        raise ValueError('passing subset failed, incomplete, or assertion inventory changed')

def run_manifest_file(args, tree, unit, spec, extra, server_args):
    """Keep required assertions whose skipped predecessors changed their setup.

    The upstream zero-capacity check leaves slowlog-max-len=0. Its skipped
    successors normally restore capacity before the EXEC check. Run that
    unchanged check on a fresh server; retain the zero-capacity assertion and
    require both runs' exact assertion inventory and completion evidence.
    """
    row=run_file(args,tree,unit,extra=extra,server_args=server_args)
    fresh=spec.get('fresh_tests', [])
    if not fresh:
        return row
    folder=args.output/unit
    (folder/'primary-result.json').write_text(json.dumps(row,indent=2)+'\n')
    row['fresh_runs']=[]
    for index, name in enumerate(fresh):
        child=copy.copy(args);child.output=folder/'fresh'/str(index)
        part=run_file(child,tree,unit,only=[name.split(' in tests/')[0]],
                      extra=spec.get('extra_args', []),server_args=server_args)
        # Validate this receipt independently: a missing, duplicated or failed
        # isolated assertion cannot be covered by another segment's passes.
        try: validate_passing(part,[name])
        except ValueError as error:
            part['error']='; '.join(filter(None,(part['error'],str(error))))
        row['fresh_runs'].append(dict(test=name,result=str(child.output/unit/'result.json'),
                                     error=part['error'],exit_code=part['exit_code']))
        row['events']+=part['events']
        for key in ('passed','failed','skipped','teardown_exceptions','seconds'):
            row[key]+=part[key]
        row['complete']=row['complete'] and part['complete']
        row['exit_code']=row['exit_code'] or part['exit_code']
        row['error']='; '.join(filter(None,(row['error'],part['error']))) or None
    (folder/'result.json').write_text(json.dumps(row,indent=2)+'\n')
    return row

def load_manifest(path, redis_root, inventory):
    """The frozen subset: upstream bytes, required passes and NAMED known failures."""
    manifest=json.loads(Path(path).read_text())
    if not manifest.get('files'): raise ValueError('empty passing subset')
    for name, expected in manifest['support'].items():
        if sha(Path(redis_root) / name) != expected:
            raise ValueError('upstream support changed: ' + name)
    for unit, spec in manifest['files'].items():
        if inventory.get(unit)!=spec['sha256']:
            raise ValueError(f'upstream changed: {unit}')
        # A known failure is named, never silently dropped: it may not also be a
        # required pass, and every required file has at least one pass.
        required = {name.split(' in tests/')[0] for name in spec['passed_tests']}
        setup_only = spec.get('setup_only', False)
        if setup_only and (unit != 'unit/printver' or spec['passed_tests'] or spec.get('skip_tests')):
            raise ValueError('invalid setup-only witness: ' + unit)
        if (not spec['passed_tests'] and not setup_only) or set(spec.get('skip_tests', ())) & required:
            raise ValueError(f'manifest file has no required pass or skips a required test: {unit}')
        fresh=spec.get('fresh_tests', [])
        if fresh and (unit!='unit/slowlog' or fresh!=[
                'SLOWLOG - EXEC is not logged, just executed commands in tests/unit/slowlog.tcl'] or
                not set(fresh)<=set(spec['passed_tests'])):
            raise ValueError(f'invalid fresh assertion setup: {unit}')
        isolated = spec.get('isolated_tests', {})
        if (not isinstance(isolated, dict) or not set(isolated) <= required or
                any(not isinstance(reason, str) or not reason for reason in isolated.values())):
            raise ValueError(f'invalid isolated required tests: {unit}')
        # The upstream histogram file assumes Redis's default yes. TomoKV's
        # owner-selected default is no, so this explicit, bound file setup
        # enables the feature under test without editing upstream assertions.
        server_args = spec.get('server_args', [])
        if server_args and (unit != 'unit/latency-monitor' or
                            server_args != ['--latency-tracking', 'yes']):
            raise ValueError(f'invalid server arguments: {unit}')
        lines = spec.get('external_lines', [])
        if any(type(n) is not int or n < 1 for n in lines) or lines != sorted(set(lines)):
            raise ValueError(f'invalid admitted external lines: {unit}')
        # Only tag exclusions (file-level setup TomoKV cannot run); never a
        # second selection such as --only/--skipfile that could hide a test.
        extra = spec.get('extra_args', [])
        if len(extra) % 2 or any(flag != '--tags' for flag in extra[::2]):
            raise ValueError(f'invalid extra runtest arguments: {unit}')
        for known in spec.get('known_setup_errors', ()):
            if (set(known) != {'command', 'reply', 'count'} or not known['command'] or not known['reply'] or
                    type(known['count']) is not int or known['count'] < 1):
                raise ValueError(f'invalid known setup error: {unit}')
    return manifest

def main():
    p=argparse.ArgumentParser();p.add_argument('--redis-root',type=Path,default=Path('/opt/redis74'))
    p.add_argument('--binary',type=Path,required=True);p.add_argument('--mode',choices=['1s', 'redis'],required=True)
    p.add_argument('--cores',required=True);p.add_argument('--port',type=int,required=True);p.add_argument('--baseport',type=int,required=True)
    p.add_argument('--output',type=Path,required=True);p.add_argument('--only-files',default='')
    p.add_argument('--idle-timeout',type=int,default=60);p.add_argument('--file-timeout',type=int,default=240)
    p.add_argument('--resume',action='store_true');p.add_argument('--manifest',type=Path)
    p.add_argument('--controller-port', type=int)
    p.add_argument('--arm-smove', action='store_true')
    p.add_argument('--probe-tests', type=Path,
                   help='diagnostic named assertions, three fresh attempts each; never retries a verdict')
    args=p.parse_args();args.output=args.output.resolve();args.binary=args.binary.resolve();args.output.mkdir(parents=True,exist_ok=True)
    args.binary = Path(str(args.binary)).resolve()
    tree=args.output/'checkout';prepare(args.redis_root,tree,controller_port=args.controller_port)
    files=sorted([*args.redis_root.glob('tests/unit/**/*.tcl'),*args.redis_root.glob('tests/integration/**/*.tcl')])
    inventory={str(f.relative_to(args.redis_root/'tests')).removesuffix('.tcl'):sha(f) for f in files}
    units=list(inventory)
    if args.only_files: units=args.only_files.split(',')
    if args.manifest:
        manifest=load_manifest(args.manifest, args.redis_root, inventory); units=list(manifest['files'])
    if 'unit/info-command' in units and args.mode != 'redis':
        info = tree/'tests/unit/info-command.tcl'
        info.write_text(info_replication_section(info.read_text()))
    if 'unit/type/stream-cgroups' in units:
        modern = args.mode != 'redis'
        if not modern:
            version = subprocess.check_output([args.binary, '--version'], text=True).split()
            if not {'v=7.4.10','v=8.8.1'}.intersection(version):
                raise ValueError('unrecognized Redis XREAD version')
            modern = 'v=8.8.1' in version
        stream = tree/'tests/unit/type/stream-cgroups.tcl'
        stream.write_text(stream_errors(stream.read_text(), modern))
    if 'unit/tracking' in units:
        tracking = tree/'tests/unit/tracking.tcl'
        tracking.write_text(tracking_default(tracking.read_text()))
    if args.manifest:
        for unit in units:
            path = tree/'tests'/(unit+'.tcl')
            path.write_text(admit_external(path.read_text(), manifest['files'][unit].get('external_lines', [])))
    report=dict(mode=args.mode,binary=str(args.binary),binary_sha256=sha(args.binary),redis_version=(args.redis_root/'src/version.h').read_text(),
                inventory=inventory,rows=[])
    if args.probe_tests:
        if args.manifest or args.resume or args.only_files:
            raise ValueError('isolated probes cannot use a passing manifest or resumed receipt')
        probes = json.loads(args.probe_tests.read_text())
        if not probes or any(unit not in inventory or not names for unit, names in probes.items()):
            raise ValueError('empty or unknown probe inventory')
        probe_manifest = load_manifest(ROOT/'tests/redis_tcl_passing.json', args.redis_root, inventory)
        for unit, names in probes.items():
            spec = probe_manifest['files'][unit]
            for name in names:
                for attempt in range(1, 4):
                    child = copy.copy(args)
                    child.output = args.output / 'probes' / hashlib.sha256((unit+name).encode()).hexdigest()[:16] / str(attempt)
                    row = run_file(child, tree, unit, only=[name],
                                   extra=spec.get('extra_args', ()), server_args=spec.get('server_args', ()))
                    expected = [name+' in tests/'+unit+'.tcl']
                    try: validate_passing(row, expected, spec.get('known_setup_errors', ()))
                    except ValueError as error:
                        row['error'] = '; '.join(filter(None, (row['error'], str(error))))
                    row.update(probe=name, attempt=attempt)
                    report['rows'].append(row)
                    (args.output/'summary.json').write_text(json.dumps(report,indent=2)+'\n')
                    print(f"{args.mode} {unit} {name} attempt {attempt}: pass={row['passed']} fail={row['failed']} error={row['error']}", flush=True)
        if sha(args.binary) != report['binary_sha256']: raise ValueError('candidate changed during probes')
        return int(any(row['error'] for row in report['rows']))
    for unit in units:
        path=args.output/unit/'result.json'
        extra=[]
        server_args=[]
        if args.manifest:
            spec=manifest['files'][unit]
            server_args=spec.get('server_args', [])
            skipfile=args.output/unit/'skip.txt'; skipfile.parent.mkdir(parents=True,exist_ok=True)
            primary_skip=set(spec.get('skip_tests', ()))
            primary_skip.update(name.split(' in tests/')[0] for name in spec.get('fresh_tests', []))
            isolated = spec.get('isolated_tests', {})
            primary_skip.update(isolated)
            skipfile.write_text(''.join(name+'\n' for name in sorted(primary_skip)), encoding='utf-8')
            extra=['--skipfile',str(skipfile),*spec.get('extra_args',[])]
        if args.resume and path.exists(): row=json.loads(path.read_text())
        elif args.manifest: row=run_manifest_file(args,tree,unit,spec,extra,server_args)
        else: row=run_file(args,tree,unit,extra=extra,server_args=server_args)
        if args.manifest:
            row['skip_tests']=sorted(spec.get('skip_tests', ()))
            row['setup_errors']=[dict(command=c, reply=r, count=n) for (c, r), n in sorted(setup_errors(row).items())]
            expected = [name for name in spec['passed_tests'] if name.split(' in tests/')[0] not in isolated]
            try: validate_passing(row, expected, spec.get('known_setup_errors', ()), spec.get('setup_only', False))
            except ValueError as error: row['error'] = '; '.join(filter(None, (row['error'], str(error))))
        report['rows'].append(row)
        if args.manifest:
            for name, reason in isolated.items():
                isolated_args = argparse.Namespace(**vars(args))
                isolated_args.output = args.output / 'isolated' / hashlib.sha256(name.encode()).hexdigest()[:16]
                isolated_row = run_file(isolated_args, tree, unit, only=[name],
                    extra=spec.get('extra_args', ()), server_args=server_args)
                isolated_row['isolation_reason'] = reason
                expected = [label for label in spec['passed_tests'] if label.split(' in tests/')[0] == name]
                try: validate_passing(isolated_row, expected)
                except ValueError as error:
                    isolated_row['error'] = '; '.join(filter(None, (isolated_row['error'], str(error))))
                report['rows'].append(isolated_row)
        (args.output/'summary.json').write_text(json.dumps(report,indent=2)+'\n')
        print(f"{args.mode} {unit}: {row['passed']} pass {row['failed']} fail {row['skipped']} skip rc={row['exit_code']} complete={row['complete']}",flush=True)
    if sha(args.binary) != report['binary_sha256']: raise ValueError('candidate changed during suite')
    # With a manifest, validate_passing has already accounted for each named
    # setup error and recorded any other failure as row['error'].
    def failed(r):
        if args.manifest:
            return bool(r['error'])
        return r['failed'] or r['error'] or not r['complete'] or r['exit_code']
    return int(any(failed(r) for r in report['rows']))
if __name__=='__main__':sys.exit(main())
