"""F1's symbol report with the two D3 ROB field replacements made explicit."""
import v13_f1_identity as report
from v13_r0_absence import compare


def check_fields(before, after):
    renames = {"read_local_write_force_": "staged_write_",
               "read_local_unarmed_write_id_": "read_local_unarmed_slots_"}
    for name, record in before.items():
        if name.endswith("::Rob<64>"):
            record["members"] = [(off, size, renames.get(field, field))
                                 for off, size, field in record["members"]]
    compare(before, after)
    print("field renames", renames)
    for name, record in after.items():
        if name.startswith(("tomo::", "tomo_strict::")):
            print(name, record["size"], record["alignment"])


if __name__ == "__main__":
    report.compare = check_fields
    report.main()
