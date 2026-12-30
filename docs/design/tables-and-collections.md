# Growing tables and finding keys

A save can still be reading the current table when more keys arrive.
Build a larger table alongside it. A cursor separates copied slots from
those still to visit. A change to a slot already visited must update the copy
as well. Otherwise switching tables could resurrect a deletion or lose an
insertion. Publish the copy only when complete and keep the old table alive
for its readers.

Start while there is room for one insertion per 16 slots. Each new key pays
for copying up to 16 slots, so even continuous insertion can finish the copy
before that space runs out. Spare worker turns can advance it too.

## Database index

Keys in different logical databases can share a shard. Index the keys of
each database so a walk of a small database need not inspect every key of
a large neighbour. Insertions, deletion, expiry and replacement must update
the index with the table. RANDOMKEY must weight shards by their live counts
or a key in a small shard would be selected too often.

With four workers and 16 shards, a complete SCAN COUNT 10 of ten keys
took 0.34 ms both alone and beside 200,000 keys in another database. Before
the change it took 65.4 ms alone and 1,077 ms beside the larger database.
There is a cost to locality. Flushing 200,000 keys beside two million rose
from 25 ms to 30–35 ms in the flush comparison.

## Collection work

An expanded collection can share an index with its prior version. Changes
still need to preserve rows that a reader can see. A stream delivery updates
its pending entries and cursor together. SORT retains its source and read
point through the final projection or STORE.

For ZRANDMEMBER, a sparse table makes repeated guesses expensive. Bound the
guesses by the bit width of the live count, then draw a fresh uniform live
rank. Each member must occur once across both tables. Drawing distinct
members uses a sparse shuffle so a small count needs only a small selection.

[`table_copy_unit.cc`](../../tests/table_copy_unit.cc) and [`v13_tables_model.py`](../../tests/v13_tables_model.py) check the copy boundary.
[`db_index.py`](../../tests/db_index.py) exercises database isolation. [`collfix.py`](../../tests/collfix.py) checks collection
replies and changes across representations.

## Merging HyperLogLogs

The gather still copies each input into the command. The last participant
checks every input, then uses the private destination buffer for the
result. Phase two installs a new string through the usual worker path.
An unchanged sketch still gets a write and an invalid cache bit.

**Proof.** Before each input, the scratch bytes are the elementwise maxima
of the earlier inputs (initially zero). Four six-bit registers occupy three
bytes, in low-bit-first order. Splitting those bytes at bits 6, 12 and 18
and taking maxima maintains the invariant. Rejoining the same fields writes
every bit once without ever reading past the buffer. The header comes from
the destination, or from the empty sketch for a missing destination.

For sparse inputs the destination goes first. Mark a position only when
a subsequent source raises its maximum. Inductively, the marked positions
are exactly those above the original destination, since maxima never fall.
At unmarked positions the old sparse update would do nothing, even after
promotion. Visiting the marked positions in increasing order therefore makes
the same splits, coalescences and promotion decision. A dense input makes
the entire set of marks irrelevant. These sizes all follow from the HYLL
format and the word type and are identical on M1 through M9.

The merge begins after the pending count joins all gather tasks. They
never revisit the payload. Later event checks use presence, and the apply
task gets the result by the usual publication. An error has no apply task.
This changes no wait, wake, yield or store lifetime. Each loop consumes an
input, opcode, bit or register. The comparison in
[`v13_pfmerge_unit.cc`](../../tests/v13_pfmerge_unit.cc) checks against
scalar packing and the full sparse update scan, including mixed inputs,
cache and reserved bytes, promotion and repeated sources. It does not
establish performance or test the kernel.

### Copy count and cycle samples

The v1.2.1 source at tag `v1.2.1` copied the gathered destination into
a temporary string in `hll::merge_result`. Then `compute_pfmerge` copied
the result into the apply vector. For an existing dense destination both
copies disappear. The unit checks that the vector retains its address,
and the coordinator moves that vector into the apply image. The gather
and immutable string install still copy their inputs as before. A sparse
destination that grows still uses the string updater. If a source is
dense, a sparse destination may need to grow its vector once.

On the [release sweep](multi-key-commands.md#measurements-on-28-december-2026),
the fill puts the same 20 integers in each of the first 1,000 sketches.
`STRLEN pf1` returned 77 bytes. The million-name range leaves the other
sources absent. Sampling `cycles:u` with a period of 2,000,003 in a second
pass over the PFMERGE cell showed `merge_result` falling from 33.3k to
0.23k cycles per command for 1,000 names and from 32.4k to 0.27k for a
million. These cells mainly measure skipping unchanged sparse registers.

With `OPT='--hll-sparse-max-bytes 0'` and 1,000 names, `STRLEN pf1` returned
12,304 bytes. In the same PRE → POST comparison the dense cell went
from 26.4k to 127.9k commands/s, p99 from 39.94 to 3.68 ms and user
cycles from 390.7k to 66.5k per command. Estimated cycles in
`merge_registers` fell from 180.3k to 7.3k. Those in `memmove` rose from
9.7k to 11.6k. The samples measure time spent copying across the server
and give no count of cold cache lines or copies.
