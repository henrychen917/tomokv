# Sampling a key in EXEC

## Proof

The transaction already places every shard, orders children on each participant,
registers the read cut and pins expiry time. Keep those participants, claims,
validation and publication. Change only which members of this command need a
sample. A one-shard read and the standalone strict probe retain their own scope.

* Receive and parse stamps the child with the physical database at its position.
  A read-only EXEC draws a shard from published counts when the parent dispatches,
  just like a plain draw. A writer cannot trust those weights for its own edits.
  Each execute worker first gives its current physical count for that database
  after earlier children on this shard. The last counts a weighted draw. A zero
  total just gives an arbitrary starting shard. Neither count is a visibility test.
* The selected worker samples physical slots or the database index. The usual
  read context supplies cut, origin, private versions and pinned time. A physical
  candidate which has a record must resolve to a live version. A probe miss
  continues through the existing bounded reservoir including visible names held
  only in records. The group retains that cursor across slices. An empty sample
  proves this shard empty at the read. In a multishard child, that alone opens
  one last stage over all other shards, including those with zero weight. Each
  uses the same rule. Only an empty set of samples gives nil. The empty string
  is a name. Error or abort follows the old completion path.
* Each active worker writes its own group, then decrements pending with acquire
  and release. Only the last reads the other groups and sets the next count.
  Its release of command.stage publishes that count and the new immutable mask.
  A participant acquires the stage before testing membership and records its
  completion for that stage once. An inactive worker checks only that mask and
  finished. The release of finished follows assembly. Each stage uses the
  existing wake of participants. Write back receives one assembled child as before.
* A nonempty membership set shrinks by one per completion. The stages progress
  from optional counts to one draw to optional remaining workers. There is no
  return to a prior stage. This fits the existing stage array regardless of
  shard count. Fair service, finite probe runs, the existing reservoir progress
  and a valid transaction cut are assumed. No new per-worker state or wait.

On M1 through M9 the mask sizes are the actual shard count, one selected worker,
and the complement. With a single hot key or a million expired rows, a lagging
count changes odds or causes more work but cannot authorize an answer. The
fallback weights a nonempty sample by at least its observed population. As in
plain RANDOMKEY, exact uniformity under lag, expiry or record-only names is
not claimed. No tuning parameter is involved.

The same audit found EXEC INFO keyspace. With no key or field deadlines an
unversioned slot contributes only one to its database. Start from worker counts,
subtract the physical occurrence of each record key, and add its visible
version. Range records, key deadlines and field deadlines keep the old walk.
This is the existing strict census identity, also valid for the default resolver.

The worker unit enumerates all arrivals and all live subsets of three shards
through the real stage functions and checks private edits and INFO. History
replay also overlaps a reader with two swaps of the only live name. Neither
test proves the underlying MVCC protocol or throughput.
