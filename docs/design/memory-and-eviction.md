# Sharing a memory limit

With `maxmemory` set, each shard leases space from a single server budget.
A change that fits its lease needs only a local check. A shard short of room
can use spare capacity elsewhere. Splitting the limit equally would reject a
write on a busy shard even if most of the memory were free. At the limit,
eviction can also reach other shards.

For admission, add up what the affected keys bring in and what they displace.
For example, deleting keys inside EXEC should free room. A version waiting
only for cleanup can still appear in `used_memory`. Storage that local readers
can still use remains charged until reclamation. A configured limit therefore
cannot predict the process's resident size. See [versions](versions.md).

## Which keys are old

Each shard records the order of uses in steps. Under eviction, advance after
roughly the number of keys in the shard divided by `maxmemory-samples` have
entered the step. Also advance after a second with use. This keeps busy
periods from collapsing into a single timestamp, while quiet periods still
give OBJECT IDLETIME a clock.

The five bits on the key name a step. A table records its order and how many
keys still use that name. Never reuse a live name. If all names are occupied,
continue the open step while a background walk combines neighbouring steps.
Sampling and ties within a step still make eviction approximate.

## Checks

[`memory_budget_model.cc`](../../tests/memory_budget_model.cc) checks conservation of leases. [`memory_full.py`](../../tests/memory_full.py)
tests pressure during allocation, eviction and saves. [`use_steps.py`](../../tests/use_steps.py) checks
idle time and compares the survival of recently used keys with untouched
ones, on small and large databases under quiet and busy traffic.
