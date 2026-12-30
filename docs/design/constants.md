# How the server chooses its limits

A Redis setting such as `maxmemory` has the meaning given in
[Configuration](../configuration.md). Several other limits depend on the
machine or on work the server has already seen. A channel can be full even
when the server has plenty of memory. Its producer must stop, keep its
place and wake when the consumer makes room. Making the channel larger
would only postpone the same case.

## At startup

The server starts from the CPUs it may use, preferring separate cores.
An automatic worker count also respects the CPU quota rounded up, the
128-worker ceiling and a memory estimate. At least one worker starts.
The estimate compares the added cost of workers with 1/32 of available
capacity. It includes communication between pairs of workers. Counting
only the cost of one worker would miss the growth in those channels.

If the quota or the memory budget leaves CPUs without workers, the kernel
can place the workers anywhere in the allowed mask. Pinning every process
to the first few CPUs would leave the rest idle. With four simultaneous
servers on eight CPUs and a quota of 1.5 CPUs per server, each server
started two workers with access to all eight CPUs.

## While running

A worker can measure a pass and give [long reads](long-reads.md) a turn
on that scale. [LRU](memory-and-eviction.md) adapts to the number of keys
entering a step. [Concurrent writes](multi-key-commands.md) try different
amounts of outstanding work and compare completions. File encodings must remain
readable after moving data to another machine.

[Machine tests](../../tests/machines.py) check the resulting choices under
different resource limits. [The inventory check](../../tests/const_table.py)
also detects new and removed names. A change to the value of an existing
constant still needs review. See the [numeric inventory](../CONSTANTS.md)
for individual formulas, fallback values and the measured comparisons.
