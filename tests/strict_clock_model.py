#!/usr/bin/env python3
"""The clock of strict order (src/core/command_clock.h): every order of its steps.

A key k ends when the server's clock goes from 0 to 1. A command finds k alive and writes k1. Can anybody be told that k
has ended and find the old k1, although the command then comes and has found k alive? With all rules no order of the
steps leads there. Each rule taken out leaves orders that do.

Three stories, each beside a commit that holds M back and two workers who move the server's clock. A worker may have read
the machine's clock long ago, and that may have been set back since: what it says bears on nothing but where to go.
Whoever moves the clock waits. That nobody waits for ever is checked as well: no order gets stuck.
  unit    a command over several shards decides (announce, read `next`, ticket, publish, withdraw); a reader looks
  step    a command runs in one step of the worker that owns k; the same worker then serves a reader
  claims  the same, and then the reader claims its keys there, and another worker draws the reader's moment
"""
import sys

RULES = ("announce", "ask first", "ticket", "time first", "wait", "settle")


def seen(s):
    n = 0
    while n + 1 in s["out"]: n += 1
    return n


def draw(s, name):
    s["drawn"] += 1; s[name] = s["drawn"]


def publish(s, name): s["out"] = s["out"] | {s[name]}


# A step changes the state and says where its process goes on: a number, or None if it cannot run yet.
def other(s, pc, rules):
    draw(s, "v") if pc == 0 else publish(s, "v")
    return pc + 1


def mover(me):
    def ask(s, rules): s["next"] = 1; return True

    def look(s, rules): return "announce" not in rules or s["lane"] is None or s["lane"] >= 1

    def step(s, pc, rules):
        first = (ask, look) if "ask first" in rules else (look, ask)
        if pc < 2:
            if not first[pc](s, rules): return None
        elif pc == 2: s[me + "drawn"] = s["drawn"] if "ticket" in rules else 0
        elif seen(s) < s[me + "drawn"]: return None
        else: s["time"] = 1
        return pc + 1
    return step


def unit(s, pc, rules):
    if pc == 0: s["alive"] = s["time"] < 1
    elif pc == 1: s["lane"] = -1
    elif pc == 2: s["c"] = s["next"]
    elif pc == 3:
        s["lane"] = s["c"]
        if s["alive"] and s["c"] >= 1: s["lane"] = None; s["alive"] = False; return 99  # it takes that back and starts over
    elif pc == 4: draw(s, "t")
    elif pc == 5: publish(s, "t"); s["decided"] = True
    else: s["lane"] = None
    return pc + 1


def reader(s, pc, rules):
    take = [lambda: s.__setitem__("r", s["time"]), lambda: s.__setitem__("cut", seen(s))]
    if "time first" not in rules: take.reverse()
    if pc < 2: take[pc]()
    else: s["told"] = (s["r"] >= 1, bool(s["decided"]) and s["t"] <= s["cut"])
    return pc + 1


def owner(claims):
    def step(s, pc, rules):
        if pc == 0: s["at"] = s["time"]
        elif pc == 1: s["alive"] = s["at"] < 1; draw(s, "t")
        elif pc == 2: publish(s, "t"); s["decided"] = True
        elif pc == 3 and claims:
            if "settle" in rules and seen(s) < s["t"]: return None
            s["placed"] = True
        elif pc == 3: s["r"] = s["time"]
        elif pc == 4:
            if claims and s["moment"] < 2: return None
            if "wait" in rules and s["r"] > s["at"] and seen(s) < s["t"]: return None
            if not claims: s["cut"] = seen(s)
        else: s["told"] = (s["r"] >= 1, s["t"] <= s["cut"])
        return pc + 1
    return step


def moment(s, pc, rules):
    if not s["placed"]: return None
    if pc == 0: s["r"] = s["time"]
    else: s["cut"] = seen(s)
    s["moment"] = pc + 1
    return pc + 1


STORIES = {
    "unit": [(other, 2), (mover("a"), 4), (mover("b"), 4), (unit, 7), (reader, 3)],
    "step": [(other, 2), (mover("a"), 4), (mover("b"), 4), (owner(False), 6)],
    "claims": [(other, 2), (mover("a"), 4), (mover("b"), 4), (owner(True), 6), (moment, 2)],
}
START = dict(next=0, time=0, lane=None, drawn=0, out=frozenset(), v=0, t=0, c=0, r=0, cut=0, at=0, moment=0, placed=False,
             alive=False, decided=False, told=None, adrawn=0, bdrawn=0)


def explore(story, rules):
    steps = STORIES[story]
    first = (tuple(sorted(START.items(), key=lambda item: item[0])), (0,) * len(steps))
    known, todo, wrong, stuck = {first}, [first], 0, 0
    while todo:
        packed, at = todo.pop()
        s = dict(packed)
        if s["told"] == (True, False) and s["alive"] and s["decided"]: wrong += 1; continue
        moved = False
        for i, (step, last) in enumerate(steps):
            if at[i] >= last: continue
            new = dict(s)
            to = step(new, at[i], rules)
            if to is None: continue
            moved = True
            state = (tuple(sorted(new.items(), key=lambda item: item[0])), at[:i] + (to,) + at[i + 1:])
            if state not in known: known.add(state); todo.append(state)
        if not moved and any(pc < last for pc, (_, last) in zip(at, steps)): stuck += 1
    return len(known), wrong, stuck


def main():
    bad = 0
    # What a story needs. A step of one worker announces nothing, and there the clock may go on before the ticket is drawn.
    needed = {"unit": ("announce", "ask first", "ticket", "time first"), "step": ("wait",), "claims": ("settle",)}
    for story in STORIES:
        states, wrong, stuck = explore(story, RULES)
        bad += bool(wrong or stuck)
        print(f"{story:7} all rules: {states} states, {wrong} wrong, {stuck} stuck")
        for rule in needed[story]:
            _, wrong, _ = explore(story, tuple(r for r in RULES if r != rule))
            print(f"{story:7} without '{rule}': {wrong} wrong")
            if not wrong: bad += 1; print("  the model does not need this rule")
    print("ok" if not bad else "FAILED")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
