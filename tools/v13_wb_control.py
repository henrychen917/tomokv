"""Emit the two WB byte controls from the expanded parent, with exactly one edit."""
from pathlib import Path
import sys
import source_tokens as cpp

# Keep the existing arm names. The byte thresholds they used to delete
# were retired by B3. Break each side of the release decision separately.
edits = {
    'cap': ('decision == wblat::Decision::Hold;', 'false;'),
    'large': ('decision == wblat::Decision::Hold;',
              'decision == wblat::Decision::Hold || decision == wblat::Decision::Slow;'),
}
source = str(cpp.read(Path('src/core/wb_rule.h')))
before, after = edits[sys.argv[1]]
if source.count(before) != 1:
    raise ValueError('lost WB byte control ' + before)
source = source.replace(before, after)
source = source.replace('"../net/conn.h"', '"src/net/conn.h"').replace('"wblat.h"', '"src/core/wblat.h"')
source = source.replace('"pull_measure.h"', '"src/core/pull_measure.h"')
Path(sys.argv[2]).write_text(source)
