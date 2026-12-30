# KEYS and SCAN

## Proof

The worker serializes one slice with edits of its shard. A key has at most one visible
slot across both tables between edits (including rehash, snapshot and generation
changes, see the invariants in flatstore.h). A version can survive only in an atomic
record. The existing cut, clock and physical database of the reader decide visibility.
The slice retains no slot, table or object. The group owns any copied reply names.

* The public SCAN cursor and the sparse index count in reversed binary. Increment
  clears the high ones of the masked home and sets its highest zero. An all-ones
  home ends the walk. This is exactly reverse, increment, reverse, even for input
  bits above the mask. COUNT, split homes and the index keep their former order.
  An EMPTY immediately before a live home rules out displacement into it. Erasure
  writes a tombstone and preserves this fact. Expiry still uses the full visitor.
* Sparse KEYS keeps the 32-bit reversed cursor. A complete index holds one
  position per visible slot of this database. With no deadlines or records the
  slice cannot edit it. Seek once and group equal positions, which the split
  rule keeps in one leaf. Check the database and the full 32 mixed bits in
  both probe runs. Each match uses one entry, so the last exhausts that
  position. Pause only after a whole position and resume at its successor.
  No leaf pointer survives. The ordinary reversed walk uses the same boundary
  if the index goes away, becomes partial or expiry or records need attention.
* For a dense walk the upper half records the initial power-of-two width W and
  the lower half the next home. Each key belongs to one range by the low bits
  of its mixed hash modulo W. A turn takes a nonempty interval [a,b) of the
  remaining homes. In each larger table, visit all its translates by W. In a
  smaller table, stop before the projected range wraps and filter by all the
  original bits. The two masks nest because capacities are powers of two.
* In each span every displaced key lies on a run of occupied words from its home.
  Probe past the end until EMPTY, at most one circuit including the span itself.
  Check the hash up to the first EMPTY, in the spill and throughout any folded
  span. In the interior, after an EMPTY, a row cannot have probed from outside.
  A row behind a tombstone or a hidden generation still belongs to the run.
* Visible slots use the usual expiry visit and record resolution. Record-only
  keys use the same interval, the existing last occurrence rule and absence
  from the slots. A move, rollback or promotion between slices changes neither
  the hash nor the interval. Thus every name visible throughout is covered once,
  including through a shrink. As before, this does not promise snapshot isolation
  for unversioned edits or suppress repeats allowed by public SCAN during shrink.

The number of unvisited initial homes decreases on each turn. Growth increases
the number of physical spans per logical home, so divide the existing grant by
that multiplicity, rounded down with one complete home as minimum. Stop at the
first fold or the end and charge actual homes. The divisor is the sum over
present tables of max(1, capacity / W). On M1 through M9 a stable table gives
one, a doubling in progress gives three, and a completed halving gives one.
A zero grant still visits one, an excessive grant ends at the boundary. A sparse
database among millions retains the database index. No clock or cache input
is needed. The bounds do not limit the length of one probe chain.

Only execute changes. Admission, ordering, migration, reply handling and
publication use the same tasks, barriers, cuts and service measurements.
The real store model in tests/key_walk_model.cc enumerates resize, passage
between records and slots, and walk orders, with read-local on and off.
It checks every prefix and the old cursor equation. The database index unit
checks grouped positions against a multiset and KEYS against the public walk
across the store model's orders. Both assume the store's slot, record and
reclamation invariants. Neither establishes scheduling or speed.
