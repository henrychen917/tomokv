"""Build a private C1p replay. Keep its schedules and assertions, exercise the C3-enabled handoff board."""
from pathlib import Path
import sys

source = Path(sys.argv[1]).read_text()


def replace(old, new):
    global source
    if source.count(old) != 1:
        raise SystemExit(f"expected exactly one C1p site for {old!r}")
    source = source.replace(old, new)


replace("config.key_lb = config.client_lb = 0;", "config.key_lb = 1; config.client_lb = 0;")
replace("/tmp/v13-c1p-", "build/v13-c1w-")
# The controller test supplies the proposal selection schedules. Here start
# accounting at the actual epoch installed by the crew, before any worker runs.
replace('                std::_Exit(2);\n            }\n        }\n        // Up to',
        """                std::_Exit(2);
            }
            pull::Proposal p{};
            p.sid = sid;
            p.to = to;
            p.from = server.worker_of_shard(sid);
            p.started = now_ns();
            server.shard_pulls()->begin(p, server.handoff_word().epoch(), server.pull_held());
        }
        // Up to""")
replace("static void moves_everything() {",
        '#include "tests/v13_c1w_cases.inc"\n    static void moves_everything() {')
replace('{"moves-everything", T::moves_everything},', '''{"serial", T::serial},
        {"lift", T::lift},
        {"held-before-plan", T::held_before_plan},
        {"stale", T::stale},
        {"stationary", T::stationary},
        {"moves-everything", T::moves_everything},''')
replace("v13_c1p_unit: %s", "v13_c1w_unit: %s")
print(source)
