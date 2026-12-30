"""Use C1p's real four-worker fixture and its ring and custody oracles."""
from pathlib import Path
import sys

text = Path(sys.argv[1]).read_text()
needle = 'config.key_lb = config.client_lb = 0;'
assert text.count(needle) == 1
text = text.replace(needle, 'config.key_lb = 1; config.client_lb = 0;')
text = text[:text.index('    // ---- cases ')]
print(text + '#include "tests/v13_c3_native.inc"')
