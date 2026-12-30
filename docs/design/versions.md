# Which old values survive a write

A change made on several shards needs one decision. Until then, readers may
need the displaced value. After the decision, readers that selected an earlier
point may still need it. Keep the versions those readers can select and
discard aborted changes as soon as it is safe. A save needs a settled image
of the value at its cut. A reply that borrowed bytes must keep those bytes
intact until the send completes.

## Room for history

The budget for retaining versions takes half the available space, leaving
the other half for work in progress. Include the allocation cost of the
version itself. A small payload can cost far more than its length. With
300 MB available the budget is 150 MB, enough for roughly 140 payloads of
1 MiB before additional overhead. Workers sample available space periodically
to keep the cost of measuring it off individual changes.

## When EXEC can edit a value directly

In the default engine a transaction made of eligible single-key operations
on one shard can finish in one call. The worker cannot run another client's
command in the middle. The decision must follow the edits in that same call.
A script or blocking operation would invalidate this argument.

Keep the previous value if another reader can need it or the transaction
could still be refused. This rules out direct edits across shards, with
local reads, during capture, under a memory limit or with the append-only
log enabled. Strict reads also need versions for certification. Commands
must still respect bytes on loan to a reply.

## Behind a command that nobody sees yet

This concerns strict order. A command over several keys, such as EXEC, a
script or COPY, is not visible the moment it is decided. The visible prefix
M must first pass its ticket, and M stands still while a commit with a
lower ticket is open. That takes a few instructions, or milliseconds if the
kernel stops the thread there.

The claims on its keys end with the decision. Suppose the command read `k1`
and wrote `k0`. A SET of `k1` waited for the claim and now goes on. Without
older versions of `k1` it would go straight into the table, where every
reader sees it at once. A reader could find the new `k1` beside the old
`k0`: the SET came after the command, the reader after the SET, and the
command after the reader.

**The rule.** Whoever comes after such a command is not seen before it. A
write that makes a version is safe, because it draws its ticket after the
decision. So a write to a key that such a command has read makes a version.
Each shard keeps these keys with the ticket of the command
(`order::UnseenReads`). A key is entered when the claim leaves, on the worker
and before the next write runs (`Shard::watch_finalize_queue`). The decision
can come from another worker at any moment, so nobody passes a claim that is
still in the line: a write that finds one decided takes it out first
(`watch_key_ready_impl`). A command within one shard has no claims and
enters what it has only read itself (`xshard_plain_prepare`). Keys leave the list when M has come to their
ticket. Until then they cannot be evicted or edited in place. A command that
wrote nothing enters nothing. Usually M is there before the claims go, and
the rule costs a load and a comparison per claim.

Holding the claims until M is there would make the writers wait, need a
wakeup of its own and miss the commands without claims.

**The next read of the same connection.** A command within one shard takes
its keys as they are now, which can be above M. A client need not wait for
the answer before it sends a read of one of these keys, and that read would
look at M and find an older value. So the list also keeps which connection
has looked at a key, and at which ticket (`Looks`). Its next read of the key
looks there at least (`atomic_resolve_internal`), a read of several keys
does so for all of them, and the answer waits until M is there. A command
over several shards needs none of this: its connection sends nothing on
before the answer is out.

**Why it is enough.** A version stands at its ticket. A change of the table
stands behind everything that M covers and before everything else. Take a
write W and what must come before it. If W replaces a version that is not
covered, W makes a version with a later ticket. What its connection did
before is covered by the gate of strict order. That leaves a command that has
read the old value. If it is undecided, W waits for its claim. If it is
covered, W may change the table. Otherwise the key is on the list, and W
draws its ticket now, after that of the command. Nobody waits for the list,
and M waits only for commits that have drawn a ticket and not yet stored
their decision. None of those waits for a claim, so M reaches every ticket.
This assumes that every change of a key asks `atomic_needs_version` or the
claims. The end of a lifetime asks neither. The section after the next is about that.

## Behind a write of its own

This, too, concerns strict order. A read of several keys looks at each of
them at M, wherever M is at that moment. A check afterwards tells whether
the values belong to one moment. But a connection finds what it has written
itself at any M, and with it whatever that write stands on. Suppose a script
has changed `k0` and `k1`, and M is not there yet. Now the connection writes
`k0` and reads both. At `k0` it finds its own write on top of the script, at
`k1` the value from before the script. The check compares with M as it is
then. If M is still in front of the script, both values look right.

**The rule.** A reader hands in only what M covers. The resolver reports the
ticket of what it has found above M (`order::resolved_above`). Before an
worker counts its part as done, it waits until M has reached the highest of
them. Every check comes after all parts, and so does the cut that a reader
with claims draws for all its keys. So both cover the script. They find `k1`
out of date, and the read starts over. A command whose keys lie in one shard
has no check afterwards. There the cut is raised before the first key is read.

The wait is for the same commits as above, those that have drawn a ticket
and not yet stored their decision, and ends for the same reason. A reader
that finds nothing of its own above M pays for a comparison per key.

## One clock in strict order

A command finds `k` alive, writes `k1` and is decided. Before M has passed
its ticket, the lifetime of `k` ends. Whoever is told so now, and reads the
old `k1`, contradicts the command, which will come and has found `k` alive.

**The rule.** The server has one clock for all commands, and it goes on only
when everything can be seen that has been decided by an earlier time
(`CommandClock`, [`command_clock.h`](../../src/core/command_clock.h)). So a reader who finds a key over by this
clock sees every command that has found it alive.

1. Whoever finds the clock behind the machine's moves it on. First he writes
   down where to. Then he waits until no announcement has an earlier time,
   reads the last ticket drawn, waits until M has reached it, and sets the
   clock.
2. A command over several shards announces its decision and then reads where
   the clock wants to go. It starts over if one of its keys has ended by then.
   Otherwise it draws its ticket, publishes the decision and takes the
   announcement back.
3. What runs in one step of one worker announces nothing. Before the worker
   goes on to a later time, or lets another worker choose the moment for
   keys of its own, it waits until everything it has decided can be seen.
4. A reader takes the time first and then the cut that it reads at.

In 1 and 2 each side writes before it reads, so at least one of them sees
the other. The proof stands in `command_clock.h`, and what the machine's clock
does plays no part in it. [`strict_clock_model.py`](../../tests/strict_clock_model.py) tries every
order of the steps in three stories. Each rule that a story needs, taken out,
leaves orders in which a reader is wrong. [`strict_hidden_lifetimes.py`](../../tests/strict_hidden_lifetimes.py) holds M
still while a key ends that a command has found alive.

The waits under 1 and 3 are for a few instructions of other threads, or for as
long as the kernel keeps one of them from running. They end, however closely
commits follow each other: once it is written down where the clock is to go,
no announcement gets an earlier time, and the last ticket is read once. A
worker that has announced or drawn something itself does not ask for the time
before that is published. So the clock is never behind the machine's when
somebody asks. It never goes back. If somebody sets the machine's clock back,
this one stands until that has caught up, and lifetimes are longer by at most
as much. How long a client waits in BLPOP goes by the machine's clock.

The default order needs none of this. There a decided command may be shown to
others later than its reply. It goes by the machine's clock, as Redis does.

[`strict_seen_model.py`](../../tests/strict_seen_model.py) tries every order of the steps for twelve sets of
up to five commands and asks whether any order of the commands explains the
replies. Each rule taken out leaves runs that none explains.
[`strict_seen.py`](../../tests/strict_seen.py) holds M still and tries 417 pairs of a command and a write, and 252
reads behind a write of their own connection.
Writes that arrive while the command is under way are the subject of the
programs `strict-behind-unit` in [`programs`](../../tests/history/programs).

## One word decides a unit

A command over several keys and an EXEC take effect at one moment: when
the ticket is stored in the decision word. The claims, the versions and the
notes for WATCH all point to this word. Whoever finds the claims over finds
the versions decided and the watchers told.

A command inside an EXEC with keys on several shards has a state of its own,
and an error flag of its own: if it fails, the EXEC goes on without it. It
has no word of its own (`publish_epoch`). In 1.2.1 it had one, and the EXEC
copied the ticket there after its decision. In between, another worker could
find the EXEC over, let the next one on to the key and check what that one
watched. The note that the key had changed still said undecided, and so the
next EXEC ran, too. The claims of a transaction knew of the gap and made the
missing copy themselves. The check of WATCH did not.

A command that has failed can still get a ticket, with its batch or with the
EXEC around it. It raises its flag before that. So whoever asks for both
reads the ticket first.

## Proof of reusing a cleanup floor

Each IO publishes the least successor of the cuts it holds. During
registration a slot can be lower than the final cut. A reader publishes,
confirms the commit watermark, then raises its slot if needed. Retirement
can raise or clear it. This is the order in `register_snapshot` and
`plain_hold_begin`. An existing hold already covers a joining reader.
The watermark cannot go backwards during service. Recovery sets its
starting value before service and the server creates fresh worker state.

A read that comes while nothing of its connection is under way gets a stamp
but holds no cut. Until its worker runs it, a version that it could see at
its stamp can leave. If it leaves from between an older one that has to stay
and a newer one, the newer takes over the value of the older. At its stamp the
read would find that older value, less than everybody saw when it came. If it
leaves from the front of the list, the table has its value from then on, and so has
every read of the key. A transaction can have written two keys of the shard, and the
version of the second has to stay, behind one that is still open. At its stamp a read
of both keys would find the transaction at the first and not at the second.
So a shard remembers up to which ticket versions have left it
(`FlatStore::atomic_cleaned`). Only its worker writes and reads that word,
and it moves with the shard. The worker raises the cut of such a read to it.
The slots of the readers could not tell: one that is just beginning has
published a cut that it may still raise, so for a moment their minimum can
be lower than what cleanup has used before. A held cut is never below the
word: a cleanup that missed its slot has an older cutoff, and one that saw
it stays behind it. So this read does not get ahead of a later one of its
connection either. The slices of a long `SCAN` do the same each time they
go on.

At the first shard needing cleanup in a pass the worker reads the commit
cutoff C, then samples the IO slots. The loads, slot publications and
reader confirmations are sequentially consistent. Suppose a full scan
found a finite positive minimum F. Any reader with a confirmed cut below
F−1 still live after the scan would have to publish after the scan's
load of its slot. Otherwise its slot would have prevented that minimum.
Its confirmation would therefore follow the load of C and give at least
C. **Only if F−1 ≤ C** does the scan certify all tickets below F, now
and for later passes. A reader can publish a lower provisional number
later, but cannot use that number without confirmation.

The worker keeps that F and the position of a slot that supplied it, in
the spare bytes of its physical drain budget. No reader or reply worker
writes it. On a subsequent pass the worker still takes a fresh cutoff.
If the current slot there is F, a full scan could advance no further at
that load and the previous scan certifies everything below F. It does
not matter if the same number came from a different reader. A different
value, absent position, empty scan or uncovered minimum requires a full
scan. A released reader can thus cost at most one more check. There is
no retry. A sweep still tests each ticket against both bounds, and
shard-specific floors still resample after the cutoff. Exact floor
queries for waits, wakes and other users do not consult this state.

[The model](../../tests/cleanup_floor_model.cc) steps the real header one
load at a time with two readers, two commits and two cleanup passes.
It checks all interleavings, including a reader stalled between publication
and confirmation. Removing the cutoff condition or the confirmation can
pass a live cut. Omitting the slot check can leave work behind after a
retirement. The model requires sequentially consistent slot loads and
tests the one-load case. It assumes the registration order above and does
not model the hardware or predict how often the same minimum persists.

## Proof of the restart point behind a stuck head

The worker first walks the prefix as before. If the same head stays, the
remaining allowance goes to a walk behind it. The worker appends at the
tail, advances the cursor over a retained record, or unlinks its successor
and keeps the cursor. A different head clears the cursor. A change in the
shard's freed count outside this walk invalidates both saved positions
before either is followed. This covers prefix cleanup, range release and
reuse of an address. Without that counter the worker starts at the head.
The index, list and count all belong to the shard through handoff.

A committed ticket `t` passes exactly when `t < floor && t <= cutoff`.
Plain tickets are fixed at install. A group publishes its final decision
with a release of its ticket, including the child error flag of an EXEC.
The walk acquires the ticket **before** reading that flag. An unpublished
decision or the cancellation sentinel gives zero and cannot certify a
skip. A refusal still goes to withdrawal regardless of ticket.

On the ordinary path every retained record before the first undecided one
is decided and failed the ticket test. The worker keeps a lower bound on
all such tickets by taking the minimum over **every** retained ticket
that failed the test, including inversions after an undecided record.
Appending does not alter any earlier ticket. A partial visit resumes at
the next link. At the tail, if the minimum can pass, the worker starts
again at the head. Otherwise no ticket in the skipped prefix can pass
and the worker resumes immediately before the first undecided record,
if any. An old minimum can only cause an extra look.

A failed key handoff or rollback ends that shortcut. The worker keeps
the floor instead of the retry position and uses the original full
retry on a floor change, an undecided record or a removal. The minimum
still catches a cutoff advancing at a fixed floor. No hint authorizes
reclamation. The per-key test, value handoff, reference drop and reader
retirement all run in their original order.

Each examined successor consumes one visit and either leaves or moves
behind the cursor. No append goes ahead of an existing successor. As
before, retries require the walk to reach the tail and the worker to get
another allowance. For a finite list this takes at most one visit per
remaining record. There is no new wait or wake, and no work for the
connection or reply loops. Neither speed nor progress under unbounded
arrivals is proved here.

`sweep_orders` in [versions_unit.cc](../../tests/versions_unit.cc)
tries every order of two decisions, an append, two bounds and two visits
on the real store, including refusal with a positive ticket.
`sweep_revisits` counts actual visits and tests cutoff-only progress.
The versions model below checks the key handoffs separately.

## Checks

[`versions_unit.cc`](../../tests/versions_unit.cc) and [`versions_kept.py`](../../tests/versions_kept.py) check retention.
[`watch_decided.py`](../../tests/watch_decided.py) stretches the decision of an EXEC and sends others into it.
[`v13_inplace_model.py`](../../tests/v13_inplace_model.py) explores the visibility of edits in a bounded model
with 20,460 states. [`v13_txncost.py`](../../tests/v13_txncost.py) compares effects such as WATCH,
notifications and the bytes of a reply with Redis.
