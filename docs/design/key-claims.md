# How concurrent commands take their places

A claim reserves a key for a command that still needs to check or change it.
For example, two clients may both send DEL a b while both keys exist. The
sum of the replies must be two. Merely removing each key once would allow two
replies of one, which no serial execution can produce.

Check earlier work on the same connection **before** reserving a place.
Otherwise MSET a b may need a while an undecided change sits on b. A later
transaction can then hold a while waiting for SET b, which is behind the
undecided change. None can finish. A parked single write keeps its position
so newcomers cannot continually jump ahead.

Competing groups use age to resolve a conflict. A worker must give every
part another turn, including parts behind unrelated parked work. A retry
leaves room for the work that can unblock it. This progress argument assumes
that workers keep getting turns and that each successful visit ends.

DEL, UNLINK and MSETNX can reserve keys, check them and prepare their changes
on the first visit. The parts still share a decision. If a part refuses,
the other parts cannot expose their prepared changes.

## Checks

[`claimlive_model.py`](../../tests/claimlive_model.py) explores schedules and runs deliberately broken controls.
The bounded study covered 17,957,303 states across 1,822 runs in both engines.
[`v13_claims_unit.cc`](../../tests/v13_claims_unit.cc) checks the real queues. [`pipeline_deadlock.py`](../../tests/pipeline_deadlock.py) and
[`v13_d8_live.py`](../../tests/v13_d8_live.py) exercise competing clients and pipelines on a server.

## Storage of a key's line

A place must survive the turn that took it. Even a delete that found an
empty key may still need to exclude a later writer until another shard
answers. Blind MSET cannot represent this dependency. A second issue is
that WATCH, blocked clients and strict readers must still learn about
the end of a claim, including one which made no version.

### Proof of the index

* State and steps. Each shard has a directory, an array of positions and
  two disjoint lists, live and free. The worker alone finds, grows, links,
  edits and erases. A position holds its physical name, one inline holder
  or a list of holders, the existing waiter chains and the writer marks.
  A holder can have a back pointer. Every linked waiter has one.
* Initially there are no positions. An insertion compares hash **and**
  physical name, including the namespace and the whole-shard discriminator.
  Only after securing the name does it take a free position and link
  it into one bucket and the live list. Erasure requires an empty
  line and removes it from both before reuse. A second holder makes room
  for both before transferring the first. Thus allocation failure cannot
  lose a reservation, its order, dirty bits or lifetime pin.
* Only a full array grows. Allocate the directory before resizing. Moving
  a position cannot throw. Rebuild each chain from its owned hash and
  repair each held handle and each waiter via the unfiltered FIFO before
  returning. The write and EXEC subsets use those same waiter objects.
  A caller retains no iterator across insertion. Whole-shard walks that
  edit the table already copy the names first. The worker can dereference
  these handles until it unlinks them, before the release decrement that
  may let IO free the unit. Other workers can publish decisions, never
  change the links. Quiesced shard transfer transfers the entire table.
* Every walk consumes a finite list. Growth visits each live line and
  handle once. No new waits, wakeups or scheduling assumptions enter the
  age argument above. Resize work occurs in the worker's operation, never
  in receipt or reply. An empty shard needs no heap storage to start.
  All command families using the registry use the same representation.
* [The header test](../../tests/v13_key_table_unit.cc) exhausts all
  34,650 shuffles of three colliding names, checks reused positions
  under allocation refusal, and fails each allocation of a growth and
  sharing sequence. Removing either handle repair or the name comparison
  breaks the test. [The worker oracle](../../tests/txnorder_index_unit.cc)
  compares the ordering rules with a linear registry. Neither establishes
  allocator speed, fairness of the kernel or the duration of a worker turn.

The input is peak simultaneous lines on this shard. With no lines yet
there is no table. A first key needs one position. Doubling a full array
pays for each move with the insertions since the preceding growth and
permits masking. The directory uses the hash half above the router bits.
A second reservation is the first point where one cannot represent the
list, including many readers of one hot key. No machine data or clocks
are needed. Oversize growth fails before mutation.

| Machine | First use | Peak three distinct names | A single key with 10,000 holders |
|---|---:|---:|---:|
| M1, M2, M3, M4, M5, M6, M7, M8, M9 | 1 | 4 | 1 position plus a growing list |

A burst leaves the array reusable at its high water mark. Repeated keys
need no new positions. A wide claim still uses the existing whole-shard
rule where applicable.

### Proof of group storage

IO prepares all side storage before it can replace the caller's group
array. In a delete, the routed distinct positions partition the names by
shard. In other small groups, the same comparison as the existing short
scan keeps the first use and upgrades a repeated key to the strongest
mode. This includes a STORE whose destination is also a source. The
partition uses the route, never the order in which workers arrive. One
array holds at most the routed positions and one holds their bytes. On
M1 through M9 these lengths are the same for the same arguments, even for
empty keys. The existing index and whole-shard paths still build the large
or dynamic lists. The ordinary attempt owns the bytes past reply retirement.

Each participating slot now also stores its own wildcard intent. Only the
shard worker links this slot after the script PIN prefix. A linked slot has
kind 2, so repeated placement neither scans other units nor relinks it.
A new link takes the same watch reference as before, before a claim can
be published. An early abort on another worker cannot retire this worker
while it still owes completion. The slot lives until both record and
watch references drain, including the anchor itself.

On a decision or shutdown, the worker first unlinks the intent, finishes
both lists including dirty marks and blocked-client wakeups, and clears
the linked kind before dropping its reference with release ordering. IO's
acquire reads guard destruction. The unlinker never reads the slot again.
A unit intent with zero independent references is embedded and cannot
be freed or charged as a heap block. Allocated intents and script PINs
keep their own counts. Migration takes the whole shard, including its
list cursor. No extra message or wait is required. Cleanup still visits
each list entry under the existing budget and cannot keep an ended group
alive once all its references have drained.

The worker fixture `packed_group` in `atomic_survivors_unit.cc` checks
duplicate names, long-name lifetime, access modes and repeated placement.
The claims model covers decision orders. The fixture checks the storage
assumptions those orders need. Neither proves speed or scheduler fairness.


### Proof of name lifetime

A lookup can always borrow for its own duration. A **new** position can
also borrow when a worker immediately holds a packed group claim. The
name is in the attempt's byte array. Publication of the position and the
first inline holder is one worker step with no intervening allocation.
The worker's embedded anchor pins the bytes independently of holder
retirement. The holder cannot leave behind a waiter, dirty reservation
or mark without another party having opened the position.

Every new party either opens the name through the table or has a linked
handle already. The latter must itself have opened the position. Opening
an existing borrowed position first copies its bytes and namespace.
That copy finishes before the assignment and before the second party is
linked. If it fails, the original remains pinned and the failing
operation takes the ordinary error path. A promoted name stays owned
until erasure. An inspection can only use, finalize or remove an existing
entry. Growth moves borrowed pointers unchanged and rebinds owned short
strings. A second opening thus breaks the dependency on the first holder
even if the second party outlives it indefinitely.

On decision, withdrawal or teardown the worker finishes the claim before
dropping the anchor. A still-private position disappears at or before
this step, and a shared position already owns its name. Nothing waits
for a copy or another worker's permission. Each opening does at most one
copy. The rule depends on the number of parties, never a name length,
allocator size class or machine. The header test denies the promotion
allocation and later overwrites the first worker's bytes. The group
fixture denies allocation for an entire warmed worker turn and checks
each allocation refusal in packed preparation.
