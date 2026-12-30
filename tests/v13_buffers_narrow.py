"""Compile the production segment queue with only its capacity type narrowed."""
from pathlib import Path
import re

source = Path("src/net/conn.h").read_text()
start = source.index("template <uint32_t Inline, size_t MaxSegmentBytes")
queue = source[start:source.index("\n};", start) + 3]
queue = queue.replace("SegmentQueue", "NarrowQueue")
for name in ("cap_", "ncap"):
    queue, changes = re.subn(r"uint32_t (\b" + name + r"\b)", r"uint8_t \1", queue)
    if changes != 1:
        raise ValueError(f"could not narrow {name} exactly once")
print("namespace tomo {")
print(queue)
print("}")
