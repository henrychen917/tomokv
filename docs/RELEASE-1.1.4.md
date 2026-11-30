# TomoKV 1.1.4

These notes describe TomoKV 1.1.4 (`1.1.4-cpp`) as released. It fixes one defect
of 1.1.3. Everything else is as described in the
[1.1.3 release notes](RELEASE-1.1.3.md), the [1.1.2 release notes](RELEASE-1.1.2.md),
the [1.1.1 release notes](RELEASE-1.1.1.md) and the [1.1 release notes](RELEASE-1.1.md).

## Fixed

| Defect in 1.1.3 | 1.1.4 behavior |
| --- | --- |
| With the io_uring network engine (the default), while a Lua script or function ran long enough to be busy, a connection whose receive had just switched from multishot to single-shot (for example after sending a command of 2 KiB or more) could not deliver `SCRIPT KILL`, `FUNCTION KILL` or `SHUTDOWN NOSAVE` on that same connection: the command was read only after the script ended, so with an endless script the client waited forever. The same commands sent on another connection worked. | The service that runs while a script is busy completes the connection's previous receive as the ordinary loop does and arms its next receive, so those commands are read and executed while the script runs. |

Why: in 1.1.3 a connection whose receives grow large switches from a multishot
receive to single-shot receives by cancelling the multishot request; that
request's final completion must be processed before the next receive can be
armed. The busy-script service skipped completions without data, including that
final one, so the connection had no armed receive until the script finished.
1.1.2 does not switch receive modes and is not affected.

## Tests

- `tests/busyrecv.py`: live regression covering EVAL and FCALL, `SCRIPT KILL`,
  `FUNCTION KILL` and `SHUTDOWN NOSAVE`, half-closed connections, connections
  that switched receive mode inside the busy window and connections already on
  single-shot receives, in fused and split modes, with 16 databases and with one.
- `tests/busyrecv_unit.cc`: deterministic schedules of a multishot receive's
  final completion inside the busy-script service (cancellation, empty buffer
  ring, end of file, final bytes, parked bytes, a full request window, receive
  errors); opt-in make targets `$(BUILD_ROOT)/busyrecv-unit` and
  `$(BUILD_ROOT)/busyrecv-db0-unit`.

## Performance

No hot path changed. The fix is confined to the busy-script service
(`src/core/script_busy.inc`); the code of every main command compiles to the same
instructions as in 1.1.3.

## Unchanged

Commands, replies, persistence files, defaults and every setting are as in
1.1.3. The [known limitations of 1.1.2](RELEASE-1.1.2.md#known-limitations)
still apply.
