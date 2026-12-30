"""Report the physical sites on a locally regenerated S1 and D-W5 tree.

Includes declarations, inactive branches and both R7 outputs. This is a
review aid, not a proof of call reachability, ordering, or ownership.
"""
from collections import Counter
from pathlib import Path
import re
import sys

root = Path(__file__).resolve().parents[1]
groups = {
    "scope": r"require_read_local_capture|publish_read_local_(?:parked|quiescent)|ReadLocalScope|foreign_window\.close",
    "epoch": r"(?:publish|require|resume|refresh|wait)_read_local_\w+|read_local_(?:publication|epoch|grace_floor)",
    "capture": r"read_local_(?:prefetch(?:_capture)?|capture\w*|validate|probe\w*|state_acquire)|foreign_read_(?:cell_epoch|key_unsafe)|hash_view_(?:acquire|present)",
    "accept": r"(?:reserve|stage|finish|publish)_access|drain_local_access|local_access_pending|apply_local_access|tracking_observe_local",
    "metadata": r"(?:write|set|touch)_eviction_meta\w*|eviction_score|note_object_access|set_score|mark_used|configure_object_idle|write_object_flags_read_local",
    "retire": r"retire_(?:obj|table|detached_obj)_read_local|(?:retire_sink|sink)\.retire|defer_resize|prepare_resize_retirement|read_retirement_available|make_room_after_unlink|reserve_one|hash_view_drop_slot",
    "waiters": r"(?:set|take)_blocking_dirty|blocking_(?:publish_fence|dirty_pending)",
}
expr = re.compile(r"\b(?:" + "|".join(f"(?P<{k}>{v})" for k,v in groups.items()) + r")\s*\(")
counts = Counter()
print("family\tphysical\tline\tname\tsource")
for path in sorted((root / "src").rglob("*")):
    if path.suffix not in {".cc", ".inc", ".h"}:
        continue
    for line_no, source in enumerate(path.read_text().splitlines(), 1):
        code = source.split("//",1)[0].strip()
        if not code or code.startswith("#"):
            continue
        for match in expr.finditer(code):
            name = match.group(match.lastgroup)
            print(match.lastgroup, path.relative_to(root), line_no, name, code.replace("\t"," "), sep="\t")
            counts[match.lastgroup] += 1
for family in groups:
    if not counts[family]:
        sys.exit("empty family " + family)
print(dict(counts), file=sys.stderr)
