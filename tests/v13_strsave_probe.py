"""Count real record decodes and PEL row accesses, including the sizing pass."""
from pathlib import Path
import sys

source, target = map(Path, sys.argv[1:])
text = source.read_text()
if source.name == "t_stream.cc":
    anchor = "const std::vector<Slice>& previous_fields, RecordView& out) {"
    assert text.count(anchor) == 1
    text = text.replace(anchor, anchor + "\n    ++::record_visits;")
else:
    start = text.index("uint64_t groups_encoded_size(")
    end = text.index("bool stream_groups_snapshot_load(", start)
    body = text[start:end]
    loop = "for (const auto& [id, pending] : group.pending) {"
    row = "const auto& [id, pending] = *pos.pending;"
    assert body.count(loop) + body.count(row) == 2
    for anchor in (loop, row):
        body = body.replace(anchor, anchor + "\n            ++::pending_visits;")
    text = text[:start] + body + text[end:]
target.write_text("extern unsigned long long record_visits, pending_visits;\n" + text)
