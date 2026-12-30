# Choosing the first ready key

For BLPOP a b, taking from b is correct only if a was empty at the instant
the pop took effect. Checking a, letting someone push to a and then taking
a newly pushed element of b would give an impossible answer. This also
matters for a command that never has to sleep.

The initial scan holds read claims on earlier empty keys through the check
and removal at the selected key. A client that must sleep registers in the
first-in, first-out queues of its keys. Before a producer makes data available
it must consult the queue or leave a pending notice. A worker serving the
client takes responsibility for it once, checks the notices for earlier keys
and falls back to the full claim protocol when it cannot establish priority.
The strict path uses the full check unless the earlier keys can be checked
on the same shard.

What the worker of an earlier key owes is one flag for each shard. It goes up
before anybody can see the element and comes down when the clients at that key
have been asked. Between the two it is handed on without a gap: from the claim of
the unit that is about to write there, to the turn that is due, to the client that
stands first and could not take the element yet. A claim can leave the line before
its unit says that it is done, because any command that looks at the key takes
the claim out once the unit is decided. So whoever takes it out also marks the turn.
For the same reason a client that one worker has called keeps its places at all
its other keys, in every step, until it has its answer or is parked again.

A client is put down at its keys in rounds. A worker that has something for it
while a round is under way only notes which key that is, and the end of the round
goes there. If somebody else has taken the element by then, another round follows.
It begins with an empty note. With the old one it would go back to the empty
key every time and never come to rest, first in line at its other keys.

SWAPDB, DEBUG RELOAD and DEBUG LOADAOF are producers for every key at once.
They also give the waiting clients other keys: keys that one worker saw together
can lie apart afterwards. All of that happens under one boundary, in steps
that every worker completes before the next one starts. First the queues leave
their old shards. Then they are placed again, the wait learns whether one worker
still sees all its keys, and every worker marks its shards as due for a round.
Only then is anybody served. The mark lasts until the worker has asked everyone:
a notice with no round behind it would be settled by the worker's next pass.

XREAD BLOCK needs a common instant for all streams, including the initial
interpretation of `$`. So a client that names several streams is put down only
after one read of all of them. (Strict order does it only if one of them is read
from its end. An attempt that fails its check finds the ends again.) Register and
check again so an arrival between the scan and sleep is never lost. A wake starts
a fresh read of the streams. [`wait_end.py`](../../tests/wait_end.py) checks it
beside a client that adds to two streams at once.

## The end of a wait

In Redis, whoever waits is served before the next command runs. When the time of
a client ends, nothing can be there for it, and the answer nil is true by itself.
Here an element can already lie there while the turn of the client is still to come:
somebody in front of it has a move that is on its way through other shards, or a
database swap has not finished. So the clock alone must not end a wait.

The rule: nil says that nothing was there for the client at a moment after its
deadline. The deadline is judged like a read that comes now.

- All its keys are in one shard: the worker looks, at what has been decided and at
  what readers are shown. If both have nothing, the answer is nil. With several keys
  it looks twice: a transaction can be decided between two looks, and what it has
  moved from a key that comes later to one that has been looked at was seen at
  neither. Nothing moves twice meanwhile, because the worker has a part in every move.
- Several workers have the keys. Their looks would have no moment in common, so the
  connection's IO runs the command once more, over all keys at one instant. What
  it finds is the answer. A pop takes it only if nobody stands before this client
  at that key.
- It cannot be said now. Something is there, for this client or for somebody
  before it, or somebody is about to serve it, or a boundary holds the waiters:
  a swap is answered before they have moved, and until then their keys have
  the names of the other database. The deadline is asked again one tick of its clock
  later, a millisecond. The timer stays until the wait has ended.

Only the timer asks for that last run. Who is woken because something has come runs as
always, also when his deadline has passed on the way: it is his turn, and he takes
what is there or, as in Redis, is told that his first key is of another type.

Every nil has its moment that way: the look, or the instant of the last run, and both
are later than the deadline. Nobody waits forever for it, because as long as something
is there somebody is due to take it. He who has a move under way is settled by the
IO of his connection, a boundary has a last step, and the queue is asked after each.

The last run says nothing that a wait would not say. It counts no lookup, a key of
another type is nothing (it wakes nobody either), and who has lost the permission
meanwhile gets nil and no entry in ACL LOG. During CLIENT PAUSE no command runs, and
the time of a wait over several shards ends without one. CLIENT UNBLOCK ends a wait as
it stands.

[`wait_end.py`](../../tests/wait_end.py) holds up the client in front and lets the time of the one behind it end.
The random histories judge every nil by the same rule.

## Proof that waiter notifications can be collected

Each registered key has an entry in its shard's queue. Its worker publishes
`place` when linking the entry and clears it before erasing the entry. Only
the worker dereferences that pointer. A participant or the IO holding the
wait can test it to decide whether to notify the worker. A note retains
the wait and increments both waiter counts until the worker consumes it.
A participant can also retain a wait that never entered a queue, as when
a BLMOVE loses its source and returns to a closing connection.

The invariant is that every posted note has a worker with a registry.
Initially the pointer is null. Linking requires a registry. A sender
that sees the pointer with acquire has observed its publication. If the
worker unlinks before the note arrives, the registry still exists and the
worker clears the note and releases its reference even with no entry.
A database move transfers the queue under the boundary. The old worker
forwards a note for a moved key and the new worker checks its place again.

For a key with no place there is no queue to wake. Cancellation during
registration still uses the request flag and the last participant's
check in `blocking_leave`. Retirement follows the last participant, so
any remaining entry has been published by then. A queued note covers
further changes until the worker clears its mark before checking the entry.

After the last change, each worker service pass that takes a note shortens
its detached list. New notes wait on a separate head. With worker turns,
completed boundaries and no more moves, every retained note is released.
This assumes the registry lives with the shard until shutdown.
[`v13_waiters_litmus.py`](../../tests/v13_waiters_litmus.py) checks both
orders of posting and unlinking for two keys, including partial registration.
Always sending leaves an uncollectable note. Never sending can strand an
entry. The model covers neither kernel wake timing nor service rates.

## Checks

[`v13_pop_model.py`](../../tests/v13_pop_model.py) tests the order of the observations, also when a database swap brings the elements, and that every client comes to rest. [`v13_waiters_unit.cc`](../../tests/v13_waiters_unit.cc) takes the server itself through those steps. [`pop_count.py`](../../tests/pop_count.py) gives
each element a distinct identity and accounts for everything popped and
everything left. In three-second runs across seven server configurations
there were no lost or duplicate elements. Counting alone cannot detect
choosing the wrong key, which is why the order check is separate.
