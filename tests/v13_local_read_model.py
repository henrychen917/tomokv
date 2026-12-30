#!/usr/bin/env python3
"""Two hand-written models of local reads: every order of steps, on sequentially consistent memory.
The memory orders of the reader window are the subject of v13_reader_window_litmus.py.

VIEWS. An owner writes a hash that has a view, and may move the views into a directory of twice the
size at any time before that. A reader looks the view up in its window, copies it and looks again; a
parser looks at a slot without a window. Wrong: a read that starts after the write was answered and
returns the old contents; a use of memory that was freed.

REPORTS. Readers put accesses into a log of two places; the owner may sleep. Wrong: an owner that
runs a command without having heard of an access that was accepted before; a reader that finds the
log full while the owner sleeps on with nobody to wake it.

Each model must hold as it is, reach something right, and fail with each of its rules removed."""
import sys


def explore(start, steps, wrong, right):
    """steps(state) yields the next states. Returns the first wrong state, or None, and whether
    anything right was reached."""
    seen, todo, good = {start}, [start], False
    while todo:
        state = todo.pop()
        if wrong(state): return state, good
        good |= right(state)
        for after in steps(state):
            if after not in seen:
                seen.add(after)
                todo.append(after)
    return None, good


# --- views -----------------------------------------------------------------------------------------
# Directory 0 is the old one, 1 the new one; a slot holds the view (1) or nothing (0).
# owner: list position; reader and parser: (position, directory they hold, view they hold)
def views(keep_old=True, wait_readers=True):
    order = ('fill', 'install')
    for grows in (False, True):
        owner = (order + (() if keep_old else ('free_old',)) if grows else ()) + ('drop', 'answer', 'free')

        def steps(s):
            o, current, slots, dirs, view, answered, r, p, blocked = s
            if o < len(owner):
                step = owner[o]
                n = dict(current=current, slots=slots, dirs=dirs, view=view, answered=answered, blocked=blocked)
                ok = True
                if step == 'fill': n['slots'] = (slots[0], 1)
                elif step == 'install': n['current'] = 1
                elif step == 'free_old': n['dirs'] = (0, 1)
                elif step == 'drop':
                    n['slots'] = (0, slots[1]) if current == 0 else (slots[0], 0)
                    n['blocked'] = r[0] not in ('idle', 'done', 'missed')  # a window that was open then
                elif step == 'answer': n['answered'] = True
                elif step == 'free':
                    ok = not (wait_readers and blocked and r[0] not in ('done', 'missed'))
                    n['view'] = 0
                if ok:
                    yield (o + 1, n['current'], n['slots'], n['dirs'], n['view'], n['answered'], r, p, n['blocked'])
            at, d, late = r
            new = None
            if at == 'idle': new = ('open', None, answered)
            elif at == 'open': new = ('dir', current, late)
            elif at == 'dir': new = ('copy' if slots[d] else 'missed', d, late)
            elif at == 'copy': new = ('again' if view else 'crash', d, late)
            elif at == 'again': new = ('dir2', current, late)
            elif at == 'dir2': new = ('done' if slots[d] else 'missed', d, late)
            if new: yield (o, current, slots, dirs, view, answered, new, p, blocked)
            if p == ('idle', None): yield (o, current, slots, dirs, view, answered, r, ('dir', current), blocked)
            elif p[0] == 'dir':
                yield (o, current, slots, dirs, view, answered, r, ('done' if dirs[p[1]] else 'crash', None), blocked)

        start = (0, 0, (1, 0), (1, 1), 1, False, ('idle', None, False), ('idle', None), False)
        bad, good = explore(start, steps,
                            lambda s: s[6][0] == 'crash' or s[7][0] == 'crash' or (s[6][0] == 'done' and s[6][2]),
                            lambda s: s[6][0] == 'done')
        if bad: return bad
        if not good: return 'no read was ever served'
    return None


# --- reports ---------------------------------------------------------------------------------------
def reports(take_first=True, wake_when_full=True):
    # reads left, reports in the log, accepted and not yet applied, owner awake, a command waiting,
    # a command that ran without a report, a reader was refused
    def steps(s):
        left, log, awake, waiting, wrong, refused = s
        if left:
            if log < 2: yield (left - 1, log + 1, awake, waiting, wrong, refused)
            else: yield (left - 1, log, awake or wake_when_full, waiting, wrong, True)  # goes to the owner
        if not waiting: yield (left, log, True, True, wrong, refused)                   # a command wakes him
        if awake:
            if waiting:
                yield (left, 0 if take_first else log, awake, False, wrong or (not take_first and log > 0),
                       refused and not take_first)
            else: yield (left, 0, False, waiting, wrong, False)                       # a pass, then sleep
    bad, good = explore((5, 0, False, False, False, False), steps,
                        lambda s: s[4] or (s[5] and s[1] == 2 and not s[2] and not s[3]),
                        lambda s: s[0] == 0 and not s[1])
    return bad or (None if good else 'the reports were never taken')


def main():
    failed = 0
    for model, rules in ((views, ('keep_old', 'wait_readers')),
                         (reports, ('take_first', 'wake_when_full'))):
        bad = model()
        print(('ok  ' if not bad else 'FAIL'), model.__name__, bad or '')
        failed += bool(bad)
        for rule in rules:
            bad = model(**{rule: False})
            print(('ok  ' if bad else 'FAIL'), model.__name__, 'without', rule, 'goes wrong' if bad else 'still holds')
            failed += not bad
    return bool(failed)


if __name__ == '__main__':
    sys.exit(main())
