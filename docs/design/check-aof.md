# Checking an append-only log

Stop the server and run the check as the user who writes the files.
Pass the append-only directory, its manifest, or the configured data
directory if the append-only directory has its usual name.

```sh
build/tomokv --check-aof DIRECTORY
```

This mode reads the log with the startup reader and changes nothing.
For each file it reports the record count and last good offset. On damage,
look at the reported location and the readable records that a cut would
discard. A group number identifies changes that must appear together.

## Repair

Keep a separate backup. Use `--fix` after the path to cut a damaged tail.
Confirm with `yes` at the terminal. The optional `--yes` bypasses that
prompt. If readable data follow the damage, repair also requires
`--from-damage`. **This discards those readable data too.**

The tool saves the bytes to remove in `<file>.cut-<offset>` next to the
file and syncs the copy before truncation. It syncs the shortened file and
checks the whole log again. A cut cannot make half a group visible because
[recovery requires its closing marker](persistence.md).

| Exit status | Meaning |
| --- | --- |
| 0 | Clean on the final check |
| 1 | Damage detected. Consult the output for changes made |
| 2 | Check could not run, for instance because the log was busy or missing |

## Limits

An ending exactly between frames may look complete even if the device
lost later frames. A local check for open writers cannot exclude another
host on a network filesystem or a server about to open the log.
[`persist13_checkaof.py`](../../tests/persist13_checkaof.py) exercises the checker, repair and refusal paths.
