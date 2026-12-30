#!/usr/bin/env python3
"""Two rules of the reply path, in every order of steps (docs/design/network-io.md has the proofs).

account  What a reply takes from its connection's output limit comes back once: op.h (Sink::reserve_limited,
         finish_output, clear_reply, reply_staged) and output_limit.h (Account::take, give, settle).
         Two replies are built by two workers while the IO retires, sends and switches the limit.
loans    A value on loan is freed once, after its last reply, and no command of the owner waits for a
         client: flatstore.h (borrow registry, flush reclaim) and t_server.cc (LoanControl).
         Two readers that may never read, one owner that flushes, overwrites and turns loans off and on.

Each rule is then taken out in turn, and the search has to find what breaks. The models are written by
hand; the statements that their steps stand for are looked up in the source (SOURCE), so that a change
there is noticed here. The third rule, how far a connection is read ahead, runs against the real header
instead: tests/v13_b2_window.cc.
"""
import itertools
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
# File, statement, how often, and the step of the model.
SOURCE = (
    ('src/net/output_limit.h', 'if (bytes > settled) charged.fetch_add(bytes - settled', 1, 'settle, up'),
    ('src/net/output_limit.h', 'else give(settled - bytes);', 1, 'settle, down'),
    ('src/exec/op.h', 'op_.set_receipt(op_.receipt() + n);', 1, 'noted'),
    ('src/exec/op.h', 'a->settled += take_receipt();', 2, 'retired, and staged in part'),
    ('src/exec/op.h', 'a->give(take_receipt());', 2, 'cleared, and a slot given up'),
    ('src/exec/op.h', 'a.give(op_.take_receipt());', 1, 'skipped'),
    ('src/store/flush_reclaim.inc', 'store.borrows_[at].retired = value;', 1, 'reclaim, a loan is out'),
    ('src/store/flush_reclaim.inc', 'if (fence) --*fence;', 2, 'reclaim, done either way'),
    ('src/store/flatstore.h', 'if (b.refs) return;\n        if (b.retired) {', 1, 'drain, the last one'),
    ('src/cmd/t_server.cc', 'if (!sh.store().drain_borrow_storage()) ++loan_control.lent;', 1, 'loans off'),
)


def explore(start, steps, wrong):
    """All states. Returns the number of them, or the first bad one with the steps that led there."""
    seen, stack = {start: None}, [start]
    while stack:
        state = stack.pop()
        following = steps(state)
        bad = wrong(state, following)
        if bad:
            path = []
            while seen[state]: state, step = seen[state]; path.append(step)
            return bad, ' > '.join(reversed(path))
        for name, after in following:
            if isinstance(after, str): return after, name
            if after not in seen:
                seen[after] = (state, name)
                stack.append(after)
    return len(seen)


# ---- account ---------------------------------------------------------------------------------------
# State: charged, settled, staged, limit on, switches left, pushes left, first reply not yet retired, and
# for each reply: phase (0 not issued, 1 building, 2 done, 3 retired), bound to the account, receipt, taken
# from the account but not yet written down, bytes in the buffer, next action of its script.
# Actions: (n, m) reserves n and writes m of them; 'clear' replaces the reply (or a parser retry gives its
# slot up); 'skip' suppresses it (CLIENT REPLY); 'stage' moves what is built to the connection and goes on
# (MGET, by the IO when the reply's turn has come); ('past', m) writes m bytes without the sink, which the
# compiler refuses (op.h, WritableReply). A push (pub/sub, tracking) enters the connection by itself.
def account(scripts, rule=''):
    def give(charged, n):
        return None if n > charged else charged - n

    def steps(s):
        charged, settled, staged, on, switches, pushes, head, ops = s
        out = []

        def put(name, charged=charged, settled=settled, staged=staged, on=on, switches=switches, pushes=pushes,
                head=head, ops=ops):
            out.append((name, 'a count below zero' if charged is None else
                        (charged, settled, staged, on, switches, pushes, head, ops)))

        def settle(name, charged, settled, staged, **more):
            """The IO puts `settled` to what the connection has staged."""
            if on:
                charged = charged + staged - settled if staged > settled else give(charged, settled - staged)
                settled = staged
            put(name, charged=charged, settled=settled, staged=staged, **more)

        for i, (phase, bound, receipt, taken, size, at) in enumerate(ops):
            def op(*new): return ops[:i] + (new,) + ops[i + 1:]
            who = f'reply {i}'
            if phase == 0 and (i == 0 or ops[i - 1][0]):
                put(f'{who} issued', ops=op(1, on, 0, 0, 0, 0))
            elif phase == 1 and taken:                                  # the worker writes its receipt
                n, m = scripts[i][at - 1]
                put(f'{who} noted', ops=op(1, bound, receipt + taken, 0, size + m, at))
            elif phase == 1 and at < len(scripts[i]):
                action = scripts[i][at]
                if action == 'clear':
                    back = size if rule == 'size' else receipt
                    put(f'{who} cleared', charged=give(charged, back) if bound else charged,
                        ops=op(1, bound, receipt if rule == 'twice' else 0, 0, 0, at + 1))
                elif action == 'skip':
                    put(f'{who} skipped', charged=give(charged, receipt) if bound else charged,
                        ops=op(1, False, 0, 0, 0, len(scripts[i])))
                elif action == 'stage':
                    if i == head:
                        moved = size if rule == 'size' else receipt
                        settle(f'{who} staged in part', charged, settled + (moved if bound else 0), staged + size,
                               ops=op(1, bound, 0, 0, 0, at + 1))
                elif action[0] == 'past':
                    put(f'{who} written past the sink', ops=op(1, bound, receipt, 0, size + action[1], at + 1))
                elif bound:
                    put(f'{who} took {action[0]}', charged=charged + action[0],
                        ops=op(1, bound, receipt, action[0], size, at + 1))
                else:
                    put(f'{who} built', ops=op(1, bound, 0, 0, size + action[1], at + 1))
            elif phase == 1:
                put(f'{who} done', ops=op(2, bound, receipt, 0, size, at))
            elif phase == 2 and i == head:                              # the IO retires in order
                moved = size if rule == 'size' else receipt
                settle(f'{who} retired', charged, settled + (moved if bound else 0), staged + size,
                       head=head + 1, ops=op(3, 0, 0, 0, 0, 0))
        for k in range(1, staged + 1):
            if rule == 'events':                                        # subtract what was sent instead
                put(f'{k} sent', charged=give(charged, k) if on else charged, settled=max(0, settled - k),
                    staged=staged - k)
            else:
                settle(f'{k} sent', charged, settled, staged - k)
        if switches:
            put('limit switched', on=not on, switches=switches - 1)
        if pushes:
            settle('push', charged, settled, staged + 1, pushes=pushes - 1)
        return out

    def wrong(s, following):
        charged, settled, staged, on, _, _, head, ops = s
        under_way = sum(receipt + taken for _, bound, receipt, taken, _, _ in ops if bound)
        if charged != settled + under_way: return f'charged {charged}, but {settled} staged and {under_way} under way'
        if on and head == len(ops) and not staged and charged and settled == staged: return 'idle, and still charged'

    idle = (0, 0, 0, 0, 0, 0)
    return explore((0, 0, 0, True, 1, 1, 0, (idle,) * len(scripts)), steps, wrong)


# ---- loans -----------------------------------------------------------------------------------------
# State: the value is in its table, loans in the registry, handed to the registry by its remover, freed,
# readers (0 idle, 1 reply unsent, 2 release on its way, 3 done), flush (0 not come, 1 under way,
# 2 answered), overwrites left, loans allowed, storage for the returns, switches left.
OWNER = ('lend', 'drain', 'flush', 'reclaim', 'overwrite', 'switch')


def loans(rule=''):
    def steps(s):
        attached, count, handed, freed, readers, flush, writes, allowed, storage, switches = s
        out = []

        def put(name, **new):
            now = dict(attached=attached, count=count, handed=handed, freed=freed, readers=readers, flush=flush,
                       writes=writes, allowed=allowed, storage=storage, switches=switches)
            now.update(new)
            out.append((name, tuple(now.values())))

        def remove(name, **new):
            """The owner has taken the value out of its table and is done with it."""
            if count and rule != 'free': put(name, handed=True, **new)
            elif freed: out.append((name, 'freed twice'))
            else: put(name, freed=True, **new)

        for i, r in enumerate(readers):
            def reader(to): return readers[:i] + (to,) + readers[i + 1:]
            if r == 0 and attached and allowed: put('lend', count=count + 1, readers=reader(1))
            if r == 1:                                                  # the client reads, or goes. Or never.
                if not storage: out.append(('read', 'a return without storage'))
                else: put('read', readers=reader(2))
            if r == 2:
                last = count == 1 and (handed or rule == 'early')
                if last and freed: out.append(('drain', 'freed twice'))
                else: put('drain', count=count - 1, readers=reader(3), freed=freed or last)
        if flush == 0:
            put('flush', flush=1, attached=False) if attached else put('flush', flush=2)
        if flush == 1 and not (rule == 'wait' and count): remove('reclaim', flush=2)
        if writes and attached: remove('overwrite', writes=writes - 1, attached=False)
        if switches:
            out_now = any(r in (1, 2) for r in readers)
            if allowed: put('switch', allowed=False, storage=out_now and rule != 'storage', switches=switches - 1)
            else: put('switch', allowed=True, storage=True, switches=switches - 1)
        return out

    def wrong(s, following):
        attached, count, handed, freed, readers, flush, *_ = s
        out = sum(r in (1, 2) for r in readers)
        if count != out: return f'{count} loans counted, {out} out'
        if freed and (attached or out): return 'freed while in use'
        if flush == 1 and not any(name == 'reclaim' for name, _ in following):
            return 'the flush waits for a client'
        if not attached and not out and flush != 1 and not freed: return 'never freed'

    return explore((True, 0, False, False, (0, 0), 0, 1, True, True, 2), steps, wrong)


def main():
    failed = 0

    def report(name, result, want):
        nonlocal failed
        good = isinstance(result, int) if want is None else not isinstance(result, int) and want in result[0]
        failed += not good
        what = f'{result} states' if isinstance(result, int) else f'{result[0]} ({result[1]})'
        print(('PASS ' if good else 'FAIL ') + name + ': ' + what)

    for file, statement, times, step in SOURCE:
        found = (ROOT / file).read_text().count(statement)
        if found != times:
            print(f'FAIL source: {file} has "{statement.splitlines()[0]}" {found} times, the step "{step}" stands for {times}')
            failed += 1
    if not failed: print(f'PASS source: {len(SOURCE)} statements that the steps stand for')

    actions = [(2, 2), (2, 1), (1, 0), 'clear', 'skip', 'stage']
    scripts = [p for n in range(3) for p in itertools.product(actions, repeat=n)]
    total, bad = 0, None
    for pair in itertools.product(scripts, repeat=2):
        result = account(pair)
        if not isinstance(result, int): bad = result; break
        total += result
    report(f'account, {len(scripts) ** 2} pairs of replies', bad or total, None)
    # Even a writer past the sink leaves no debt behind, for only receipts travel.
    report('account, a writer past the sink', account(((('past', 1), (2, 2)), ((2, 1),))), None)
    # Without its rules.
    less = (((2, 1),), ((2, 2), 'clear'))
    report('without receipts, a writer that writes less', account(less, 'size'), 'charged')
    past = ((('past', 1),), ((2, 2),))
    report('without receipts, a writer past the sink (NET.1)', account(past, 'size'), 'charged')
    report('a receipt that is not torn up', account((((2, 2), 'clear'), ()), 'twice'), 'charged')
    report('sent bytes subtracted, and the limit switched', account((((2, 2),), ((2, 2),)), 'events'), 'charged')

    report('loans', loans(), None)
    report('a flush that waits for the last loan (NET.4)', loans('wait'), 'waits for a client')
    report('a flush that frees what is lent', loans('free'), 'in use')
    report('a last return that frees what nobody removed', loans('early'), 'freed')
    report('loans off that drops the storage of the returns', loans('storage'), 'without storage')
    print('netfix model:', 'FAILED' if failed else 'all rules hold, and each is needed')
    return bool(failed)


if __name__ == '__main__':
    sys.exit(main())
