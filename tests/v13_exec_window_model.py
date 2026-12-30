"""Small checks for docs/design/multi-key-commands.md. Run alongside claimlive_claims.py and the owner units."""
from itertools import permutations, product
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def source(path, *parts):
    text = ' '.join((ROOT / path).read_text().split())
    for part in parts:
        pos = text.find(part)
        if pos < 0:
            raise AssertionError(f'{path} changed at {part!r}, check the model')
        text = text[pos + len(part):]


def bindings():
    source('src/cmd/multi.inc', 'if (!state.first_visit && !TOMO_EXECONEWAVE_TEST(5))',
           'txn_blind_scan(', 'if (blind == TxnBlind::Crossing)', 'TxnPhase::Wounded',
           'bool multi_first_visit(', '!state.read_only && !state.attempt',
           'state.shards.size() > 1 && broad_all_finished(client.rob())',
           'dispatch->first_visit = multi_first_visit(*dispatch, client)', 'begin_dispatch()',
           'bool multi_exec_wait_ready(', 'worker_of_shard(task.shard) != owner) return true',
           'case ExecPollWait::OlderUnit:', '!state.place_blockers[state.slot(task.shard)].live()',
           'state.decision.aborted.load(std::memory_order_acquire) ||',
           'state.decision.epoch.load(std::memory_order_acquire) ||',
           'server.shard(task.shard).store().atomic_may_have_blind_records()')
    source('src/cmd/multi.h', 'struct TxnPlaceBlocker', 'bool live() const',
           'epoch->load(std::memory_order_acquire) == 0 && !aborted->load(std::memory_order_acquire)')
    source('src/core/broad_order.h', 'inline bool broad_all_finished(',
           'id = rob.flush_id(); id != end; ++id', 'op.state.load(std::memory_order_acquire)',
           'state != OpState::Done && state != OpState::AofWait) return false')
    source('src/core/ex_loop.h', 'uint32_t service_multi_retries(', 'bool clear = false',
           'if (!clear || srv_->blocking_waiters()) clear = service_txn_boundary<IofusedPrivateQueue>()',
           'if (!multi_exec_wait_ready(task, self_->id()))', 'task.look()', 'multi_retries_.rotate_fast()',
           'work += tell_wait(task, all)', 'continue;', 'clear = false;', 'resume(multi_retries_.pop(true))')
    source('src/cmd/txn_retry_queue.h', 'void rotate_fast()', 'if (node.runnable) clear_runnable(node)',
           'if (&node == fast_tail) return', 'fast_head = node.next', 'fast_head->prev = nullptr',
           'fast_tail->next = &node', 'node.prev = fast_tail', 'node.next = nullptr', 'fast_tail = &node')
    source('src/cmd/scatter_engine.inc', 'bool own_write_executed(',
           'older.state.load(std::memory_order_acquire)',
           'state != OpState::Done && state != OpState::AofWait', 'if constexpr (!Read) return true',
           'unit ? unit_ticket(server, unit->epoch) : client.seen()',
           'bool local_writes_pending(', 'rob.read_local_matching_writes(hash_at(i)) & ~checked',
           'checked |= slots', 'own_write_executed<Read>(server, client, older, ticket)',
           'pool.raise_cut(server, op, ticket)',
           'bool own_writes_open(', 'rob.read_local_write_conflicts(hash_at(i))',
           'return local_writes_pending<Read>', 'if (Read && ticket <= cut)',
           'writes->find(oldest, count, hash_at', 'own_write_executed<Read>(server, client, rob.at(command), ticket)',
           'if (Read && own != OwnWrite::None && ticket > cut)',
           'head && atomic_write && !force_atomic && origin_client && origin_client->has_atomic_group_io()',
           'own_writes_open<false>', 'head->prefix = true', 'return ScatterPrepare::Backpressure',
           'server.atomic_try_admit(')
    source('src/store/flatstore_atomic.inc', 'bool atomic_may_leave(', 'if (passed) return false',
           'if (!passed && needs_next) continue', 'passed && !atomic_refused(other) ? atomic_epoch(other) : 0',
           'passed && !needs_next && (!ticket || ticket >= epoch)', '.key_eq(key)) continue',
           'needs_next = true', 'ticket && ticket < epoch', '!ticket || ticket >= floor || ticket > cleanup_cutoff',
           'if (!i) first = {true, node->entry, node->index}', 'needs_next = false',
           'if (needs_next) return false', 'i ? atomic_around(index, *entry, i) : first')


def waits():
    # A poll may straddle any publication. Release of a pinned blocker and
    # a wound each give a step. Route, cache and blind-install checks are
    # local escape conditions on a poll, not sources of notifications.
    reasons = ('move', 'unpin', 'commit', 'abort', 'wound', 'cancel', 'blind')
    killed = set()
    cases = 0
    for mask in product((False, True), repeat=len(reasons)):
        moved, absent, decided, aborted, wounded, cancelled, blind = mask
        live = not (absent or decided or aborted)
        must_run = moved or not live or wounded or cancelled or blind
        for omit in ('', 'guard', *reasons):
            run = omit == 'guard' or any(bit and name != omit for name, bit in zip(reasons, mask))
            if run != must_run:
                assert omit
                killed.add(omit)
            cases += 1
    for order in permutations(('poll', 'release', 'signal')):
        if order.index('release') > order.index('signal'):
            continue
        for omit in ('', 'signal'):
            visible = pending = resumed = False
            for event in order:
                if event == 'release':
                    visible = True
                elif event == 'signal':
                    pending = omit != 'signal'
                else:
                    resumed = visible
            if not (resumed or pending):
                assert omit
                killed.add(omit)
            cases += 1
    assert killed == {*reasons, 'guard', 'signal'}
    return cases


def batches(keys, omit=''):
    # A fresh pipeline with known write hashes, no false positives. The two
    # owners install in either order. Decision, AOF completion and ordered
    # retirement are separate. Negative states denote unposted commands.
    end = (6,) * len(keys)
    states = {(-1,) * len(keys)}
    todo = list(states)
    while todo:
        st = todo.pop()
        steps = []
        for i, stage in enumerate(st):
            if stage == -1:
                if -1 in st[:i]:
                    break
                conflict = any(v < 4 and keys[i] & keys[j] for j, v in enumerate(st[:i]))
                if omit == 'overlap' or not conflict:
                    steps.append((i, 0))
            elif stage < 3:
                for bit in (1, 2):
                    if stage & bit:
                        continue
                    # The old owner gate can park an overlapping part. It
                    # cannot prevent another part from installing elsewhere.
                    if any(v < 4 and keys[i] & keys[j] & bit for j, v in enumerate(st[:i])):
                        continue
                    if any(v < 4 and keys[i] & keys[j] for j, v in enumerate(st[:i])):
                        return False
                    steps.append((i, stage | bit))
            elif stage < 5 or (stage == 5 and all(v == 6 for v in st[:i])):
                steps.append((i, stage + 1))
        if not steps and st != end:
            return False
        for i, value in steps:
            after = (*st[:i], value, *st[i+1:])
            if after not in states:
                states.add(after)
                todo.append(after)
    assert end in states
    return len(states)


def versions():
    # One occurrence in a bucket. Other occurrences may collide in the full
    # hash. 0 stands for undecided/refused, 1 for lower, 2 for equal, 3 for
    # higher and 4 for still protected by a cut. A second self occurrence
    # always disqualifies the record, independently of either name.
    killed = set()
    cases = 0
    for length in range(4):
        for nodes in product(range(-1, 5), repeat=length):  # -1 is a different key
            for at in range(length + 1):
                older = any(t >= 0 for t in nodes[:at])
                later = [(j, nodes[j]) for j in range(at, length) if nodes[j] >= 0]
                successor = later[0][0] if older and later else None
                safe = (not older or bool(later) and 0 < later[0][1] < 4) and all(t != 1 for _, t in later)
                for duplicate, omit in product((False, True), ('', 'exact', 'duplicate', 'lower', 'next', 'handoff')):
                    need = False
                    found = None
                    ok = not duplicate or omit == 'duplicate'
                    for j, t in enumerate(nodes):
                        if j < at and need:
                            continue
                        if t == -1 and omit != 'exact':
                            continue
                        if j < at:
                            need = True
                        elif t == 1 and omit != 'lower':
                            ok = False
                        elif need:
                            if omit != 'next' and t in (0, 4):
                                ok = False
                            found = j if omit != 'handoff' else None
                            need = False
                    ok &= not need or omit == 'next'
                    if ok != (safe and not duplicate) or (ok and found != successor):
                        assert omit, (nodes, at, duplicate)
                        killed.add(omit)
                    cases += 1
    assert killed == {'exact', 'duplicate', 'lower', 'next', 'handoff'}
    return cases


if __name__ == '__main__':
    bindings()
    # bit 1 and bit 2 say whether the command uses the common key on
    # that owner. Otherwise it names its own private key there.
    count = sum(batches(keys) for keys in product(range(4), repeat=3))
    assert not batches((1, 1), 'overlap')
    print(f'PASS {waits()} wait cases, {count} batch states, {versions()} cleanup cases including controls')
