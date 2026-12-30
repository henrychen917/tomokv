"""Reject a second collection or an odd/even reader, even on a quiet run."""
from pathlib import Path
import re
import sys

src = Path(__file__).resolve().parents[1] / "src"
failed = False


def check(ok, label):
    global failed
    print("ok" if ok else "FAIL", label)
    failed |= not ok


def read(path):
    return re.sub(r"//[^\n]*|/\*.*?\*/", "", (src / path).read_text(), flags=re.S)


def once_in_order(body, *tokens):
    return all(body.count(token) == 1 for token in tokens) and all(
        body.index(a) < body.index(b) for a, b in zip(tokens, tokens[1:])
    )


if sys.argv[1:] == ["--strict-read"]:
    # Whole-shard reads, EXEC and scripts are collected once before they claim. MGET, EXISTS and
    # TOUCH have a rule of their own (order::LeanOdds, tests/v13_d_w3_lean.cc).
    for file, pattern in (
        ("store/strict_reads.h", r"kReadCollectAttempts\s*=\s*(?!1\s*;)\d+"),
        ("cmd/multi.inc", r"previous\.attempt\s*\+\s*1\s*<\s*order::kReadCollectAttempts"),
        ("cmd/scatter_engine.inc", r"\+\+state\.script_retries\s*<\s*order::kReadCollectAttempts"),
    ):
        check(not re.search(pattern, read(file)), "StrictRead single collection in " + file)
    sys.exit(int(failed))

for path in (
    "store/flatstore.h", "store/flatstore_impl.h", "store/flatstore_atomic.inc",
    "core/ex_loop.h", "core/read_local_hash.inc",
):
    banned = (r"ReadLocalTableGuard|kReadLocalTableMutationBit|read_local_table_(?:mutat|guard)|"
              r"read_local_topology_store|"
              r"probe_sequence|table_mutation_depth|use_epochs|kMaxEpochKeys|"
              r"__atomic_load_n\(&(?:tab_|mask_|cap_)")
    check(not re.search(banned, read(path)), path)

store = read("store/flatstore.h")
reader = store[store.index("ReadLocalCheck read_local_sample"):]
probe = reader.index("ReadLocalProbe read_local_probe(")  # the last of these readers
reader = reader[:reader.index("\n    }\n", probe)]
check(not re.search(r"\b(?:while|goto|do)\b|(?:state|after|generation)\s*(?:&|%)\s*[12]\b", reader),
      "no reader restart or parity test")
sample = reader[:reader.index("ReadLocalCheck read_local_validate")]
check(once_in_order(sample, "read_local_state_acquire(", "foreign_read_cell_epoch(",
                    "foreign_read_key_unsafe("), "sample W, epoch and safety")
impl = read("store/flatstore_impl.h")
topology = impl[impl.index("bool FlatStore::read_local_snapshot_topology"):
                impl.index("const KvObj* FlatStore::read_local_capture_in")]
check(topology.count(".lookup.load(") == 1 and
      not re.search(r"\b(?:while|for|goto|do|cap_|mask_|tab_)\b", topology),
      "single immutable lookup root")
window = read("core/ex_loop.h")
body = window[window.index("PreparedLocalRead prepare_captured_local_mget"):
              window.index('#include "read_local_hash.inc"')]
check(once_in_order(body, "window.reserve(", "local_mget_window_open(",
                    "read_local_capture_slot(", "read_local_reply_string(",
                    "!stage_access(op, *window.keys[first + offset].store,", "local_mget_window_close(",
                    "return accept_capture(op, prepared.") and
      "publish_access(" not in body,
      "one command-wide window opens before all slots and closes after the last copy")
view = read("core/read_local_hash.inc")
lane = window[window.index("const bool point_capture_batch"):]
lane = lane[:lane.index("\n    }\n")]
inline = window[window.rindex("begin_access("):]  # one read by itself
hit = view[view.index("hash_view_acquire(op.hash)"):]  # past the branch for a missing key
check(once_in_order(hit, "read_local_hash_reply(op, view)", "validate_point(",
                    "!= view)", "!stage_access(op, store, op.hash", "return accept_capture(") and
      all(once_in_order(path, "begin_access(", "finish_access(", "publish_access(",
                        "tracking_observe_local(") for path in (inline, lane)) and
      not re.search(r"note_local_read_access|touch_eviction_meta_foreign|note_object_access|"
                    r"mark_used|->used|set_eviction_meta|apply_local_access",
                    window + view + inline),
      "hash identity checked before staging, owner alone updates accepted metadata")
sys.exit(int(failed))
