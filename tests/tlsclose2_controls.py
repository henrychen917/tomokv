#!/usr/bin/env python3
"""One-fix source reversions for the serverless TLS close regressions."""
from pathlib import Path
import shutil
import sys

arm, destination = sys.argv[1:]
root = Path(destination)
shutil.copytree('src', root / 'src', dirs_exist_ok=True)
(root / 'tests').mkdir(parents=True, exist_ok=True)
for name in ('tlsclose2_unit.cc', 'core_concurrency_unit.cc'):
    shutil.copyfile(Path('tests') / name, root / 'tests' / name)
for path in Path('tests').glob('*.inc'):
    shutil.copyfile(path, root / 'tests' / path.name)
if arm == 'alert':
    path = root / 'src/core/eof.cc'
    old = 'close_client(client, drained && tls_slot_conn(client));'
    new = 'close_client(client);'
elif arm == 'force':
    path = root / 'src/core/io_loop.h'
    old = """        receive_eof_forget(c);
        close_client(c);
    }

    // Close on the connection's IO owner;"""
    new = """        close_client(c);
    }

    // Close on the connection's IO owner;"""
elif arm == 'empty':
    path = root / 'src/core/eof.cc'
    old = """    ParseResult result;
    bool skipped_empty = false;
    do {
        result = resp_parse_limited(client->rbuf(), client->rlen(), position, probe, &error,
                                    1024 * 1024, proto_max_bulk_len_);
        skipped_empty |= result == ParseResult::Empty;
    } while (result == ParseResult::Empty && position < client->rlen());
    if (skipped_empty && result == ParseResult::Ok)
        srv_->note_txn(self_->id(), TxnCounter::TlsEmptyDrainGuards);
    return result == ParseResult::Ok;"""
    new = """    return resp_parse_limited(client->rbuf(), client->rlen(), position, probe, &error,
                              1024 * 1024, proto_max_bulk_len_) == ParseResult::Ok;"""
else:
    raise SystemExit('unknown control: ' + arm)
source = path.read_text()
assert source.count(old) == 1, (arm, source.count(old))
path.write_text(source.replace(old, new))
