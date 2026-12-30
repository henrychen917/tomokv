"""Count actual row visits in a private unit build. Never alter release sources."""
from pathlib import Path
import sys

source, target = map(Path, sys.argv[1:])
body = source.read_text()


def replace(old, new):
    global body
    if body.count(old) != 1:
        raise ValueError(f"{source}: expected one {old!r}")
    body = body.replace(old, new)


if source.stem == "t_hash":
    replace("for (uint32_t i = 0; i < size(); ++i) fn(nodes()[i]);",
            "for (uint32_t i = 0; i < size(); ++i) { ++dw_walk; fn(nodes()[i]); }")
    replace("fn(j < batch_->rows.size() && batch_->rows[j].index == i ?",
            "++dw_walk, fn(j < batch_->rows.size() && batch_->rows[j].index == i ?")
    replace("const Bucket& bucket = tab_[table][pos];\n            if (bucket.state == kEmpty)",
            "++dw_probe; const Bucket& bucket = tab_[table][pos];\n            if (bucket.state == kEmpty)")
elif source.stem == "t_zset":
    replace("if (!fn(node->score, node_member(node)))",
            "if ((++dw_walk, !fn(node->score, node_member(node))))")
    replace("ZsetNode* node = table.slots[slot];\n            if (!node) return nullptr;",
            "++dw_probe; ZsetNode* node = table.slots[slot];\n            if (!node) return nullptr;")
    # On both arms substitute a real empty slot for the first draws. Bound
    # the control itself so the original rejection loop eventually finishes.
    replace("const uint64_t pos = random_bounded(total);", """
            uint64_t pos = random_bounded(total);
            ++dw_blind;
            if (dw_force) {
                --dw_force;
                pos = 0;
                while (pos < table_[0].cap && table_[0].slots[pos]) ++pos;
                if (pos == table_[0].cap) std::abort();
            }""")
    replace("if (rank == 0 || rank > length) return nullptr;",
            "++dw_rank; if (rank == 0 || rank > length) return nullptr;")
else:
    raise ValueError(source)
target.parent.mkdir(parents=True, exist_ok=True)
target.write_text("extern unsigned long dw_walk, dw_probe, dw_blind, dw_force, dw_rank;\n" + body)
