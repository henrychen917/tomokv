#!/usr/bin/env python3
"""Every order of the steps of a sleep that waits for another worker (src/core/step_wait.h).

A sleeper with one waiting task, and a stepper that takes the step the task waits for, in the middle
of its other work. No state may be left in which the sleeper sleeps, the step is done and no wake is
on its way: only the park net would end that sleep. Each line of the two programs is one atomic step.
The fences of the code make this order the real one: each side writes, fences and then reads. Every
condition is taken out in turn, and each time such a state must appear."""
import sys

# What the code has to say for the model to be about it.
SOURCES = {
    'src/core/step_wait.h': ('fetch_or', 'atomic_thread_fence(std::memory_order_seq_cst);', 'Asked after the step.'),
    # In this order: announce, look, arm, check the bell. The last look before the sleep asks every door
    # of the worker, and the owner's bell is one of them.
    'src/core/io_loop.h': ('StepSleep step_sleep(srv_->step_sleepers(), idle_stats, self_->id(), fused_executor_->waits_for_steps());',
                           'const uint32_t swept = sweep<HasUnix, HasTls, kEp, Fused>();', 'self_->arm_blocked();',
                           'return credit_room || idle_work_pending(wb_groups)'),
    # Ring the bell, then read whether it is parked.
    'src/core/thread.h': ('return any_door_up(tasks, std::make_index_sequence<static_cast<size_t>(Door::Count)>{});', 'if (any_door_up(tasks)) return true;'),
    'src/core/server.h': ('raise<Door::Owner>(',),
    'src/cmd/scatter_engine.inc': ('const bool awaited = server.step_sleepers().any();',),
}
SLEEPER = ('announce', 'look', 'arm', 'check the bell', 'sleep')
STEPPER = ('step', 'read the line', 'ring the bell', 'read parked', 'wake')
CONTROLS = {
    'look again after the announcement': ('look', None),
    'announce before the look': ('announce', 'after look'),
    'arm before the bell is checked': ('arm', 'after check'),
    'check the bell': ('check the bell', None),
    'read the line after the step': ('read the line', 'before step'),
    'ring before parked is read': ('ring the bell', 'after parked'),
    'wake a parked worker': ('wake', None),
}


def programs(off):
    sleeper, stepper = list(SLEEPER), list(STEPPER)
    if off:
        what, where = CONTROLS[off]
        program = sleeper if what in sleeper else stepper
        program.remove(what)
        if where == 'after look':
            program.insert(program.index('look') + 1, what)
        elif where == 'after check':
            program.insert(program.index('check the bell') + 1, what)
        elif where == 'before step':
            program.insert(0, what)
        elif where == 'after parked':
            program.insert(program.index('read parked') + 1, what)
    return sleeper, stepper


def explore(off=None):
    sleeper, stepper = programs(off)
    #        sleeper pc, stepper pc, step, line, bell, parked, message, seen line, seen parked, asleep
    start = (0, 0, False, False, False, False, False, False, False, False)
    seen, todo, bad = {start: None}, [start], []
    while todo:
        state = todo.pop()
        a, b, step, line, bell, parked, message, saw, up, asleep = state
        following = []
        if a < len(sleeper) and not asleep:
            op, s = sleeper[a], dict(zip('abslepmwuz', (a + 1, b, step, line, bell, parked, message, saw, up, asleep)))
            done = len(sleeper)            # it went on with its task
            if op == 'announce':
                s['l'] = True
            elif op == 'look' and step:
                s['a'] = done
            elif op == 'arm':
                s['p'] = True
            elif op == 'check the bell' and bell:
                s['a'] = done
            elif op == 'sleep':
                s['z'] = True
            following.append(('sleeper: ' + op, tuple(s.values())))
        if asleep and message:
            following.append(('the wake arrives', (len(sleeper), b, step, line, bell, False, False, saw, up, False)))
        if b < len(stepper):
            op, s = stepper[b], dict(zip('abslepmwuz', (a, b + 1, step, line, bell, parked, message, saw, up, asleep)))
            if op == 'step':
                s['s'] = True
            elif op == 'read the line':
                s['w'] = line
            elif op == 'ring the bell' and saw:
                s['e'] = True
            elif op == 'read parked':
                s['u'] = parked
            elif op == 'wake' and saw and up:
                s['m'] = True
            following.append(('stepper: ' + op, tuple(s.values())))
        if not following and asleep and step:
            bad.append(state)
        for label, after in following:
            if after not in seen:
                seen[after] = (state, label)
                todo.append(after)
    trace = []
    state = bad[0] if bad else None
    while state and seen[state]:
        state, label = seen[state]
        trace.append(label)
    return len(seen), trace[::-1]


def main():
    for path, words in SOURCES.items():
        text, at = " ".join(open(path).read().split()), -1
        for word in words:
            at = text.find(word, at + 1 if path.endswith('io_loop.h') else 0)
            assert at >= 0, (path, word)
    failed = 0
    states, trace = explore()
    print(f'as built: {states} states, ' + ('nobody oversleeps' if not trace else 'OVERSLEEPS: ' + ' / '.join(trace)))
    failed += bool(trace)
    for control in CONTROLS:
        _, trace = explore(control)
        print(f'   without "{control}": ' + ('; '.join(trace) if trace else 'NOTHING BREAKS'))
        failed += not trace
    print('step_sleep model:', 'PASS' if not failed else f'{failed} FAILED')
    return bool(failed)


if __name__ == '__main__':
    sys.exit(main())
