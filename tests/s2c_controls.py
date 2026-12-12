#!/usr/bin/env python3
"""Fix-removed production sources; compile and run only through lk-build."""
from pathlib import Path
out = Path('build/s2c-controls')
out.mkdir(parents=True, exist_ok=True)
s = Path('src/cmd/commands.cc').read_text()
needle = 'copy.set_script_allowed(script_allowed_at_boot(copy));'
assert s.count(needle) == 1
(out / 'commands.cc').write_text(s.replace(needle,
    'copy.set_script_allowed(script_legacy_name_allowed_at_boot(copy.name));'))
s = Path('src/cmd/scripting.cc').read_text()
for needle, replacement in [
    ('if (spec.script_extended() && command_name_is(spec, "TIME")) {', 'if (false) {'),
    ('if (!admission.maxmemory_enabled()) {', 'if (false) {'),
]:
    assert s.count(needle) == 1
    s = s.replace(needle, replacement)
(out / 'scripting.cc').write_text(s)
(out / 'stamp').touch()
