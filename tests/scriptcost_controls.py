#!/usr/bin/env python3
"""Emit fix-removed production variants; compile/run through a build lock."""
from pathlib import Path
root = Path(__file__).resolve().parents[1]
out = root / 'build/scriptcost-controls'
out.mkdir(parents=True, exist_ok=True)
commands = (root / 'src/cmd/commands.cc').read_text()
needle = 'copy.set_script_allowed(script_allowed_at_boot(copy));'
assert commands.count(needle) == 1
(out / 'commands.cc').write_text(commands.replace(needle, 'copy.set_script_allowed(false);'))
cache = (root / 'src/cmd/script_source_cache.h').read_text()
needle = 'if (local.generation != generation)'
assert cache.count(needle) == 1
stale = cache.replace(needle, 'if (local.generation == 0)')
# A removed script is also marked itself. Either check alone refuses it after a FLUSH.
needle = 'found->second->resident.load(std::memory_order_acquire)'
assert stale.count(needle) == 1
(out / 'cache.h').write_text(stale.replace(needle, 'true'))

needle = "            // Other threads' positive entries remain valid, and absence is never cached."
assert cache.count(needle) == 1
(out / 'store.h').write_text(cache.replace(needle,
    '            generation_.fetch_add(1, std::memory_order_release);'))
