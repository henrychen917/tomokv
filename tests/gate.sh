#!/bin/bash
# RELEASE GATE for tomokv-cpp (split/fused correctness and performance).
#
#   tests/gate.sh         iteration (default): ALL full correctness + the smoke ABBA subset.
#   tests/gate.sh iteration   same default tier; the subset saves only regression cells.
#   tests/gate.sh push    full correctness + ALL regression cells, required for push/release.
#   tests/gate.sh release same as push. `full` is the legacy alias for the same complete gate.
#   tests/gate.sh perf --dry-run  print the 64-cell p32 network-IO product and argv; no CPU work.
#   The frozen 181-cell headline pass is followed by 32 epoll twins of h01-h32
#   (eight twins in iteration). GATE_ABBA_EPOLL_NULL names their separate standing null.
#   tests/gate.sh quick   legacy correctness-only diagnostic: build (release+ASAN), footprint locks, boot
#                         matrix, smoke, torture, RYOW, atomic torn/mixed-write/window gates,
#                         shutdown invariants, counter-fired feature matrix, idle-loop ceiling. Runs on
#                         any machine with at least 16 physical cores.
#   Complete gates add torture-under-ASAN + the Redis 7.4 differential matrix and mandatory ABBA
#                         (the last pushed binary against
#                         the candidate, same session, same box, threshold derived from the
#                         reference's own spread; a missing reference SKIPS LOUDLY and stays red)
#                         + NIC regression cells vs tests/gate_refs.txt (the NIC cells need the 25GbE
#                         netns rig and an executable Redis CLI: GATE_NIC_CLI, /usr/bin/redis-cli,
#                         or $REDIS74_ROOT/src/redis-cli, in that order).
#
#   Resource options (CPU lists accept ranges and commas):
#     --server-cores LIST  --server-smt LIST  --load-cores LIST  --load-smt LIST
#     --ports FIRST-LAST  --reference-binary PATH  --candidate-binary PATH
#   Omitted physical ranges use the available topology (at most 128 physical cores). Server SMT
#   is enabled only when explicitly supplied. Correctness uses eight physical cores per slot and at
#   least two separate physical load cores: modest protocol traffic is sufficient for these rows.
#   ABBA runs after all correctness children are reaped, keeps at most 32 physical server cores,
#   and gives all remaining selected physical cores plus their available SMT siblings to load.
#   Explicit --load-smt (including an empty string) overrides that automatic ABBA sibling set.
#   A load CPU must never share a physical core with a server CPU. --subset smoke is forbidden
#   for push/release/full; iteration can opt into full, and perf can select either diagnostically.
#   --candidate-binary bypasses only the release build; instrumented source builds still run.
#   Such external binaries remain valid perf/iteration diagnostics but cannot earn a source receipt.
#   GATE_ONLY_JOBS='debug-0 debug-1' selects whole jobs plus build prerequisites.
#   GATE_RL12_PREBUILT_UNITS=1 lets selected rl12 jobs use make -q-verified fresh units;
#   this is partial-run diagnostics only and cannot produce a release receipt.
#   GATE_NET_IO=epoll selects the engine for ordinary boots, including ASAN;
#   explicitly parameterized engine-matrix legs retain their own selection.
#   GATE_DIFFER_ORACLE_CORES reserves an explicit oracle CPU mask (default: slot servers).
#   With one slot, unused selected server cores remain available to prerequisite builds.
#   Commas are accepted too. Output is a separate PARTIAL ledger, never counted
#   against EXPECT and never eligible for a receipt; ABBA/NIC do not run.
#   --shared-correctness-cpus permits one selected correctness slot to share eight explicit
#   server/load CPUs, only with GATE_PROOF_NO_RATES=1. Complete gates and perf reject it.
#   Push/release/full also require a source/binary-bound local receipt. GATE_RECEIPT_BASELINE
#   selects a trusted full ledger; GATE_RECEIPT_NULL selects a recent full byte-identical ABBA
#   control. The ledger default comes from a certified receipt; explicit promote-null
#   publishes the standing control independently. On first use, every check still
#   runs; missing baseline/null evidence withholds the receipt and makes the final gate nonzero.
#   The owner reviews that completed full ledger before explicitly using it as the next baseline.
#
#   Every feature battery runs on three boots: split (both atomic modes), fused, and fused with the
#   read-local lane ARMED (--read-local 1, the recommended read-heavy production posture; that leg
#   is the only one on which a clean GET/MGET is served by the lane instead of an owner).
#
#   GATE_QUIET_FILE=<path> (opt-in, for a shared box): nothing that starts CPU work -- a battery, a
#   boot, a build, a load generator -- is launched unless that file exists and is older than
#   GATE_QUIET_MINUTES (3). A running battery always finishes; a build is SIGSTOPped; the idle server
#   is SIGSTOPped while waiting; waited time is taken out of the ledger's per-row seconds and logged
#   to $LEDGER.pauses. GATE_LEDGER overrides the ledger path.
#
# The vacuous-validation rule is load-bearing here: every section proves its mechanism FIRED
# (counters, accepts, direct>0), not merely that nothing crashed. A gate that can pass while
# testing nothing is worse than no gate.
set -u
# Make every ordinary server/oracle child independent of the caller's locale.
# Locale-specific batteries (CD4.6) arm other collations through CONFIG.
export LC_ALL=C
cd "$(dirname "$0")/.."
# The observation campaign remains outside landing counts and performance tiers.
if [ "${1:-}" = lottery ]; then
  shift
  exec tests/lottery_nightly.sh "$@"
fi
GATE_SELF_TEST=0
for gate_arg in "$@"; do
  case "$gate_arg" in
    --dry-run) exec python3 tests/gateprod.py "$@";;
    -h|--help|--json) exec python3 tests/gateplan.py "$@";;
    --self-test) GATE_SELF_TEST=1;;
  esac
done
if [ "$GATE_SELF_TEST" = 1 ]; then
  if [ "${1:-iteration}" = perf ]; then
    shift
    exec python3 tests/abbagate.py "$@"
  fi
  exec python3 tests/gateplan.py "$@"
fi
GATE_STARTED=$SECONDS
GATE_PARTIAL=0
[ -z "${GATE_ONLY_JOBS:-}" ] || GATE_PARTIAL=1
# Timing ratios remain maintainer work even inside a correctness battery.
# This existing opt-out is legal only for an explicitly selected partial run.
case "${GATE_PROOF_NO_RATES:-0}:$GATE_PARTIAL" in
  0:*|1:1) ;;
  *) echo 'GATE_PROOF_NO_RATES=1 requires selected partial jobs' >&2; exit 2;;
esac
PLAN=$(python3 tests/gateplan.py "$@") || exit $?
eval "$PLAN"
export GATE_SHARED_CORRECTNESS_CPUS
if [ "${GATE_PARTIAL:-0}" = 1 ] && [ "$TIER" = perf ]; then
  echo 'GATE_ONLY_JOBS selects correctness jobs; perf has no selectable jobs' >&2
  exit 2
fi
source tests/gate_subset.sh
ALL_BUILD_CORES=$BUILD_CORES
ORACLE_CORES_OVERRIDE=${GATE_DIFFER_ORACLE_CORES:-}
mkdir -p "$PWD/build" || exit 2
RUN_DIR=$(mktemp -d "$PWD/build/gate-run.XXXXXX") || exit 2
phase(){ printf '%s\t%s\n' "$1" "$(date +%s.%N)" >> "$RUN_DIR/phases.tsv"; }
phase begin
printf '%s\n' "$PLAN" > "$RUN_DIR/plan.sh"
export TMPDIR="$RUN_DIR/main"
mkdir -p "$TMPDIR" "$RUN_DIR/jobs" "$PWD/build/gate-cache"
CORES=${SLOT_CORES[0]}; LOAD_CORES=${SLOT_LOAD_CORES[0]}; PORT=${SLOT_PORTS[0]}
# The planner supplies the measured correctness geometry. A caller's core allocation
# must not derive or override its io/ex shape after that geometry was validated.
NCORES=8
export GATE_CANDIDATE_BINARY="$CANDIDATE_BINARY"
# splitout: split mode (2s) and FLIP live only in the tomokv-split TEST executable
# (make tomokv-split: build/split/tomokv-split, default engine only, never installed). Every
# server boot whose arguments select split mode or FLIP runs it directly (split_image below);
# rows booting fused mode keep the default tomokv. The split_release job builds it, or a
# partial diagnostic run may name an external one with GATE_SPLIT_BINARY.
SPLIT_EXTERNAL=${GATE_SPLIT_BINARY:+1}
SPLIT_BINARY="${GATE_SPLIT_BINARY:-$PWD/build/split/tomokv-split}"
SPLIT_ASAN="${GATE_SPLIT_ASAN_BINARY:-$PWD/build/tomokv-split-asan}"
export GATE_SPLIT_BINARY="$SPLIT_BINARY" GATE_SPLIT_ASAN_BINARY="$SPLIT_ASAN"
# Pin the coordinator so every otherwise unpinned Python/CLI child inherits the load allocation.
# Server boot helpers explicitly replace this affinity with their eight physical server cores.
set_slot(){
  local slot=$1
  CORES=${SLOT_CORES[$slot]}; LOAD_CORES=${SLOT_LOAD_CORES[$slot]}; PORT=${SLOT_PORTS[$slot]}
  export GATE_CORES="$CORES" GATE_LOAD_CORES="$LOAD_CORES" GATE_PORT="$PORT"
  export GATE_FEATURE_PORT="$PORT" GATE_SPARE_PORT="$((PORT+2))"
  export GATE_DIFFER_ORACLE_PORT="$((PORT+1))" GATE_GLOBCASE_ORACLE_PORT="$((PORT+2))"
  export GATE_DIFFER_ORACLE_CORES="${ORACLE_CORES_OVERRIDE:-$CORES}"
  taskset -pc "$LOAD_CORES" "$BASHPID" >/dev/null
}
set_slot 0
printf 'GATE(%s): %s\n  artifacts: %s\n' "$GATE_PURPOSE" "$PLAN_HEADER" "$RUN_DIR"
if [ "$TIER" = perf ]; then
  # An omitted candidate means the current tree in every tier. Otherwise a perf-only invocation
  # could measure stale release objects after a source edit and still label them the candidate.
  if [ "$BUILD_CANDIDATE" = 1 ]; then
    # ABBA checks this opt-in sharing signal itself, but compilation now precedes that check.
    # Keep its same absent/recent-file rejection before any compiler starts.
    if [ -n "${GATE_QUIET_FILE:-}" ]; then
      python3 - "$GATE_QUIET_FILE" "${GATE_QUIET_MINUTES:-3}" <<'PY' || exit 3
from pathlib import Path
import sys, time
quiet = Path(sys.argv[1])
age = time.time() - quiet.stat().st_mtime if quiet.exists() else -1
if age < 60 * float(sys.argv[2]):
    print(f'GATE(perf): quiet file {quiet} is absent or too recent; candidate build not started', file=sys.stderr)
    sys.exit(3)
PY
    fi
    if ! taskset -c "$BUILD_CORES" make -j"$BUILD_JOBS" >"$RUN_DIR/release-build.log" 2>&1; then
      cat "$RUN_DIR/release-build.log" >&2
      echo "GATE(perf): candidate build failed" >&2
      exit 1
    fi
  fi
  exec python3 tests/gateprod.py --run "${ABBA_ARGS[@]}"
fi
PASS=0; FAIL=0
SRV=0; SRVLOG=/dev/null
GLOBCASE_ORACLE=0; MMPID=0; ABBA_PID=0
# The pinned vanilla Redis 7.4 tree (source + built src/redis-server). The ACL-category generator
# reads its SOURCE in both tiers; the differential and globcase rows boot its BINARY in the full
# tier. The preflight below says exactly what is missing instead of a traceback in row 4.
export REDIS74_ROOT=${REDIS74_ROOT:-/tmp/claude-1000/redis74}
# TLS oracle is independent of the ordinary Redis oracle; every consumer gets it explicitly.
export REDIS74_TLS_ROOT=${REDIS74_TLS_ROOT:-/home/user/Projects/redis74-tls}
# A battery that records a STRICT skip (a DEBUG hook it needed was denied) fails under the gate:
# a gate row must run the arm it exists for, never turn green by skipping it (tests/_lib.py).
export TOMO_GATE_STRICT=1
# Ledger columns are verdict, the row's own elapsed seconds, and stable identity,
# assembled in source order. Compare identities/verdicts after projecting out duration.
# The sidecar retains observed labels/counters; families.tsv measures whole worker jobs.
LEDGER=${GATE_LEDGER:-$PWD/build/gate-ledger-$GATE_PURPOSE.txt}
if [ "${GATE_PARTIAL:-0}" = 1 ]; then
  # Even an explicit full-ledger path must not overwrite a complete receipt input.
  LEDGER="${GATE_LEDGER:-$RUN_DIR/ledger}.partial"
fi
TIMINGS="$LEDGER.timings"
ROW_T=$(date +%s.%N)
ROW_HISTORY=${GATE_HISTORY:-$PWD/.gate-history/rows}
ROW_RUN_ID="$GATE_PURPOSE:${RUN_DIR##*/}"
export GATE_RUN_ID="$ROW_RUN_ID"
RECEIPT_REQUIRED=0; RECEIPT_START=
case "${GATE_PARTIAL:-0}:$GATE_PURPOSE" in
  0:push|0:release|0:full)
    RECEIPT_REQUIRED=1
    # A missing baseline must not abort before correctness or silently skip performance. The
    # helper records a withheld bootstrap state; only a reviewed prior full ledger can arm it.
    RECEIPT_START=$(python3 tests/gate_receipt.py begin --run-id "$ROW_RUN_ID" --tier "$GATE_PURPOSE" \
        --expected-ledger "${GATE_RECEIPT_BASELINE:-$PWD/.gate-history/receipts/baselines/full.tsv}" \
        --allow-missing-baseline --nic-auto 2>"$RUN_DIR/receipt-begin.log") || RECEIPT_START=
    cat "$RUN_DIR/receipt-begin.log" >&2
    ;;
esac
# Freeze the reviewed baseline before rotating outputs: an explicit GATE_RECEIPT_BASELINE may
# name this very ledger from the previous run. Reading it after truncation would discard the
# owner's bootstrap evidence. The manifest keeps exact labels and its digest before any writes.
[ -f "$LEDGER" ] && mv -f "$LEDGER" "$LEDGER.prev"
[ ! -f "$TIMINGS" ] || mv -f "$TIMINGS" "$TIMINGS.prev"
: > "$LEDGER"; : > "$TIMINGS"
if [ "${GATE_PARTIAL:-0}" = 1 ]; then
  # Deliberately outside the receipt parser's ok/FAIL grammar, not a counted row.
  printf 'PARTIAL\t0\tGATE_ONLY_JOBS=%s; NOT A RECEIPT\n' "${GATE_ONLY_JOBS//$'\n'/ }" > "$LEDGER"
fi
ROW_PLAN="$RUN_DIR/row-timeouts.json"
HISTORY_ARGS=()
[ ! -s "$TIMINGS.prev" ] || HISTORY_ARGS+=(--import-ledger "$TIMINGS.prev")
python3 tests/gate_history.py prepare --history "$ROW_HISTORY" "${HISTORY_ARGS[@]}" \
    --output "$ROW_PLAN" || exit 2
# Expected check counts. These are the whole point of the ledger row: a battery that silently
# stops running drops the count and turns the gate red instead of quietly shrinking coverage.
# Bump them DELIBERATELY when rows are added, and say which rows in the commit message.
# 152 -> 172: the s6 oracle battery, concur, execiso and xacct, each under both atomic modes.
# 172 -> 178: snapcut added two cross-shard snapshot-cut rows per persist-io engine, and execfix
# added its battery under both atomic modes.
# 178 -> 184: edgeproto, edgeenc and edgetime batteries joined the feature loop (both modes each).
# 184 -> 189: cross-owner scripts add their battery under both atomic modes plus three control
# boots (off / byte-limit / window), each needing its own knob value and so its own server.
# 189 -> 192: the three efficiency guards, each on its own boot geometry.
# 192 -> 194: the AOF frame-order battery, on persist-io normal under both atomic modes.
# 194 -> 207: arity, blockmulti, cmdgap, multires and xmove were shipped but not invoked; aclsel,
# cmdmeta and expwide joined the feature loop; cmdmeta coverage is a new static row. Each feature
# battery runs under both atomic modes, so one battery is two rows.
# 207 -> 211: contarity exercises XGROUP/XINFO under the feature boot's 16-shard, >=2-executor
# geometry and infofix checks measured INFO telemetry; each runs in both atomic modes.
# 211 -> 213: cross-owner SORT has its required 16-shard, 6:2 geometry under both atomic modes.
# 213 -> 215: pushtear proves out-of-band frames cannot splice borrowed replies and requires the
# segmented/deferred and zero-copy counters to fire, under both atomic modes.
# 215 -> 224: nine rows landed without a history line (two sibling lanes each claimed 207 -> 209
# and the merged history double-counted). The totals were recounted statically at 239/250 in
# AUDIT-TESTS.md; the per-row ledger file ($LEDGER) is what keeps this list honest from here on.
# 224 -> 236: fused mode adds one boot-line assertion plus five directed batteries (s6,
# multi_exec, edgeproto, atomfix, spinprobe) under each of the two atomic modes: 2 * (1 + 5) = 12.
# 236 -> 238: atomic MGET/MSET throughput floor + tripwire arm/disarm round-trip (a 9x armed-by-
# default tax on the atomic chain read once passed this gate with nothing measuring the path).
# 238 -> 239: pipelined same-connection program order (seed-19 divergence; 74% stale pre-fix).
# 239 -> 240: the flip-controller model unit test (tests/flipctl_unit.cc) as a static build row;
# it compiled clean but nothing built or ran it (AUDIT-TESTS F15). Full: 250 -> 251.
# 240 -> 241: atomic_hazards locks the S1 FLUSH read-cut and S2 XREAD touched-key fixes on the
# existing atomic-on, DEBUG-enabled 2s boot. Full: 251 -> 252.
# 241 -> 243: B+ adds the counting-fingerprint representation unit plus the deterministic
# held-group GET/MGET filter battery. Full: 252 -> 254.
# 243 -> 245 quick: each fused boot now proves its schema-1 final report is present, clean, and
# labels itself as fused instead of relying only on the live INFO assertion. Full: 254 -> 256.
# 256 -> 258 full: the CLIENT REPLY OFF/SKIP cross-shard MGET zero-copy rows (both atomic modes).
# 245 -> 246 quick, 258 -> 259 full: the armed local-read lane-admission battery on the B+ boot
# (deferral, never demotion, when connections x window exceed the 1024-entry lane; P128.md).
# 245 -> 313 quick, 258 -> 326 full: the FUSED + read-local ARMED leg. Fused alone never arms the
# local read lane, so no row had ever run a feature battery on the path that serves every clean
# GET/MGET in the recommended read-heavy posture (30 of 32 passed there on first contact; expwide
# S1 and climon2 NO-TOUCH did not). Per atomic mode: one boot-line row (INFO thread_mode:1s AND
# read_local:1), the same 32 feature batteries as the split loop, and one shutdown row (clean
# report, 1s/fused, AND the lane's hit counters moved): 2 * (1 + 32 + 1) = 68 rows, both tiers.
# 313 -> 321 quick, 326 -> 334 full: eviction accounting rows. tests/evict_battery.py had no gate
# row on any boot; its lfu section failed on the armed lane because lane-served reads never touched
# the LFU/LRU metadata (hot keys were evicted FIRST). lfu and the new lruclock section, each on its
# own fresh boot, on the split and the fused+armed boots, both atomic modes: 2 * 2 * 2 = 8 rows.
# Merged: 245 base + 1 lane-admission row + 76 fused+armed and eviction rows = 322 quick;
# 258 base + 1 + 76 = 335 full. The two additions are disjoint: the lane-admission battery is its
# own row on the B+ boot, not a member of the 32-battery feature list the fused+armed loop runs.
# 245 -> 247 quick (258 -> 260 full): multirace joins the armed debug-surface loop under both
# atomic modes. An MSETNX aborted by a key on another owner had already installed its candidate,
# and a MULTI/EXEC the same connection sent behind it read that withdrawn value through the
# store's connection-scoped RYOW overlay and committed a clone of it.
# 260 -> 261 full: a SECOND differential matrix in the armed-fused geometry (--thread-mode fused
# --read-local 1). The canonical row boots split with the read-local lane disarmed, so it cannot
# reach that lane at all; the armed run carries its own non-vacuity check on read_local_hits.
# ARITHMETIC FOR THE MERGE. This lane (t-multirace) contributes +2 quick and +3 full: two
# multirace battery rows (one per atomic mode, quick and full alike) and one full-only armed-fused
# differ row. It branched from 245/258. A sibling lane (t-replycode) contributes +2 FULL-only from
# the same base, i.e. 245/260. Whichever lands second resolves this hunk by ADDING both lanes'
# deltas to the shared base rather than by taking one side: 245+2 / 258+2+3 = 247/263.
# Merged: 322 quick + 2 (multirace: the multi_exec order-late row per atomic mode) = 324;
# 335 full + 3 = 338. Additions are disjoint from the fused+armed and lane-admission rows.
# 258 -> 260 full: reply codes make a blocking timeout's "*-1"/"_" a CODE rather than bytes, so the
# ACL retire-recheck's discard has a second representation to drop; one battery per thread mode.
# Merged: the aclreply battery adds one row per thread mode and both run BEFORE the quick-tier exit,
# so quick is 324 + 2 = 326 and full is 338 + 2 = 340. (Corrected 2026-09-07: the first resolution read
# the branch deltas 245/260 over 245/258 as full-only and left quick at 324, so every quick gate failed
# its own ledger row by exactly 2 while the full tier was right.)
# 340 -> 343 full: the armed-write block cache's ownership laws (DESIGN-P0REPLY.md). A shard that
# changed owner kept its read-local retire sink pointing at the OLD owner's QSBR ring and block
# cache until the destination's own later pass rebound it, so the new owner wrote through another
# thread's unlocked free list. Three rows: the -DTOMO_RL_CACHE_DEBUG build, the churn battery on it
# (which carries its own non-vacuity checks, including that the balancer MOVED shards), and the
# invariant check over that server's log.
# COUNTED BY LINE, NOT BY INFERENCE (which is what produced the 324/326 correction above): the
# quick tier exits at the `[ "$TIER" = quick ]` block, and all three rows are emitted after it, so
# they are full-only. Quick is unchanged at 326; full is 340 + 3 = 343.
# 324 -> 325 quick (340 -> 341 full): the RYOW write-ring unit joins the static rows, carrying the
# arm-on-demand transient cases (t-ringdiet, DESIGN-RINGDIET.md). One row in BOTH tiers, because it
# is server-less and costs under two seconds; the arithmetic is 324+1 / 340+1 and it is disjoint
# from every boot-geometry loop above.
# Merged 2026-09-07: the ring unit is one row in BOTH tiers (server-less, under two seconds), so
# quick is 326 + 1 = 327 and full is 343 + 1 = 344. Counted by line: the ring row is emitted with
# the static rows, far above the quick-tier exit, and the P0 rows stay below it.
# Measured on the 2026-09-10 full run: 418 rows before the quick-tier exit, 467 total. This run
# then removed the 32-row stored-reference loopback tier and added two ABBA rows -- the serverless
# negative control BEFORE the quick exit (quick +1, full +1) and the mandatory headline result
# AFTER it (full +1). 418+1 = 419 quick; 467-32+2 = 437 full.
# multidb: +1 serverless owner row and +8 (mode x read-local x atomic) batteries.
# Both collection sites are above the quick-tier exit: 419+9 / 435+9.
# multidb2: +1 boundary row, +1 script diagnostic, +8 serial-order rows, all before quick exit.
# wbrule: three serverless rows collected with the static units BEFORE the quick
# exit: policy + clause controls, PHASE 2 + FIFO controls, and unchanged 2s stages.
# Explicit lane task (requirement 5) authorizes this count update: +3 in both tiers.
# encodingfix owner ruling: two serverless rows before the quick exit (+2/+2).
# aclkeys4: one fresh SWAPDB/XREAD row per multidb mode/read-local/atomic cell,
# eight rows collected above the quick-tier exit (+8 quick, +8 full).
# overlapaxe: retire only split-overlap WB row, collected before quick exit (-1/-1).
# Matrix client-lb dimension preserves every former split correctness scenario.
# persistfix2: four directed rows are collected before the quick-tier exit.
# DQ=+4 / DF=+4; maintainer updates 768->772 and 785->789. Constants stay unchanged.
# aoffix2: job_aof adds 44 rows before the quick exit: 8 cases x 2 modes x 2
# engines + 2 fsync policies x 2 modes x 2 engines + 4 fused large-value rows.
# Maintainer action: DQ=+44, DF=+44; 511+44=555 quick, 528+44=572 full.
# scriptfix: eight rows (four cases x two modes), collected before the quick exit.
# DQ=+8, DF=+8: 511+8=519 quick; 528+8=536 full. Owner updates EXPECT.
# savefix: 12 rows per network engine in snapshot/aof, collected BEFORE quick exit.
# DQ=DF=24; owner update required: 511+24=535 quick, 528+24=552 full.
# aclfix: six round-4 ACL reproductions per thread mode (sort, streams-name, save-load, capacity,
# wake-pop, wake-scatter x 1s/2s), emitted by job_aclfix and collected after acl_recheck, above
# the quick-tier exit: DQ=+12, DF=+12. Quick 511+12 = 523; full 528+12 = 540.
# authfix: five rows collected before quick exit; DQ=+5 / DF=+5.
# Maintainer must set EXPECT_QUICK=511+5=516 and EXPECT_FULL=528+5=533.
# clientfix: 7 findings/forms x 2 modes = DQ +14 / DF +14. job_clientfix is
# collected BEFORE the quick-tier exit: required EXPECT = 511+14=525 / 528+14=542.
# EXPECT assignments remain maintainer-owned.
# racefix: two rows collected before the quick-tier exit: DQ=+2, DF=+2.
# Maintainer updates EXPECT: 511+2=513 quick; 528+2=530 full.
# flipfix (IO4.1/IO4.2/IO4.4/CT4.3): +3 live rows in job_flip (close during FLIP on uring and
# epoll, signal stop during FLIP + second SIGINT) and +2 serverless rows in job_flipfix_units;
# both jobs are collected before the quick-tier exit: 511+5 = 516 quick, 528+5 = 533 full.
# perfio: two IO4.19 rows + two PFDATATY.1 mode rows before the quick-tier exit: DQ=+4, DF=+4.
# perfex/perfex2: two binary rows plus two live TTL sampler rows (perfex2's flush-freshness cases
# extend the sampler rows), all before the quick exit: DQ=+4, DF=+4.
# lottery: no gate row (its nightly tier is outside the landing gate): DQ=+0, DF=+0.
# rlresize: three serverless rows collected before the quick-tier exit -- storage
# flush-prepared-capacity (job_storage_units) and armed resize retirement atomic-growth /
# flush-prepared (job_atomic_units): DQ=+3, DF=+3.
# dbdefault: one default-config row (both modes), collected BEFORE the quick exit: DQ=+1, DF=+1.
# wave2 total: perfio +4/+4, perfex2 +4/+4, lottery +0, rlresize +3/+3, dbdefault +1/+1
# = DQ=+12, DF=+12: maintainer sets EXPECT_QUICK=625+12=637 / EXPECT_FULL=642+12=654.
# respresume (NT4.2/NT4.3): twelve RESP resumable rows (fragment, cpu, neighbour x 1s/2s x
# epoll/uring), collected after respcompat, before the quick-tier exit: DQ=+12, DF=+12.
# rlfix (RL4.3/RL4.4): read-local GET miss and one-key delete batteries per mode, in the
# read-local MGET fence job, before the quick-tier exit: DQ=+4, DF=+4.
# mkfix (count study tooling) + mkfix2 parts A/B (part C reverted): no gate row, DQ=+0, DF=+0.
# aoforder (F3): AOF commit order single / crossing / rewrite (job_aoforder, collected after
# aof_frame), before the quick-tier exit: DQ=+3, DF=+3.
# hexpread (HX-1/HX-2): hexpread torn / replies / deferred and OBJECT expiry per mode (job_hexpread,
# collected after atomic_batteries), before the quick-tier exit: DQ=+8, DF=+8.
# wave3 total: respresume +12/+12, rlfix +4/+4, mkfix +0, aoforder +3/+3, hexpread +8/+8
# = DQ=+27, DF=+27: maintainer sets EXPECT_QUICK=637+27=664 / EXPECT_FULL=654+27=681.
# publishfix: one deterministic publication-unit row (job_atomic_units, collected before the
# quick-tier exit): DQ=+1, DF=+1. With wave3: EXPECT_QUICK=664+1=665 / EXPECT_FULL=681+1=682.
# ntfix N1-N4: DQ=+4, DF=+4; all four rows are collected before the quick exit.
# Maintainer updates required counts from 665/682 to 669/686.
# clockcut: job_ntnew4_live's three rows (2s, 1s, 2s epoll; NT-new-4 plus the NT-new-7 exact-
# deadline assertions) are collected before the quick exit: DQ=+3, DF=+3. Maintainer updates
# required counts from 669/686 to 672/689 and adds the three labels to the label fixture.
# notifyorder: job_notify_order is collected before the quick exit: DQ=+1, DF=+1.
# notifyorder A5: job_notify_aof is also before the quick exit: another +1/+1.
# Maintainer count update: 669/686 -> 671/688 (combined DQ=+2, DF=+2).
# wave4 (compat2 +3, moverfix +8, clockcut +3, notifyorder +2, all collected before the
# quick exit): DQ=+16, DF=+16 over 8656f9fa9's 669/686, so required counts are 685/702.
# The constants below read 672/689 from the maintainer's compat2 commit a7e318a14.
# flipfix5: job_flipfix5_units (two serverless rows) and job_flipfix5 (one live row), all three
# collected before the quick exit: DQ=+3, DF=+3. Maintainer updates 946/963 -> 949/966 and adds
# the three labels to the label fixture.
# hang12: job_hang12_units, one serverless row collected before the quick exit: DQ=+1, DF=+1.
# rlorder: job_rlorder_units (one serverless row) and job_rlorder (eight live rows), all collected
# before the quick exit: DQ=+9, DF=+9.
# rlxshard: job_rlxshard_units, one serverless row collected before the quick exit: DQ=+1, DF=+1.
# Maintainer, 27 November 2026: 1343/1360 -> 1344/1361 and the label added to the label fixture.
# rlhash (7 Dec 2026, brief asks the lane to update the counts): job_rlhash_units (five rows)
# and eight job_rlhash cells (G1-G3 each), all collected before the quick exit: DQ=+29, DF=+29.
# 1345/1362 -> 1374/1391, equal to tests/gateplan.py --json row_inventory.
# rlrelax: one U-K row and eight L-K rows, collected before the quick-tier exit.
# DQ=DF=+9. Maintainer changes required counts: 1374/1391 -> 1383/1400.
# rlint: the WIP key-order unit + eight live rows below precede the quick exit: +9/+9.
# rl12tests item 3 authorizes the source-count reconciliation: +23 existing strict
# rows and +10 new rows, all collected before the quick exit: 1383/1400 -> 1416/1433.
# STRICTORDER3: L2a +1 (strict3gate_live), L2b +2 (strict3mget_units, strict3mget_live) and
# L3 +9 (strict3live_liveness, eight strict3live-litmus-* configurations), all collected before
# the quick exit. The strict3live lane brief authorizes this update: 1424/1441 -> 1436/1453,
# equal to tests/gateplan.py --json row_inventory.
# strict4val: six rows collected before the quick exit (+6/+6): strict4gate_forced,
# strict4mk_forced, strict4fix_forced and strict4mk_hold-{release,asan,tsan}. The strict4val brief
# authorizes this update: 1436/1453 -> 1442/1459, equal to tests/gateplan.py --json row_inventory.
# strict5adopt: two rows collected before the quick exit (+2/+2): strict5poll_forced and
# strict5poll_idle_chain. The strict5adopt brief authorizes this update: 1442/1459 -> 1444/1461,
# equal to tests/gateplan.py --json row_inventory.
# gatefix23: candidate_identity is collected before the quick-tier exit and
# after the full collection: one new row in each tier, 1448/1465 -> 1449/1466.
EXPECT_QUICK=1449
EXPECT_FULL=1466                 # ABBA reports only; self-test remains counted.
# txnfix/txnfix2: four txniso, four txn_nx, two txngroup rows before the quick exit:
# DQ=10, DF=10; maintainer update required: 625+10=635 quick, 642+10=652 full.
# txnorder: four rows before the quick exit, DQ=4, DF=4; cumulative +14/+14.
# txnorder2: seventeen more rows before quick exit. Against merged origin/cpp:
# DQ=DF=+31; maintainer counts 685+31=716 quick, 702+31=733 full.
# EXPECT assignments are owner-owned and unchanged by this lane.
# snapfix: three directed rows (XS-SHUT-1, SNAP-STORM-1 script and EXEC+writer storms), each over
# both modes, engines and atomic settings, collected before the quick exit: DQ=+3, DF=+3 over
# a214652ec's 807/824, so the maintainer's counts become 810/827.
say(){ printf '  %-52s %s\n' "$1" "$2"; }
canonical_label(){ sed -E \
      -e 's/(direct|hits|records|skipped|suppressed|zc_sends)=[0-9]+/\1=N/g' \
      -e 's/(dispatched==executed) \([0-9]+\)/\1 (N)/' \
      -e 's/(atomic MGET\/MSET floor) \([0-9]+\/s/\1 (N\/s/' \
      -e 's/(TLS connection slots all freed) \([0-9]+\/[0-9]+\)/\1 (N\/N)/'; }
# Explicit scopes begin before the row's work, including compound shell assertions. A
# watchdog bounds the WHOLE row rather than only Python: compiler, redis-cli, pipelines,
# shell loops and waits all count. On expiry the family stops red; later rows are visibly
# unreached through the existing completion/count checks. No timeout becomes a skip.
ROW_ID=; ROW_WATCHDOG=0; ROW_EXPIRED=0; ROW_START=0; ROW_PAUSED=0
ROW_WATCH_SEQUENCE=0; ROW_WATCHDOG_START=0; ROW_WATCH_PARENT=0; ROW_WATCH_PARENT_START=0
row_clock(){
  # Kernel uptime is monotonic and has 10 ms resolution. A wall-clock/NTP step
  # must neither manufacture an expiry nor extend a hung row's measured history.
  # Bash reads it directly, avoiding another Python startup for every endpoint.
  read -r ROW_NOW row_idle < /proc/uptime || exit 2
}
row_watch(){
  local parent_stat parent_start remaining parent_pid=$BASHPID
  read -r parent_stat < "/proc/$BASHPID/stat"
  parent_stat=${parent_stat##*) }; read -ra parent_fields <<< "$parent_stat"
  parent_start=${parent_fields[19]}
  ROW_WATCH_PARENT=$parent_pid; ROW_WATCH_PARENT_START=$parent_start
  ROW_WATCH_SEQUENCE=$((${ROW_WATCH_SEQUENCE:-0}+1))
  ROW_WATCH_GENERATION="$parent_pid.$parent_start.$ROW_WATCH_SEQUENCE"
  ROW_WATCH_CANCEL="${ROW_MARKER%.json}.$ROW_WATCH_GENERATION.cancel"
  ROW_WATCH_RECEIPT="${ROW_MARKER%.json}.$ROW_WATCH_GENERATION.cancelled"
  row_clock
  remaining=$(awk -v budget="$ROW_TIMEOUT" -v start="$ROW_START" -v now="$ROW_NOW" -v paused="$ROW_PAUSED" \
      'BEGIN {v=budget-(now-start-paused); print (v>0?v:0.001)}')
  python3 tests/gate_history.py watch --pid "$parent_pid" --parent-start "$parent_start" \
      --seconds "$remaining" --marker "$ROW_MARKER" --generation "$ROW_WATCH_GENERATION" \
      --cancel-request "$ROW_WATCH_CANCEL" --cancel-receipt "$ROW_WATCH_RECEIPT" &
  ROW_WATCHDOG=$!
  ROW_WATCHDOG_START=0
  if { read -r parent_stat < "/proc/$ROW_WATCHDOG/stat"; } 2>/dev/null; then
    parent_stat=${parent_stat##*) }; read -ra parent_fields <<< "$parent_stat"
    [ "${parent_fields[1]}" != "$parent_pid" ] || ROW_WATCHDOG_START=${parent_fields[19]}
  fi
}
row_watch_probe(){
  local state fields
  ROW_WATCH_STATE=gone
  if { read -r state < "/proc/$ROW_WATCHDOG/stat"; } 2>/dev/null; then
    state=${state##*) }; read -ra fields <<< "$state"
    if [ "${fields[1]}" != "${ROW_WATCH_PARENT:-0}" ] ||
        [ "${fields[19]}" != "${ROW_WATCHDOG_START:-0}" ] ||
        [ "$BASHPID" != "${ROW_WATCH_PARENT:-0}" ]; then
      ROW_WATCH_STATE=mismatch
    else ROW_WATCH_STATE=${fields[0]}
    fi
  fi
}
row_watch_clock(){
  local uptime idle whole fraction
  read -r uptime idle < /proc/uptime || return 1
  whole=${uptime%.*}; fraction=${uptime#*.}00
  ROW_WATCH_CLOCK=$((10#$whole*100+10#${fraction:0:2}))
}
row_watch_receipt(){
  local line expected lines=()
  [ -f "${ROW_WATCH_RECEIPT:-}" ] || return 1
  mapfile -t lines < "$ROW_WATCH_RECEIPT"
  [ "${#lines[@]}" = 1 ] || return 1
  IFS= read -r line < "$ROW_WATCH_RECEIPT" || return 1
  printf -v expected 'CANCELLED\t%s\t%s\t%s\t%s\t%s' "$ROW_WATCH_PARENT" "$ROW_WATCH_PARENT_START" \
      "$ROW_WATCHDOG" "$ROW_WATCHDOG_START" "$ROW_WATCH_GENERATION"
  [ "$line" = "$expected" ]
}
row_unwatch(){
  local watcher_rc=0 until expired=0 forced=0 can_wait=1
  if [ "$ROW_WATCHDOG" -gt 0 ]; then
    # Captured 2026-09-10: TERM in Bash's fork/exec transition was lost, leaving three
    # Python watchers sleeping for 900s while their parents waited forever. An EXIT-owner
    # guard prevents false publication but cannot make that first signal reliable.
    # Publish a generation-specific request before TERM; a child that starts afterwards
    # acknowledges it. Pause/rearm generations never share cancellation evidence.
    row_watch_probe
    if [ "$ROW_WATCH_STATE" != gone ] && [ "$ROW_WATCH_STATE" != Z ] &&
        [ "$ROW_WATCH_STATE" != mismatch ] && [ ! -f "$ROW_MARKER" ]; then
      if ! { printf 'CANCEL\t%s\t%s\t%s\t%s\t%s\n' "$ROW_WATCH_PARENT" "$ROW_WATCH_PARENT_START" \
          "$ROW_WATCHDOG" "$ROW_WATCHDOG_START" "$ROW_WATCH_GENERATION" > "$ROW_WATCH_CANCEL.tmp" &&
          mv "$ROW_WATCH_CANCEL.tmp" "$ROW_WATCH_CANCEL"; }; then ROW_MONITOR_FAILED=1; fi
      kill -TERM "$ROW_WATCHDOG" 2>/dev/null || :
    fi
    row_watch_clock || { ROW_MONITOR_FAILED=1; return 1; }
    until=$((ROW_WATCH_CLOCK+500)) # Match watch()'s existing five-second cleanup grace.
    while :; do
      row_watch_probe
      case "$ROW_WATCH_STATE" in
        gone|Z) break;;
        mismatch)
          ROW_MONITOR_FAILED=1; can_wait=0
          say "$ROW_ID" 'FAIL (row watchdog PID/start or direct-parent identity changed)'
          break;;
      esac
      row_watch_clock || { ROW_MONITOR_FAILED=1; can_wait=0; break; }
      if [ -f "$ROW_MARKER" ] && [ "$expired" = 0 ]; then
        # Expiry owns descendant reclamation. Allow its full five seconds plus one
        # second for marker publication/scheduling; never TERM/KILL it immediately.
        expired=1; until=$((ROW_WATCH_CLOCK+600))
      fi
      if [ "$ROW_WATCH_CLOCK" -ge "$until" ]; then
        forced=1; ROW_MONITOR_FAILED=1
        say "$ROW_ID" 'FAIL (row watchdog cancellation/expiry cleanup exceeded its bounded grace)'
        # This exceptional path pays for a pidfd helper so PID reuse across inspection
        # and SIGKILL cannot touch another process. Forced cleanup can never turn green.
        python3 tests/gate_history.py signal-child --pid "$ROW_WATCHDOG" --start "$ROW_WATCHDOG_START" \
            --parent "$ROW_WATCH_PARENT" --parent-start "$ROW_WATCH_PARENT_START" || :
        row_watch_clock || { can_wait=0; break; }
        until=$((ROW_WATCH_CLOCK+100))
        while :; do
          row_watch_probe
          case "$ROW_WATCH_STATE" in gone|Z) break;; mismatch) can_wait=0; break;; esac
          row_watch_clock || { can_wait=0; break; }
          [ "$ROW_WATCH_CLOCK" -lt "$until" ] || { can_wait=0; break; }
          sleep .01
        done
        break
      fi
      sleep .01
    done
    # A published timeout owns its five-second kill escalation. Let it finish so a
    # TERM-ignoring child cannot survive the correctness barrier into performance.
    # wait is reached only after this exact child is gone/zombie, never while it runs.
    if [ "$can_wait" = 1 ]; then
      wait "$ROW_WATCHDOG" 2>/dev/null || watcher_rc=$?
    else
      watcher_rc=255; ROW_MONITOR_FAILED=1
      say "$ROW_ID" 'FAIL (row watchdog remains live/unowned; refusing an unbounded wait)'
    fi
    if [ "$watcher_rc" != 143 ] &&
        { [ "$watcher_rc" != 0 ] || { [ ! -f "$ROW_MARKER" ] && ! row_watch_receipt; }; }; then
      ROW_MONITOR_FAILED=1
      say "$ROW_ID" "FAIL (row watchdog exited unexpectedly: $watcher_rc)"
    fi
    ROW_WATCHDOG=0
    [ "$forced" = 0 ] && [ "$can_wait" = 1 ] || return 1
  fi
}
row_begin(){
  if [ -n "$ROW_ID" ]; then
    bad "$ROW_ID" "row scope was replaced without a verdict"
    exit 2
  fi
  quiet_wait
  ROW_ID=$(printf '%s\n' "$1" | canonical_label)
  ROW_HISTORY_ID="$ROW_ID${2:+ [$2]}"
  local budget
  budget=$(python3 tests/gate_history.py budget --correctness --plan "$ROW_PLAN" \
      --label "$ROW_HISTORY_ID" --base-label "$ROW_ID") || exit 2
  IFS=$'\t' read -r ROW_TIMEOUT ROW_MEDIAN ROW_BASIS <<< "$budget"
  # The ABBA row's recorded history is dominated by runs that aborted before measuring (median
  # 0.42s), so a history-derived budget kills every genuine measurement at 30s -- three overnight
  # rounds on 2026-09-13 died exactly that way. The row only reports now; give it the full-matrix
  # budget on every basis, including the 900s no-history default and explicit plan entries.
  if [ "$ROW_ID" = 'headline ABBA vs last pushed binary' ]; then
    # Only timeout negative controls override the production full-matrix budget.
    ROW_TIMEOUT=${GATE_ABBA_ROW_BUDGET_S:-43200}; ROW_BASIS=abba-full-matrix-not-history
  fi
  if [ "$ROW_ID" = 'txnorder FIFO live fairness' ]; then
    # Sixteen 60-second legs plus bounded boot/shutdown per leg.
    ROW_TIMEOUT=1440; ROW_BASIS=fifo-16-legs-60s-plus-30s-setup-each
  fi
  if [ "$ROW_ID" = 'at412 T6' ]; then
    # 27 legs of one 30-second storm each (3 oracle, 24 TomoKV): 813-873s measured, against the
    # 900s fallback. A TomoKV leg whose fresh boot never opened the wound window re-runs on at
    # most two more fresh boots, so the bound is 3 + 24*3 = 75 storms of ~30.5s with boot and
    # shutdown (gate-run.88Z1At: seven re-rolls in four legs reached 900s mid-matrix).
    ROW_TIMEOUT=2400; ROW_BASIS=at412-T6-75-storms-30.5s-each
  fi
  if [ "$ROW_ID" = 'tailgen client-lb outstanding bound' ]; then
    ROW_TIMEOUT=90; ROW_BASIS=tailgen-populate-3s-warmup-20s-window
  fi
  if [ "$ROW_ID" = 'strictfix: every seeded defect fails its exact negative-control witness' ]; then
    # Nine serial negative-control images, then 51 witnesses. strict3live gate-strict-1/-2
    # (gate-run.YLEJJ7, gate-run.QVETk3): the eight release strictorder-unit images took 677s and
    # 697s (75-95s each) and all 50 release witnesses passed (<=0.008s each) before the ninth image,
    # ASAN core-concurrency-mdbqsbr-asan for f3, hit the 900s fallback 223s/203s into its compile.
    # strict4gate harness, slot build geometry (10 physical cores, --jobs 24): that ASAN image
    # alone 293.52s on a quiet box; the whole row (tests/rl12strictfix.py --case negative) passed
    # 51/51 in 1113.87s while two other lanes loaded the box (release images 94-104s, ASAN 321s).
    # Budget: the larger measured runtime +40%, rounded up to a minute (the ABBA self-test rule
    # above): 1113.87s x 1.4 = 1559.4s -> 1560s.
    ROW_TIMEOUT=1560; ROW_BASIS=strictfix-negative-1113.87s-end-to-end-plus-40pct-rounded
  fi
  # strict4val rows: each row's exact gate command measured end to end in one release-gate slot's
  # geometry (8 server cores, build cores = server + load = 10 CPUs) on 9 Dec 2026 while the live
  # litmus campaign loaded cores 0-63 (docs/strict4val/budget/). Cold: the strict4mk and strict4fix
  # negative-control trees did not exist yet (later runs only check make freshness). Same rule as
  # above: the measured runtime +40%, rounded up to a minute. The sanitizer strict-server builds of
  # the hold rows run before row_begin as a hidden build dependency (900 s mechanism floor; cold on
  # 10 CPUs: ASAN 555.37s, TSAN 179.67s).
  case "$ROW_ID" in
    'strict4gate forced: gate fast path, R6 followers, deferral, unrung busy owner, multi-owner polls, chain table and F8 (release ASAN TSAN) and its negative-control')
      ROW_TIMEOUT=60; ROW_BASIS=strict4gate-forced-8.65s-cold-slot-plus-40pct-rounded;;
    'strict4mk forced: precise multi-key validation schedules (release ASAN TSAN) and five negative-controls')
      # 33 fixture checks, then five whole release fixture trees (95-100 s each, cold) and witnesses.
      ROW_TIMEOUT=720; ROW_BASIS=strict4mk-forced-493.53s-cold-slot-plus-40pct-rounded;;
    'strict4fix forced: hold-released frames re-admitted ahead of cut-pool refills (release ASAN TSAN) and the CUT_GATE negative-control')
      ROW_TIMEOUT=180; ROW_BASIS=strict4fix-forced-110.73s-cold-slot-plus-40pct-rounded;;
    'strict4mk key-scoped hold: younger other-key write runs, same-key write held (release, read-local/reorder 00 and 11)')
      ROW_TIMEOUT=60; ROW_BASIS=strict4mk-hold-release-4.27s-slot-plus-40pct-rounded;;
    'strict4mk key-scoped hold: younger other-key write runs, same-key write held (asan, read-local/reorder 00 and 11)')
      ROW_TIMEOUT=60; ROW_BASIS=strict4mk-hold-asan-5.02s-slot-plus-40pct-rounded;;
    'strict4mk key-scoped hold: younger other-key write runs, same-key write held (tsan, read-local/reorder 00 and 11)')
      ROW_TIMEOUT=60; ROW_BASIS=strict4mk-hold-tsan-4.38s-slot-plus-40pct-rounded;;
    # strict5adopt rows, same rule and slot geometry, measured on 10 Dec 2026 while the live litmus
    # campaign loaded cores 0-63 (docs/strict5adopt/budget/): the forced row with both cold
    # negative-control trees (build/strict5poll/nc did not exist yet), the idle chain idle.
    'strict5poll forced: head-only poll, chain order, sorted insertion, hold walk, sleep rule and late progress (release ASAN TSAN) and two negative-controls')
      ROW_TIMEOUT=360; ROW_BASIS=strict5poll-forced-223.40s-cold-slot-plus-40pct-rounded;;
    'strict liveness: idle-server chain, 64 cross-owner writes wake sleeping owners (20 ms per write)')
      ROW_TIMEOUT=60; ROW_BASIS=strict5poll-idle-chain-0.89s-slot-plus-40pct-rounded;;
  esac
  # gatefix28: re-derive release-gate budgets from the larger full-gate measurement
  # on 12 Dec 2026, plus 40%, rounded up to a whole minute. Gates: 19:07 rel12
  # 5f7be975fc (archive/gate-rel12-5f7be975fc-20261212), 22:12 rel12 e4fb1d17ab
  # (cx-rel12/build/gate-run.cWMPpH). Mark censored timeout observations explicitly.
  case "$ROW_ID" in
    'ASAN build')
      # Since gatefix23 B6 this row also builds the split ASAN image. 898.94s x 1.4
      # = 1258.516s -> 1260s, overriding the 900s cached-build floor. The 22:12
      # e4fb1d17ab run timed out at 900.11s; that is not a completed build timing.
      ROW_TIMEOUT=1260; ROW_BASIS=gatefix28-rel12-5f7be975fc-2026-12-12-1907-898.94s-plus-40pct-rounded-includes-split-asan-since-gatefix23-B6;;
    'ACLKEYS3 last-owner-task wake')
      # 710.85s x 1.4 = 995.19s -> 1020s.
      ROW_TIMEOUT=1020; ROW_BASIS=gatefix28-rel12-5f7be975fc-2026-12-12-1907-710.85s-plus-40pct-rounded;;
    'strict default: function diff to the pre-split default 504a9967e1 (every changed function listed), negative-control; I-2 layouts, I-3 wire and INFO')
      # 694.32s x 1.4 = 972.048s -> 1020s.
      ROW_TIMEOUT=1020; ROW_BASIS=gatefix28-rel12-5f7be975fc-2026-12-12-1907-694.32s-plus-40pct-rounded;;
    'build dependency: make build/rl12strictfix/negative-build')
      # The 22:12 gate exhausted the hidden build's 900s floor before its witnesses.
      # Its 900.12s timeout is only a lower bound; both earlier full gates refused
      # this build for disk, so neither measured it. The consumer row's documented
      # 1113.87s end-to-end measurement includes this prerequisite:
      # 1113.87s x 1.4 = 1559.418s -> 1560s. The 13 Dec 2026 selected proof gate
      # gate-run.mr4JRj started without build/rl12strictfix and built all nine images
      # in 960.87s (0-7,84-85; 10 build jobs); all 51 witnesses then passed.
      # 960.87s x 1.4 = 1345.218s -> 1380s; max(1560s, 1380s) retains 1560s.
      ROW_TIMEOUT=1560; ROW_BASIS=gatefix28-proof-2026-12-13-gate-run.mr4JRj-960.87s-cold-build-plus-40pct-rounded-1380s-max-consumer-1113.87s-end-to-end-1560s-floor;;
  esac
  if [ "$ROW_ID" = 'ABBA comparison + saturation negative controls' ]; then
    # Landing worktrees have no history: cx-compat2 measured 851.44s and wave4
    # exhausted the 900s default. The serial wave4c breakdown is 541.90s; its
    # exhaustive 64-cell/two-arm argv test takes only 1.68s. Allow the measured
    # landing runtime +40%, rounded up to a minute, for all suites. The wave-6
    # landing measured 1128.59s and the wave-7 landing exhausted the old 1200s,
    # so the basis became the wave-6 landing: 1128.59s x 1.4, rounded up = 1620s.
    # wave7b then removed the contention pathologies (fingerprint path filtering,
    # bounded scheduler fixtures) and the wave-7 landing measured 442.80s
    # (cx-final build/gate-ledger-iteration.txt, 2026-10-26). Same rule, then newest
    # landing: 442.80s x 1.4 = 619.92s, rounded up to a minute = 660s.
    # gatefix26 remeasured the expanded row alone on an otherwise idle box on
    # 2026-12-12: 589.78s (cx-gatefix25 build/gate-run.JJbmpO/ledger.partial,
    # GATE_ONLY_JOBS=abba_selftest, server cores 0-83, load cores 84-111).
    # Same rule: 589.78s x 1.4 = 825.692s, rounded up to a minute = 840s.
    # Timing receipts and per-test breakdown: `git show v1.0:docs/wave4c/timing/README.md` and
    # `git show v1.0:MEASURE-REQUEST-harness5.md` (harness5 before/after, landing-like geometry).
    ROW_TIMEOUT=840; ROW_BASIS=abba-selftest-gatefix26-2026-12-12-589.78s-plus-40pct-rounded
  fi
  ROW_MARKER="$TMPDIR/row-timeout-$BASHPID.json"
  rm -f "$ROW_MARKER"
  row_clock
  ROW_EXPIRED=0; ROW_MONITOR_FAILED=0; ROW_PAUSED=0; ROW_START=$ROW_NOW
  trap row_timeout USR1
  row_watch
  printf '  row budget: %ss; median=%ss; %s; %s\n' "$ROW_TIMEOUT" "$ROW_MEDIAN" "$ROW_BASIS" "$ROW_ID"
}
row_timeout(){
  trap '' USR1
  ROW_EXPIRED=1
  ledger FAIL "${ROW_ID:-row watchdog}"
  exit 124
}
row_finish(){
  row_clock
  local now=$ROW_NOW
  row_unwatch
  ROW_SECONDS=$(awk -v start="$ROW_START" -v now="$now" -v paused="$ROW_PAUSED" \
      'BEGIN {v=now-start-paused; printf "%.6f", (v>0?v:0)}')
  if [ -f "$ROW_MARKER" ] || awk -v elapsed="$ROW_SECONDS" -v budget="$ROW_TIMEOUT" 'BEGIN {exit !(elapsed>=budget)}'; then
    ROW_EXPIRED=1
  fi
}
row_save_history(){
  local verdict=$1 scored=${2:-1} timed=() identity=()
  [ "$ROW_EXPIRED" != 1 ] || { verdict=FAIL; timed=(--timed-out); }
  [ "${ROW_MONITOR_FAILED:-0}" = 0 ] || verdict=FAIL
  [ "$scored" != 1 ] || identity=(--ledger-label "$ROW_ID")
  python3 tests/gate_history.py record --history "$ROW_HISTORY" --run-id "$ROW_RUN_ID" \
      --label "$ROW_HISTORY_ID" --seconds "$ROW_SECONDS" --verdict "$verdict" \
      --scored "$scored" "${identity[@]}" "${timed[@]}"
}
ledger(){
  local verdict=$1 label=$2 scored=${3:-1} identity duration
  if [ -n "$ROW_ID" ]; then
    row_finish
    identity=$ROW_ID; duration=$ROW_SECONDS
    [ "${ROW_MONITOR_FAILED:-0}" = 0 ] || verdict=FAIL
    if [ "$ROW_EXPIRED" = 1 ]; then
      verdict=FAIL
      # TIMEOUT is distinct in the report and timed_out history; it still fails the gate.
      say "$identity" "TIMEOUT ${ROW_TIMEOUT}s; median=${ROW_MEDIAN}s; $ROW_BASIS"
    fi
    row_save_history "$verdict" "$scored" || exit 2
  else
    # Infrastructure failures (boot/worker/count) are red even without a normal row
    # scope. An unscoped SUCCESS is a harness defect, never manufactured zero timing.
    verdict=FAIL; duration=0
    identity=$(printf '%s\n' "$label" | canonical_label)
    [ "$1" != ok ] || say "$identity" 'FAIL (row was not timed: missing row_begin)'
  fi
  printf '%s\t%s\t%s\n' "$verdict" "$duration" "$identity" >> "$LEDGER"
  printf '%s\t%s\t%s\n' "$verdict" "$duration" "$label" >> "$TIMINGS"
  if [ "$verdict" = ok ]; then PASS=$((PASS+1)); else FAIL=$((FAIL+1)); fi
  ROW_ID=; ROW_EXPIRED=0
  trap - USR1
}
ok(){ say "$1" "ok"; ledger ok "$1"; }
bad(){ say "$1" "FAIL${2:+ ($2)}"; ledger FAIL "$1"; }
ledger_labels(){
  # Read the previous three-column format too when a caller keeps its old GATE_LEDGER path.
  awk -F '\t' 'NF >= 3 {print $3; next} {print $2}' "$1" | canonical_label
}
program_state(){
  local expect=$1 actual=$((PASS+FAIL))
  if [ "$actual" -eq "$expect" ]; then
    say "PROGRAM-STATE ledger ($actual/$expect checks)" "ok"
  else
    bad "PROGRAM-STATE ledger" "$actual/$expect checks"
    if [ -f "$LEDGER.prev" ]; then
      echo "  rows that differ from the previous $GATE_PURPOSE ledger (< only in previous run, > only now):"
      diff <(ledger_labels "$LEDGER.prev") <(ledger_labels "$LEDGER") | grep '^[<>]' | sed 's/^/    /'
    fi
  fi
  echo "  ledger: $LEDGER (verdict / own-row seconds / stable label); timings: $TIMINGS; slowest rows:"
  sort -t "$(printf '\t')" -k2,2 -rn "$TIMINGS" | head -12 \
      | awk -F '\t' '{printf "    %7.1fs  %-4s %s\n", $2, $1, $3}'
  # Every observation remains in the durable corpus, including failures and
  # timeouts. A previous failure is evidence to investigate, never an anecdote
  # erased by this run's green verdict or a make clean.
  if python3 tests/gate_history.py report --history "$ROW_HISTORY" > "$RUN_DIR/verdict-history.txt"; then
    cat "$RUN_DIR/verdict-history.txt"
  else
    bad 'verdict history report' "could not read $ROW_HISTORY"
  fi
}
redis_cli_expect_ok(){
  local reply
  reply=$(redis-cli -h 127.0.0.1 -p "$PORT" "$@" 2>&1 | tr -d '\r')
  [ "$reply" = OK ] || { printf 'unexpected redis-cli reply to %s: %s\n' "$*" "$reply" >&2; return 1; }
}
# Cooperative box sharing (opt-in, see header). quiet_ok is the whole rule; its two callers are
# quiet_wait (before anything that starts CPU work) and pausable (around a build -- the one kind
# of row long enough to need stopping mid-flight and free of timing semantics).
QUIET_FILE=${GATE_QUIET_FILE:-}
QUIET_MIN=${GATE_QUIET_MINUTES:-3}
PAUSABLE_PID=0
quiet_ok(){ [ -z "$QUIET_FILE" ] || [ -n "$(find "$QUIET_FILE" -mmin +"$QUIET_MIN" 2>/dev/null)" ]; }
quiet_note(){ printf '%s %s\n' "$(date '+%H:%M:%S')" "$*" | tee -a "$LEDGER.pauses" >&2; }
quiet_wait(){ # block until quiet_ok. The live server is SIGSTOPped meanwhile (an idle fused loop
              # still spins on cores an owner measurement may share); the waited time leaves the
              # ledger's next row, which measures rows, not the box.
  quiet_ok && return 0
  local t0 now stopped=0 row_was_active=0
  if [ -n "$ROW_ID" ]; then row_unwatch; row_was_active=1; fi
  row_clock; t0=$ROW_NOW
  if [ "$SRV" -gt 0 ] 2>/dev/null && kill -0 "$SRV" 2>/dev/null; then
    kill -STOP "$SRV" 2>/dev/null && stopped=1
  fi
  quiet_note "quiet: waiting for $QUIET_FILE to be >$QUIET_MIN min old" \
      "($([ "$stopped" = 1 ] && echo "server $SRV stopped" || echo "no server up"))"
  until quiet_ok; do sleep 5; done
  [ "$stopped" = 1 ] && kill -CONT "$SRV" 2>/dev/null
  row_clock; now=$ROW_NOW
  ROW_T=$(awk -v a="$ROW_T" -v b="$t0" -v c="$now" 'BEGIN{printf "%.9f", a + (c - b)}')
  if [ "$row_was_active" = 1 ]; then
    ROW_PAUSED=$(awk -v p="$ROW_PAUSED" -v b="$t0" -v c="$now" 'BEGIN{print p+c-b}')
    row_watch
  fi
  quiet_note "quiet: resumed after $(awk -v b="$t0" -v c="$now" 'BEGIN{printf "%.0f", c - b}')s"
}
signal_owned_tree(){ # signal only the recorded build PID and its descendants, never an argv match
  python3 - "$@" <<'PY'
import os, signal, sys
signum=getattr(signal, 'SIG'+sys.argv[1]); root=int(sys.argv[2]); processes={}
for entry in os.scandir('/proc'):
    if not entry.name.isdigit(): continue
    try:
        fields=open(entry.path+'/stat').read().rsplit(')',1)[1].split()
        processes[int(entry.name)]=(int(fields[1]), fields[19])
    except (OSError,ValueError): pass
owned={root} if root in processes else set()
while True:
    more={pid for pid,(parent,_) in processes.items() if parent in owned}-owned
    if not more: break
    owned.update(more)
for pid in sorted(owned, reverse=signum != signal.SIGCONT):
    if pid in (os.getpid(),os.getppid()): continue
    try:
        # PID reuse after the snapshot never grants ownership of the replacement process.
        current=open(f'/proc/{pid}/stat').read().rsplit(')',1)[1].split()
        if current[19] == processes[pid][1]: os.kill(pid,signum)
    except (OSError,ValueError): pass
PY
}
pausable(){
  local dependency_scope=0 dependency_rc dependency_identity
  if [ -z "$ROW_ID" ]; then
    dependency_identity=$(python3 tests/gate_history.py dependency-label -- "$@") || return 2
    row_begin "$dependency_identity"
    dependency_scope=1
  fi
  pausable_body "$@"; dependency_rc=$?
  if [ "$dependency_scope" = 1 ]; then
    row_finish
    if [ "$ROW_EXPIRED" = 1 ] || [ "${ROW_MONITOR_FAILED:-0}" != 0 ]; then
      bad "$ROW_ID" 'build dependency deadline/monitor failed'
      exit 124
    fi
    # Hidden prerequisite work is timed evidence too, but adds no passing gate row. Its
    # dependent rows retain their original build/readiness assertions and expected counts.
    if [ "$dependency_rc" = 0 ]; then row_save_history ok 0 || exit 2
    else row_save_history FAIL 0 || exit 2; fi
    ROW_ID=; trap - USR1
  fi
  return "$dependency_rc"
}
pausable_body(){ # run "$@" to completion; pause/resume its owned descendant PIDs for quiet-file waits
  [ -n "$QUIET_FILE" ] || { "$@"; return $?; }
  quiet_wait
  local pid stopped=0 t0=0 paused=0 rc now
  setsid "$@" &
  pid=$!; PAUSABLE_PID=$pid
  while kill -0 "$pid" 2>/dev/null; do
    if quiet_ok; then
      if [ "$stopped" = 1 ]; then
        signal_owned_tree CONT "$pid"; stopped=0
        row_clock; now=$ROW_NOW
        if [ -n "$ROW_ID" ]; then
          ROW_PAUSED=$(awk -v p="$ROW_PAUSED" -v b="$t0" -v c="$now" 'BEGIN{print p+c-b}')
          row_watch
        fi
        paused=$(awk -v p="$paused" -v b="$t0" -v c="$now" \
                     'BEGIN{printf "%.3f", p + (c - b)}')
        quiet_note "quiet: build resumed"
      fi
    elif [ "$stopped" = 0 ]; then
      [ -z "$ROW_ID" ] || row_unwatch
      signal_owned_tree STOP "$pid"; stopped=1; row_clock; t0=$ROW_NOW
      quiet_note "quiet: build paused until $QUIET_FILE is >$QUIET_MIN min old"
    fi
    sleep 2
  done
  wait "$pid"; rc=$?
  PAUSABLE_PID=0
  ROW_T=$(awk -v a="$ROW_T" -v p="$paused" 'BEGIN{printf "%.9f", a + p}')
  return $rc
}
py(){ # All callers belong to an explicit whole-row watchdog scope.
  local rc
  quiet_wait
  # splitout: tests/splitroute.py runs the driver with its split/FLIP server boots routed to
  # tomokv-split (the split_image rule of launch); fused boots keep the default tomokv.
  python3 tests/splitroute.py "$@"; rc=$?
  [ "$rc" != 3 ] || echo 'GATE: battery SKIPPED ITSELF: a gate row must run, not skip' >&2
  return "$rc"
}

reap_children(){
  local owner_pid=$BASHPID owner_start p rc=0
  owner_start=$(python3 tests/gate_history.py identity --pid "$owner_pid") || return 1
  # The helper is a direct child and validates parent PID/start identity before walking
  # descendants. CONT/TERM/grace/KILL bounds paused builds and TERM-ignoring teardown.
  # Only after every owned process has stopped can wait() safely reap direct children.
  python3 tests/gate_history.py reap-tree --pid "$owner_pid" --parent-start "$owner_start" || rc=$?
  # Exit3 means all processes stopped only after forced KILL: reap them, then fail loudly.
  # Other failures may retain a live D-state child, so an unbounded wait is forbidden.
  [ "$rc" = 0 ] || [ "$rc" = 3 ] || return "$rc"
  for p in "${WORKER_PIDS[@]}" "${PAUSABLE_PID:-0}" "${ABBA_PID:-0}" \
           "${SRV:-0}" "${GLOBCASE_ORACLE:-0}" "${MMPID:-0}"; do
    [ "$p" -le 0 ] || wait "$p" 2>/dev/null || :
  done
  WORKER_PIDS=( ); PAUSABLE_PID=0; ABBA_PID=0; SRV=0; GLOBCASE_ORACLE=0; MMPID=0
  return "$rc"
}
publish_abba(){
  [ "${ABBA_PENDING:-0}" = 1 ] || return 0
  LEDGER=$ABBA_LEDGER; TIMINGS=$ABBA_TIMINGS
  { head -n "$ABBA_PREFIX_ROWS" "$LEDGER"; cat "$RUN_DIR/abba.ledger";
    tail -n +"$((ABBA_PREFIX_ROWS+1))" "$LEDGER"; } > "$RUN_DIR/assembled.ledger" || return 1
  mv "$RUN_DIR/assembled.ledger" "$LEDGER" || return 1
  cat "$RUN_DIR/abba.timings" >> "$TIMINGS" || return 1
  ABBA_PENDING=0
}
cleanup(){ # EXIT/INT/TERM: publication and teardown remain bounded outside normal row scopes.
  [ "$BASHPID" = "$CLEANUP_OWNER" ] || return 0
  row_unwatch
  publish_abba || return 1
  reap_children
}
CLEANUP_OWNER=$BASHPID
trap 'cleanup || exit 1' EXIT
trap 'exit 130' INT TERM

port_listeners(){ # pids bound to a port, listening or not yet accepting (ss names the owner)
  ss -H -ltnp "sport = :$1" 2>/dev/null | sed -n 's/.*pid=\([0-9][0-9]*\).*/\1/p' | sort -u \
      | paste -sd, -
}
guard_port(){ # a bound listener OR an accepting peer on the port ends the gate, naming the pid
  local owners; owners=$(port_listeners "$1")
  if [ -n "$owners" ] || (exec 3<>/dev/tcp/127.0.0.1/$1) 2>/dev/null; then
    say "port $1 pre-boot guard" \
        "FAIL (already listening${owners:+; pid=$owners} -- a leftover server; kill it and re-run)"
    exit 1
  fi
}
settle(){ # after a server is gone: wait for $PORT to stop accepting, then a short settle.
  # Replaces a fixed `sleep 5` (x55 per run, ~4.6 min). Not load-bearing: the listener sets
  # SO_REUSEADDR+SO_REUSEPORT (src/core/io_loop.h:167) and `wait` already reaped the process.
  # GATE_STOP_SETTLE=5 restores the old timing if a row ever turns out to depend on it -- which
  # would itself be a finding worth a NOTES line.
  for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$PORT) 2>/dev/null || break; sleep 0.1; done
  sleep "${GATE_STOP_SETTLE:-1}"
}
# splitout: a boot selects split mode or FLIP by its own arguments: --thread-mode 2s|split,
# --ratio (split-only), or --flip-auto 1. The gate never relies on the default mode for split.
boot_selects_split(){ # args... -> 0 when this boot runs split mode (2s) or FLIP
  local previous= arg
  # A strict boot targets tomokv (its strict engine refuses split mode): never routed.
  for arg in "$@"; do
    case "$previous:$arg" in --strict-order:1) return 1;; esac
    [ "$arg" != --strict-order=1 ] || return 1
    previous=$arg
  done
  previous=
  for arg in "$@"; do
    case "$previous:$arg" in
      --thread-mode:2s|--thread-mode:split|--flip-auto:1) return 0;;
    esac
    case "$arg" in --ratio|--ratio=*|--thread-mode=2s|--thread-mode=split|--flip-auto=1) return 0;; esac
    previous=$arg
  done
  return 1
}
split_image(){ # binary args... -> the executable this boot runs: the candidate's tomokv-split
  local bin=$1; shift          # counterpart for split/FLIP boots, otherwise the binary itself
  if boot_selects_split "$@"; then
    case "$bin" in
      "$CANDIDATE_BINARY") printf '%s\n' "$SPLIT_BINARY"; return;;
      "$ASAN") printf '%s\n' "$SPLIT_ASAN"; return;;
    esac
  fi
  printf '%s\n' "$bin"
}
mode_binary(){ # 1s|2s|fused|split|flip -> the candidate executable for that mode
  case "$1" in 2s|split|flip) printf '%s\n' "$SPLIT_BINARY";; *) printf '%s\n' "$CANDIDATE_BINARY";; esac
}
launch(){ # logtag binary args... -> pid in $SRV, log in $SRVLOG; waits up to 30 s for the port
  local tag=$1 bin=$2 arg; shift 2
  bin=$(split_image "$bin" "$@")
  local engine_args=()
  if [ -n "${GATE_NET_IO:-}" ]; then
    case "$GATE_NET_IO" in epoll|uring) engine_args=(--net-io "$GATE_NET_IO");;
      *) echo 'GATE_NET_IO must be epoll or uring' >&2; return 2;; esac
  fi
  # Preserve the DB0 battery; explicit multi-DB rows own their image.
  local database_args=(--databases 1)
  for arg in "$@"; do
    case "$arg" in --databases|--databases=*) database_args=();; esac
  done
  quiet_wait
  SRV=0; SRVLOG=/dev/null
  guard_port "$PORT"
  [ -x "$bin" ] || { say "boot ($tag)" "FAIL ($bin is not an executable)"; return 1; }
  SRVLOG=$(mktemp "$TMPDIR/gate-srv-$tag.XXXXXX")
  # Every ordinary boot gets an empty persistence directory. Explicit recovery arms override it
  # through their later --dir argument; a previous battery's SAVE must not become this one's input.
  local boot_dir
  boot_dir=$(mktemp -d "$TMPDIR/gate-data-$tag.XXXXXX") || return 1
  # Persistence batteries may override this later; cleanup must not replace a tested BGSAVE cut.
  local proof_engine=()
  if [ -n "${GATE_PROOF_NET_IO:-}" ]; then
    case "$GATE_PROOF_NET_IO" in uring|epoll) proof_engine=(--net-io "$GATE_PROOF_NET_IO");;
      *) echo 'GATE_PROOF_NET_IO must be uring or epoll' >&2; return 2;; esac
  fi
  taskset -c $CORES "$bin" --port $PORT --bind 127.0.0.1 --shards 16 --dir "$boot_dir" --save '' "${database_args[@]}" "${engine_args[@]}" "${proof_engine[@]}" "$@" > "$SRVLOG" 2>&1 &
  SRV=$!
  # 30s, not 10s: the AOF replay boot replays its file BEFORE it listens, and on a box shared
  # with other lanes that overran a 10s deadline and turned six AOF rows red with no defect behind
  # them. A generous deadline costs nothing when the server is quick — the loop exits on connect.
  for _ in $(seq 150); do
    if ! kill -0 "$SRV" 2>/dev/null; then
      wait "$SRV" 2>/dev/null; boot_log_tail "$tag" "exited before it listened"; return 1
    fi
    (exec 3<>/dev/tcp/127.0.0.1/$PORT) 2>/dev/null && return 0; sleep 0.2; done
  boot_log_tail "$tag" "never accepted on $PORT within 30s"
  return 1
}
boot_log_tail(){ # a boot that failed is a defect report, not a filename: SHOW the server's words.
                 # Tonight three boot failures were triaged twice over because the row said only
                 # "see $SRVLOG" and the log was rotated by the next row's mktemp before anyone
                 # opened it.
  printf 'GATE: boot (%s) %s -- last 25 lines of %s:\n' "$1" "$2" "$SRVLOG" >&2
  tail -n 25 "$SRVLOG" 2>/dev/null | sed 's/^/GATE|   /' >&2
}
boot(){ local bin=$1; shift; launch main "$bin" --ratio $GATE_RATIO "$@"; }
boot_fused(){ # deliberately omits --ratio, which fused mode rejects
  local bin=$1; shift; launch fused "$bin" --thread-mode fused "$@"; }
txn_proof_boot(){
  # Run the same complete transaction/scatter jobs in the other thread mode.
  # The default retains their established split boots and row counts.
  case "${GATE_TXN_FUSED:-0}" in
    0) boot "$@";;
    1) boot_fused "$@";;
    *) echo 'GATE_TXN_FUSED must be 0 or 1' >&2; return 2;;
  esac
}
stop(){
  if [ "$SRV" -gt 0 ]; then
    kill -TERM "$SRV" 2>/dev/null
    if ! timeout --kill-after=1 30 tail --sleep-interval=.1 --pid="$SRV" -f /dev/null; then
      kill -KILL "$SRV" 2>/dev/null
      bad 'server shutdown' "TIMEOUT after 30s waiting for owned PID $SRV"
    fi
    wait "$SRV" 2>/dev/null; SRV=0
  fi
  settle
}
shutdown_clean(){ python3 tests/shutdown_report.py "$SRVLOG" clean; }
shutdown_present(){ python3 tests/shutdown_report.py "$SRVLOG" present; }
shutdown_value(){ python3 tests/shutdown_report.py "$SRVLOG" get "$1"; }


# Each worker owns a server/load/port slot for its entire lifetime. A locked queue chooses the
# next job; completion never writes the shared ledger. collect_job emits fragments in the source
# order below, including on failure. One slot uses the same worker/collector path as twelve.
WORKER_PIDS=()
JOB_NAMES=()
# ---- feature batteries: every shipped feature's directed test, BOTH atomic settings -----------
# The gate accumulates a section per landed feature (owner rule). Each test is directed and
# asserts its own mechanisms fired; the boot covers multi/blocking/pubsub+sharded/lua/limits.
# ONE list, shared with the fused+armed leg below, so the two legs cannot drift apart: a battery
# added here runs on the armed lane too, and the ledger arithmetic counts it twice per atomic mode.
FEATURE_BATTERIES="s6 multi_exec blocking blockmulti stream streamgroups pubsub lua_scripting scriptsurf limits resp3 bitfield dumprestore zsetops geo climon climon2 tracking hexpire servertail lcs concur edgeproto edgeenc edgetime arity contarity cmdgap aclsel expwide infofix pushtear netcmd"
feature_split_job(){
  local AT=$1 t FEATURE_ARGS
  boot "$CANDIDATE_BINARY" --atomic $AT --enable-debug-command yes \
      || bad "feature battery boot (atomic $AT)"
  for t in $FEATURE_BATTERIES; do
    FEATURE_ARGS=()
    [ "$t" = stream ] && FEATURE_ARGS+=(--release-build)
    row_begin "$t battery (atomic $AT)"
    py tests/feature_atomic.py 127.0.0.1 "$PORT" "$AT" \
        python3 tests/$t.py 127.0.0.1 "$PORT" "${FEATURE_ARGS[@]}" >$TMPDIR/gate-$t-$AT.txt 2>&1 \
        && ok "$t battery (atomic $AT)" || bad "$t battery (atomic $AT)" "see $TMPDIR/gate-$t-$AT.txt"
  done
  stop
  row_begin "feature shutdown invariants (atomic $AT)"
  shutdown_clean \
      && ok "feature shutdown invariants (atomic $AT)" || bad "feature shutdown invariants (atomic $AT)"
}

# ---- FUSED + read-local ARMED: the recommended read-heavy posture runs the whole feature list ----
# The fused boots above never arm the local read lane, so until this leg no gate row had run a
# feature battery on the path that serves every clean GET/MGET in that posture. The boot row asserts
# the WIRE says so: INFO server thread_mode:1s AND read_local:1 -- the effective lane state, and the
# boot banner must agree with that resolved state. The shutdown row is the
# leg's vacuity guard: the lane's own hit counters must have moved during the batteries, or the 32
# rows between ran on the owner path and proved nothing about the armed one.
sample_armed_lane(){
  local label=$1 info hits
  info=$(redis-cli -h 127.0.0.1 -p "$PORT" INFO stats 2>/dev/null | tr -d '\r')
  hits=$(awk -F: '/^read_local_keyspace_hits:|^read_local_mget_local_hits:/{
      if ($2 !~ /^[0-9]+$/) invalid=1; n++; s+=$2
    } END {if (n==2 && !invalid) printf "%.0f\n", s; else exit 1}' <<<"$info")
  if ! [[ "$hits" =~ ^[0-9]+$ ]]; then
    ARMED_SAMPLE_FAILED=1
    printf '%s\tINVALID\n' "$label" >> "$TMPDIR/read-local-armed-$AT.tsv"
    return 1
  fi
  [ "$hits" -le "$ARMED_HITS" ] || ARMED_HITS=$hits
  printf '%s\t%s\n' "$label" "$hits" >> "$TMPDIR/read-local-armed-$AT.tsv"
}

feature_armed_job(){
  local AT=$1 t FEATURE_ARGS ARMED_INFO ARMED_MODE ARMED_RL ARMED_HITS ARMED_REPORT_MODE ARMED_REPORT_KIND
  local ARMED_SAMPLE_FAILED=0
  ARMED_HITS=0
  printf 'battery\thits\n' > "$TMPDIR/read-local-armed-$AT.tsv"
  row_begin "fused+armed boot line (atomic $AT)"
  if boot_fused "$CANDIDATE_BINARY" --atomic "$AT" --read-local 1 --enable-debug-command yes; then
    ARMED_INFO=$(redis-cli -h 127.0.0.1 -p "$PORT" INFO server 2>/dev/null | tr -d '\r')
    ARMED_MODE=$(printf '%s\n' "$ARMED_INFO" | sed -n 's/^thread_mode://p')
    ARMED_RL=$(printf '%s\n' "$ARMED_INFO" | sed -n 's/^read_local://p')
    [ "$ARMED_MODE" = 1s ] && [ "$ARMED_RL" = 1 ] \
        && grep -Eq '^tomokv-cpp: .*thread-mode=1s,.*read-local=1([,[:space:]]|$)' "$SRVLOG" \
        && ok "fused+armed boot line (atomic $AT)" \
        || bad "fused+armed boot line (atomic $AT)" "wire mode=$ARMED_MODE read_local=$ARMED_RL; banner must agree; see $SRVLOG"
  else
    bad "fused+armed boot line (atomic $AT)" "server did not boot; see $SRVLOG"
  fi
  for t in $FEATURE_BATTERIES; do
    FEATURE_ARGS=()
    [ "$t" = stream ] && FEATURE_ARGS+=(--release-build)
    row_begin "fused+armed $t battery (atomic $AT)"
    py tests/feature_atomic.py 127.0.0.1 "$PORT" "$AT" \
        python3 tests/$t.py 127.0.0.1 "$PORT" "${FEATURE_ARGS[@]}" >$TMPDIR/gate-fusedarmed-$t-$AT.txt 2>&1 \
        && ok "fused+armed $t battery (atomic $AT)" \
        || bad "fused+armed $t battery (atomic $AT)" "see $TMPDIR/gate-fusedarmed-$t-$AT.txt"
    # RESETSTAT in a later battery must not erase an observed execution of this lane.
    # No synthetic reads: witness the actual battery, and latch malformed INFO as a failure.
    sample_armed_lane "$t" || :
  done
  row_begin "fused+armed shutdown report + lane fired (hits=N, atomic $AT)"
  sample_armed_lane final || :
  stop
  ARMED_REPORT_MODE=$(shutdown_value thread_mode)
  ARMED_REPORT_KIND=$(shutdown_value work.kind)
  shutdown_clean && [ "$ARMED_REPORT_MODE" = 1s ] && [ "$ARMED_REPORT_KIND" = fused ] \
      && [ "$ARMED_SAMPLE_FAILED" -eq 0 ] && [ "$ARMED_HITS" -gt 0 ] \
      && ok "fused+armed shutdown report + lane fired (hits=$ARMED_HITS, atomic $AT)" \
      || bad "fused+armed shutdown report + lane fired (atomic $AT)" \
             "mode=$ARMED_REPORT_MODE kind=$ARMED_REPORT_KIND peak_hits=$ARMED_HITS sample_failed=$ARMED_SAMPLE_FAILED; see $SRVLOG"
}

job_label(){
  case "$1" in
    feature-split-*) echo "s6 battery (atomic ${1##*-})";;
    feature-armed-*) echo "fused+armed boot line (atomic ${1##*-})";;
    differ-split) echo 'Redis 7.4 differential matrix';;
    differ-armed) echo 'Redis 7.4 differential matrix (armed fused + read-local)';;
    differ-split-[01]) echo "Redis 7.4 differential part (split, atomic ${1##*-})";;
    differ-armed-[01]) echo "Redis 7.4 differential part (armed fused, atomic ${1##*-})";;
    differ-equivalence) echo 'mode equivalence part (all execution modes and knobs)';;
    flipctl) echo 'flip controller: ramp gate, hold, surge + mix re-maneuvers';;
    evict-*) local kind section mode atomic
      IFS=- read -r kind section mode atomic <<< "$1"
      [ "$mode" != armed ] || mode=fused+armed
      echo "eviction $section battery ($mode, atomic $atomic)";;
    evictcap-*) evictcap_label "${1#evictcap-}";;
    feature-cell-*) echo "feature ${1#feature-cell-}";;
    *) echo "correctness family $1";;
  esac
}
job_body(){
  local name=$1 label; label=$(job_label "$name")
  case "$name" in
    netfix2-*) job_netfix2 "$name";;
    exit11-*) job_exit11 "$name";;
    iowake-*) job_iowake "${name#iowake-}";;
    cmdfix2-*) job_cmdfix2 "${name#cmdfix2-}";;
    txnfix4-*) job_txnfix4 "${name#txnfix4-}";;
    iofix-deferred) job_iofix_deferred "$name";;
    cfgfix2-*) job_cfgfix2 "${name#cfgfix2-}";;
    wave15-block-*) job_wave15_block_repeat "$name";;
    iofix-hz) job_iofix_hz "$name";;
    iofix-sleep) job_iofix_sleep "$name";;
    iofix-signal) job_iofix_signal "$name";;
    infofix_compat-*) job_infofix_compat "$name";;
    rlfix5-*) job_rlfix5 "${name#rlfix5-}";;
    rootcore-waitaof) job_rootcore "waitaof known difference WAITAOF-NOOP-RECEIPT";;
    rootcore-misconf) job_rootcore "misconf known difference MISCONF-NEVER-CLEARS";;
    rootcore-*) job_rootcore "${name#rootcore-}";;
    wave14_order) job_wave14_order;;
    stall11_progress) job_stall11_progress;;
    stall11_reap) job_stall11_reap;;
    stall11_ttlindex) job_stall11_ttlindex;;
    stall11_wake_events) job_stall11_wake_events;;
    stall11_shutdown) job_stall11_shutdown;;
    stall11_wake_order) job_stall11_wake_order;;
    wave14_epoll_eof) job_wave14_epoll_eof;;
    wave14_eof_data) job_wave14_eof_data;;
    rootcompat) job_rootcompat all;;
    rootcompat-*) job_rootcompat "${name#rootcompat-}";;
    tornread-*) job_tornread "$name";;
    rl12_torn_shapes) job_rl12_torn_shapes;;
    rl12_broad) job_rl12_broad;;
    rl12_observe) job_rl12_observe;;
    rl12_multidb) job_rl12_multidb;;
    rl12_partial) job_rl12_partial;;
    rl12_sensitivity) job_rl12_sensitivity;;
    rl12_identity) job_rl12_identity;;
    rl12_migration) job_rl12_migration;;
    rl12_flip) job_rl12_flip;;
    rl12_ack) job_rl12_ack;;
    rl12strictfix_units) job_rl12strictfix_units;;
    rl12strictfix_negative) job_rl12strictfix_negative;;
    rl12strictfix_live) job_rl12strictfix_live;;
    strictorder_units) job_strictorder_units;;
    strictorder-control) job_strictorder_control;;
    strictorder-nc) job_strictorder_nc;;
    strictorder-*) job_strictorder "$name";;
    rlorder-*) job_rlorder "$name";;
    rlrelax-*) job_rlrelax "$name";;
    rlhash_units) job_rlhash_units;;
    rlhash-*) job_rlhash "$name";;
    tornhold-progress-*) job_tornhold_progress "$name";;
    tornhold-wait-*) job_tornhold_progress "$name";;
    tornhold-flip-*) job_tornhold_progress "$name";;
    tornhold-*) job_tornhold "$name";;
    multifix-*) job_multifix "$name";;
    climonfix4-*) job_climonfix4 "$name";;
    scriptfix4-*) job_scriptfix4 "${name#scriptfix4-}";;
    clientcompat-*) job_clientcompat "${name#clientcompat-}";;
    multidb-*) job_multidb "$name";;
    feature-cell-*) job_feature_cell "$name";;
    snapshot-*) job_snapshot "$name";;
    aof-*) job_aof "$name";;
    aofblock-*) job_aofblock "$name";;
    atomfix6-live-*) job_atomfix6_live "$name";;
    atomwake-live-*) job_atomwake_live "$name";;
    blockwake-live-*) job_blockwake_live "$name";;
    parkwake-*) job_parkwake_live "$name";;
    txnorder2) job_txnorder2;;
    txnorder_wake) job_txnorder_wake;;
    at412-*) job_at412 "${name#at412-}";;
    txnorder-*) job_txnorder "$name";;
    onewave11-*) job_onewave11 "$name";;
    debug-*) job_debug "$name";;
    fused-*) job_fused "$name";;
    netio-*) job_netio "${name##*-}";;
    respresume-*) job_respresume "$name";;
    acceptbalance-spread-*) job_acceptbalance_spread "$name";;
    acceptbalance-controllers-*) job_acceptbalance_controllers "$name";;
    acceptbalance-flip-*) job_acceptbalance_flip "$name";;
    acceptbalance-busy-*) job_acceptbalance_busy "$name";;
    acceptbalance-slotless-*) job_acceptbalance_slotless "$name";;
    lb-stationary-*) job_lb_stationary "${name##*-}";;
    feature-split-*) feature_split_job "${name##*-}";;
    feature-armed-*) feature_armed_job "${name##*-}";;
    differ-*)
      export GATE_DIFFER_GEOMETRY=split
      export GATE_DIFFER_OUT="$TMPDIR/differ"
      export GATE_DIFFER_PART="${name#differ-}" GATE_DIFFER_PLAN="$RUN_DIR/differ-plan.json"
      [[ "$name" != differ-armed-* ]] || export GATE_DIFFER_GEOMETRY=armed-fused
      row_begin "$label"
      # splitout: differ_gate.sh boots its target itself; the split geometry (--ratio) is a
      # tomokv-split boot, the armed-fused geometry stays on the default tomokv.
      local differ_target=$CANDIDATE_BINARY
      [ "$GATE_DIFFER_GEOMETRY" != split ] || differ_target=$(mode_binary split)
      # Private rows retain their watchdog and verdict evidence. Only the two complete folds
      # below are scored publicly; all atomic lifetimes and every equivalence stream are required.
      if tests/differ_gate.sh "$differ_target" "$PORT" "$((PORT+1))" "$CORES" "$GATE_RATIO"; then
        say "$label" ok; ledger ok "$label" 0
      else
        say "$label" FAIL; ledger FAIL "$label" 0
      fi;;
    evict-*)
      local kind section mode atomic
      IFS=- read -r kind section mode atomic <<< "$name"
      if [ "$mode" = split ]; then
        boot "$CANDIDATE_BINARY" --atomic "$atomic" || bad "eviction $section boot (split, atomic $atomic)"
      else
        boot_fused "$CANDIDATE_BINARY" --atomic "$atomic" --read-local 1 \
            || bad "eviction $section boot (fused+armed, atomic $atomic)"
      fi
      row_begin "$label"
      py tests/evict_battery.py "$PORT" "$section" >"$TMPDIR/battery.log" 2>&1 \
          && ok "$label" || bad "$label" "see $TMPDIR/battery.log"
      stop;;
    evictcap-*) job_evictcap "${name#evictcap-}";;
    flipctl)
      boot "$CANDIDATE_BINARY" --ratio 6:2 --atomic 0 --enable-debug-command yes --flip-auto 1 \
          || bad 'flipctl boot'
      # Retain the original bounded stationary-hold re-rolls and every directed assertion.
      row_begin "$label"
      python3 tests/flipctl.py --host 127.0.0.1 --port "$PORT" --stable-seconds 30 \
          >"$TMPDIR/battery.log" 2>&1 && ok "$label" || bad "$label" "see $TMPDIR/battery.log"
      stop;;
    strict3live-litmus-*) job_strict3live_litmus "$name";;
    strict4mk_hold-*) job_strict4mk_hold "$name";;
    *) "job_$name";;
  esac
}
job_recover(){
  local name=$1 slot=$2 rc=$3 dir="$RUN_DIR/jobs/$1" label now
  [ ! -f "$dir/done" ] || return 0
  mkdir -p "$dir"
  touch "$dir/ledger" "$dir/timings" # Preserve earlier verdicts if the finalizer was interrupted.
  label=$(job_label "$name")
  if ! grep -q $'^FAIL\t' "$dir/ledger"; then
    # Unreached infrastructure has no measured row scope; zero is explicit, and must
    # never enter exact timing history. Both ledger formats retain their three columns.
    printf 'FAIL\t0\t%s\n' "$label" >> "$dir/ledger"
    printf 'FAIL\t0\t%s\n' "$label" >> "$dir/timings"
  fi
  printf 'GATE: family %s did not publish completion (exit %s); partial rows retained\n' \
      "$name" "$rc" >> "$dir/output.log"
  [ "$rc" != 0 ] || rc=1
  now=$(date +%s.%N)
  [ -f "$dir/family.tsv" ] || printf '%s\t%s\t%s\t%s\n' "$name" "$slot" "$now" "$now" > "$dir/family.tsv"
  printf '%s\t%s\t%s\n' "$rc" \
      "$(awk -F '\t' '$1=="ok"{n++} END{print n+0}' "$dir/ledger")" \
      "$(awk -F '\t' '$1=="FAIL"{n++} END{print n+0}' "$dir/ledger")" > "$dir/done.tmp"
  mv "$dir/done.tmp" "$dir/done"
}
job_finalize(){
  # A fast row can cancel its watchdog after fork but before Python exec. Bash may then
  # run the inherited EXIT trap in that child (captured 2026-09-10), while its parent correctly
  # waits status143. Only the worker may publish its ledger/done or reclaim its children.
  # Keep row_unwatch's unexpected-status checks: this fixes ownership, not the verdict rule.
  [ "$BASHPID" = "$CLEANUP_OWNER" ] || return 0
  local rc=$1 ended
  trap - EXIT INT TERM
  if [ -n "$ROW_ID" ]; then
    bad "$ROW_ID" "family exited $rc before this row produced a verdict"
    [ "$rc" != 0 ] || rc=1
  fi
  if ! cleanup; then
    bad "$(job_label "$name")" "owned process teardown did not complete"
    rc=1
  fi
  if [ "$rc" != 0 ] && ! grep -q $'^FAIL\t' "$LEDGER"; then
    bad "$(job_label "$name")" "worker exited $rc after its rows"
  fi
  # EXIT is the publication point even for row_timeout's exit124. Preserve every partial
  # row (including its own duration) and publish the actual counts after bounded cleanup.
  PASS=$(awk -F '\t' '$1=="ok"{n++} END{print n+0}' "$LEDGER")
  FAIL=$(awk -F '\t' '$1=="FAIL"{n++} END{print n+0}' "$LEDGER")
  ended=$(date +%s.%N)
  printf '%s\t%s\t%s\t%s\n' "$name" "$slot" "$started" "$ended" > "$TMPDIR/family.tsv"
  printf '%s\t%s\t%s\n' "$rc" "$PASS" "$FAIL" > "$TMPDIR/done.tmp"
  mv "$TMPDIR/done.tmp" "$TMPDIR/done"
  exit "$rc"
}
run_job(){ (
  local name=$1 slot=$2 started=$EPOCHREALTIME ended rc CLEANUP_OWNER=$BASHPID
  WORKER_PIDS=(); SRV=0; GLOBCASE_ORACLE=0; MMPID=0; PAUSABLE_PID=0
  PASS=0; FAIL=0; ROW_ID=; ROW_WATCHDOG=0; ROW_EXPIRED=0
  export TMPDIR="$RUN_DIR/jobs/$name"
  mkdir -p "$TMPDIR"
  LEDGER="$TMPDIR/ledger"; TIMINGS="$TMPDIR/timings"
  : > "$LEDGER"; : > "$TIMINGS"
  trap 'job_finalize "$?" >>"$TMPDIR/output.log" 2>&1' EXIT
  trap 'exit 130' INT TERM
  set_slot "$slot"
  BUILD_CORES="$CORES,$LOAD_CORES"
  [ "$GATE_SLOTS" != 1 ] || BUILD_CORES="$ALL_BUILD_CORES"
  BUILD_JOBS=$(taskset -c "$BUILD_CORES" nproc)
  export PARBUILD_JOBS="$BUILD_JOBS"
  quiet_wait
  started=$(date +%s.%N); ROW_T=$started
  job_body "$name" >"$TMPDIR/output.log" 2>&1
  rc=$?
  exit "$rc"
); }
plan_jobs(){
  # Serialization is limited to binary publication, shared release-object writes, one job per
  # CPU/three-port slot, and the operations inside a shared boot/recovery chain. All files written
  # by independent batteries are private TMPDIR/mktemp paths; the coordinator alone owns ledgers.
  # TLS uses PORT+1, nested servertail uses PORT+2, and oracle boots use these same reserved ports.
  # NIC's global namespace/interface changes and every regression measurement follow the final
  # join barrier. atomic_batteries also waits for every other family: its RYOW row contains
  # a performance assertion, so it is an explicit exception to parallel correctness work.
  # Correctness traffic is modest and stays on each slot's two or more physical load cores.
  # Compilers use that slot's server+load cores. The release build alone unlocks release jobs;
  # ASAN and standalone units do not delay boots, and full-only builds start immediately too.
  JOB_NAMES=(release split_release splitout_boot asan core_tsan_build waits_tsan_build racefix_tsan_build tailgen_build pubtrackfix maxmemrace storefix5)
  JOB_NAMES+=(s1pair)
  JOB_NAMES+=(txnfix4-oom txnfix4-watch txnfix4-crash txnfix4-hash txnfix4-placement)
  for TR_SHAPE in 2s-0 1s-0 1s-1; do for TR_ENGINE in uring epoll; do
    for TR_ATOMIC in 0 1; do
      JOB_NAMES+=("tornread-$TR_SHAPE-$TR_ENGINE-$TR_ATOMIC")
      JOB_NAMES+=("tornhold-$TR_SHAPE-$TR_ENGINE-$TR_ATOMIC")
    done
  done; done
  JOB_NAMES+=(tornhold_units)
  for TH_MODE in 1s 2s; do for TH_ENGINE in uring epoll; do
    JOB_NAMES+=("tornhold-progress-$TH_MODE-$TH_ENGINE" "tornhold-wait-$TH_MODE-$TH_ENGINE")
  done; done
  for TH_ENGINE in uring epoll; do JOB_NAMES+=("tornhold-flip-2s-$TH_ENGINE"); done
  JOB_NAMES+=(clientcompat-pause clientcompat-disconnect clientcompat-multi-tracking clientcompat-multi-controls clientcompat-enable-race)
  JOB_NAMES+=(cmdfix2-geo cmdfix2-scores cmdfix2-hll cmdfix2-lcs cmdfix2-channels cmdfix2-xsetid)
  for MF_MODE in 1s 2s; do for MF_ENGINE in uring epoll; do
    JOB_NAMES+=("multifix-$MF_MODE-$MF_ENGINE")
    JOB_NAMES+=("climonfix4-$MF_MODE-$MF_ENGINE")
  done; done
  [ "$TIER" != full ] || JOB_NAMES+=(rldbg)
  JOB_NAMES+=(datafix1_randscan datafix1_hexpire datafix1_bitfield datafix1_locale datafix1_lists datafix1_spop datafix1_geo cfgfix cfgfix2-file cfgfix2-acl cfgfix2-latency cfgfix2-auth cfgfix2-shutdown cfgfix2-maxmemory config_unit flip_unit filter_unit ring_unit storage_units
              production_units aclkeys_wake list_namespace source_identity acl_metadata cmd_metadata abba_selftest redis_tcl bugs5)
  # Start long waits and whole boot families early; short jobs occupy the slots they release.
  if [ "$TIER" = full ]; then
    # Each target already rebooted between atomic modes. Those four independent lifetimes can
    # occupy separate CPU/port/TMPDIR slots; seeds and the accumulated-state MULTI repeats cannot.
    # Plan failure remains loud and makes every required differential fold red, while unrelated
    # correctness jobs still run and retain their evidence.
    JOB_NAMES+=(differ-split-0 differ-split-1 differ-armed-0 differ-armed-1 differ-equivalence)
  fi
  JOB_NAMES+=(rootcore-inbox rootcore-eval rootcore-segments rootcore-notify rootcore-functions rootcore-waitaof rootcore-misconf)
  JOB_NAMES+=(wave14_functions)
  JOB_NAMES+=(aofblock-epoll aofblock-uring)
  JOB_NAMES+=(netfix2-tls-watch netfix2-exclusive netfix2-fds netfix2-tls-idle netfix2-boot)
  for section in cap tracking blocked shutdown dirty; do JOB_NAMES+=("scriptfix4-$section"); done
  local atomic mode section slot FM FR FO FQ FF
  for section in lruclock lfu; do
    for atomic in 0 1; do for mode in split armed; do JOB_NAMES+=("evict-$section-$mode-$atomic"); done; done
  done
  JOB_NAMES+=(evictcap-split evictcap-fused evictcap-armed evictcap-fused64 evictcap-paths evictcap-bootload evictcap-enable)
  JOB_NAMES+=(flushfix3 flushfix3_units flushfix2 flushfix2_units flipctl witness_contracts reorder_bounds rob_portable slotless wb_mixed inline_quoted)
  JOB_NAMES+=(atomfix6_units)
  JOB_NAMES+=(frontrun11_f1 frontrun11_f2 frontrun11_a4)
  for mode in 1s 2s; do for FR in 0 1; do for section in 1 16; do
    [ "$mode" != 2s ] || [ "$FR" = 0 ] || continue
    JOB_NAMES+=("atomfix6-live-$mode-$FR-$section")
  done; done; done
  for mode in 2s 1s; do for section in uring epoll; do JOB_NAMES+=("atomwake-live-$mode-$section"); done; done
  JOB_NAMES+=(atomwake_unit)
  for mode in 2s 1s; do for section in uring epoll; do JOB_NAMES+=("blockwake-live-$mode-$section"); done; done
  for section in retry control epoch slotless watchdog; do
    for mode in 2s 1s; do for FR in uring epoll; do JOB_NAMES+=("parkwake-$section-$mode-$FR"); done; done
  done
  for FR in uring epoll; do JOB_NAMES+=("parkwake-script-2s-$FR"); done
  JOB_NAMES+=(parkwake_unit)
  for section in T1 T2 T3 T4 T5 T6 T7 T8 T9 T10 T11a T11b T12 T13 T14 T15 T16 owner; do JOB_NAMES+=("at412-$section"); done
  local resp_case resp_engine
  for resp_case in fragment cpu neighbour; do for mode in 1s 2s; do
    for resp_engine in epoll uring; do JOB_NAMES+=("respresume-$resp_case-$mode-$resp_engine"); done
  done; done
  for atomic in 0 1; do JOB_NAMES+=("feature-split-$atomic" "feature-armed-$atomic"); done
  for mode in 1s 2s; do
    for FR in 0 1; do for atomic in 0 1; do
      [ "$mode" != 2s ] || [ "$FR" = 0 ] || continue
      JOB_NAMES+=("multidb-$mode-$FR-$atomic"); done; done
  done
  JOB_NAMES+=(wave15_stream wave15_flip_eof wave15_rebind wave15_idle wave15_errorstats wave15_aof_participants wave15_aof_large blockfix4 blockfix2 blockrace blockfix_structure blockfix_registry blockfix_mkstream persistfix2_lastsave persistfix2_shutdown persistfix2_commands persistfix2_errors aof-epoll aof-uring snapshot-epoll snapshot-uring snapfix_shutdown snapfix_bgsave_script snapfix_bgsave_exec snapfix2_tables debug-0 debug-1
              passrot iofix-deferred iofix-hz iofix-sleep iofix-signal wb_policy netio-1s netio-2s perfio_stream lb-stationary-1s lb-stationary-2s
              reorder_sync reorder_engagement reorder_identity
              stallfix_cuts stallfix_units atomfix5_watch atomfix5_accounting core_units flipfix_units flipfix5_units flipfix6_units flipfix7_units climonfix clientfix racefix_counters racefix_climon persistfix_units perfex_units perfex_live ntnew4_live lbplanner_units exbatch_units exbatch_live wb_rule_units wbland_units splitlocal_units atomic_units netcmd_units netcap netfix_query_stats netfix_unix netfix_config netfix_tls netfix_idle_buffers respcompat crlffix boot_grammar dbdefault wait_units readonly
              release_batteries atomic_batteries moverfix hexpread compat2 compat3 streamfix datafix2_notouch datafix2_encoding datafix2_subkeys datafix2_watch datafix2_idle dispatch_arity dispatch_errors dispatch_children acl_subcommands router_uniform bplus rlfix3_zc rlfix3_info acl_recheck aclfix sort script_bounds scriptfix scriptfix2 lualibs
              efficiency dump_restore persistfmt persistfmt_aof_error auth authfix latencyfix_grammar latencyfix_shape latencyfix_off wave8b_off serverfix_lines serverfix_scalar serverfix_config serverfix_hello serverfix_waitaof serverfix_hll serverfix_slowlog serverfix_acllog notify notifycompat tracking_redirect trackorder notify_order notify_aof trackfix_accounting trackfix_order flip fliplisten flip_saturated flipfix5 flipfix6 flipfix7_output flipfix7_blocked flipfix7_tls atomic_floor
              aof_frame aoforder tls ntfix_input fused-0 fused-1 txn_group_fused txn_group_split
              execfair exec1s txnorder_fifo txnorder_fifo_live txnorder_chain txnorder_index txnorder_wound txnorder2 txnorder_wake txnorder-fused-0 txnorder-fused-1 txnorder-split-0 txnorder-split-1)
  for mode in fused split; do for atomic in 0 1; do JOB_NAMES+=("onewave11-$mode-$atomic"); done; done
  for section in tls aof bgsave loadaof; do JOB_NAMES+=("iowake-$section"); done
  [ "$TIER" != full ] || JOB_NAMES+=(asan_batteries replyoff zc rlcache globcase)
  for mode in 1s 2s; do for db in 1 16; do JOB_NAMES+=("exit11-$mode-$db"); done; done
  for FM in 1s 2s; do
    for FR in 0 1; do for FC in 0 1; do for FQ in 0 1; do for FF in 0 1; do
      [ "$FM" != 2s ] || { [ "$FR" = 0 ] && [ "$FQ" = 0 ]; } || continue
      JOB_NAMES+=("feature-cell-$FM-$FR-$FC-$FQ-$FF")
    done; done; done; done
  done
  JOB_NAMES+=(infofix_latency infofix_compat-missing infofix_compat-docs infofix_compat-loadaof)
  JOB_NAMES+=(rootcompat)
  JOB_NAMES+=(block11_units)  # block11: chaos11 B1 resumed-move cut FIFO (unit, ASAN+TSAN)
  JOB_NAMES+=(block11_snapshot_units)  # block11: chaos11 B2 snapshot-backlog order (unit, ASAN+TSAN)
  JOB_NAMES+=(snapstall11_units)  # snapstall11: chaos11 N3 snapshot/atomic-group cycle (unit, ASAN+TSAN)
  JOB_NAMES+=(snapstall11_drain_units)  # snapstall11: bounded snapshot cut drain (unit, ASAN+TSAN)
  JOB_NAMES+=(collapse11_units)  # collapse11: MVCC cleanup by two owners after a shard transfer (unit, ASAN+TSAN)
  JOB_NAMES+=(hot8hang11_units)  # hot8hang11: same-connection MSET cycle after a boundary service (unit, ASAN+TSAN)
  JOB_NAMES+=(hang12_units)  # hang12: read-local lowering vs the plain-cut FIFO (unit, ASAN+TSAN)
  JOB_NAMES+=(rlhash_units)
  for RH_ENGINE in uring epoll; do for RH_ATOMIC in 0 1; do for RH_REORDER in 0 1; do
    JOB_NAMES+=("rlhash-$RH_ENGINE-$RH_ATOMIC-$RH_REORDER")
  done; done; done
  JOB_NAMES+=(rlrelax_units)
  for RK_ENGINE in uring epoll; do for RK_ATOMIC in 0 1; do for RK_REORDER in 0 1; do
    JOB_NAMES+=("rlrelax-$RK_ENGINE-$RK_ATOMIC-$RK_REORDER")
  done; done; done
  JOB_NAMES+=(rl12_broad)
  JOB_NAMES+=(rl12_observe)
  JOB_NAMES+=(rl12_multidb)
  JOB_NAMES+=(rl12_partial)
  JOB_NAMES+=(rl12_sensitivity)
  JOB_NAMES+=(rl12_identity)
  JOB_NAMES+=(rl12_migration)
  JOB_NAMES+=(rl12_flip)
  JOB_NAMES+=(strictorder_units strictorder-control strictorder-nc rl12_ack rl12_torn_shapes)
  JOB_NAMES+=(strictv_boot strictv_identity strictv_plumbing strictplumb_units strictplumb_live strict3gate_live strict3mget_units strict3mget_live)
  # strict3live (STRICTORDER3 L3): liveness under load and the eight-configuration live litmus rows.
  JOB_NAMES+=(strict3live_liveness)
  for SL_RL in 0 1; do for SL_RO in 0 1; do for SL_NET in uring epoll; do
    JOB_NAMES+=("strict3live-litmus-rl$SL_RL-ro$SL_RO-$SL_NET")
  done; done; done
  # strict4val: the strict4gate/strict4mk/strict4fix forced rows and the key-scoped hold witness.
  JOB_NAMES+=(strict4mk_forced strict4fix_forced strict4gate_forced)
  for S4_FLAVOR in asan tsan release; do JOB_NAMES+=("strict4mk_hold-$S4_FLAVOR"); done
  # strict5adopt: the polling gate's forced rows and negative-controls, and the idle-server chain.
  JOB_NAMES+=(strict5poll_forced strict5poll_idle_chain)
  JOB_NAMES+=(rl12strictfix_units rl12strictfix_negative rl12strictfix_live)
  for SO_MODE in 1s 2s; do for SO_RL in 0 1; do for SO_RO in 0 1; do
    [ "$SO_MODE" = 1s ] || { [ "$SO_RL" = 0 ] && [ "$SO_RO" = 0 ]; } || continue
    for SO_AT in 0 1; do for SO_NET in uring epoll; do
      JOB_NAMES+=("strictorder-$SO_MODE-rl$SO_RL-ro$SO_RO-at$SO_AT-$SO_NET")
    done; done
  done; done; done
  JOB_NAMES+=(rlorder_units)  # rlorder: one connection's read order with local reads on (unit, ASAN+TSAN)
  JOB_NAMES+=(rlxshard_units)  # rlxshard: forced cross-shard read-local schedule vs one atomic MSET (unit, ASAN+TSAN)
  for RO_ENGINE in uring epoll; do for RO_ATOMIC in 0 1; do for RO_REORDER in 0 1; do
    JOB_NAMES+=("rlorder-$RO_ENGINE-$RO_ATOMIC-$RO_REORDER")  # rlorder: live read-order probe
  done; done; done
  JOB_NAMES+=(rlfix5-monotonic rlfix5-yes-no rlfix5-no-yes)
  # One complete-gate worker retains all nine rows. Named partial jobs keep the
  # directed interface without adding nine shells to the serial scheduler.
  if [ "${GATE_PARTIAL:-0}" = 1 ]; then
    JOB_NAMES+=(wave14_order wave14_epoll_eof wave14_eof_data eoffix_aof wave15_survey_harness)
    # stall11 rows: partial-only until the maintainer adds them to the inventory and EXPECT_*.
    JOB_NAMES+=(stall11_progress stall11_reap stall11_ttlindex stall11_wake_events stall11_shutdown
                stall11_wake_order)
    JOB_NAMES+=(hang11_loadtimeout hang11_setgrowth hang11_killkind hang11_shutdown hang11_multibusy)
    JOB_NAMES+=(hang11_busyall hang11_keysgrowth)
    JOB_NAMES+=(h3fix11_oommulti h3fix11_latency)  # h3fix11: partial-only until the maintainer adds the rows
    JOB_NAMES+=(snapstall12_units snapstall12_live)  # snapstall12: partial-only until the maintainer adds the rows
    JOB_NAMES+=(chaos11_smoke)  # Packaging smoke only; complete inventories are unchanged.
    for mode in 1s 2s; do for resp_engine in epoll uring; do
      for FR in 0 1; do
        [ "$mode" != 2s ] || [ "$FR" = 0 ] || continue
        for section in 1 16; do JOB_NAMES+=("wave15-block-$mode-$resp_engine-$FR-$section"); done
      done
    done; done
    for section in proc password replication sort-acl redact xsnotify tracking hscan setpast stringlimit hx3 errorstats xsexpiry; do JOB_NAMES+=("rootcompat-$section"); done
  fi
  JOB_NAMES+=(feature-cell-split-home-min feature-cell-fused-home-max-nopin feature-cell-split-shards-auto)
  JOB_NAMES+=(acceptbalance acceptbalance_asan acceptbalance_tsan)
  for mode in 1s 2s; do for section in uring epoll; do
    JOB_NAMES+=("acceptbalance-spread-$mode-$section" "acceptbalance-controllers-$mode-$section")
  done; done
  for section in uring epoll; do
    JOB_NAMES+=("acceptbalance-flip-2s-$section" "acceptbalance-busy-1s-$section" "acceptbalance-slotless-2s-$section")
  done
}
start_workers(){
  phase parallel-begin
  plan_jobs
  select_jobs || exit $?
  if [[ " ${JOB_NAMES[*]} " == *' differ-'* ]]; then
    python3 tests/differ_fanout.py plan --run "${ROW_RUN_ID:-$RUN_DIR}" --output "$RUN_DIR/differ-plan.json" \
        --repeats "${GATE_DIFFER_MULTI_REPEATS:-4}" || true
  fi
  local slot name selected pending queue_fd wide_job=
  # The selected dependency graph is fixed for this run. Resolve each list
  # once before forking workers; readiness still reads live done markers.
  # Re-evaluating shell substitutions under queue.lock on every pending scan
  # serialized the expanded 1.2 scheduler inventory and its complete controls.
  declare -gA JOB_DEPENDENCIES=()
  for name in "${JOB_NAMES[@]}"; do
    JOB_DEPENDENCIES["$name"]=$(job_dependencies "$name") || exit 2
  done
  mkdir -p "$RUN_DIR/claimed"
  # txnorder FIFO live fairness drives 64 EXEC clients and four plain writers from one
  # driver process per load CPU; its FIFO share is only meaningful when those drivers
  # keep every client outstanding, as in its validated eight-load-CPU geometry. The
  # planner's wide slot runs it first and exclusively; no other slot may claim it.
  # A single slot is already exclusive and must still run the job's prerequisites
  # (release): holding it for the FIFO job would wait on itself forever.
  if [ "${GATE_WIDE_SLOT:--1}" != -1 ] && [ "$GATE_SLOTS" -gt 1 ] &&
      [[ " ${JOB_NAMES[*]} " == *' txnorder_fifo_live '* ]]; then
    wide_job=txnorder_fifo_live
  fi
  for ((slot=0; slot<GATE_SLOTS; slot++)); do
    (
      WORKER_PIDS=(); SRV=0; GLOBCASE_ORACLE=0; MMPID=0; PAUSABLE_PID=0
      trap 'exit 130' INT TERM
      while :; do
        exec {queue_fd}>"$RUN_DIR/queue.lock"
        flock "$queue_fd"
        selected=; pending=0
        if [ -n "$wide_job" ] && [ "$slot" = "$GATE_WIDE_SLOT" ] && [ ! -d "$RUN_DIR/claimed/$wide_job" ]; then
          # Hold the wide slot for its job until that job's dependencies have finished.
          pending=1
          if job_ready "$wide_job"; then
            selected=$wide_job
            mkdir "$RUN_DIR/claimed/$wide_job"
          fi
        else
          for name in "${JOB_NAMES[@]}"; do
            [ ! -d "$RUN_DIR/claimed/$name" ] || continue
            pending=1
            [ "$name" != "$wide_job" ] || continue
            if job_ready "$name"; then
              selected=$name
              mkdir "$RUN_DIR/claimed/$name"
              break
            fi
          done
        fi
        flock -u "$queue_fd"; exec {queue_fd}>&-
        if [ -n "$selected" ]; then
          run_job "$selected" "$slot"
          job_recover "$selected" "$slot" "$?"
        elif [ "$pending" = 0 ]; then break
        else sleep 0.2
        fi
      done
    ) &
    WORKER_PIDS+=("$!")
  done
}
collect_differ_group(){
  local group=$1 name dir p live row verdict duration label fold_rc=0
  local parts=("differ-$group-0" "differ-$group-1")
  [ "$group" != split ] || parts+=(differ-equivalence)
  label=$(job_label "differ-$group")
  for name in "${parts[@]}"; do
    dir="$RUN_DIR/jobs/$name"
    while [ ! -f "$dir/done" ]; do
      live=0
      for p in "${WORKER_PIDS[@]}"; do kill -0 "$p" 2>/dev/null && live=1; done
      [ "$live" = 1 ] || break
      sleep 0.2
    done
    [ ! -f "$dir/output.log" ] || cat "$dir/output.log"
  done
  # Fold only after every named child's normal finalizer has published its real exit and cleanup
  # result. The helper revalidates ordered leg inventories and coverage, including failed-seed
  # replays; a missing/unreached child is one failed original row, never a smaller passing matrix.
  row=$(python3 tests/differ_fanout.py fold --plan "$RUN_DIR/differ-plan.json" --group "$group" \
      --run-directory "$RUN_DIR" --row-plan "$ROW_PLAN" --row-history "$ROW_HISTORY" --row-run "$ROW_RUN_ID") || fold_rc=$?
  # A completed failed matrix still has real elapsed time and public-label history. Accept
  # that nonzero helper result only as one exact FAIL row for this group; malformed/empty
  # output or an error accompanied by an ok fragment remains an infrastructure failure.
  if ! [[ "$row" =~ ^(ok|FAIL)$'\t'[0-9]+([.][0-9]+)?$'\t'"$label"$ ]] ||
      { [ "$fold_rc" -ne 0 ] && [[ "$row" != FAIL$'\t'* ]]; }; then
    bad "$label" "incomplete differential children or malformed fold; see $RUN_DIR/jobs/differ-*"
    return
  fi
  IFS=$'\t' read -r verdict duration label <<< "$row"
  printf '%s\n' "$row" >> "$LEDGER"
  printf '%s\n' "$row" >> "$TIMINGS"
  if [ "$fold_rc" = 124 ]; then
    say "$label" "TIMEOUT (${duration}s across concurrent children)"
  else
    say "$label" "$verdict (${duration}s across concurrent children)"
  fi
  if [ "$verdict" = ok ]; then PASS=$((PASS+1)); else FAIL=$((FAIL+1)); fi
}
collect_job(){
  case "$1" in differ-split|differ-armed) collect_differ_group "${1#differ-}"; return;; esac
  local name=$1 dir="$RUN_DIR/jobs/$1" live p job_rc job_pass job_fail ledger_counts ledger_pass ledger_fail
  local completion=()
  while [ ! -f "$dir/done" ]; do
    live=0
    for p in "${WORKER_PIDS[@]}"; do kill -0 "$p" 2>/dev/null && live=1; done
    [ "$live" = 1 ] || break
    sleep 0.2
  done
  if [ ! -s "$dir/ledger" ] || [ ! -f "$dir/done" ]; then
    bad "$(job_label "$name")" "worker did not complete; see $dir"
    return
  fi
  mapfile -t completion < "$dir/done"
  read -r job_rc job_pass job_fail <<< "${completion[0]:-}"
  if [ "${#completion[@]}" != 1 ] ||
      ! [[ "$job_rc" =~ ^(0|[1-9][0-9]{0,2})$ && "$job_pass" =~ ^[0-9]+$ && "$job_fail" =~ ^[0-9]+$ ]] ||
      [ "$job_rc" -gt 255 ]; then
    bad "$(job_label "$name")" "malformed worker completion; see $dir"
    return
  fi
  if ! ledger_counts=$(awk -F '\t' '
      NF != 3 || $1 !~ /^(ok|FAIL)$/ || $2 !~ /^[0-9]+([.][0-9]+)?$/ || $3 == "" {exit 1}
      $1 == "ok" {passed++}
      $1 == "FAIL" {failed++}
      END {printf "%d %d\n", passed, failed}' "$dir/ledger"); then
    bad "$(job_label "$name")" "malformed worker ledger; see $dir"
    return
  fi
  read -r ledger_pass ledger_fail <<< "$ledger_counts"
  # The completion record is independent failure evidence. Ignoring its counts lets an
  # explicit failed completion turn green when its fragment contains only passing rows.
  # Require an exact inventory agreement before publishing either artifact to the gate.
  if [ "$job_pass" != "$ledger_pass" ] || [ "$job_fail" != "$ledger_fail" ]; then
    bad "$(job_label "$name")" "worker completion disagrees with ledger ($job_pass/$job_fail versus $ledger_pass/$ledger_fail); see $dir"
    return
  fi
  # A child can print success and then fail (including during teardown). Its process result is
  # evidence too: never let a previously emitted green fragment swallow that failure.
  if [ "$job_rc" -ne 0 ] && [ "$ledger_fail" = 0 ]; then
    cat "$dir/output.log"
    bad "$(job_label "$name")" "worker exited $job_rc after its rows; see $dir"
    return
  fi
  cat "$dir/output.log"
  cat "$dir/ledger" >> "$LEDGER"; cat "$dir/timings" >> "$TIMINGS"
  PASS=$((PASS + ledger_pass))
  FAIL=$((FAIL + ledger_fail))
  ROW_T=$(date +%s.%N)
}
join_workers(){
  local p
  for p in "${WORKER_PIDS[@]}"; do wait "$p" || bad 'correctness worker completion'; done
  WORKER_PIDS=()
  BUILD_CORES=$ALL_BUILD_CORES
  cat "$RUN_DIR"/jobs/*/family.tsv > "$RUN_DIR/families.tsv"
}
stop_workers(){ reap_children; }


# The bodies below preserve every same-server sequence and persistence recovery chain. Only
# dispatch moved: collection at the original tier/source positions remains the ledger contract.
# Correctness-only historical reproductions may supply a matching instrumented arm.
# Complete gates always build their own source-bound ASAN binary.
ASAN="${GATE_ASAN_BINARY:-$PWD/build/gate-cache/tomokv-asan}"
export GATE_ASAN_BINARY_ROUTE="$ASAN"  # splitout: tests/splitroute.py routes its split boots
if [ -n "${GATE_ASAN_BINARY:-}" ] && [ "$GATE_PARTIAL" != 1 ]; then
  echo 'GATE_ASAN_BINARY is only supported with GATE_ONLY_JOBS' >&2
  exit 2
fi
RLDBG="$PWD/build/gate-cache/tomokv-rlcachedbg"
CORE_TSAN="$PWD/build/gate-cache/core-concurrency-tsan"
WAITS_TSAN="$PWD/build/gate-cache/waits-unit-tsan"
FEATURE_OUTPUT=${GATE_FEATURE_OUTPUT:-$(mktemp -d "$PWD/build/gate-feature.XXXXXX")}

reject_boot(){
  local conf=() directory
  # A broken rejection may accidentally start a server. Its affinity, bind, data directory and
  # lifetime must still obey this slot. Config-file paths remain first, as the parser requires.
  if [[ "$1" != --* ]]; then conf=("$1"); shift; fi
  directory=$(mktemp -d "$TMPDIR/reject-boot.XXXXXX") || return 1
  # splitout: these rejection probes keep their split boot shape, so they run tomokv-split.
  timeout --kill-after=5 10 taskset -c "$CORES" "$SPLIT_BINARY" "${conf[@]}" \
      --port "$PORT" --bind 127.0.0.1 --databases 1 --shards 16 --ratio "$GATE_RATIO" --dir "$directory" --save '' "$@"
}

store_build(){
  local variant=${1:-} flags=${CXXFLAGS-'-std=c++20 -O2 -g -Wall -Wextra -march=native -pthread'}
  # Match the two Makefile recipes, including the later -O1 override for TSan. Their former
  # single compiler invocation serialized the large translation units on every cache miss.
  # Reuse the header-aware cache and keep compilation on this slot while other batteries run.
  if [ "$variant" = tsan ]; then
    flags+=' -O1 -fsanitize=thread -fno-omit-frame-pointer -no-pie'
  fi
  flags+=' -ffunction-sections -fdata-sections -DTOMO_STORE_REGRESSION_TEST'
  flags+=' -I.'
  pausable taskset -c "$CORES,$LOAD_CORES" tests/parbuild.sh \
      "$PWD/build/store-regression${variant:+-$variant}" \
      "$PWD/build/gate-cache/store${variant:+-$variant}-objects" \
      "$flags" '-Wl,--gc-sections' \
      tests/store_regression.cc src/cmd/t_hash.cc src/cmd/t_hash_ttl.cc src/cmd/t_hash_readlocal.cc src/cmd/hexpread.cc src/cmd/storesize.cc src/store/flush.cc
}

candidate_identity_snapshot(){
  python3 - "$CANDIDATE_BINARY" "$BUILD_CANDIDATE" <<'PY'
import hashlib
import json
import os
from pathlib import Path
import sys

candidate = Path(sys.argv[1]).absolute()
paths = [candidate]
# External diagnostic images have no known local link inputs. A local product,
# including an explicitly selected build/tomokv, must have every build artifact.
if sys.argv[2] == '1' or candidate == Path('build/tomokv').absolute():
    paths += [Path('build') / name for name in (
        'strict_engine.ld', 'tomokv.default-layout', 'tomokv.default-got.ld',
        'tomokv.layout.json')]

def metadata(info):
    return dict(inode=info.st_ino, mtime_ns=info.st_mtime_ns, ctime_ns=info.st_ctime_ns)

snapshot = {}
for path in paths:
    with path.open('rb') as source:
        before = metadata(os.fstat(source.fileno()))
        digest = hashlib.file_digest(source, 'sha256').hexdigest()
    if metadata(path.stat()) != before:
        raise RuntimeError(f'candidate input changed during identity capture: {path}')
    snapshot[str(path.absolute())] = dict(sha256=digest, **before)
print(json.dumps(snapshot, indent=2, sort_keys=True))
PY
}
candidate_identity_capture(){
  candidate_identity_snapshot >"$RUN_DIR/candidate-start.json"
}
candidate_identity(){
  local label="candidate image unchanged during gate"
  row_begin "$label"
  if [ -s "$RUN_DIR/candidate-start.json" ] &&
      candidate_identity_snapshot >"$RUN_DIR/candidate-end.json" 2>"$RUN_DIR/candidate-end.log" &&
      diff -u "$RUN_DIR/candidate-start.json" "$RUN_DIR/candidate-end.json" >>"$RUN_DIR/candidate-end.log" 2>&1; then
    ok "$label"
  else bad "$label" "see $RUN_DIR/candidate-{start.json,end.json,end.log}"; fi
}

job_release(){
if [ "$BUILD_CANDIDATE" = 1 ]; then
  row_begin "release build (+footprint locks)"
  pausable taskset -c "$BUILD_CORES" make -j"$BUILD_JOBS" >$TMPDIR/gate-build.txt 2>&1 \
    && ok "release build (+footprint locks)" || bad "release build" "see $TMPDIR/gate-build.txt"
else
  row_begin "release build (+footprint locks)" external-candidate
  [ -x "$CANDIDATE_BINARY" ] && ok "release build (+footprint locks)" \
      || bad "release build" "candidate is not executable: $CANDIDATE_BINARY"
fi
if [ "$FAIL" = 0 ]; then
  candidate_identity_capture || bad "candidate identity capture"
fi
if [ "$FAIL" = 0 ] && [ -n "$RECEIPT_START" ]; then
  # Publish the binary binding before this worker's done marker unlocks release batteries.
  # A binding problem withholds certification; it does not delete or bypass any gate row.
  # An external executable has no demonstrated relationship to this source tree. Its full
  # diagnostic run remains useful, but only our normal source build can obtain a push receipt.
  if [ "$BUILD_CANDIDATE" = 1 ]; then
    python3 tests/gate_receipt.py bind --start "$RECEIPT_START" --candidate "$CANDIDATE_BINARY" \
        >"$RUN_DIR/receipt-bind.log" 2>&1 || cat "$RUN_DIR/receipt-bind.log" >&2
  else
    echo 'GATE RECEIPT WITHHELD: --candidate-binary skips the source build; all diagnostic rows still run, but external bytes cannot certify this source tree' \
        >"$RUN_DIR/receipt-bind.log"
    cat "$RUN_DIR/receipt-bind.log" >&2
  fi
fi
}

# splitout: the split-mode/FLIP test executable. Every split or FLIP boot waits for this row.
job_split_release(){
row_begin "tomokv-split build (split mode and FLIP test executable)"
if [ -z "${SPLIT_EXTERNAL:-}" ]; then
  pausable taskset -c "$BUILD_CORES" make -j"$BUILD_JOBS" tomokv-split >$TMPDIR/gate-split-build.txt 2>&1 \
    && [ -x "$SPLIT_BINARY" ] && ok "tomokv-split build (split mode and FLIP test executable)" \
    || bad "tomokv-split build (split mode and FLIP test executable)" "see $TMPDIR/gate-split-build.txt"
else
  # A partial diagnostic run may name an external split executable (GATE_SPLIT_BINARY).
  [ -x "$SPLIT_BINARY" ] && ok "tomokv-split build (split mode and FLIP test executable)" \
      || bad "tomokv-split build (split mode and FLIP test executable)" "not executable: $SPLIT_BINARY"
fi
}

# splitout boot contract: tomokv refuses split mode and FLIP-on naming tomokv-split and accepts
# the off values; tomokv-split boots split mode and FLIP; make install installs tomokv only.
job_splitout_boot(){
  splitout_boot_case(){ # case -> 0 on PASS
    python3 tests/splitout_boot.py --binary "$CANDIDATE_BINARY" --split-binary "$SPLIT_BINARY" \
        --case "$1" --cores "$CORES" --port "$PORT" --output "$TMPDIR/$1" >"$TMPDIR/$1.log" 2>&1
  }
  row_begin "splitout boot contract: tomokv refuses split mode and FLIP-on naming tomokv-split, accepts the off values"
  splitout_boot_case default \
    && ok "splitout boot contract: tomokv refuses split mode and FLIP-on naming tomokv-split, accepts the off values" \
    || bad "splitout boot contract: tomokv refuses split mode and FLIP-on naming tomokv-split, accepts the off values" "see $TMPDIR/default.log"
  row_begin "splitout boot contract: tomokv-split boots split mode and FLIP"
  splitout_boot_case split \
    && ok "splitout boot contract: tomokv-split boots split mode and FLIP" \
    || bad "splitout boot contract: tomokv-split boots split mode and FLIP" "see $TMPDIR/split.log"
  row_begin "splitout build contract: make install installs tomokv only; tomokv-split is not in all"
  splitout_boot_case build \
    && ok "splitout build contract: make install installs tomokv only; tomokv-split is not in all" \
    || bad "splitout build contract: make install installs tomokv only; tomokv-split is not in all" "see $TMPDIR/build.log"
}

job_asan(){
# 42 translation units: compiled in parallel with a header-aware object cache rather than in one
# serial g++, which cost 365s and was the largest row in the gate.
row_begin "ASAN build"
if [ -n "${GATE_ASAN_BINARY:-}" ]; then
  [ -x "$ASAN" ] && readelf -Ws "$ASAN" | grep -q __asan_init \
    && ok "ASAN build" || bad "ASAN build" "instrumented arm is missing or lacks ASAN: $ASAN"
  return
fi
# strict6single: build/asan/tomokv is one executable holding both engines (--strict-order 1
# selects the strict engine in-process). The lock serializes it with the strict4mk ASAN row.
pausable taskset -c "$BUILD_CORES" flock "$PWD/build/.make-asan.lock" make -C "$PWD" -j"$BUILD_JOBS" asan asan-split \
    >"$TMPDIR/gate-asan-build.txt" 2>&1 \
    && ln -sfn "$PWD/build/asan/tomokv" "$ASAN" \
    && ok "ASAN build" || bad "ASAN build" "see $TMPDIR/gate-asan-build.txt"
}

# readability-a0: one row collected before quick exit (DQ=+1, DF=+1).
# EXPECT constants remain maintainer-owned.
# atomfix6: 12 serverless rows + 8 live rows, collected before quick exit.
# DQ=+20, DF=+20. EXPECT_QUICK / EXPECT_FULL remain maintainer-owned.
job_atomfix6_units(){
  local ns flavor target label mode source park_sanitized=1 park_db0_sanitized=1
  pausable taskset -c "$BUILD_CORES" make -j"$BUILD_JOBS" \
      build/atomfix6-unit build/atomfix6-db0-unit build/atomfix6-asan build/atomfix6-db0-asan \
      build/atomfix6-tsan build/atomfix6-db0-tsan build/atomfix6-queue-asan build/atomfix6-queue-tsan \
      >"$TMPDIR/build.log" 2>&1
  # Both park modes use real split-capable owners, including every sanitizer arm.
  pausable taskset -c "$BUILD_CORES" tools/split_units.sh build -j"$BUILD_JOBS" \
      build/atomfix6-park-unit build/atomfix6-park-db0-unit >>"$TMPDIR/build.log" 2>&1
  pausable taskset -c "$BUILD_CORES" tools/split_units.sh build -f Makefile -f tools/atomfix6.mk \
      -j"$BUILD_JOBS" build/atomfix6-park-asan >>"$TMPDIR/build.log" 2>&1 || park_sanitized=0
  local sources=()
  for source in src/net/*.cc src/core/*.cc src/cmd/*.cc src/snapshot/*.cc src/persist/*.cc src/store/*.cc third_party/lua/helpers/*.c; do
    case "$source" in src/core/version.cc|src/core/strict_boot.cc) continue;; esac
    sources+=("$source")
  done
  pausable taskset -c "$BUILD_CORES" tests/parbuild.sh build/atomfix6-park-tsan \
      "$PWD/build/gate-cache/obj-atomfix6-park-tsan" \
      '-std=c++20 -O1 -g -march=native -pthread -fsanitize=thread -fno-omit-frame-pointer -no-pie -DTOMO_CORE_CONCURRENCY_TEST -DTOMO_SPLIT_BUILD=1 -I.' \
      '-luring -pthread -lssl -lcrypto -lm -Wl,--compress-debug-sections=zlib' \
      tests/atomfix6_park_unit.cc "${sources[@]}" >>"$TMPDIR/build.log" 2>&1 || park_sanitized=0
  for flavor in asan tsan; do
    local sanitizer='-fsanitize=address,undefined'
    [ "$flavor" != tsan ] || sanitizer='-fsanitize=thread'
    # DB0 delegates the process-wide Lua VM to the normal namespace, exactly as
    # the release link does. Both namespaces remain fully instrumented; helper C
    # objects are already in this parbuild and must be linked only once.
    local -a normal_objects=()
    if [ "$flavor" = asan ]; then
      normal_objects=(build/split-units/build/mdbqsbr-asan/src/*/*.o)
    else
      for source in build/gate-cache/obj-atomfix6-park-tsan/src_*.o; do
        case "$source" in *_main.o|*_version.o) continue;; esac
        normal_objects+=("$source")
      done
    fi
    pausable taskset -c "$BUILD_CORES" tests/parbuild.sh "build/atomfix6-park-db0-$flavor" \
        "$PWD/build/gate-cache/obj-atomfix6-db0-$flavor" \
        "-std=c++20 -O1 -g -gz=zlib -march=native -pthread $sanitizer -fno-omit-frame-pointer -no-pie -DTOMO_CORE_CONCURRENCY_TEST -DTOMO_SPLIT_BUILD=1 -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I." \
        "${normal_objects[*]} -luring -pthread -lssl -lcrypto -lm -Wl,--compress-debug-sections=zlib" \
        tests/atomfix6_park_unit.cc "${sources[@]}" >>"$TMPDIR/build.log" 2>&1 || park_db0_sanitized=0
  done
  for ns in normal db0; do
    for flavor in unit asan tsan; do
      target="build/atomfix6-${ns/normal/}-$flavor"
      [ "$ns" != normal ] || target="build/atomfix6-$flavor"
      label="atomfix6 collapse ($ns, $flavor)"
      row_begin "$label"
      local -a run=(taskset -c "$CORES" "$target")
      [ "$flavor" != tsan ] || run=(setarch x86_64 -R "${run[@]}")
      if make -q "$target" && ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
          TSAN_OPTIONS=halt_on_error=1:exitcode=66 "${run[@]}" >"$TMPDIR/$ns-$flavor.log" 2>&1; then
        ok "$label"
      else bad "$label" "see $TMPDIR/$ns-$flavor.log and build.log"; fi
    done
    target=build/atomfix6-park-unit
    [ "$ns" != db0 ] || target=build/atomfix6-park-db0-unit
    for mode in 1s 2s; do
      label="atomfix6 parked MSET8 heads ($mode, $ns)"
      row_begin "$label"
      local park_ok=1 suffix=''
      [ "$ns" != db0 ] || suffix=-db0
      tools/split_units.sh fresh "$target" && taskset -c "$CORES" "$target" "$mode" \
          >"$TMPDIR/park-$ns-$mode.log" 2>&1 || park_ok=0
      [ "$park_sanitized" = 1 ] && [ "$park_db0_sanitized" = 1 ] && \
          make -C build/split-units TOMO_SPLIT_BUILD=1 TOMO_SPLIT_TREE=1 BUILD_ROOT=build \
            -f Makefile -f tools/atomfix6.mk -q build/atomfix6-park-asan || park_ok=0
      ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
          taskset -c "$CORES" "build/atomfix6-park$suffix-asan" "$mode" \
          >"$TMPDIR/park-asan-$ns-$mode.log" 2>&1 || park_ok=0
      TSAN_OPTIONS=halt_on_error=1:exitcode=66 setarch x86_64 -R \
          taskset -c "$CORES" "build/atomfix6-park$suffix-tsan" "$mode" \
          >"$TMPDIR/park-tsan-$ns-$mode.log" 2>&1 || park_ok=0
      [ "$park_ok" = 1 ] && ok "$label" \
          || bad "$label" "see $TMPDIR/park-*-$ns-$mode.log and build.log"
    done
  done
  for flavor in asan tsan; do
    target="build/atomfix6-queue-$flavor"
    label="atomfix6 park index lifetime ($flavor)"
    row_begin "$label"
    local -a run=(taskset -c "$CORES" "$target")
    [ "$flavor" != tsan ] || run=(setarch x86_64 -R "${run[@]}")
    if make -q "$target" && ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
        TSAN_OPTIONS=halt_on_error=1:exitcode=66 "${run[@]}" >"$TMPDIR/queue-$flavor.log" 2>&1; then
      ok "$label"
    else bad "$label" "see $TMPDIR/queue-$flavor.log and build.log"; fi
  done
}
job_atomfix6_live(){
  local prefix family mode read_local databases label
  IFS=- read -r prefix family mode read_local databases <<< "$1"
  label="atomfix6 MSET pairs/capture/restart ($mode, read-local $read_local, databases $databases)"
  row_begin "$label"
  if py tests/atomfix6.py --binary "$CANDIDATE_BINARY" --cores "$CORES" --port "$PORT" \
      --ratio "$GATE_RATIO" --mode "$mode" --read-local "$read_local" --databases "$databases" \
      --engine "${GATE_PROOF_NET_IO:-${GATE_NET_IO:-uring}}" --output "$TMPDIR/proof" \
      >"$TMPDIR/proof.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/proof.log and proof/result.json"; fi
}

# mset8fix: a lone IO connection refused by the global atomic window must be woken by a credit
# retirement, not by the 50 ms ring timeout. Four rows (2s/1s x uring/epoll), each over
# read-local 0/1 x databases 1/16 x three fresh placements, collected before the quick exit.
# DQ=+4, DF=+4. EXPECT_QUICK / EXPECT_FULL remain maintainer-owned.
job_atomwake_live(){
  local prefix family mode engine label
  IFS=- read -r prefix family mode engine <<< "$1"
  label="atomwake lone-IO credit wake ($mode, $engine)"
  row_begin "$label"
  if py tests/atomwake.py --binary "$CANDIDATE_BINARY" --cores "$CORES" --port "$PORT" \
      --ratio "$GATE_RATIO" --mode "$mode" --engine "$engine" --output "$TMPDIR/proof" \
      >"$TMPDIR/proof.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/proof.log and proof/result.json"; fi
}
# mset8fix: one serverless row, collected before the quick exit with the live rows (DQ=+1, DF=+1).
# Deterministic doorbell schedules on real rings in both engines: publish/retire in both orders,
# one wake per credit in turn, an awake holder skipped, and the snapshot barrier clear.
# blockwake F6a/F6b: a push served to a cancelled blocking waiter (CLIENT KILL/UNBLOCK/disconnect)
# loses the popped element (S1 data loss); a still-registering front waiter strands the waiters
# queued behind it (BLPOP .. 0 hang). Two rows per mode/engine: cancel (vs the Redis 7.4 oracle)
# and strand. Four jobs x two rows collected before the quick exit: DQ=+8, DF=+8.
# EXPECT_QUICK / EXPECT_FULL remain maintainer-owned.
job_blockwake_live(){
  local prefix family mode engine
  IFS=- read -r prefix family mode engine <<< "$1"
  row_begin "blockwake cancel: no element lost to a cancelled waiter ($mode, $engine)"
  if py tests/blockwake.py cancel --binary "$CANDIDATE_BINARY" \
      --oracle "$REDIS74_ROOT/src/redis-server" --cores "$CORES" --port "$PORT" \
      --ratio "$GATE_RATIO" --mode "$mode" --engine "$engine" --output "$TMPDIR/cancel" \
      >"$TMPDIR/cancel.log" 2>&1; then ok "blockwake cancel: no element lost to a cancelled waiter ($mode, $engine)"
  else bad "blockwake cancel: no element lost to a cancelled waiter ($mode, $engine)" "see $TMPDIR/cancel.log"; fi
  row_begin "blockwake strand: a registering front waiter does not strand its followers ($mode, $engine)"
  if py tests/blockwake.py strand --binary "$CANDIDATE_BINARY" --cores "$CORES" --port "$PORT" \
      --ratio "$GATE_RATIO" --mode "$mode" --engine "$engine" --output "$TMPDIR/strand" \
      >"$TMPDIR/strand.log" 2>&1; then ok "blockwake strand: a registering front waiter does not strand its followers ($mode, $engine)"
  else bad "blockwake strand: a registering front waiter does not strand its followers ($mode, $engine)" "see $TMPDIR/strand.log"; fi
}
job_atomwake_unit(){
  local label="atomwake credit doorbell unit (uring, epoll)" passed=1 engine
  pausable taskset -c "$BUILD_CORES" make -j"$BUILD_JOBS" build/atomwake-unit >"$TMPDIR/build.log" 2>&1
  row_begin "$label"
  if make -q build/atomwake-unit; then
    for engine in uring epoll; do
      taskset -c "$CORES" build/atomwake-unit "$engine" >>"$TMPDIR/unit.log" 2>&1 || passed=0
    done
    [ "$(grep -c '^PASS atomwake doorbell' "$TMPDIR/unit.log")" = 2 ] || passed=0
  else passed=0; fi
  [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/unit.log and build.log"
}
# parkwake: park/wake witnesses of the IO and executor loops (tests/parkwake.py), one fresh
# pinned boot per leg (databases 16 and 1, except the namespace watchdog: 16), LC_ALL=C.
# 23 rows, all collected before the quick-tier exit: retry/control/epoch/slotless/watchdog in
# 2s and 1s x uring and epoll (20), script in 2s x uring and epoll (2; one executor is a split
# geometry), and the serverless unit (1). DQ=+23, DF=+23; EXPECT_QUICK/EXPECT_FULL and the
# label fixture remain maintainer-owned.
job_parkwake_live(){
  local prefix case mode engine label databases=16,1
  IFS=- read -r prefix case mode engine <<< "$1"
  [ "$case" != watchdog ] || databases=16
  # A literal case map (as job_txnfix4/job_iowake): tests/gate_ledger_fixture.py reads these
  # finite titles to declare the 22 row labels statically; no command substitution in a label.
  case "$case" in
    retry) label='IO retry lane: EXEC with PUBLISH/SUBSCRIBE, retries, escalation';;
    script) label='script re-post refused by its own executor lane';;
    watchdog) label='SWAPDB during a command longer than the namespace watchdog';;
    control) label='CONFIG rendezvous, CLIENT UNPAUSE and DEBUG CLIENT-LB wakes';;
    epoch) label='disconnect fd release across the park';;
    slotless) label='slot-less completion notices beyond a full channel';;
    *) echo "unknown parkwake case $case" >&2; return 2;;
  esac
  label="parkwake $label ($mode, $engine)"
  row_begin "$label"
  if py tests/parkwake.py --binary "$CANDIDATE_BINARY" --case "$case" --cores "$CORES" \
      --port "$PORT" --ratio "$GATE_RATIO" --mode "$mode" --engine "$engine" \
      --databases "$databases" --output "$TMPDIR/$case" >"$TMPDIR/$case.log" 2>&1; then
    ok "$label"
  else bad "$label" "see $TMPDIR/$case.log and $case/result.json"; fi
}
job_parkwake_unit(){
  local label="parkwake park/wake unit (F3 ExDrain ack, F11 epoch, F12 notice, F10 announce)"
  pausable taskset -c "$BUILD_CORES" tools/split_units.sh build -j"$BUILD_JOBS" build/parkwake-unit >"$TMPDIR/build.log" 2>&1
  row_begin "$label"
  if tools/split_units.sh fresh build/parkwake-unit && taskset -c "$CORES" build/parkwake-unit >"$TMPDIR/unit.log" 2>&1 &&
      [ "$(grep -c '^PASS parkwake' "$TMPDIR/unit.log")" = 5 ]; then ok "$label"
  else bad "$label" "see $TMPDIR/unit.log and build.log"; fi
}

job_flushfix3(){
  local databases label
  for databases in 16 1; do
    label="flushfix3 idle FLUSH deadlines all eight legs (databases $databases)"
    row_begin "$label"
    py tests/flushfix3.py --binary "$CANDIDATE_BINARY" --databases "$databases" \
        --cores "$CORES" --port "$PORT" --output "$TMPDIR/db$databases" \
        >"$TMPDIR/db$databases.log" 2>&1 \
        && ok "$label" || bad "$label" "see $TMPDIR/db$databases.log"
  done
}

job_flushfix3_units(){
  local target namespace
  pausable taskset -c "$BUILD_CORES" make -f Makefile -f tools/flushfix3.mk -j"$BUILD_JOBS" \
      build/flushfix3-unit build/flushfix3-db0-unit >"$TMPDIR/build.log" 2>&1
  for target in flushfix3-unit flushfix3-db0-unit; do
    namespace=normal; [ "$target" != flushfix3-db0-unit ] || namespace=db0
    row_begin "$target linear collapse, collisions, OOM and saturated ranges"
    make -f Makefile -f tools/flushfix3.mk -q "build/$target" && \
        taskset -c "$CORES" "build/$target" >"$TMPDIR/$target.log" 2>&1 \
        && pausable taskset -c "$BUILD_CORES" python3 tools/flushfix3_work_reference.py \
            --namespace "$namespace" --cores "$BUILD_CORES" --output "$TMPDIR/reference-$namespace" \
            >"$TMPDIR/reference-$namespace.log" 2>&1 \
        && ok "$target linear collapse, collisions, OOM and saturated ranges" \
        || bad "$target linear collapse, collisions, OOM and saturated ranges" \
            "see $TMPDIR/build.log and $TMPDIR/$target.log"
  done
}

job_flushfix2(){
  local cell case databases command mode label
  # Explicit finite declarations also feed gate_ledger_fixture's source census.
  # Conditional shell assignments hid FLUSHDB and invented ASYNC labels there.
  for cell in flush-pair:FLUSHALL:SYNC flush-script:FLUSHALL:SYNC flush-only:FLUSHALL:SYNC \
      namespace:FLUSHALL:SYNC namespace:FLUSHALL:ASYNC namespace:FLUSHDB:SYNC namespace:FLUSHDB:ASYNC; do
    IFS=: read -r case command mode <<< "$cell"
    for databases in 16 1; do
      label="flushfix2 $case $command $mode (databases $databases)"
      row_begin "$label"
      py tests/flushfix2.py --case "$case" --databases "$databases" --command "$command" \
          --flush-mode "$mode" --fresh-attempts "${GATE_FLUSHFIX2_FRESH_ATTEMPTS:-1}" \
          --require-counters "${GATE_FLUSHFIX2_REQUIRE_COUNTERS:-1}" \
          --binary "$CANDIDATE_BINARY" --oracle "$REDIS74_ROOT/src/redis-server" \
          --cores "$CORES" --port "$PORT" --output "$TMPDIR/$case-$databases-$command-$mode" \
          >"$TMPDIR/$case-$databases-$command-$mode.log" 2>&1 \
          && ok "$label" || bad "$label" "see $TMPDIR/$case-$databases-$command-$mode.log"
    done
  done
}

job_flushfix2_units(){
  local target
  pausable taskset -c "$BUILD_CORES" make -f Makefile -f tools/flushfix2.mk -j"$BUILD_JOBS" \
      build/flushfix2-unit build/flushfix2-db0-unit >"$TMPDIR/build.log" 2>&1
  for target in flushfix2-unit flushfix2-db0-unit; do
    row_begin "$target ranges and rollback"
    make -f Makefile -f tools/flushfix2.mk -q "build/$target" && \
        taskset -c "$CORES" "build/$target" >"$TMPDIR/$target.log" 2>&1 \
        && ok "$target ranges and rollback" \
        || bad "$target ranges and rollback" "see $TMPDIR/build.log and $TMPDIR/$target.log"
  done
}

job_source_identity(){
  local label="production source identity + stable assertion ids"
  row_begin "$label"
  if pausable taskset -c "$BUILD_CORES" make -j"$BUILD_JOBS" \
      ASSERT_LINT_JOBS="$BUILD_JOBS" source-identity-check \
      >"$TMPDIR/source-identity-build.log" 2>&1 && \
      pausable taskset -c "$BUILD_CORES" make -j"$BUILD_JOBS" build/tomo-assert-fail \
      >>"$TMPDIR/source-identity-build.log" 2>&1 && \
      taskset -c "$CORES" python3 tests/tomo_assert_checks.py \
      >"$TMPDIR/source-identity-checks.log" 2>&1; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/source-identity-build.log and $TMPDIR/source-identity-checks.log"
  fi
}

job_cfgfix(){
  row_begin "cfgfix CONFIG oracle parity (all modes and engines)"
  py tests/cfgfix.py --binary "$CANDIDATE_BINARY" \
      --oracle "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" \
      --cores "$CORES" --ratio "$GATE_RATIO" --port "$PORT" --output "$TMPDIR/proof" \
      >"$TMPDIR/proof.log" 2>&1 \
      && ok "cfgfix CONFIG oracle parity (all modes and engines)" \
      || bad "cfgfix CONFIG oracle parity (all modes and engines)" "see $TMPDIR/proof.log"
}

job_cfgfix2(){
  local label="cfgfix2 $1 (oracle, both modes and engines)"
  row_begin "$label"
  py tests/cfgfix2.py --case "$1" --binary "$CANDIDATE_BINARY" \
      --oracle "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" \
      --cores "$CORES" --ratio "$GATE_RATIO" --port "$PORT" --output "$TMPDIR/proof" \
      >"$TMPDIR/proof.log" 2>&1 && ok "$label" || bad "$label" "see $TMPDIR/proof.log"
}

job_config_unit(){
quiet_wait
row_begin "configuration docs match parser"
taskset -c "$CORES" python3 tests/docs_drift.py --self-test >"$TMPDIR/docs-drift.log" 2>&1 \
    && ok "configuration docs match parser" \
    || bad "configuration docs match parser" "see $TMPDIR/docs-drift.log"
# docsregen: +1 quick and +1 full; config_unit is collected before the quick exit.
# EXPECT_QUICK/EXPECT_FULL remain maintainer-owned.
row_begin "Redis config quoting + mid-value #"
g++ -std=c++20 -O2 -DTOMO_SPLIT_BUILD=1 -I. tests/config_parser_test.cc -o $TMPDIR/tomokv-config-parser-test \
    && taskset -c "$CORES" $TMPDIR/tomokv-config-parser-test \
    && ok "Redis config quoting + mid-value #" || bad "Redis config quoting + mid-value #"
}

job_flip_unit(){
# The flip-controller MODEL (fingerprint classes, ramp gate, count-noise rejection) has a unit
# test that nothing built; a model regression surfaced only in flipctl.py's live 2-5 min row.
row_begin "flip controller model unit"
local controller_ok=1
# splitout: FLIP is a tomokv-split feature; its units compile and link the split build.
g++ -std=c++20 -O2 -DTOMO_SPLIT_BUILD=1 -I. tests/flipctl_unit.cc src/core/flipctl.cc -o $TMPDIR/tomokv-flipctl-unit \
    2>$TMPDIR/gate-flipctl-unit.txt \
    && $TMPDIR/tomokv-flipctl-unit >>$TMPDIR/gate-flipctl-unit.txt 2>&1 \
    || controller_ok=0
pausable taskset -c "$BUILD_CORES" tools/split_units.sh build -f tests/ctlfix.mk -j"$BUILD_JOBS" build/ctlfix-unit \
    >>$TMPDIR/gate-flipctl-unit.txt 2>&1 || controller_ok=0
if tools/split_units.sh fresh build/ctlfix-unit 2>/dev/null || \
    make -C build/split-units TOMO_SPLIT_BUILD=1 TOMO_SPLIT_TREE=1 BUILD_ROOT=build -f tests/ctlfix.mk -q build/ctlfix-unit; then
  for regression in completions boot calibration; do
    taskset -c "$CORES" build/ctlfix-unit "$regression" >>$TMPDIR/gate-flipctl-unit.txt 2>&1 \
        || controller_ok=0
  done
else controller_ok=0; fi
[ "$controller_ok" = 1 ] && ok "flip controller model unit" \
    || bad "flip controller model unit" "see $TMPDIR/gate-flipctl-unit.txt"
}

job_flipfix_units(){
# flipfix IO4.4/CT4.3: two serverless rows, collected BEFORE the quick-tier exit (+2/+2). Each runs
# the core fixture's selection under ASAN/UBSAN (production_units) and under TSAN (core_tsan_build):
# a planned connection closing during FLIP must stay owned and allocated until its source drops it,
# and the monitor must read fingerprint windows through the release/acquire publication.
flipfix_unit(){
  quiet_wait
  unit_ready core-concurrency-unit && \
      ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
      taskset -c "$CORES" ./build/core-concurrency-unit "$1" \
          >"$TMPDIR/gate-$1.txt" 2>&1 && \
      tsan_unit "$CORE_TSAN" core-concurrency-tsan \
          "PASS core concurrency $1 (state assertions fired)" "$1"
}
row_begin "FLIP planned-connection close lifetime (ASAN+TSAN)"
flipfix_unit flipfix-plan \
    && ok "FLIP planned-connection close lifetime (ASAN+TSAN)" \
    || bad "FLIP planned-connection close lifetime (ASAN+TSAN)" "see $TMPDIR/gate-flipfix-plan.txt and $TMPDIR/tsan-core-concurrency-tsan-flipfix-plan.log"
row_begin "FLIP fingerprint publication (ASAN+TSAN)"
flipfix_unit flipfix-fingerprint \
    && ok "FLIP fingerprint publication (ASAN+TSAN)" \
    || bad "FLIP fingerprint publication (ASAN+TSAN)" "see $TMPDIR/gate-flipfix-fingerprint.txt and $TMPDIR/tsan-core-concurrency-tsan-flipfix-fingerprint.log"
}

job_flipfix5_units(){
# flipfix5: a FLIP control pass held between its stage load and its acknowledgement test while
# its FLIP finished and the next began replayed the stale stage (ExInstall re-masked an inbox
# that resumed dispatch was refilling: all_quiesced() false, abort). Two serverless rows before
# the quick exit (+2 quick / +2 full; EXPECT stays maintainer-owned): the deterministic hold for
# ExInstall (with and without a resumed task, and inside the owed test after its validation),
# DatabaseExDrain and IO RoleReady under ASAN/UBSAN and TSAN; then the same holds with the pre-fix
# live-epoch test (or a token read after the validation) planted, which must replay (four FAIL
# witnesses) or abort in the re-mask (SIGABRT witness, exit 134).
local planted rc planted_ok=1
row_begin "FLIP stale stage sample refused (ASAN+TSAN)"
quiet_wait
if unit_ready core-concurrency-unit && \
    ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
    taskset -c "$CORES" ./build/core-concurrency-unit flipfix5 >"$TMPDIR/gate-flipfix5.txt" 2>&1 && \
    grep -Fxq 'PASS core concurrency flipfix5 (state assertions fired)' "$TMPDIR/gate-flipfix5.txt" && \
    [ "$(grep -c '^ARMED flipfix5 post: .*; refused$' "$TMPDIR/gate-flipfix5.txt")" = 5 ] && \
    tsan_unit "$CORE_TSAN" core-concurrency-tsan \
        "PASS core concurrency flipfix5 (state assertions fired)" flipfix5; then
  ok "FLIP stale stage sample refused (ASAN+TSAN)"
else
  bad "FLIP stale stage sample refused (ASAN+TSAN)" "see $TMPDIR/gate-flipfix5.txt and $TMPDIR/tsan-core-concurrency-tsan-flipfix5.log"
fi
row_begin "FLIP stale stage planted pre-fix controls fail"
quiet_wait
if unit_ready core-concurrency-unit; then
  for planted in flipfix5-planted flipfix5-planted-boundary flipfix5-planted-io flipfix5-planted-late-token; do
    ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 \
        taskset -c "$CORES" ./build/core-concurrency-unit "$planted" >"$TMPDIR/gate-$planted.txt" 2>&1
    rc=$?
    { [ "$rc" = 1 ] && grep -Eq '^FAIL core concurrency: stale [A-Za-z]+ sample replayed' "$TMPDIR/gate-$planted.txt"; } \
        || planted_ok=0
  done
  ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 \
      taskset -c "$CORES" ./build/core-concurrency-unit flipfix5-planted-abort \
      >"$TMPDIR/gate-flipfix5-planted-abort.txt" 2>&1
  rc=$?
  { [ "$rc" = 134 ] && grep -Fxq 'ABORT flipfix5 planted: stale ExInstall re-mask met a live lane' \
        "$TMPDIR/gate-flipfix5-planted-abort.txt"; } || planted_ok=0
else planted_ok=0; fi
[ "$planted_ok" = 1 ] && ok "FLIP stale stage planted pre-fix controls fail" \
    || bad "FLIP stale stage planted pre-fix controls fail" "see $TMPDIR/gate-flipfix5-planted*.txt"
}

job_flipfix6_units(){
# Two rows before the quick exit: real WATCH aliases, S2 on both source kinds,
# close publication fence and cleanup resumption; then allocator rollback.
row_begin "FLIP session handover S2 and close fences (ASAN+TSAN)"
quiet_wait
if unit_ready core-concurrency-unit && \
    ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
    taskset -c "$CORES" ./build/core-concurrency-unit flipfix6 >"$TMPDIR/flipfix6.txt" 2>&1 && \
    [ "$(grep -c '^ARMED flipfix6 ' "$TMPDIR/flipfix6.txt")" = 54 ] && \
    [ "$(grep -c '^ARMED wave13 ' "$TMPDIR/flipfix6.txt")" = 12 ] && \
    [ "$(grep -c '^ARMED wave14 ' "$TMPDIR/flipfix6.txt")" = 4 ] && \
    tsan_unit "$CORE_TSAN" core-concurrency-tsan \
        "PASS core concurrency flipfix6 (state assertions fired)" flipfix6 && \
    [ "$(grep -c '^ARMED wave13 ' "$TMPDIR/tsan-core-concurrency-tsan-flipfix6.log")" = 12 ] && \
    [ "$(grep -c '^ARMED wave14 ' "$TMPDIR/tsan-core-concurrency-tsan-flipfix6.log")" = 4 ]; then
  ok "FLIP session handover S2 and close fences (ASAN+TSAN)"
else
  bad "FLIP session handover S2 and close fences (ASAN+TSAN)" "see $TMPDIR/flipfix6.txt and TSAN log"
fi
row_begin "FLIP WATCH alias allocation rollback (db1/db16)"
if unit_ready atomic-survivors-unit && \
    taskset -c "$CORES" ./build/atomic-survivors-unit watch_oom >"$TMPDIR/watch-oom-db1.txt" 2>&1 && \
    taskset -c "$CORES" ./build/atomic-survivors-unit watch_oom_db16 >"$TMPDIR/watch-oom-db16.txt" 2>&1; then
  ok "FLIP WATCH alias allocation rollback (db1/db16)"
else
  bad "FLIP WATCH alias allocation rollback (db1/db16)" "see $TMPDIR/watch-oom-db*.txt"
fi
}

job_flipfix7_units(){
row_begin "FLIP socket drain and stationary-client fences (ASAN+UBSAN+TSAN)"
if unit_ready core-concurrency-unit && \
    ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
    taskset -c "$CORES" ./build/core-concurrency-unit flipfix7 >"$TMPDIR/flipfix7-unit.txt" 2>&1 && \
    [ "$(grep -c '^ARMED flipfix7 ' "$TMPDIR/flipfix7-unit.txt")" = 12 ] && \
    tsan_unit "$CORE_TSAN" core-concurrency-tsan \
        "PASS core concurrency flipfix7 (state assertions fired)" flipfix7; then
  ok "FLIP socket drain and stationary-client fences (ASAN+UBSAN+TSAN)"
else
  bad "FLIP socket drain and stationary-client fences (ASAN+UBSAN+TSAN)" "see $TMPDIR/flipfix7-unit.txt and TSAN log"
fi
}

flipfix7_live(){
local cases=$1 title=$2 databases read_local good=1
row_begin "$title"
for databases in 1 16; do for read_local in 0; do
  py tests/flipfix7.py --binary "$CANDIDATE_BINARY" --cores "$CORES" --port "$PORT" \
    --arm post --cases "$cases" --databases "$databases" --read-local "$read_local" \
    --output "$TMPDIR/flipfix7-d$databases-r$read_local" \
    >"$TMPDIR/flipfix7-d$databases-r$read_local.log" 2>&1 || good=0
done; done
if [ "$good" = 1 ]; then ok "$title"
else bad "$title" "see $TMPDIR/flipfix7-*.log"; fi
}
job_flipfix7_output(){ flipfix7_live late,late-move,signal,signal-int,output,output-stay,borrow,borrow-stay "FLIP late and non-draining output (all 2s legs)"; }
job_flipfix7_blocked(){ flipfix7_live blocked,blocked-stay,blmove-stay "FLIP blocked connection liveness (all 2s legs)"; }
job_flipfix7_tls(){ flipfix7_live tls,tls-stay "FLIP TLS connection liveness (all 2s legs)"; }

job_flipfix6(){
# One row before the quick exit. Each subcase/leg boots fresh at 6:2 / 16 shards.
# Approved S2/close refusals must match their counters and return below one second;
# all other FLIPs complete. Every transaction reply and final value is checked.
row_begin "FLIP MULTI WATCH session storm (all legs)"
local databases sibling_ok=1 sessions_ok=1
for databases in 16 1; do
  py tests/flushfix2_siblings.py --case live-flip --databases "$databases" \
      --binary "$CANDIDATE_BINARY" --oracle "$REDIS74_ROOT/src/redis-server" \
      --cores "$CORES" --port "$PORT" --seconds 4 --modes 2s \
      --output "$TMPDIR/flush-live-flip-db$databases" \
      >"$TMPDIR/flush-live-flip-db$databases.log" 2>&1 || sibling_ok=0
done
py tests/flipfix6.py --binary "$CANDIDATE_BINARY" --cores "$CORES" --port "$PORT" \
    --cases exec p1 p2 p3 watch semantics exec-close --seconds 6 \
    --output "$TMPDIR/flipfix6" >"$TMPDIR/flipfix6.log" 2>&1 || sessions_ok=0
py tests/flipfix6.py --binary "$CANDIDATE_BINARY" --cores "$CORES" --port "$PORT" \
    --cases exec exec-close --clients-per-io 8 --seconds 6 \
    --output "$TMPDIR/flipfix6-scale" >"$TMPDIR/flipfix6-scale.log" 2>&1 || sessions_ok=0
if [ "$sessions_ok" = 1 ] && [ "$sibling_ok" = 1 ]; then
  ok "FLIP MULTI WATCH session storm (all legs)"
else
  bad "FLIP MULTI WATCH session storm (all legs)" "see $TMPDIR/flipfix6*.log"
fi
}

job_flipfix5(){
# flipfix5 directed live row, every leg FLIP has (2s; FLIP is unavailable in 1s): both engines x
# atomic 0/1 x databases 1/16, one fresh boot per leg. A FLIP storm runs against every operation
# class whose step-1 storm aborted e2b237926 (pipelined MSET+FLUSHALL SYNC, FLUSHALL ASYNC,
# FLUSHDB, DBSIZE NOW, SCAN, RANDOMKEY, EVAL): 6 s as is, then 4 s with DEBUG FLIP-STAGE-HOLD
# holding an executor that already acknowledged ExInstall until the next FLIP is admitted. Each
# phase must complete FLIPs with every worker progressing, and the held phase must raise
# flip_stale_stage_refusals; every leg must exit cleanly. e2b237926 aborts on io_uring and PAD-A
# aborts on every leg. One row before the quick exit: DQ=+1, DF=+1. EXPECT stays maintainer-owned.
row_begin "FLIP stale stage storm (all legs)"
py tests/flipfix5.py --case row --binary "$CANDIDATE_BINARY" --cores "$CORES" --port "$PORT" \
    --seconds 10 --output "$TMPDIR/flipfix5-row" >"$TMPDIR/gate-flipfix5-row.txt" 2>&1 \
    && ok "FLIP stale stage storm (all legs)" \
    || bad "FLIP stale stage storm (all legs)" "see $TMPDIR/gate-flipfix5-row.txt"
}

job_filter_unit(){
row_begin "B+ counting-fingerprint filter unit"
g++ -std=c++20 -O2 -pthread -I. tests/foreign_read_safety_test.cc \
    -o $TMPDIR/tomokv-foreign-read-safety-test \
    && $TMPDIR/tomokv-foreign-read-safety-test \
    && ok "B+ counting-fingerprint filter unit" \
    || bad "B+ counting-fingerprint filter unit"
}

job_ring_unit(){
# THE RYOW WRITE RING, INCLUDING ITS ARMING TRANSIENT (DESIGN-RINGDIET.md). The connection records
# nothing until a local read arms it, so the reads that arrive with pre-arming writes still in
# flight must be DEMOTED -- and the fence that demotes them must be one-shot, or a 1:1 connection
# would never be served locally again. That is a per-frame ordering property of the ROB, so it is
# tested server-less and deterministically here rather than inferred from a live counter: the five
# directed arming cases plus a 200k-frame soak that starts UNARMED and crosses the transition, on
# top of the fourteen ring cases the sizing lane left (which this row also brings into the gate for
# the first time -- they were `make unit` only). 20 cases, one row.
row_begin "read-local write ring + arming transient unit"
g++ -std=c++20 -O2 -march=native -pthread -I. tests/read_local_write_ring_unit.cc \
    -o $TMPDIR/tomokv-read-local-write-ring-unit 2>$TMPDIR/gate-ring-unit.txt \
    && $TMPDIR/tomokv-read-local-write-ring-unit >>$TMPDIR/gate-ring-unit.txt 2>&1 \
    && ok "read-local write ring + arming transient unit" \
    || bad "read-local write ring + arming transient unit" "see $TMPDIR/gate-ring-unit.txt"
# SV1: logical owners i/i+64 need no 65-CPU allocation in a parallel gate slot.
row_begin "climon 128-owner delivery mask"
pausable taskset -c "$CORES" make -j"$BUILD_JOBS" build/climon-mask-unit build/climon-mask-old-unit \
    >"$TMPDIR/climon-mask.log" 2>&1 \
    && taskset -c "$CORES" ./build/climon-mask-unit >>"$TMPDIR/climon-mask.log" 2>&1 \
    && { taskset -c "$CORES" ./build/climon-mask-old-unit >"$TMPDIR/climon-mask-old.log" 2>&1; test "$?" -eq 1; } \
    && grep -q '^FAIL climon mask: disarm retains the other owner at distance 64$' "$TMPDIR/climon-mask-old.log" \
    && ok "climon 128-owner delivery mask" \
    || bad "climon 128-owner delivery mask" "see $TMPDIR/climon-mask.log"

# RL1: all three completion paths must release a covered MGET fence before retirement.
# One new row, collected before the quick exit; EXPECT counts remain maintainer-owned.
row_begin "read-local MGET fence symmetry unit"
pausable taskset -c "$BUILD_CORES" make -j"$BUILD_JOBS" build/rlfence-unit \
    >$TMPDIR/gate-rlfence-unit.txt 2>&1 \
    && taskset -c "$CORES" ./build/rlfence-unit >>$TMPDIR/gate-rlfence-unit.txt 2>&1 \
    && py tests/read_local_lane.py --self-test mget-fence >>$TMPDIR/gate-rlfence-unit.txt 2>&1 \
    && ok "read-local MGET fence symmetry unit" \
    || bad "read-local MGET fence symmetry unit" "see $TMPDIR/gate-rlfence-unit.txt"

}

job_climonfix(){
  row_begin "shutdown policy + signal handoff serverless"
  unit_ready shutdown-unit && taskset -c "$CORES" ./build/shutdown-unit \
      >"$TMPDIR/shutdown-unit.log" 2>&1 \
      && { taskset -c "$CORES" ./build/shutdown-unit --without-join-cleanup \
             >"$TMPDIR/shutdown-client-negative.log" 2>&1; test "$?" = 1; } \
      && grep -q 'FAIL shutdown: post-join cleanup releases dead FIFO and admitted receive pins' \
             "$TMPDIR/shutdown-client-negative.log" \
      && { taskset -c "$CORES" ./build/shutdown-unit --cap-default \
             >"$TMPDIR/shutdown-default-negative.log" 2>&1; test "$?" = 1; } \
      && grep -q 'FAIL shutdown: default shutdown keeps retrying beyond ten seconds' \
             "$TMPDIR/shutdown-default-negative.log" \
      && { taskset -c "$CORES" ./build/shutdown-unit --uncap-explicit \
             >"$TMPDIR/shutdown-explicit-negative.log" 2>&1; test "$?" = 1; } \
      && grep -q 'FAIL shutdown: busy shutdown retry is bounded' \
             "$TMPDIR/shutdown-explicit-negative.log" \
      && ok "shutdown policy + signal handoff serverless" \
      || bad "shutdown policy + signal handoff serverless" "see $TMPDIR/shutdown-unit.log"
  local mode stop_case label
  for mode in 1s 2s; do
    for stop_case in command sigterm sigint; do
      label="shutdown persistence ($mode, $stop_case)"
      row_begin "$label"
      py tests/shutdown_persist.py --binary "$CANDIDATE_BINARY" --cores "$CORES" \
          --port "$PORT" --ratio "$GATE_RATIO" --mode "$mode" --case "$stop_case" \
          --net-io "${GATE_SHUTDOWN_NET_IO:-uring}" \
          --output "$TMPDIR/shutdown-$mode-$stop_case" >"$TMPDIR/shutdown-$mode-$stop_case.log" 2>&1 \
          && ok "$label" || bad "$label" "see $TMPDIR/shutdown-$mode-$stop_case.log"
    done
  done
}

job_lbplanner_units(){
# Connreset: the observer must join before server teardown on rejected baselines.
# One new serverless row BEFORE the quick exit (+1 quick/full); counts are owner-owned.
row_begin "LB sampler exceptional cleanup + negative control"
if py tests/connreset_harness_test.py >"$TMPDIR/connreset-harness.log" 2>&1 \
    && { py tests/connreset_harness_test.py --negative-control >"$TMPDIR/connreset-negative.log" 2>&1; test "$?" -eq 1; } \
    && grep -q 'FAIL: test_baseline_failure_joins_monitor_before_server_and_preserves_cause' "$TMPDIR/connreset-negative.log"; then
  ok "LB sampler exceptional cleanup + negative control"
else
  bad "LB sampler exceptional cleanup + negative control" "see $TMPDIR/connreset-harness.log and $TMPDIR/connreset-negative.log"
fi
# CT1: one hand-off witness row, collected BEFORE the quick exit (+1 quick/full).
row_begin "LB monitor plan handoff + negative controls"
if unit_ready lbplanner-units && taskset -c "$CORES" python3 tests/lbplanner_checks.py \
    >"$TMPDIR/lbplanner-unit.log" 2>&1; then
  ok "LB monitor plan handoff + negative controls"
else
  bad "LB monitor plan handoff + negative controls" "see $TMPDIR/lbplanner-unit.log"
fi
}

job_perfex_units(){
  local check label
  for check in clock batch; do
    label="perfex $check binary regression"
    row_begin "$label"
    if taskset -c "$CORES" python3 tests/perfex_checks.py "$check" --binary "$CANDIDATE_BINARY" \
        >"$TMPDIR/perfex-$check.log" 2>&1; then
      ok "$label"
    else
      bad "$label" "see $TMPDIR/perfex-$check.log"
    fi
  done
}

job_perfex_live(){
  local mode label launch_fn
  for mode in 1s 2s; do
    label="perfex TTL sampler beat ($mode)"
    row_begin "$label"
    launch_fn=boot; [ "$mode" != 1s ] || launch_fn=boot_fused
    # A failed boot is this row's failure; never run the client against an old listener.
    if py tests/perfex_checks.py prepare --clock-file "$TMPDIR/perfex-clock" &&
        LD_PRELOAD="$TMPDIR/perfex-clock.so" TOMO_PERFEX_CLOCK="$TMPDIR/perfex-clock" "$launch_fn" "$CANDIDATE_BINARY" --atomic 1 --read-local 0 --databases 1 \
        --key-lb 0 --client-lb 0 --flip-auto 0 --enable-debug-command yes \
        --save '' --appendonly no && \
        py tests/perfex_checks.py sampler --port "$PORT" --clock-file "$TMPDIR/perfex-clock" \
          >"$TMPDIR/perfex-sampler-$mode.log" 2>&1; then
      ok "$label"
    else
      bad "$label" "see $TMPDIR/perfex-sampler-$mode.log and $SRVLOG"
    fi
    stop
  done
}

ntnew4_live_leg(){
  local mode=$1 engine=$2 launch_fn=boot
  [ "$mode" != 1s ] || launch_fn=boot_fused
  py tests/ntnew4_clock.py prepare --clock-file "$TMPDIR/ntnew4-clock" &&
    LD_PRELOAD="$TMPDIR/ntnew4-clock.so" TOMO_NTNEW4_CLOCK="$TMPDIR/ntnew4-clock" \
      "$launch_fn" "$CANDIDATE_BINARY" --net-io "$engine" --atomic 0 --read-local 0 \
      --databases 1 --key-lb 0 --client-lb 0 --flip-auto 0 \
      --enable-debug-command yes --save '' --appendonly no &&
    py tests/ntnew4_clock.py check --port "$PORT" --mode "$mode" --server-log "$SRVLOG" \
      --clock-file "$TMPDIR/ntnew4-clock" >"$TMPDIR/ntnew4-$mode-$engine.log" 2>&1
}

job_ntnew4_live(){
  local mode label
  for mode in 2s 1s; do
    label="NT-new-4 command clock after dequeue ($mode)"
    row_begin "$label"
    if ntnew4_live_leg "$mode" uring; then ok "$label";
    else bad "$label" "see $TMPDIR/ntnew4-$mode-uring.log and $SRVLOG"; fi
    stop
  done
  label="NT-new-4 command clock after dequeue (2s, epoll)"
  row_begin "$label"
  if ntnew4_live_leg 2s epoll; then ok "$label";
  else bad "$label" "see $TMPDIR/ntnew4-2s-epoll.log and $SRVLOG"; fi
  stop
}

job_persistfix_units(){
# PS1/PS2/PS14: one row, collected BEFORE the quick-tier exit. EXPECT stays owner-owned.
row_begin "AOF publication/shutdown witnesses + negative controls"
if unit_ready persistfix-units && taskset -c "$CORES" python3 tests/persistfix_checks.py \
    >"$TMPDIR/persistfix-unit.log" 2>&1 \
    && taskset -c "$CORES" ./build/persistfix-unit blocking >>"$TMPDIR/persistfix-unit.log" 2>&1; then
  ok "AOF publication/shutdown witnesses + negative controls"
else
  bad "AOF publication/shutdown witnesses + negative controls" "see $TMPDIR/persistfix-unit.log"
fi
}

job_exbatch_units(){
  local group label
  for group in publication watch metadata; do
    label="exbatch $group unit + negative controls"
    row_begin "$label"
    if unit_ready exbatch-unit && unit_ready exbatch-db0-unit && \
        taskset -c "$CORES" python3 tests/exbatch_checks.py "$group" \
          >"$TMPDIR/exbatch-$group.log" 2>&1; then
      ok "$label"
    else
      bad "$label" "see $TMPDIR/exbatch-$group.log"
    fi
  done
}

job_exbatch_live(){
  local mode label launch_fn
  for mode in 1s 2s; do
    label="exbatch publication and WATCH lifecycle ($mode)"
    row_begin "$label"
    launch_fn=boot; [ "$mode" != 1s ] || launch_fn=boot_fused
    if "$launch_fn" "$CANDIDATE_BINARY" --atomic 1 --read-local "$([ "$mode" = 1s ] && echo 1 || echo 0)" --databases 4 \
        --key-lb 0 --client-lb 0 --flip-auto 0 --enable-debug-command yes \
        --save '' --appendonly no && \
        py tests/exbatch.py 127.0.0.1 "$PORT" >"$TMPDIR/exbatch-$mode.log" 2>&1; then
      ok "$label"
    else
      bad "$label" "see $TMPDIR/exbatch-$mode.log and $SRVLOG"
    fi
    stop
  done
}

job_atomfix5_accounting(){
  local label="atomfix5 undecided-unit exact accounting (both modes, both engines, atomic 1)"
  row_begin "$label"
  py tests/atomfix5_accounting.py --binary "$CANDIDATE_BINARY" \
      --oracle "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" --cores "$CORES" --port "$PORT" \
      --ratio "$GATE_RATIO" --output "$TMPDIR/accounting" >"$TMPDIR/accounting.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/accounting.log"
}

job_atomfix5_watch(){
  local label="atomfix5 WATCH key count (both modes, both engines, atomic 0/1)"
  row_begin "$label"
  py tests/atomfix5.py --case watch --binary "$CANDIDATE_BINARY" \
      --oracle "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" --cores "$CORES" --port "$PORT" \
      --ratio "$GATE_RATIO" --output "$TMPDIR/watch" >"$TMPDIR/watch.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/watch.log"
}

job_clientfix(){
  local mode case label
  # Each regression owns its boot on this job's assigned port; no preboot to collide with.
  for mode in 1s 2s; do
    for case in tracking-cap tracking-pipeline reply-skip pattern-cleanup pause-deadline geo-count geo-store; do
      label="clientfix $case ($mode)"
      row_begin "$label"
      if py tests/clientfix.py --binary "$CANDIDATE_BINARY" --port "$PORT" \
          --cores "$CORES" --ratio "$GATE_RATIO" --mode "$mode" --case "$case" \
          --net-io "${GATE_NET_IO:-uring}" \
          >"$TMPDIR/clientfix-$case-$mode.log" 2>&1; then
        ok "$label"
      else
        bad "$label" "see $TMPDIR/clientfix-$case-$mode.log"
      fi
    done
  done
}

job_compat2(){
  local mode engine case failed
  for case in autharity expire_notify ktls_lifetime; do
    row_begin "compat2 $case"
    failed=0
    local extra=() detail="see $TMPDIR/compat2-$case-*.log"
    if [ "$case" = autharity ]; then
      # The private Tcl job is a prerequisite of this existing compatibility
      # verdict. Missing/failed/unreached subsets cannot disappear from the gate.
      # Its two private rows are never collected, so show them here on failure.
      if [ ! -f "$RUN_DIR/unit-ready/redis-tcl" ]; then
        failed=1
        detail="Redis 7.4.10 Tcl passing subset did not pass; see $RUN_DIR/jobs/redis_tcl and $detail"
        cat "$RUN_DIR/jobs/redis_tcl/output.log" 2>/dev/null || :
      fi
      extra=(--oracle "$REDIS74_ROOT/src/redis-server" --oracle-cores "$GATE_DIFFER_ORACLE_CORES")
    elif [ "$case" = expire_notify ]; then
      unit_ready expire-notify-unit && taskset -c "$CORES" build/expire-notify-unit \
          >"$TMPDIR/compat2-expire-unit.log" 2>&1 || failed=1
    elif [ "$case" = ktls_lifetime ]; then
      for mode in 1s 2s; do
        unit_ready ktls-lifetime-unit && taskset -c "$CORES" build/ktls-lifetime-unit "$mode" \
            >"$TMPDIR/compat2-ktls-unit-$mode.log" 2>&1 || failed=1
      done
      py tests/tls.py --generate "$TMPDIR/compat2-certs" \
          >"$TMPDIR/compat2-certs.log" 2>&1 || failed=1
      extra=(--certs "$TMPDIR/compat2-certs")
    fi
    for mode in 1s 2s; do for engine in epoll uring; do
      py "tests/$case.py" --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" \
          --mode "$mode" --engine "$engine" "${extra[@]}" \
          --output "$TMPDIR/compat2-$case-$mode-$engine" \
          >"$TMPDIR/compat2-$case-$mode-$engine.log" 2>&1 || failed=1
    done; done
    if [ "$failed" = 0 ]; then ok "compat2 $case";
    else bad "compat2 $case" "$detail"; fi
  done
}

# Each dispatchfix feature owns one scored row with all four correctness legs.
# The scripts retain the oracle replies and both listener command lines.
dispatchfix_job(){
  local battery=$1 label=$2 mode engine failed=0
  for mode in 1s 2s; do for engine in epoll uring; do
    py "tests/$battery.py" --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" \
        --mode "$mode" --engine "$engine" --oracle "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" \
        --output "$TMPDIR/$battery-$mode-$engine" \
        >"$TMPDIR/$battery-$mode-$engine.log" 2>&1 || failed=1
  done; done
  if [ "$failed" = 0 ]; then ok "$label";
  else bad "$label" "see $TMPDIR/$battery-*.log"; fi
}
job_dispatch_arity(){
  row_begin 'dispatchfix EX4.10 container outer arity'
  dispatchfix_job dispatch_arity 'dispatchfix EX4.10 container outer arity'
}
job_dispatch_errors(){
  row_begin 'dispatchfix EX4.11 container errors'
  dispatchfix_job dispatch_errors 'dispatchfix EX4.11 container errors'
}
job_dispatch_children(){
  row_begin 'dispatchfix EX4.4 advertised children'
  dispatchfix_job dispatch_children 'dispatchfix EX4.4 advertised children'
}
job_acl_subcommands(){
  row_begin 'dispatchfix CC4.15 ACL subcommand grants'
  dispatchfix_job acl_subcommands 'dispatchfix CC4.15 ACL subcommand grants'
}

job_router_uniform(){
  row_begin 'dispatchfix EX4.17 uniform routing and legacy recovery'
  dispatchfix_job router_uniform 'dispatchfix EX4.17 uniform routing and legacy recovery'
}

job_hexpread(){
  local mode case label
  for mode in 1s 2s; do
    for case in torn replies deferred; do
      label="hexpread $case ($mode)"
      row_begin "$label"
      if py tests/hexpread.py --binary "$CANDIDATE_BINARY" --port "$PORT" \
          --cores "$CORES" --ratio "$GATE_RATIO" --mode "$mode" --case "$case" \
          --policy always --artifacts "$TMPDIR/hexpread-$case-$mode" \
          >"$TMPDIR/hexpread-$case-$mode.log" 2>&1; then
        ok "$label"
      else
        bad "$label" "see $TMPDIR/hexpread-$case-$mode.log"
      fi
    done
    label="hexpread OBJECT expiry ($mode)"
    row_begin "$label"
    if py tests/objectpread.py --binary "$CANDIDATE_BINARY" --port "$PORT" \
        --cores "$CORES" --ratio "$GATE_RATIO" --mode "$mode" \
        --artifacts "$TMPDIR/hexpread-object-$mode" >"$TMPDIR/hexpread-object-$mode.log" 2>&1; then
      ok "$label"
    else
      bad "$label" "see $TMPDIR/hexpread-object-$mode.log"
    fi
  done
}

# stallfix: two live rows and one native/TSAN row, collected before the quick exit.
# EXPECT_QUICK/FULL remain maintainer-owned (DQ=DF=+3).
job_stallfix_cuts(){
  local mode label
  for mode in 1s 2s; do
    label="read-cut FIFO bounded wait ($mode)"
    row_begin "$label"
    if py tests/stallfix.py --binary "$CANDIDATE_BINARY" --cores "$CORES" \
        --load-cores "$LOAD_CORES" --port "$PORT" --mode "$mode" \
        --output "$TMPDIR/cut-$mode" >"$TMPDIR/cut-$mode.log" 2>&1; then
      ok "$label"
    else
      bad "$label" "see $TMPDIR/cut-$mode.log"
    fi
  done
}

job_stallfix_units(){
  local label="LB observed-stage ack with in-flight EVALSHA (ASAN+TSAN)"
  row_begin "$label"
  if unit_ready core-concurrency-unit && \
      ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
      taskset -c "$CORES" ./build/core-concurrency-unit stallfix \
          >"$TMPDIR/stallfix.log" 2>&1 && \
      ( ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 \
        taskset -c "$CORES" ./build/core-concurrency-unit stallfix-planted \
            >"$TMPDIR/stallfix-planted.log" 2>&1
        [ "$?" = 1 ] && grep -Fxq \
            'FAIL core concurrency: IO must not acknowledge ExDrain before executor quiescence' \
            "$TMPDIR/stallfix-planted.log" ) && \
      tsan_unit "$CORE_TSAN" core-concurrency-tsan \
          'PASS core concurrency stallfix (state assertions fired)' stallfix; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/stallfix*.log and $TMPDIR/tsan-core-concurrency-tsan-stallfix.log"
  fi
}

# block11 (TomoKV 1.1 stabilization, chaos11 class B1): a woken BLMOVE whose continuation the IO
# prepares without a connection must not wait forever behind a stale plain-cut FIFO member.
# One serverless row: the native ASAN/UBSAN selection and its TSAN twin, each in 1 and 16
# databases. EXPECT_QUICK/FULL remain maintainer-owned.
job_block11_units(){
  local label="woken BLMOVE continuation vs stale read-cut FIFO member (ASAN+TSAN)"
  row_begin "$label"
  if unit_ready core-concurrency-unit && \
      ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
      taskset -c "$CORES" ./build/core-concurrency-unit block11 >"$TMPDIR/block11.log" 2>&1 && \
      [ "$(grep -c '^ARMED block11 resume-cut-fifo db' "$TMPDIR/block11.log")" = 2 ] && \
      tsan_unit "$CORE_TSAN" core-concurrency-tsan \
          'PASS core concurrency block11 (state assertions fired)' block11 && \
      [ "$(grep -c '^ARMED block11 resume-cut-fifo db' \
          "$TMPDIR/tsan-core-concurrency-tsan-block11.log")" = 2 ]; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/block11.log and $TMPDIR/tsan-core-concurrency-tsan-block11.log"
  fi
}

# block11 (chaos11 class B2): during a background snapshot capture a connection's later EXEC or
# cross-shard part must not run around its earlier write held in the shard's snapshot backlog.
# One serverless row: SET->MGET, SET->MSET->GET, SET->EXEC and MSET,SET->EXEC, each in 1/16
# databases and atomic 0/1, native ASAN/UBSAN and TSAN. EXPECT_QUICK/FULL remain maintainer-owned.
job_block11_snapshot_units(){
  local label="snapshot backlog keeps a connection's program order (ASAN+TSAN)"
  row_begin "$label"
  if unit_ready core-concurrency-unit && \
      ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
      taskset -c "$CORES" ./build/core-concurrency-unit block11-snapshot \
          >"$TMPDIR/block11-snapshot.log" 2>&1 && \
      [ "$(grep -c '^ARMED block11 snapshot-order ' "$TMPDIR/block11-snapshot.log")" = 16 ] && \
      tsan_unit "$CORE_TSAN" core-concurrency-tsan \
          'PASS core concurrency block11-snapshot (state assertions fired)' block11-snapshot && \
      [ "$(grep -c '^ARMED block11 snapshot-order ' \
          "$TMPDIR/tsan-core-concurrency-tsan-block11-snapshot.log")" = 16 ]; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/block11-snapshot.log and $TMPDIR/tsan-core-concurrency-tsan-block11-snapshot.log"
  fi
}

# snapstall11 (chaos11 class N3): during a background snapshot a connection's younger atomic MSET
# must not install before its older write held for a pre-image; otherwise the older write parks
# behind the younger group, the group's other part is never polled, the group never decides and the
# next save's cut drain wedges its IO thread. One serverless row: 2s and 1s fixtures, 1 and 16
# databases, native ASAN/UBSAN and TSAN. EXPECT_QUICK/FULL remain maintainer-owned.
job_snapstall11_units(){
  local label="background snapshot vs same-connection atomic MSET cycle (ASAN+TSAN)"
  row_begin "$label"
  if unit_ready core-concurrency-unit && \
      ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
      taskset -c "$CORES" ./build/core-concurrency-unit snapstall11 \
          >"$TMPDIR/snapstall11.log" 2>&1 && \
      [ "$(grep -c '^ARMED snapstall11 cycle ' "$TMPDIR/snapstall11.log")" = 4 ] && \
      tsan_unit "$CORE_TSAN" core-concurrency-tsan \
          'PASS core concurrency snapstall11 (state assertions fired)' snapstall11 && \
      [ "$(grep -c '^ARMED snapstall11 cycle ' \
          "$TMPDIR/tsan-core-concurrency-tsan-snapstall11.log")" = 4 ]; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/snapstall11.log and $TMPDIR/tsan-core-concurrency-tsan-snapstall11.log"
  fi
}

# snapstall11: a save that is not a shutdown save gives up its cut when an admitted atomic group
# makes no progress for Server::kShutdownSaveWaitNs, instead of waiting on its IO thread forever.
# One serverless row (about 10 s per fixture): 2s and 1s, native ASAN/UBSAN and TSAN.
job_snapstall11_drain_units(){
  local label="snapshot cut drain gives up on a group that cannot close (ASAN+TSAN)"
  row_begin "$label"
  if unit_ready core-concurrency-unit && \
      ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
      taskset -c "$CORES" ./build/core-concurrency-unit snapstall11-drain \
          >"$TMPDIR/snapstall11-drain.log" 2>&1 && \
      [ "$(grep -c '^ARMED snapstall11 drain-bound ' "$TMPDIR/snapstall11-drain.log")" = 2 ] && \
      tsan_unit "$CORE_TSAN" core-concurrency-tsan \
          'PASS core concurrency snapstall11-drain (state assertions fired)' snapstall11-drain && \
      [ "$(grep -c '^ARMED snapstall11 drain-bound ' \
          "$TMPDIR/tsan-core-concurrency-tsan-snapstall11-drain.log")" = 2 ]; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/snapstall11-drain.log and $TMPDIR/tsan-core-concurrency-tsan-snapstall11-drain.log"
  fi
}

# snapstall12 (int4v O8, chaos11): an admitted EXEC that publication refused (this IO's read-cut
# window or an owner inbox full) waits unpublished, its frame held back while a snapshot barrier is
# armed. Its apply window used to open at admission, so a save's cut drain waited for it forever
# (with snapstall11's bound: -ERR after 10 s). One serverless row: 2s and 1s fixtures, 1 and 16
# databases, atomic 0 and 1, native ASAN/UBSAN and TSAN. Partial-only; EXPECT_QUICK/FULL are
# maintainer-owned.
job_snapstall12_units(){
  local label="background save beside an admitted unpublished EXEC (unit, ASAN+TSAN)"
  row_begin "$label"
  if unit_ready core-concurrency-unit && \
      ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
      taskset -c "$CORES" ./build/core-concurrency-unit snapstall12 \
          >"$TMPDIR/snapstall12.log" 2>&1 && \
      [ "$(grep -c '^ARMED snapstall12 pending-exec ' "$TMPDIR/snapstall12.log")" = 8 ] && \
      tsan_unit "$CORE_TSAN" core-concurrency-tsan \
          'PASS core concurrency snapstall12 (state assertions fired)' snapstall12 && \
      [ "$(grep -c '^ARMED snapstall12 pending-exec ' \
          "$TMPDIR/tsan-core-concurrency-tsan-snapstall12.log")" = 8 ]; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/snapstall12.log and $TMPDIR/tsan-core-concurrency-tsan-snapstall12.log"
  fi
}

# snapstall12: the same cycle end to end on the candidate binary, one row per mode, four legs each
# (atomic 0/1 x databases 1/16, BGSAVE/BGREWRITEAOF/SAVE). Partial-only; each row owns its boots on
# PORT, so no preboot may stay up.
job_snapstall12_live(){
  stop
  local mode label
  for mode in 1s 2s; do
    label="snapstall12 save beside an admitted unpublished EXEC ($mode)"
    row_begin "$label"
    py tests/snapstall12.py --binary "$CANDIDATE_BINARY" --cores "$CORES" --port "$PORT" \
        --ratio "$GATE_RATIO" --mode "$mode" --output "$TMPDIR/$mode" \
        >"$TMPDIR/$mode.log" 2>&1 \
        && ok "$label" || bad "$label" "see $TMPDIR/$mode.log and $TMPDIR/$mode/result.json"
  done
}

# collapse11: an LB or FLIP transfer moves one of an atomic group's shards, with its pending
# record, to another executor. That executor's cleanup must not write the old owner's per-owner
# record counter while the old owner cleans the same group's record on a shard it kept (TSAN data
# race on the counter and the arena's lifetime; a lost decrement leaves the arena referenced
# forever). One serverless row: 2s and 1s fixtures, 1 and 16 databases, native ASAN/UBSAN and TSAN.
# EXPECT_QUICK/FULL remain maintainer-owned.
job_collapse11_units(){
  local label="MVCC cleanup by two owners after a shard transfer (ASAN+TSAN)"
  row_begin "$label"
  if unit_ready core-concurrency-unit && \
      ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
      taskset -c "$CORES" ./build/core-concurrency-unit collapse11 \
          >"$TMPDIR/collapse11.log" 2>&1 && \
      [ "$(grep -c '^ARMED collapse11 shard-move ' "$TMPDIR/collapse11.log")" = 4 ] && \
      tsan_unit "$CORE_TSAN" core-concurrency-tsan \
          'PASS core concurrency collapse11 (state assertions fired)' collapse11 && \
      [ "$(grep -c '^ARMED collapse11 shard-move ' \
          "$TMPDIR/tsan-core-concurrency-tsan-collapse11.log")" = 4 ]; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/collapse11.log and $TMPDIR/tsan-core-concurrency-tsan-collapse11.log"
  fi
}

# hot8hang11: a boundary service (service_txn_boundary) runs a connection's parked bare MSET parts
# in FIFO order, which is not program order once an older part re-parks; the younger group installs
# ahead of the older one on a shared key and the two then wait for each other's undecided record
# forever (pipelined MULTI/MSET/EXEC beside bare atomic MSET; v1.0 and 1.1). One serverless row: 2s
# and 1s fixtures, 1 and 16 databases, native ASAN/UBSAN and TSAN. EXPECT_QUICK/FULL remain
# maintainer-owned.
job_hot8hang11_units(){
  local label="same-connection MSET cycle after a transaction boundary service (ASAN+TSAN)"
  row_begin "$label"
  if unit_ready core-concurrency-unit && \
      ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
      taskset -c "$CORES" ./build/core-concurrency-unit hot8hang11 \
          >"$TMPDIR/hot8hang11.log" 2>&1 && \
      [ "$(grep -c '^ARMED hot8hang11 cycle ' "$TMPDIR/hot8hang11.log")" = 4 ] && \
      tsan_unit "$CORE_TSAN" core-concurrency-tsan \
          'PASS core concurrency hot8hang11 (state assertions fired)' hot8hang11 && \
      [ "$(grep -c '^ARMED hot8hang11 cycle ' \
          "$TMPDIR/tsan-core-concurrency-tsan-hot8hang11.log")" = 4 ]; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/hot8hang11.log and $TMPDIR/tsan-core-concurrency-tsan-hot8hang11.log"
  fi
}

# hang12: the fused read-local lane lowers an already-published local MGET through xshard_prepare.
# Refused by a full eight-cut window, the lowering joined the plain-cut FIFO under its connection's
# NEXT frame id, and its admission at the head published nothing, so the member stayed at the head
# while that connection sent nothing new. Every later cut on the IO -- lane lowerings with every
# local read queued behind them, fresh cross-shard read frames -- waited behind an idle connection:
# the T3 pressure stall (v1.0, 1.1, 1.1.1 with read-local 1). One serverless row: fresh-frame and
# lane waiters, plain and reordered demotion entries, native ASAN/UBSAN and TSAN. DQ=+1, DF=+1.
# hang12 part 2 (audit F3) adds four variants to the same row: a frame queued at the FIFO head
# while a lowering has room, and with the read-local lane at its parse gate (each fails on a build
# whose lowerings wait for an empty FIFO). Same row and label; four more ARMED lines per tier.
job_hang12_units(){
  local label="read-local MGET lowering behind an idle connection's cut-FIFO head (ASAN+TSAN)"
  row_begin "$label"
  if unit_ready core-concurrency-unit && \
      ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
      taskset -c "$CORES" ./build/core-concurrency-unit hang12 \
          >"$TMPDIR/hang12.log" 2>&1 && \
      [ "$(grep -c '^ARMED hang12 cycle ' "$TMPDIR/hang12.log")" = 4 ] && \
      [ "$(grep -c '^ARMED hang12 head ' "$TMPDIR/hang12.log")" = 4 ] && \
      tsan_unit "$CORE_TSAN" core-concurrency-tsan \
          'PASS core concurrency hang12 (state assertions fired)' hang12 && \
      [ "$(grep -c '^ARMED hang12 cycle ' \
          "$TMPDIR/tsan-core-concurrency-tsan-hang12.log")" = 4 ] && \
      [ "$(grep -c '^ARMED hang12 head ' \
          "$TMPDIR/tsan-core-concurrency-tsan-hang12.log")" = 4 ]; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/hang12.log and $TMPDIR/tsan-core-concurrency-tsan-hang12.log"
  fi
}

# rlorder: with local reads on, one connection's reads took effect out of program order. A read
# demoted to its owner (or an owner-routed read) ran after a younger read of another key that the
# lane served first, and an older lane read could run after a younger owner-routed one; at atomic 0
# a single-shard MSET of values above the IO prebuild cutoff (general path) was half-visible to a
# local MGET. One serverless row: every class (owner-routed read, own write, execution-time
# demotion in both key orders and two value sizes, older lane read vs younger owner read, a
# younger write demoting a read, and the other-key control) through the plain and reordered
# parsers with read-local 1, and the owner path with read-local 0; native ASAN/UBSAN and TSAN.
# 30 variants, one ARMED line each. DQ=+1, DF=+1.
# RLHASH: U1-U5 and G1-G3. All 29 rows are collected before quick exit.
# DQ=DF=+29: EXPECT_QUICK/EXPECT_FULL updated from 1345/1362 to 1374/1391 with these rows.
rlhash_run_unit(){
  local row=$1 binary=$2 variant root
  for variant in release asan tsan; do
    root="build/rlhash-gate-$variant"
    [ "${RLHASH_BUILD_OK:-0}" = 1 ] || return 1
    if [ "$variant" = tsan ]; then
      TSAN_OPTIONS=halt_on_error=1:exitcode=66 taskset -c "$CORES" setarch "$(uname -m)" -R \
        "$root/rlhash-$binary-unit" "$row" >"$TMPDIR/$row-$variant.log" 2>&1 || return 1
    else
      ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
        taskset -c "$CORES" "$root/rlhash-$binary-unit" "$row" \
          >"$TMPDIR/$row-$variant.log" 2>&1 || return 1
    fi
  done
}
job_rlhash_units(){
  local variant root flags je
  RLHASH_BUILD_OK=1
  for variant in release asan tsan; do
    root="build/rlhash-gate-$variant"
    flags='-std=c++20 -O2 -g -Wall -Wextra -march=native -pthread'; je=1
    if [ "$variant" = asan ]; then
      flags+=' -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -no-pie'; je=0
    elif [ "$variant" = tsan ]; then
      flags+=' -O1 -fsanitize=thread -fno-omit-frame-pointer -no-pie'; je=0
    fi
    pausable taskset -c "$BUILD_CORES" make -j"$BUILD_JOBS" BUILD_ROOT="$root" JE="$je" \
      CXXFLAGS="$flags" "$root/rlhash-view-unit" "$root/rlhash-core-unit" \
      >"$TMPDIR/build-$variant.log" 2>&1 || RLHASH_BUILD_OK=0
  done
  row_begin "rlhash U1 encoder caps and field TTL (release ASAN TSAN)"
  if rlhash_run_unit view view; then ok "rlhash U1 encoder caps and field TTL (release ASAN TSAN)"
  else bad "rlhash U1 encoder caps and field TTL (release ASAN TSAN)" "see $TMPDIR/view-*.log"; fi
  row_begin "rlhash U2 admission CLOCK budget OOM collisions (release ASAN TSAN)"
  if rlhash_run_unit cache view; then ok "rlhash U2 admission CLOCK budget OOM collisions (release ASAN TSAN)"
  else bad "rlhash U2 admission CLOCK budget OOM collisions (release ASAN TSAN)" "see $TMPDIR/cache-*.log"; fi
  row_begin "rlhash U3 retire and publish ABA hooks (release ASAN TSAN)"
  if rlhash_run_unit retire core && rlhash_run_unit publish core; then
    ok "rlhash U3 retire and publish ABA hooks (release ASAN TSAN)"
  else bad "rlhash U3 retire and publish ABA hooks (release ASAN TSAN)" "see $TMPDIR/retire-*.log and publish-*.log"; fi
  row_begin "rlhash U4 forced copy and peek-drop windows (release ASAN TSAN)"
  if rlhash_run_unit copy core; then ok "rlhash U4 forced copy and peek-drop windows (release ASAN TSAN)"
  else bad "rlhash U4 forced copy and peek-drop windows (release ASAN TSAN)" "see $TMPDIR/copy-*.log"; fi
  row_begin "rlhash U5 registry equivalence and integrated lane (release ASAN TSAN)"
  if rlhash_run_unit registry0 view && rlhash_run_unit registry1 view; then
    ok "rlhash U5 registry equivalence and integrated lane (release ASAN TSAN)"
  else bad "rlhash U5 registry equivalence and integrated lane (release ASAN TSAN)" "see $TMPDIR/registry*-*.log"; fi
}
job_rlhash(){
  local prefix engine atomic reorder battery label ready=1
  IFS=- read -r prefix engine atomic reorder <<< "$1"
  if boot_fused "$CANDIDATE_BINARY" --net-io "$engine" --atomic "$atomic" --reorder "$reorder" \
      --read-local 0 --key-lb 0 --client-lb 0 --flip-auto 0; then
    py tests/read_local_hash.py 127.0.0.1 "$PORT" --transcript-only --transcript "$TMPDIR/reference.json" \
      >"$TMPDIR/reference.log" 2>&1 || ready=0
  else ready=0; fi
  stop
  boot_fused "$CANDIDATE_BINARY" --net-io "$engine" --atomic "$atomic" --reorder "$reorder" \
    --read-local 1 --key-lb 0 --client-lb 0 --flip-auto 0 \
    --enable-debug-command yes || ready=0
  for battery in G1 G2 G3; do
    label="rlhash $battery (1s read-local 1 $engine atomic $atomic reorder $reorder)"
    row_begin "$label"
    local rc=1
    if [ "$ready" = 1 ]; then
      case "$battery" in
        G1) py tests/read_local_hash.py 127.0.0.1 "$PORT" --reference "$TMPDIR/reference.json" \
              >"$TMPDIR/$battery.log" 2>&1; rc=$?;;
        G2) py tests/rlorder_probe.py --hash --port "$PORT" --seconds "${GATE_RLHASH_SECONDS:-6}" \
              >"$TMPDIR/$battery.log" 2>&1; rc=$?;;
        G3) py tests/tornread.py --hash --port "$PORT" --seconds "${GATE_RLHASH_SECONDS:-6}" \
              >"$TMPDIR/$battery.log" 2>&1; rc=$?;;
      esac
    fi
    [ "$rc" = 0 ] && ok "$label" || bad "$label" "see $TMPDIR/$battery.log, reference.log and $SRVLOG"
  done
  stop
}

# Key ordering: 56 forced schedules per build, plus each independent guard deletion.
# One unit row and eight live rows; all are collected before the quick-tier exit.
job_rlrelax_units(){
  local label="read-local key ordering: same-key guards and cross-key witnesses (release ASAN TSAN)"
  local rc=0 arm binary macro klass expected control_rc
  # splitout: a default-build row: default tree. Its ASAN arm runs core-concurrency-mdbqsbr-asan
  # (what core-concurrency-unit copies), never rebuilding the split core-concurrency-unit that the
  # FLIP unit rows read.
  pausable taskset -c "$BUILD_CORES" make -j"$BUILD_JOBS" build/rlrelax-unit build/rl12-route-unit \
      build/core-concurrency-mdbqsbr-asan build/core-concurrency-mdbqsbr-tsan \
      build/rlrelax-nc-parse build/rlrelax-nc-plan build/rlrelax-nc-drain \
      >"$TMPDIR/build.log" 2>&1 || rc=1
  row_begin "$label"
  if [ "$rc" = 0 ]; then
    taskset -c "$CORES" build/rl12-route-unit >"$TMPDIR/route-equivalence.log" 2>&1 || rc=1
    taskset -c "$CORES" build/rl12-route-unit armed >>"$TMPDIR/route-equivalence.log" 2>&1 || rc=1
    for arm in release asan tsan; do
      binary=build/rlrelax-unit
      [ "$arm" != asan ] || binary=build/core-concurrency-mdbqsbr-asan
      [ "$arm" != tsan ] || binary=build/core-concurrency-mdbqsbr-tsan
      if [ "$arm" = tsan ]; then
        TSAN_OPTIONS=halt_on_error=1:exitcode=66 setarch x86_64 -R taskset -c "$CORES" \
          "$binary" rlrelax >"$TMPDIR/$arm.log" 2>&1 || rc=1
      else
        ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 taskset -c "$CORES" \
          "$binary" rlrelax >"$TMPDIR/$arm.log" 2>&1 || rc=1
      fi
      [ "$(grep -c '^ARMED rlorder ' "$TMPDIR/$arm.log")" = 56 ] || rc=1
      grep -Fxq 'PASS core concurrency rlrelax (state assertions fired)' "$TMPDIR/$arm.log" || rc=1
    done
    for macro in parse plan drain; do
      case "$macro" in
        parse) klass=owner-read-same; expected='rlkey parse must route the same-key younger read';;
        plan) klass=owner-read-second-same; expected='rlkey planner must move the older same-key read';;
        drain) klass=exec-demote-same; expected='rlkey drain must reject younger same-key local read';;
      esac
      for arm in plain r7; do for size in 100 4096; do
        control_rc=0
        taskset -c "$CORES" "build/rlrelax-nc-$macro" "rlrelax-$klass-$arm-$size" \
          >"$TMPDIR/nc-$macro-$arm-$size.log" 2>&1 || control_rc=$?
        [ "$control_rc" = 1 ] && grep -Fq "$expected" "$TMPDIR/nc-$macro-$arm-$size.log" || rc=1
      done; done
    done
  fi
  [ "$rc" = 0 ] && ok "$label" || bad "$label" "see $TMPDIR/{build,release,asan,tsan,nc-*}.log"
}

job_rlrelax(){
  local prefix engine atomic reorder cell label rc=0 cells geometry
  IFS=- read -r prefix engine atomic reorder <<< "$1"
  label="rlrelax key order (1s read-local 1 $engine atomic $atomic reorder $reorder)"
  row_begin "$label"
  cells="owner-read owner-read-value owner-read-second own-write control-other-key mset-pair-100b mset-pairrev-100b mset-pair-4k mset-pairrev-4k mgetpair-100b mgetpair-4k same-owner-read same-owner-second same-mget same-hash"
  [ "$atomic" != 0 ] || cells="$cells f1-mget-8193 f1-mget-16k f1-mget-k160"
  if boot_fused "$CANDIDATE_BINARY" --net-io "$engine" --atomic "$atomic" --reorder "$reorder" \
      --read-local 1 \
      --key-lb 0 --client-lb 0 --flip-auto 0 --enable-debug-command yes; then
    for cell in $cells; do
      local extra=(--allow-cross-key)
      [ "$cell" != owner-read ] || extra+=(--require-cross-key 1)
      py tests/rlorder_probe.py --port "$PORT" --cell "$cell" --seconds "${GATE_RLORDER_SECONDS:-6}" \
        --require-read-local 1 "${extra[@]}" --tag "$1-$cell" --json "$TMPDIR/$cell.json" \
        >"$TMPDIR/$cell.log" 2>&1 || { rc=1; echo "FAIL $cell" >>"$TMPDIR/cells.log"; }
    done
    py tests/read_local_order.py ycsb-shape --port "$PORT" --seconds "${GATE_RLORDER_SECONDS:-6}" \
      >"$TMPDIR/ycsb-shape.log" 2>&1 || { rc=1; echo 'FAIL ycsb-shape' >>"$TMPDIR/cells.log"; }
    local torn_extra=()
    [ "$atomic" != 0 ] || torn_extra+=(--inside-shard)
    py tests/torn_mset.py 127.0.0.1 "$PORT" 6 "${torn_extra[@]}" \
      >"$TMPDIR/torn-mset.log" 2>&1 || { rc=1; echo 'FAIL torn-mset' >>"$TMPDIR/cells.log"; }
    for geometry in inside cross; do
      local writer=mset
      [ "$atomic:$geometry" != 0:cross ] || writer=exec
      py tests/tornread.py --port "$PORT" --label "$1-$geometry" --seconds 6 --read-mode getmget \
        --writer-kind "$writer" --key-geometry "$geometry" --geometry debug \
        --require-atomic "$atomic" --require-mode 1s --require-read-local 1 --require-reorder "$reorder" \
        --json "$TMPDIR/getmget-$geometry.json" >"$TMPDIR/getmget-$geometry.log" 2>&1 \
        || { rc=1; echo "FAIL getmget-$geometry" >>"$TMPDIR/cells.log"; }
    done
    py tests/hash_torn.py --port "$PORT" >"$TMPDIR/hash-torn.log" 2>&1 \
      || { rc=1; echo 'FAIL hash-torn' >>"$TMPDIR/cells.log"; }
    py tests/ryow.py 127.0.0.1 "$PORT" >"$TMPDIR/ryow.log" 2>&1 \
      || { rc=1; echo 'FAIL ryow' >>"$TMPDIR/cells.log"; }
    py tests/hash_ryow.py --port "$PORT" >"$TMPDIR/hash-ryow.log" 2>&1 \
      || { rc=1; echo 'FAIL hash-ryow' >>"$TMPDIR/cells.log"; }
    py tests/read_local_lane.py 127.0.0.1 "$PORT" >"$TMPDIR/lane.log" 2>&1 \
      || { rc=1; echo 'FAIL lane' >>"$TMPDIR/cells.log"; }
    # These batteries explicitly change atomic themselves; run them after the boot-mode probes.
    py tests/atomic_torn.py 127.0.0.1 "$PORT" >"$TMPDIR/atomic-torn.log" 2>&1 \
      || { rc=1; echo 'FAIL atomic-torn' >>"$TMPDIR/cells.log"; }
    py tests/atomic_hazards.py 127.0.0.1 "$PORT" >"$TMPDIR/atomic-hazards.log" 2>&1 \
      || { rc=1; echo 'FAIL atomic-hazards' >>"$TMPDIR/cells.log"; }
    if [ "$atomic" = 1 ]; then
      py tests/atomic_ryow.py 127.0.0.1 "$PORT" --no-rate-assertions >"$TMPDIR/atomic-ryow.log" 2>&1 \
        || { rc=1; echo 'FAIL atomic-ryow' >>"$TMPDIR/cells.log"; }
    fi
  else rc=1; fi
  stop
  [ "$rc" = 0 ] && ok "$label" || bad "$label" "see $TMPDIR/cells.log and cell logs"
}

# One aggregate unit row, twenty paper configurations, and two control rows.
# All 23 strict-order collect sites precede the quick exit.
# rl12strictfix: three aggregate rows collected before the quick-tier exit.
# The 8 December lane brief explicitly authorizes the matching EXPECT update.
job_rl12strictfix_units(){
  local label="strictfix: forced cleanup, ack and EXEC schedules (release ASAN TSAN)"
  row_begin "$label"
  if py tests/rl12strictfix.py --case units --output "$TMPDIR" --cores "$CORES"; then ok "$label"
  else bad "$label" "see $TMPDIR/result.json"; fi
}
job_rl12strictfix_negative(){
  local label="strictfix: every seeded defect fails its exact negative-control witness" ready=0
  # Build isolated mutants before timing their witnesses, as for rl12pub. The
  # consuming phase rechecks source and binary digests; no stale image can pass.
  if pausable taskset -c "$BUILD_CORES" make -C "$PWD" -f tests/rl12strictfix.mk \
       build/rl12strictfix/negative-build RL12STRICTFIX_BUILD_CORES="$BUILD_CORES" \
       RL12STRICTFIX_BUILD_JOBS="$BUILD_JOBS" >"$TMPDIR/build.log" 2>&1; then ready=1; fi
  row_begin "$label"
  if [ "$ready" = 1 ] && py tests/rl12strictfix.py --case negative --no-build --output "$TMPDIR" --cores "$CORES" \
       --build-cores "$BUILD_CORES" --jobs 24; then ok "$label"
  else bad "$label" "see $TMPDIR/result.json and negative-control build logs"; fi
}
job_rl12strictfix_live(){
  local label="strictfix: ordered publications and disconnect progress in every configuration"
  row_begin "$label"
  if py tests/rl12strictfix.py --case live --binary "$CANDIDATE_BINARY" --output "$TMPDIR" \
       --cores "$CORES" --client-cores "$LOAD_CORES" --port "$PORT"; then ok "$label"
  else bad "$label" "see $TMPDIR/result.json and cell logs"; fi
}

# STRICTORDER2 lane 1: three rows, collected before the quick exit (+3/+3).
# EXPECT_QUICK / EXPECT_FULL remain maintainer-owned.
# STRICTORDER2 plumbing brief explicitly authorizes these +2/+2 rows and the
# pending lane-1 +3/+3 count correction. Collect sites precede the quick exit.
job_strictplumb_units(){
  local label="strict plumbing: prefix, exact ring, wakes and negative-controls"
  row_begin "$label"
  if py tests/strictplumb_checks.py --output "$TMPDIR" --cores "$CORES" --build-cores "$BUILD_CORES" \
       >"$TMPDIR/campaign.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/campaign.log and result.json"; fi
}
job_strictplumb_live(){
  local label="strict plumbing: publication classes, lifetime and AOF completion"
  row_begin "$label"
  if py tests/strictplumb_live.py --binary "$CANDIDATE_BINARY" --output "$TMPDIR" \
       --cores "$CORES" --port "$PORT" >"$TMPDIR/campaign.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/campaign.log and boot logs"; fi
}
# STRICTORDER3 L2a: +1 quick / +1 full, collection precedes the quick exit.
# Maintainer owns EXPECT_QUICK / EXPECT_FULL (1424/1441 -> 1425/1442).
job_strict3gate_live(){
  local label="strict IOP: forced gate, allowed reads, M idle, EXEC, WATCH and blocking wake"
  row_begin "$label"
  if py tests/strict3gate_live.py --binary "$CANDIDATE_BINARY" --output "$TMPDIR" \
       --cores "$CORES" --port "$PORT" >"$TMPDIR/campaign.log" 2>&1 && \
     py tests/strict3gate_live.py --binary "$CANDIDATE_BINARY" --output "$TMPDIR/local" \
       --local-only --cores "$CORES" --port "$PORT" >"$TMPDIR/local.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/campaign.log and server.log"; fi
}
# STRICTORDER3 L2b: two additional rows before the quick exit (+2/+2).
# Including L2a's pending row: maintainer-owned counts become 1427/1444.
job_strict3mget_units(){
  local label="strict multikey: forced schedules, sanitizers, model and negative-controls"
  row_begin "$label"
  if py tests/strict3mget_forced.py --output "$TMPDIR" --cores "$CORES" \
       --build-cores "$BUILD_CORES" --negative --model >"$TMPDIR/campaign.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/campaign.log and result.json"; fi
}
job_strict3mget_live(){
  local label="strict multikey: one instant, current M, atomic groups and blocking XREAD"
  row_begin "$label"
  if py tests/strict3mget_live.py --binary "$CANDIDATE_BINARY" --output "$TMPDIR" \
       --cores "$CORES" --port "$PORT" >"$TMPDIR/campaign.log" 2>&1 && \
     py tests/strict3mget_live.py --binary "$CANDIDATE_BINARY" --output "$TMPDIR/local" \
       --read-local 1 --reorder 1 --cores "$CORES" --port "$PORT" >"$TMPDIR/local.log" 2>&1 && \
     py tests/strict3mget_live.py --binary "$CANDIDATE_BINARY" --output "$TMPDIR/versioned" \
       --versioned-allow-only --cores "$CORES" --port "$PORT" >"$TMPDIR/versioned.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/campaign.log and server.log"; fi
}
# STRICTORDER3 L3 (strict3live): nine rows before the quick exit (+9/+9). The lane brief
# authorizes the EXPECT update, including L2a's +1 and L2b's +2 pending rows.
job_strict3live_liveness(){
  local label="strict liveness: chains, key-LB, AOF, pause, scripts, kills, M hold, shutdown, multikey (idle + loaded)"
  row_begin "$label"
  # Idle rows keep the 100 ms stall bound. Loaded rows (one busy process per server core)
  # require completion and bound stalls at 500 ms; the lane report records the observed
  # worst loaded stalls, which exceed 100 ms in two rows. The eleven rows are named: the
  # idle-server chain (strict5adopt) is its own gate row, job_strict5poll_idle_chain.
  if py tests/strict3live_liveness.py --binary "$CANDIDATE_BINARY" --output "$TMPDIR" \
       --cores "$CORES" --client-cores "$LOAD_CORES" --port "$PORT" --load both \
       --rows chains64 --rows mset-del-chains --rows keylb-moves --rows aof-rewrite \
       --rows appendfsync-always --rows client-pause --rows busy-script --rows kill-storms \
       --rows m-hold-1s --rows shutdown-gated --rows multikey-hot-writer \
       --load-stall-ms "${GATE_STRICT3LIVE_LOAD_STALL_MS:-500}" >"$TMPDIR/campaign.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/campaign.log and $TMPDIR/result.json"; fi
}
job_strict3live_litmus(){
  local prefix kind rl ro net label
  IFS=- read -r prefix kind rl ro net <<< "$1"
  label="strict live litmus $rl $ro $net: every FORBID row zero, controls and allowed outcomes armed"
  row_begin "$label"
  if py tests/strict3live_litmus.py --cell --gate --binary "$CANDIDATE_BINARY" --output "$TMPDIR" \
       --cores "$CORES" --client-cores "$LOAD_CORES" --port "$PORT" \
       --read-local "${rl#rl}" --reorder "${ro#ro}" --net "$net" \
       --iterations "${GATE_STRICT3LIVE_ITERATIONS:-20000}" --cap 4 --control-cap 10 --allow-cap 10 \
       --burst 2 >"$TMPDIR/campaign.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/campaign.log and $TMPDIR/result.json"; fi
}
# strict4val (9 Dec 2026): the strict4gate, strict4mk and strict4fix lanes' tests, six rows collected
# before the quick exit (+6/+6). The strict4val brief authorizes EXPECT 1436/1453 -> 1442/1459,
# equal to tests/gateplan.py --json row_inventory. The forced rows run the strictplumb owner fixtures
# that strictplumb_units builds (release, ASAN/UBSAN, TSAN under setarch -R), then their seeded-defect
# negative-controls (each must fail with its exact witness). No server boots in the forced rows.
job_strict4gate_forced(){
  local label="strict4gate forced: gate fast path, R6 followers, deferral, unrung busy owner, multi-owner polls, chain table and F8 (release ASAN TSAN) and its negative-control"
  row_begin "$label"
  # negative-control: the strict3fix_negative.py image TOMO_STRICT4GATE_NC_UNCLASSIFIED (a write
  # published without NB classification) must abort the drain's retirement check.
  if py tests/strict4gate_forced.py --output "$TMPDIR/forced" --cores "$CORES" \
       --build-cores "$BUILD_CORES" --skip-build >"$TMPDIR/forced.log" 2>&1 && \
     py tests/strict3fix_negative.py --output "$TMPDIR/negative" --cores "$CORES" \
       --build-cores "$BUILD_CORES" --control unclassified >"$TMPDIR/negative.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/forced.log, $TMPDIR/negative.log and their result.json"; fi
}
job_strict4mk_forced(){
  local label="strict4mk forced: precise multi-key validation schedules (release ASAN TSAN) and five negative-controls"
  row_begin "$label"
  # The five negative-controls are whole release fixture trees under build/strict4mk/nc (FlatStore
  # marks are inline in every object); make rebuilds them only when their sources change.
  if py tests/strict4mk_forced.py --output "$TMPDIR" --cores "$CORES" --build-cores "$BUILD_CORES" \
       --negative --build-nc >"$TMPDIR/campaign.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/campaign.log, result.json and negative-control-*.build.log"; fi
}
job_strict4fix_forced(){
  local label="strict4fix forced: hold-released frames re-admitted ahead of cut-pool refills (release ASAN TSAN) and the CUT_GATE negative-control"
  row_begin "$label"
  if py tests/strict4fix_forced.py --output "$TMPDIR/forced" --cores "$CORES" \
       --build-cores "$BUILD_CORES" --skip-build >"$TMPDIR/forced.log" 2>&1 && \
     py tests/strict4fix_forced.py --output "$TMPDIR/negative" --cores "$CORES" \
       --build-cores "$BUILD_CORES" --negative >"$TMPDIR/negative.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/forced.log, $TMPDIR/negative.log and their result.json"; fi
}
# The key-scoped hold witness boots the strict engine of each flavor twice (read-local/reorder 00 and
# 11). Release uses the candidate; ASAN/UBSAN and TSAN build their one executable (both engines,
# --strict-order 1 selects strict in-process) first, outside the row (a timed hidden build
# dependency on the slot's build cores), under the same lock as the ASAN build and racefix TSAN rows.
# Every flavor runs under setarch -R (required by TSAN); sanitizer reports are fatal.
job_strict4mk_hold(){
  local prefix flavor binary label rc=0 cell
  IFS=- read -r prefix flavor <<< "$1"
  binary=$CANDIDATE_BINARY
  if [ "$flavor" != release ]; then
    binary="$PWD/build/$flavor/tomokv"
    pausable taskset -c "$BUILD_CORES" flock "$PWD/build/.make-$flavor.lock" make -C "$PWD" -j"$BUILD_JOBS" "$flavor" \
        >"$TMPDIR/build.log" 2>&1 || rc=1
  fi
  label="strict4mk key-scoped hold: younger other-key write runs, same-key write held ($flavor, read-local/reorder 00 and 11)"
  row_begin "$label"
  if [ "$rc" = 0 ]; then
    for cell in 00 11; do
      quiet_wait
      ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
        TSAN_OPTIONS=halt_on_error=1:exitcode=66 setarch x86_64 -R \
        python3 tests/strict4mk_hold_live.py --binary "$binary" --output "$TMPDIR/$cell" \
        --cores "$CORES" --port "$PORT" --read-local "${cell:0:1}" --reorder "${cell:1:1}" \
        >"$TMPDIR/$cell.log" 2>&1 || rc=1
    done
  fi
  if [ "$rc" = 0 ]; then ok "$label"
  else bad "$label" "see $TMPDIR/build.log, $TMPDIR/00.log, $TMPDIR/11.log and */result.json"; fi
}
# strict5adopt (10 Dec 2026): the polling write gate is the only strict gate. Two rows collected
# before the quick exit (+2/+2); the strict5adopt brief authorizes EXPECT 1442/1459 -> 1444/1461,
# equal to tests/gateplan.py --json row_inventory.
# strict5poll_forced: tests/strict5poll_forced.py on the release, ASAN/UBSAN and TSAN (setarch -R)
# owner fixtures that strictplumb_units builds (no server boots), then both seeded-defect
# negative-control trees: TOMO_STRICT5POLL_NC_EARLY_RELEASE must fail its MP and 2+2W witnesses
# and TOMO_STRICT5POLL_NC_NO_SLEEP_REGISTER its 1 s liveness witness.
job_strict5poll_forced(){
  local label="strict5poll forced: head-only poll, chain order, sorted insertion, hold walk, sleep rule and late progress (release ASAN TSAN) and two negative-controls"
  row_begin "$label"
  if py tests/strict5poll_forced.py --output "$TMPDIR/forced" --cores "$CORES" \
       --build-cores "$BUILD_CORES" --skip-build >"$TMPDIR/forced.log" 2>&1 && \
     py tests/strict5poll_forced.py --output "$TMPDIR/negative" --cores "$CORES" \
       --build-cores "$BUILD_CORES" --negative >"$TMPDIR/negative.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/forced.log, $TMPDIR/negative.log and their result.json"; fi
}
# The idle-server chain (tests/strict3live_liveness.py row idle-chain, idle only: the row pauses
# its prober so every owner sleeps between rounds): one connection pipelines 64 writes across
# every owner, alternating plain and slow-head rounds; each hop needs a sleeping owner woken. A
# missed ring costs the 50 ms park timeout, above the row's 20 ms per-write bound.
job_strict5poll_idle_chain(){
  local label="strict liveness: idle-server chain, 64 cross-owner writes wake sleeping owners (20 ms per write)"
  row_begin "$label"
  if py tests/strict3live_liveness.py --binary "$CANDIDATE_BINARY" --output "$TMPDIR" \
       --cores "$CORES" --client-cores "$LOAD_CORES" --port "$PORT" --rows idle-chain --load off \
       >"$TMPDIR/campaign.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/campaign.log and $TMPDIR/result.json"; fi
}
# strict6single: one executable. The build contract (no strict executable; the engine's objects,
# namespaces and budgets; default compile commands identical to the two-executable build) and the
# in-process selection (sources, refusals, one process, INFO tomokv_engine, exact argv).
job_strictv_boot(){
  local label="strict engine: in-process selection, build contract, source precedence and atomic refusals"
  row_begin "$label"
  if py tests/strict_build_contract.py --output "$TMPDIR/build-contract.json" \
       --cores "$BUILD_CORES" >"$TMPDIR/build-contract.log" 2>&1 && \
     py tests/strict_boot.py --binary "$CANDIDATE_BINARY" --output "$TMPDIR" \
       --cores "$CORES" --port "$PORT" >"$TMPDIR/campaign.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/campaign.log and boot logs"; fi
}
# strict6single: the default side of the one executable against frozen 879648e615 (I-1) and against
# the two-executable default build of a6e0ed4802 (every differing function listed; only the boot
# selection may differ), each with a binary negative-control; I-3 wire; I-2 layouts, I-4 placement.
job_strictv_identity(){
  # splitout: split mode and FLIP left the default build, so the default no longer matches the
  # frozen 879648e615 reference by design. I-1 is replaced by the function diff against the
  # pre-split default (strictv 504a9967e1): every differing function is listed; split/FLIP code
  # left outside the shared, documented set or in the strict engine fails, and a binary
  # negative-control must be detected. I-2 (sizes, member offsets, I-4 symbol placement) and I-3
  # (COMMAND wire, INFO schema with the removed fields listed, CONFIG) stay checks.
  local label="strict default: function diff to the pre-split default 504a9967e1 (every changed function listed), negative-control; I-2 layouts, I-3 wire and INFO" ready=0
  local pre="$PWD/build/splitout-pre/source/build/tomokv"
  # The reference compilation is outside the row watchdog, on the leased build cores.
  if py tests/splitout_identity.py --post "$CANDIDATE_BINARY" --output "$TMPDIR/functions" \
       --cores "$BUILD_CORES" --jobs 24 --build-only >"$TMPDIR/build.log" 2>&1; then ready=1; fi
  row_begin "$label"
  if [ "$ready" = 1 ] && \
     py tests/splitout_identity.py --pre "$pre" --post "$CANDIDATE_BINARY" --split "$SPLIT_BINARY" \
       --output "$TMPDIR/functions" --cores "$BUILD_CORES" >"$TMPDIR/functions.log" 2>&1 && \
     py tests/splitout_layout.py --pre "$pre" --post "$CANDIDATE_BINARY" --output "$TMPDIR/offsets" \
       >"$TMPDIR/offsets.log" 2>&1 && \
     py tests/splitout_wire_identity.py --pre "$pre" --post "$CANDIDATE_BINARY" --post-split "$SPLIT_BINARY" \
       --output "$TMPDIR/wire" --cores "$CORES" --port "$PORT" >"$TMPDIR/wire.log" 2>&1 && \
     py tests/strict3gate_identity.py --binary "$CANDIDATE_BINARY" --output "$TMPDIR/layouts" \
       --reference "$PWD/build/splitout-pre/source" --cores "$BUILD_CORES" >"$TMPDIR/i2-i4.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/{functions,offsets,wire,i2-i4,build}.log"; fi
}
job_strictv_plumbing(){
  local label="strict visibility plumbing: eight-worker assertion smoke" ready=0
  if pausable taskset -c "$BUILD_CORES" make -C "$PWD" build/strict-plumbing-bench \
       >"$TMPDIR/build.log" 2>&1; then ready=1; fi
  row_begin "$label"
  if [ "$ready" = 1 ] && py tests/strict_plumbing_smoke.py --binary "$PWD/build/strict-plumbing-bench" \
       --output "$TMPDIR" --cpus "$CORES" --reader-cpus "$LOAD_CORES" --build-cores "$BUILD_CORES" \
       >"$TMPDIR/smoke.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/{build,smoke}.log"; fi
}

job_strictorder_units(){
  local label="strict session order: forced production schedules (release ASAN TSAN)" rc=0 flavor binary
  row_begin "$label"
  pausable taskset -c "$BUILD_CORES" make -j24 build/strictorder-unit \
      build/core-concurrency-mdbqsbr-asan build/core-concurrency-mdbqsbr-tsan \
      >"$TMPDIR/build.log" 2>&1 || rc=1
  if [ "$rc" = 0 ]; then
    for flavor in release asan tsan; do
      case "$flavor" in
        release) binary=build/strictorder-unit;;
        asan) binary=build/core-concurrency-mdbqsbr-asan;;
        tsan) binary=build/core-concurrency-mdbqsbr-tsan;;
      esac
      if [ "$flavor" = tsan ]; then
        ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 TSAN_OPTIONS=halt_on_error=1:exitcode=66 \
          setarch x86_64 -R taskset -c "$CORES" "$binary" strictorder >"$TMPDIR/$flavor.log" 2>&1 || rc=1
      else
        ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
          taskset -c "$CORES" "$binary" strictorder >"$TMPDIR/$flavor.log" 2>&1 || rc=1
      fi
      [ "$(grep -c '^ARMED strictorder ' "$TMPDIR/$flavor.log")" = 180 ] || rc=1
    done
  fi
  [ "$rc" = 0 ] && ok "$label" || bad "$label" "see $TMPDIR/{build,release,asan,tsan}.log"
}
job_rl12_torn_shapes(){
  local label="torn-read shape oracle: reply-wait ordering and IOP pipelined reads"
  row_begin "$label"
  if py tests/tornread_shape_test.py >"$TMPDIR/oracle.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/oracle.log"; fi
}

job_rl12_broad(){
  local label="broad routes: whole-connection conflicts in every valid mode" publication_controls_ready=0
  # rl12broad/pub extend this existing pre-quick row: DQ=DF=0; EXPECT remains unchanged.
  # Full-source negative-control builds belong outside the correctness watchdog,
  # like rlhash_units' builds. The timed row refuses any stale/missing image.
  if pausable taskset -c "$BUILD_CORES" make -C "$PWD" -f tests/rl12pub.mk \
      build/rl12pub/negative-build RL12PUB_BUILD_CORES="$BUILD_CORES" \
      RL12PUB_OUTPUT="$TMPDIR/publication-negative-build" \
      >"$TMPDIR/publication-negative-build.log" 2>&1; then publication_controls_ready=1; fi
  # splitout: the split tree's strictorder-unit runs the 2s SWAPDB broad schedules (tests/rl12_units.py).
  pausable taskset -c "$BUILD_CORES" tools/split_units.sh build-local -j"$BUILD_JOBS" build/strictorder-unit \
      >"$TMPDIR/split-unit-build.log" 2>&1 || publication_controls_ready=0
  row_begin "$label"
  if [ "$publication_controls_ready" = 1 ] &&
     py tests/rl12_units.py --case broad --output "$TMPDIR/forced" --cores "$CORES" --build-cores "$BUILD_CORES" >"$TMPDIR/forced.log" 2>&1 &&
     py tests/rl12_units.py --case broad2 --output "$TMPDIR/pipelines" --cores "$CORES" --build-cores "$BUILD_CORES" >"$TMPDIR/pipelines.log" 2>&1 &&
     py tests/rl12pub.py --output "$TMPDIR/publications" --cores "$CORES" >"$TMPDIR/publications.log" 2>&1 &&
     py tests/rl12pub_controls.py --no-build --output "$TMPDIR/publication-negative-controls" --cores "$BUILD_CORES" --test-cores "$CORES" >"$TMPDIR/publication-negative-controls.log" 2>&1 &&
     py tests/rl12pub_busy_timeout.py --output "$TMPDIR/publication-busy-timeout" --build-cores "$BUILD_CORES" --cores "$CORES" >"$TMPDIR/publication-busy-timeout.log" 2>&1 &&
     py tests/rl12_matrix.py --case broad --binary "$CANDIDATE_BINARY" --output "$TMPDIR" --port "$PORT" --cores "$CORES" --client-cores "$LOAD_CORES" >"$TMPDIR/campaign.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/campaign.log and per-cell logs"; fi
}

job_rl12_observe(){
  local label="read-local MONITOR and TRACKING: strings and hash views in both order modes"
  row_begin "$label"
  if py tests/rl12_matrix.py --case observe --binary "$CANDIDATE_BINARY" --output "$TMPDIR" --port "$PORT" --cores "$CORES" --client-cores "$LOAD_CORES" >"$TMPDIR/campaign.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/campaign.log and per-cell logs"; fi
}

job_rl12_multidb(){
  local label="read-local databases: SELECT MOVE SWAPDB preserve live hash views"
  row_begin "$label"
  if py tests/rl12_matrix.py --case multidb --binary "$CANDIDATE_BINARY" --output "$TMPDIR" --port "$PORT" --cores "$CORES" --client-cores "$LOAD_CORES" >"$TMPDIR/campaign.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/campaign.log and per-cell logs"; fi
}

job_rl12_partial(){
  local label="read-local partial demotion: cleared suffix refusal and tombstones"
  row_begin "$label"
  if py tests/rl12_units.py --case partial --output "$TMPDIR" --cores "$CORES" --build-cores "$BUILD_CORES" >"$TMPDIR/campaign.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/campaign.log and per-cell logs"; fi
}

job_rl12_sensitivity(){
  local label="live same-key cells kill ordering negative-control in every relaxed configuration"
  row_begin "$label"
  if py tests/rl12_sensitivity.py --binary "$CANDIDATE_BINARY" --output "$TMPDIR" --port "$PORT" --cores "$CORES" --client-cores "$LOAD_CORES" --build-cores "$BUILD_CORES" >"$TMPDIR/campaign.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/campaign.log and per-cell logs"; fi
}

job_rl12_identity(){
  local label="public 1.1.7 read-local-zero COMMAND CONFIG and INFO identity"
  row_begin "$label"
  if py tests/rl12_identity.py --binary "$CANDIDATE_BINARY" --output "$TMPDIR" --port "$PORT" --cores "$CORES" >"$TMPDIR/campaign.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/campaign.log and per-cell logs"; fi
}

job_rl12_migration(){
  local label="key-LB migration with live hash views in both order modes"
  row_begin "$label"
  if py tests/rl12_matrix.py --case migration --binary "$CANDIDATE_BINARY" --output "$TMPDIR" --port "$PORT" --cores "$CORES" --client-cores "$LOAD_CORES" >"$TMPDIR/campaign.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/campaign.log and per-cell logs"; fi
}

job_rl12_flip(){
  local label="2s FLIP with parked hash reads in both order modes"
  row_begin "$label"
  if py tests/rl12_matrix.py --case flip --binary "$CANDIDATE_BINARY" --output "$TMPDIR" --port "$PORT" --cores "$CORES" --client-cores "$LOAD_CORES" >"$TMPDIR/campaign.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/campaign.log and per-cell logs"; fi
}

job_rl12_ack(){
  local label="strict acknowledgements: visibility hold and out-of-band third-party reads"
  row_begin "$label"
  if py tests/rl12_ack.py --binary "$CANDIDATE_BINARY" --output "$TMPDIR" \
      --cores "$CORES" --client-cores "$LOAD_CORES" --build-cores "$BUILD_CORES" --port "$PORT" \
      >"$TMPDIR/campaign.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/campaign.log and candidate/negative-control logs"; fi
}

job_strictorder(){
  local label="strict session order ${1#strictorder-}: probes or required boot refusal"
  row_begin "$label"
  if py tests/strict_order_lane.py --binary "$CANDIDATE_BINARY" --config "${1#strictorder-}" \
      --output "$TMPDIR" --port "$PORT" --cores "$CORES" --client-cores "$LOAD_CORES" \
      --seconds "${GATE_STRICTORDER_SECONDS:-3}" >"$TMPDIR/campaign.log" 2>&1; then
    ok "$label"
  else bad "$label" "see $TMPDIR/campaign.log and configuration logs"; fi
}
job_strictorder_control(){
  local label="strict session order zero: sensitive controls in all twenty configurations" rc=0
  row_begin "$label"
  if py tests/strict_order_lane.py --binary "$CANDIDATE_BINARY" --control \
      --output "$TMPDIR" --port "$PORT" --cores "$CORES" --client-cores "$LOAD_CORES" \
      --seconds "${GATE_STRICTORDER_SECONDS:-3}" --skew "${GATE_STRICTORDER_SKEW:-4}" \
      >"$TMPDIR/campaign.log" 2>&1; then :; else rc=1; fi
  if [ -n "${GATE_STRICTORDER_PRE:-}" ]; then
    py tests/strict_order_wire_identity.py --pre "$GATE_STRICTORDER_PRE" --post "$CANDIDATE_BINARY" \
      --output "$TMPDIR/identity" --port "$PORT" --cores "$CORES" \
      >"$TMPDIR/identity.log" 2>&1 || rc=1
  fi
  [ "$rc" = 0 ] && ok "$label" || bad "$label" "see $TMPDIR/campaign.log and identity.log; NOT-SENSITIVE is not a pass"
}
job_strictorder_nc(){
  local label="strict IOP negative-controls: eight defects fail their armed witness"
  row_begin "$label"
  if py tests/strict3gate_controls.py --output "$TMPDIR" --cores "$CORES" \
      --build-cores "$BUILD_CORES" \
      >"$TMPDIR/campaign.log" 2>&1; then
    ok "$label"
  else bad "$label" "see $TMPDIR/campaign.log and control logs"; fi
}

job_rlorder_units(){
  local label="read-local read order of one connection: owner-routed, own-write, demoted and older-lane reads (ASAN+TSAN)"
  row_begin "$label"
  if unit_ready core-concurrency-unit && \
      ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
      taskset -c "$CORES" ./build/core-concurrency-unit rlorder \
          >"$TMPDIR/rlorder.log" 2>&1 && \
      [ "$(grep -c '^ARMED rlorder ' "$TMPDIR/rlorder.log")" = 30 ] && \
      tsan_unit "$CORE_TSAN" core-concurrency-tsan \
          'PASS core concurrency rlorder (state assertions fired)' rlorder && \
      [ "$(grep -c '^ARMED rlorder ' \
          "$TMPDIR/tsan-core-concurrency-tsan-rlorder.log")" = 30 ]; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/rlorder.log and $TMPDIR/tsan-core-concurrency-tsan-rlorder.log"
  fi
}

# rlxshard: the paper reviewer's forced schedule. One connection queues GET F; GET S (keys on two
# shards with two owners), one atomic cross-shard MSET {x, y} from another client is driven phase by
# phase (each part on its owner, the group decision, the per-shard cleanup early or late), the older
# GET is served by the local lane and the younger one by its owner; plain and reordered parsers
# with read-local 1 and the owner path with read-local 0, both key orders, every writer schedule,
# the four cleanup timings, the read hold absent or present at the first read, the reader's QSBR
# publication pinned or rotating. These atomic-cut schedules retain their existing stronger
# no-new-then-predecessor assertion and witnessed owner window; general cross-key relaxation
# is tested by rlrelax. Native ASAN/UBSAN and TSAN; 1840 variants, one ARMED line each. DQ=+1, DF=+1.
job_rlxshard_units(){
  local label="read-local forced cross-shard schedule: older lane GET, younger owner GET vs one atomic MSET (ASAN+TSAN)"
  row_begin "$label"
  if unit_ready core-concurrency-unit && \
      ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
      taskset -c "$CORES" ./build/core-concurrency-unit rlxshard \
          >"$TMPDIR/rlxshard.log" 2>&1 && \
      [ "$(grep -c '^ARMED rlxshard ' "$TMPDIR/rlxshard.log")" = 1840 ] && \
      tsan_unit "$CORE_TSAN" core-concurrency-tsan \
          'PASS core concurrency rlxshard (state assertions fired)' rlxshard && \
      [ "$(grep -c '^ARMED rlxshard ' \
          "$TMPDIR/tsan-core-concurrency-tsan-rlxshard.log")" = 1840 ]; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/rlxshard.log and $TMPDIR/tsan-core-concurrency-tsan-rlxshard.log"
  fi
}

# rlorder live: tests/rlorder_probe.py cells on a fused read-local boot of every mode in which
# local reads exist (io_uring and epoll, atomic 0 and 1, reorder 0 and 1). Each cell: 32 writers and
# 32 readers on groups whose keys share one shard, values stamped per group; any read that observes
# an older state of the same key, or a torn value, fails the row; a cell that
# checked too little or served nothing locally fails it as vacuous. The F1 cells (a single-shard
# MSET above the IO prebuild cutoff against local MGET) run at atomic 0, where they could fail.
# One row per boot: 8 rows. DQ=+8, DF=+8.
job_rlorder(){
  local prefix engine atomic reorder cell label rc=0 cells
  IFS=- read -r prefix engine atomic reorder <<< "$1"
  label="rlorder read order (1s read-local 1 $engine atomic $atomic reorder $reorder)"
  row_begin "$label"
  cells="mset-pair-4k mset-pairrev-4k mset-pair-100b mset-pairrev-100b owner-read owner-read-value owner-read-second own-write control-other-key"
  [ "$atomic" != 0 ] || cells="$cells f1-mget-8193 f1-mget-16k f1-mget-k160"
  if boot_fused "$CANDIDATE_BINARY" --net-io "$engine" --atomic "$atomic" --reorder "$reorder" \
      --read-local 1 --key-lb 0 --client-lb 0 --flip-auto 0 --enable-debug-command yes; then
    for cell in $cells; do
      py tests/rlorder_probe.py --port "$PORT" --cell "$cell" --seconds "${GATE_RLORDER_SECONDS:-6}" \
        --require-read-local 1 --allow-cross-key --tag "$1-$cell" --json "$TMPDIR/$cell.json" \
        >"$TMPDIR/$cell.log" 2>&1 || { rc=1; echo "rlorder cell $cell FAILED" >>"$TMPDIR/cells.log"; }
    done
  else
    rc=1
  fi
  stop
  [ "$rc" = 0 ] && ok "$label" || bad "$label" "see $TMPDIR/cells.log, $TMPDIR/*.log and $SRVLOG"
}

job_core_units(){
# SURVIVING core concurrency regressions. Seven rows, all ABOVE the quick-tier exit.
# Each selection asserts its hazardous state; ASAN/UBSAN and bounded interleaving hooks
# make a broken mechanism fail. The fixture starts no server and opens no listener.
CORE_UNIT_READY=0
unit_ready core-concurrency-unit && CORE_UNIT_READY=1
for core_row in watch lifetime drain route snapshot config notify; do
  row_begin "core concurrency $core_row"
  quiet_wait
  if [ "$CORE_UNIT_READY" = 1 ] && \
      ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
      taskset -c "$CORES" ./build/core-concurrency-unit "$core_row" \
          >"$TMPDIR/gate-core-$core_row.txt" 2>&1 && \
      { [ "$core_row" != lifetime ] || (
          ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 \
          taskset -c "$CORES" ./build/core-concurrency-unit slowlog-completion-negative \
              >"$TMPDIR/slowlog-completion-negative.txt" 2>&1
          [ "$?" = 1 ] && grep -Fxq \
              'FAIL core concurrency: slowlog threshold decision and identity capture precede Done' \
              "$TMPDIR/slowlog-completion-negative.txt"
        ); } && \
      tsan_unit "$CORE_TSAN" core-concurrency-tsan \
          "PASS core concurrency $core_row (state assertions fired)" "$core_row"; then
    ok "core concurrency $core_row"
  else
    bad "core concurrency $core_row" "see $TMPDIR/gate-core-$core_row.txt, $TMPDIR/tsan-core-concurrency-tsan-$core_row.log, and $RUN_DIR/jobs/production_units/build.log and $RUN_DIR/jobs/core_tsan_build/build.log"
  fi
done
# Two topology witnesses, collected with core_units BEFORE the quick-tier exit.
# Each mode runs its own forced-window, retry-restored and missing-window controls.
for mode in 1s; do
  row_begin "read-local topology demotion ($mode)"
  if unit_ready rltopo-unit && \
      ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
      taskset -c "$CORES" ./build/rltopo-unit "$mode" \
          >"$TMPDIR/gate-rltopo-$mode.txt" 2>&1 && \
      grep -Fxq "PASS rltopo $mode (demotions, zero retries, negative controls, arm transients)" \
          "$TMPDIR/gate-rltopo-$mode.txt"; then
    ok "read-local topology demotion ($mode)"
  else
    bad "read-local topology demotion ($mode)" "see $TMPDIR/gate-rltopo-$mode.txt and $RUN_DIR/jobs/production_units/build.log"
  fi
done
}

job_wb_rule_units(){
  local group label
  for group in policy phase stages split-phase; do
    label="writeback c12 $group witnesses + negative controls"
    row_begin "$label"
    if unit_ready wb-rule-units && taskset -c "$CORES" python3 tests/wb_rule_checks.py check "$group" \
        >"$TMPDIR/wb-rule-$group.log" 2>&1; then
      ok "$label"
    else
      bad "$label" "see $TMPDIR/wb-rule-$group.log and $RUN_DIR/jobs/production_units/build.log"
    fi
  done
}

job_wbland_units(){
  local group label
  for group in clauses paths; do
    label="writeback policy $group witnesses + negative controls"
    row_begin "$label"
    if unit_ready wbland-units && taskset -c "$CORES" python3 tests/wbland_checks.py check "$group" \
        >"$TMPDIR/wbland-$group.log" 2>&1; then
      ok "$label"
    else
      bad "$label" "see $TMPDIR/wbland-$group.log and $RUN_DIR/jobs/production_units/build.log"
    fi
  done
}

job_reorder_sync(){
  local label='R7 generated envelope parity'
  row_begin "$label"
  py tests/r7shadow_sync.py >"$TMPDIR/sync.log" 2>&1 \
      && py tests/r7shadow_sync_test.py >>"$TMPDIR/sync.log" 2>&1 \
      && py tests/source_tokens_test.py >>"$TMPDIR/sync.log" 2>&1 \
      && py tests/lottery_build_test.py >>"$TMPDIR/sync.log" 2>&1 \
      && py tests/lottery_windows_test.py >>"$TMPDIR/sync.log" 2>&1 \
      && py tests/lottery_evidence_test.py >>"$TMPDIR/sync.log" 2>&1 \
      && py tests/lottery_runner_test.py >>"$TMPDIR/sync.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/sync.log"
}
job_reorder_engagement(){
  local label='R7 production engagement (both database runtimes)'
  row_begin "$label"
  if unit_ready reorder-engagement-unit && unit_ready reorder-engagement-unit-db0 &&
      taskset -c "$CORES" python3 tests/reorder_receipt.py build/reorder-engagement-unit "$TMPDIR/multi" \
          --engagement >"$TMPDIR/engagement.log" 2>&1 &&
      taskset -c "$CORES" python3 tests/reorder_receipt.py build/reorder-engagement-unit-db0 "$TMPDIR/db0" \
          --engagement >>"$TMPDIR/engagement.log" 2>&1; then
    ok "$label"
  else bad "$label" "see $TMPDIR/engagement.log and production_units/build.log"; fi
}
job_reorder_identity(){
  local label='R7 FIFO twin off-path identity + negative controls'
  row_begin "$label"
  py tests/reorder_receipt.py "$CANDIDATE_BINARY" "$TMPDIR/receipt" >"$TMPDIR/receipt.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/receipt.log"
}
iofix_legs(){
  local feature=$1 label=$2 mode engine failed=0
  for mode in 2s 1s; do for engine in uring epoll; do
    py "tests/iofix_${feature}.py" --binary "$CANDIDATE_BINARY" --port "$PORT" \
        --cores "$CORES" --ratio "$GATE_RATIO" --mode "$mode" --net-io "$engine" \
        --output "$TMPDIR/$feature-$mode-$engine" \
        >"$TMPDIR/$feature-$mode-$engine.log" 2>&1 || failed=1
  done; done
  [ "$failed" = 0 ] && ok "$label" || bad "$label" "see $TMPDIR/$feature-*.log"
}

job_inline_quoted(){
  local mode engine boot_fn failed
  for mode in 1s 2s; do for engine in epoll uring; do
    row_begin "inline quoted argument decoding ($mode, $engine)"
    failed=0
    boot_fn=boot; [ "$mode" != 1s ] || boot_fn=boot_fused
    if "$boot_fn" "$CANDIDATE_BINARY" --net-io "$engine"; then
      py tests/inline_quoted.py 127.0.0.1 "$PORT" >"$TMPDIR/$mode-$engine.log" 2>&1 || failed=1
    else failed=1; fi
    stop
    [ "$failed" = 0 ] && ok "inline quoted argument decoding ($mode, $engine)" \
        || bad "inline quoted argument decoding ($mode, $engine)" "see $TMPDIR/$mode-$engine.log"
  done; done
}


# One row before quick exit: fused FIFO/reorder and split FIFO, both engines.
# EXPECT_QUICK/FULL remain maintainer-owned (+1/+1).
job_passrot(){
  local label='passrot capped parse fairness (1s FIFO/reorder, 2s FIFO; uring/epoll)'
  local mode engine reorder failed=0
  row_begin "$label"
  taskset -c "$CORES" g++ -std=c++20 -O2 -I. tests/passrot_unit.cc -o "$TMPDIR/passrot-unit" \
      >"$TMPDIR/unit-build.log" 2>&1 &&
      taskset -c "$CORES" "$TMPDIR/passrot-unit" >"$TMPDIR/unit.log" 2>&1 || failed=1
  if [ -x "$TMPDIR/passrot-unit" ]; then
    taskset -c "$CORES" "$TMPDIR/passrot-unit" --old >"$TMPDIR/old-control.log" 2>&1
    [ "$?" = 1 ] && grep -q 'pending connection exceeded a complete budget rotation' \
        "$TMPDIR/old-control.log" || failed=1
  fi
  for mode in 1s 2s; do for engine in uring epoll; do
    for reorder in 0 1; do
      [ "$mode:$reorder" != 2s:1 ] || continue
      py tests/passrot.py --binary "$CANDIDATE_BINARY" --port "$PORT" \
          --cores "$CORES" --ratio "$GATE_RATIO" --mode "$mode" --net-io "$engine" \
          --reorder "$reorder" --output "$TMPDIR/$mode-$engine-r$reorder" \
          >"$TMPDIR/$mode-$engine-r$reorder.log" 2>&1 || failed=1
    done
  done; done
  [ "$failed" = 0 ] && ok "$label" || bad "$label" "see $TMPDIR/*.log"
}

job_iofix_deferred(){
  row_begin "iofix WB4.1 deferred IO parks"
  iofix_legs deferred "iofix WB4.1 deferred IO parks"
}

job_iofix_hz(){
  row_begin "iofix IO4.9 Redis hz cron"
  iofix_legs hz "iofix IO4.9 Redis hz cron"
}

job_iofix_sleep(){
  row_begin "iofix IO4.10 global DEBUG SLEEP"
  iofix_legs sleep "iofix IO4.10 global DEBUG SLEEP"
}

job_iofix_signal(){
  row_begin "iofix IO4.17 immediate signal shutdown"
  iofix_legs signal "iofix IO4.17 immediate signal shutdown"
}

job_wb_policy(){
  local label='writeback policies 0/1: 22 standard fixtures'
  local mode policy boot_fn rc=0
  # One scored row owns four boots and compares independent policy lifetimes.
  row_begin "$label"
  unit_ready wbland-units && py tests/wb_policy.py --traces >"$TMPDIR/traces.log" 2>&1 || rc=1
  for mode in 1s 2s; do
    boot_fn=boot; [ "$mode" != 1s ] || boot_fn=boot_fused
    for policy in 1 0; do
      local compare=()
      [ "$policy" != 0 ] || compare=(--compare "$TMPDIR/$mode-1.json")
      if "$boot_fn" "$CANDIDATE_BINARY" --wb-policy "$policy" --enable-debug-command yes &&
          py tests/wb_policy.py --port "$PORT" --policy "$policy" --output "$TMPDIR/$mode-$policy.json" \
              "${compare[@]}" >"$TMPDIR/$mode-$policy.log" 2>&1; then :; else rc=1; fi
      stop
    done
  done
  [ "$rc" = 0 ] && ok "$label" || bad "$label" "see $TMPDIR/*.log"
}
job_netio(){
  local mode=$1 boot_fn=boot engine rc=0 label="epoll directed correctness ($1)"
  [ "$mode" != 1s ] || boot_fn=boot_fused
  row_begin "$label"
  for engine in uring epoll; do
    if "$boot_fn" "$CANDIDATE_BINARY" --net-io "$engine" &&
        py tests/netio.py 127.0.0.1 "$PORT" "$engine" --coalesced-eof >"$TMPDIR/$engine.log" 2>&1; then :; else rc=1; fi
    stop
  done
  [ "$rc" = 0 ] && ok "$label" || bad "$label" "see $TMPDIR/{uring,epoll}.log"
}
job_perfio_stream(){
  # These rows own their boots; no live pre-boot occupies $PORT.
  for MODE in 1s 2s; do
    row_begin "perfio XREADGROUP bounded delivery + Redis metadata ($MODE)"
    py tests/perfio.py stream --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" \
        --ratio "$GATE_RATIO" --mode "$MODE" --net-io uring --output "$TMPDIR/perfio-$MODE" \
        >"$TMPDIR/perfio-$MODE.log" 2>&1 \
        && ok "perfio XREADGROUP bounded delivery + Redis metadata ($MODE)" \
        || bad "perfio XREADGROUP bounded delivery + Redis metadata ($MODE)" "see $TMPDIR/perfio-$MODE.log"
  done
}

job_lb_stationary(){
  local mode=$1 boot_fn=boot label="stationary balanced LB holds still ($1)"
  [ "$mode" != 1s ] || boot_fn=boot_fused
  row_begin "$label"
  if "$boot_fn" "$CANDIDATE_BINARY" --key-lb 1 --client-lb 1 --flip-auto 0 --enable-debug-command yes &&
      py tests/lb_stationary.py --port "$PORT" --output "$TMPDIR/hold.json" >"$TMPDIR/hold.log" 2>&1; then
    ok "$label"
  else bad "$label" "see $TMPDIR/hold.log and $SRVLOG"; fi
  stop
}

job_splitlocal_units(){
  local label="splitlocal template forwarding + old-argument controls"
  row_begin "$label"
  if unit_ready splitlocal-unit && taskset -c "$CORES" python3 tests/splitlocal_checks.py check \
      --output "$TMPDIR/splitlocal-controls" >"$TMPDIR/splitlocal.log" 2>&1; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/splitlocal.log and $RUN_DIR/jobs/production_units/build.log"
  fi
}

job_storage_units(){
# Thirteen storage regressions, all BEFORE the quick-tier exit. The hash reaper is production code;
# store-boundary spies make held epochs, capture cursors, eviction and allocation failures exact.
# No case skips. Build failure makes every dependent row red. EXPECT constants are maintainer-owned.
STORE_REGRESSION_BUILT=0; STORE_TSAN_BUILT=0
store_build >$TMPDIR/gate-store-build.txt 2>&1 & store_pid=$!
store_build tsan >$TMPDIR/gate-store-flags-build.txt 2>&1 & store_tsan_pid=$!
wait "$store_pid" && STORE_REGRESSION_BUILT=1
wait "$store_tsan_pid" && STORE_TSAN_BUILT=1
for STORE_CASE in unlinked randomkey rehash rollback snapshot-eviction flags aof-eviction intents imported-hash field-index-failure hash-bytes deadline-allocation-failure flush-prepared-capacity; do
  row_begin "storage $STORE_CASE regression"
  STORE_RUN=(./build/store-regression "$STORE_CASE")
  STORE_CASE_BUILT=$STORE_REGRESSION_BUILT
  if [ "$STORE_CASE" = flags ]; then
    # Only this process disables address randomization: GCC TSan otherwise collides with the
    # host's mappings before main. A runtime race report or unavailable TSan is a red row.
    STORE_CASE_BUILT=0
    [ "$STORE_TSAN_BUILT" = 1 ] && STORE_CASE_BUILT=1
    STORE_RUN=(setarch x86_64 -R ./build/store-regression-tsan flags)
  fi
  quiet_wait
  if [ "$STORE_CASE_BUILT" = 1 ] && \
      "${STORE_RUN[@]}" \
          >$TMPDIR/gate-store-$STORE_CASE.txt 2>&1; then
    ok "storage $STORE_CASE regression"
  else
    bad "storage $STORE_CASE regression" "see $TMPDIR/gate-store-build.txt, $TMPDIR/gate-store-$STORE_CASE-build.txt and $TMPDIR/gate-store-$STORE_CASE.txt"
  fi
done
}

job_aclkeys_wake(){
  local label="ACLKEYS3 last-owner-task wake" log="$TMPDIR/aclkeys-wake.log"
  row_begin "$label"
  # V1: both database images, split/fused, atomic 0/1 and all eleven schedules.
  # The unit asserts latch stages 1/2/3 and the final ready-mask notification.
  taskset -c "$BUILD_CORES" tools/split_units.sh build -j"$BUILD_JOBS" build/aclkeys-wake-unit build/aclkeys-wake-db0-unit \
      >"$log" 2>&1 \
      && taskset -c "$CORES" python3 tools/aclkeys3_verify.py "$TMPDIR/aclkeys-wake" \
          --rounds 1 --cores "$CORES" >>"$log" 2>&1 \
      && ok "$label" || bad "$label" "see $log"
}

job_list_namespace(){
  local label="AT4.5 list publisher physical namespaces" log="$TMPDIR/list-namespace.log"
  row_begin "$label"
  taskset -c "$BUILD_CORES" make -f Makefile -f tests/list_namespace.mk -j"$BUILD_JOBS" build/list-namespace-unit >"$log" 2>&1 \
      && taskset -c "$CORES" build/list-namespace-unit >>"$log" 2>&1 \
      && ok "$label" || bad "$label" "see $log"
}

job_atomic_units(){
# publishfix: one deterministic row collected before quick exit (DQ=+1, DF=+1).
row_begin "atomic commit publication catches up at quiescence"
unit_ready publishfix-unit && taskset -c "$CORES" ./build/publishfix-unit \
    >"$TMPDIR/publishfix-unit.log" 2>&1 \
    && ok "atomic commit publication catches up at quiescence" \
    || bad "atomic commit publication catches up at quiescence" "see $TMPDIR/publishfix-unit.log"
# ST1/ST10: two rows collected here, before the quick-tier exit (+2 quick/full).
for FLUSHFIX_CASE in flush headers; do
  row_begin "flushfix $FLUSHFIX_CASE witnesses"
  if unit_ready flushfix-units && taskset -c "$CORES" python3 tests/flushfix_checks.py check "$FLUSHFIX_CASE" \
      >"$TMPDIR/flushfix-$FLUSHFIX_CASE.log" 2>&1; then
    ok "flushfix $FLUSHFIX_CASE witnesses"
  else
    bad "flushfix $FLUSHFIX_CASE witnesses" "see $TMPDIR/flushfix-$FLUSHFIX_CASE.log"
  fi
done
row_begin "multidb serverless owners"
unit_ready multidb-unit && unit_ready mdbqsbr-unit && taskset -c "$CORES" ./build/multidb-unit \
    >"$TMPDIR/multidb-unit.log" 2>&1 \
    && taskset -c "$CORES" python3 tests/mdbqsbr_checks.py build/mdbqsbr-unit \
        >>"$TMPDIR/multidb-unit.log" 2>&1 \
    && ok "multidb serverless owners" \
    || bad "multidb serverless owners" "see $TMPDIR/multidb-unit.log"
row_begin "multidb global namespace boundary"
unit_ready multidb-boundary-unit && taskset -c "$CORES" ./build/multidb-boundary-unit \
    >"$TMPDIR/multidb-boundary-unit.log" 2>&1 \
    && python3 tests/multidb_serial.py --self-test >>"$TMPDIR/multidb-boundary-unit.log" 2>&1 \
    && ok "multidb global namespace boundary" \
    || bad "multidb global namespace boundary" "see $TMPDIR/multidb-boundary-unit.log"
# ST2: one serverless row before the quick-tier exit. The owner changes EXPECT.
# Both database images share this equality and bounded-work witness.
row_begin "storesize published monitoring"
unit_ready storesize-unit && taskset -c "$CORES" python3 tests/storesize_checks.py check-all build/storesize-unit \
    >"$TMPDIR/storesize-unit.log" 2>&1 \
    && ok "storesize published monitoring" \
    || bad "storesize published monitoring" "see $TMPDIR/storesize-unit.log"
# One serverless EXECABORT/WATCH row, collected BEFORE the quick exit (+1/+1).
# AT15: one serverless row before the quick exit (+1/+1); EXPECT/fixtures are owner-owned.
row_begin "MULTI admin command replies"
at15_ok=1
for variant in at15-unit at15-db0-unit; do
  if ! unit_ready "$variant"; then at15_ok=0; continue; fi
  for mode in 1s 2s; do
    taskset -c "$CORES" "./build/$variant" "$mode" \
        >"$TMPDIR/$variant-$mode.log" 2>&1 || at15_ok=0
  done
done
[ "$at15_ok" = 1 ] && ok "MULTI admin command replies" \
    || bad "MULTI admin command replies" "see $TMPDIR/at15-*.log"

# EXPECT_* and the ledger-label fixture remain maintainer-owned.
row_begin "EXECABORT releases WATCH reservation"
execabort_ok=1
for variant in execabort-watch-unit execabort-watch-db0-unit; do
  if ! unit_ready "$variant"; then execabort_ok=0; continue; fi
  for mode in 1s 2s; do
    for control in armed no-watch no-error; do
      args=("$mode"); [ "$control" = armed ] || args+=("$control")
      taskset -c "$CORES" "./build/$variant" "${args[@]}" \
          >"$TMPDIR/$variant-$mode-$control.log" 2>&1 || execabort_ok=0
    done
  done
  if taskset -c "$CORES" "./build/$variant" 2s no-arm \
      >"$TMPDIR/$variant-no-arm.log" 2>&1; then
    execabort_ok=0
  elif ! grep -qF 'WATCH window never armed' "$TMPDIR/$variant-no-arm.log"; then
    execabort_ok=0
  fi
done
[ "$execabort_ok" = 1 ] && ok "EXECABORT releases WATCH reservation" \
    || bad "EXECABORT releases WATCH reservation" "see $TMPDIR/execabort-watch-*.log"
# SURVIVING.md's atomic lane, plus the post-APPLY diagnostic: one build and sixteen
# named defect rows. This collection site remains above the quick-tier exit.
row_begin "atomic survivors unit build"
unit_ready atomic-survivors-unit \
    && ok "atomic survivors unit build" \
    || bad "atomic survivors unit build" "see $RUN_DIR/jobs/production_units/build.log"
for defect in admission closure script_keys rename_overlay write_latest script_apply post_apply_probe \
              lua_conversion watch_parent watch_cycle mset_arity watch_oom lua_lines \
              library_limit stage_flag instruction_limit; do
  quiet_wait
  row_begin "atomic survivor: $defect"
  taskset -c "$CORES" ./build/atomic-survivors-unit "$defect" \
      >"$TMPDIR/gate-atomic-survivors-$defect.txt" 2>&1 \
      && ok "atomic survivor: $defect" \
      || bad "atomic survivor: $defect" "see $TMPDIR/gate-atomic-survivors-$defect.txt"
done
# rlresize: two serverless rows, collected before the quick-tier exit (+2 quick/+2 full). Each
# forks one child on the production owner queue (defer_resize bound) and completes a resize the
# pre-fix code started without its retirement record: armed atomic growth, and a FLUSH between
# snapshot prepare and mark. PRE 991d48f65 dies in rehash_step_read_local with SIGABRT.
for RLRESIZE_CASE in atomic-growth flush-prepared; do
  row_begin "armed resize retirement: $RLRESIZE_CASE"
  unit_ready rehash-waits-unit && taskset -c "$CORES" ./build/rehash-waits-unit "$RLRESIZE_CASE" \
      >"$TMPDIR/rlresize-$RLRESIZE_CASE.log" 2>&1 \
      && ok "armed resize retirement: $RLRESIZE_CASE" \
      || bad "armed resize retirement: $RLRESIZE_CASE" "see $TMPDIR/rlresize-$RLRESIZE_CASE.log"
done
}

job_netcmd_units(){
# Surviving networking/command audit: deterministic serverless failure states, both tiers.
# notify-retry and flush prepare a four-thread topology. Workers inherit their small load
# slot, so every unit case runs on the assigned eight-CPU server slot instead.
row_begin "netcmd regression build"
unit_ready netcmd-unit \
    && ok "netcmd regression build" || bad "netcmd regression build" "see $RUN_DIR/jobs/production_units/build.log"
# CD1: +1 row before the quick-tier exit; EXPECT counts remain maintainer-owned.
# wbknobs: +2/+2 before the quick exit; owner authorized matching EXPECT updates.
for NETCMD_CASE in streams zpop notify-oom notify-retry flush output pubsub receive config wb-small-pipe wb-complete-visits hexpire-oom; do
  row_begin "netcmd $NETCMD_CASE regression"
  taskset -c "$CORES" ./build/netcmd-unit "$NETCMD_CASE" >$TMPDIR/gate-netcmd-$NETCMD_CASE.txt 2>&1 \
      && ok "netcmd $NETCMD_CASE regression" \
      || bad "netcmd $NETCMD_CASE regression" "see $TMPDIR/gate-netcmd-$NETCMD_CASE.txt"
done
for ENCODING_CASE in knob precedence; do
  row_begin "encodingfix $ENCODING_CASE"
  unit_ready encodingfix-unit && taskset -c "$CORES" ./build/encodingfix-unit "$ENCODING_CASE" \
      >"$TMPDIR/gate-encodingfix-$ENCODING_CASE.txt" 2>&1 \
      && ok "encodingfix $ENCODING_CASE" \
      || bad "encodingfix $ENCODING_CASE" "see $TMPDIR/gate-encodingfix-$ENCODING_CASE.txt"
done
row_begin "NET1 serverless bounds + scan + reclamation"
unit_ready netcap-unit && taskset -c "$CORES" ./build/netcap-unit >"$TMPDIR/gate-netcap-unit.txt" 2>&1 \
    && ok "NET1 serverless bounds + scan + reclamation" \
    || bad "NET1 serverless bounds + scan + reclamation" "see $TMPDIR/gate-netcap-unit.txt"
}

# iowake: round-5 bounded-queue wake audit witnesses (F5, F4, F9, F13), one public row each.
# Every row boots its own servers on this slot (PORT, and PORT+1 for TLS) in each declared mode
# and engine, and bounds the delayed operation well below the 50 ms idle-park rescue.
job_iowake(){
  local case=$1 label
  case "$case" in
    tls) label='iowake F5 TLS multi-unit output re-drive (kTLS, TLS 1.3, CBC memory BIO; 2s, 1s, 1s reorder; both engines)';;
    aof) label='iowake F4 AOF writer re-wake during a large record (both modes, both engines)';;
    bgsave) label='iowake F9 BGSAVE owner re-wake from its chunk channel (both modes, both engines)';;
    loadaof) label='iowake F13 DEBUG LOADAOF on the AOF writer thread (both modes, both engines)';;
    *) echo "unknown iowake case $case" >&2; return 2;;
  esac
  row_begin "$label"
  py tests/iowake.py --case "$case" --binary "$CANDIDATE_BINARY" --cores "$CORES" --port "$PORT" \
      --output "$TMPDIR/proof" >"$TMPDIR/proof.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/proof.log"
}

job_netfix2(){
  local case=${1#netfix2-} label="netfix2 ${1#netfix2-}"
  local reordered=()
  [ "${GATE_NETFIX2_REORDER:-0}" != 1 ] || reordered=(--mode 1s --reorder 1)
  row_begin "$label"
  py tests/netfix2.py --case "$case" --binary "$CANDIDATE_BINARY" \
      --oracle "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" \
      --cores "$CORES" --ratio "$GATE_RATIO" --port "$PORT" --output "$TMPDIR/proof" \
      "${reordered[@]}" \
      >"$TMPDIR/proof.log" 2>&1 \
    && ok "$label" || bad "$label" "see $TMPDIR/proof.log"
}

job_netfix_query_stats(){
  row_begin "netfix NT4.6 query-limit INFO parity"
  py tests/netfix_query_stats.py --binary "$CANDIDATE_BINARY" \
      --oracle "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" \
      --tls-oracle "${GATE_TLS_ORACLE_BIN:-$REDIS74_TLS_ROOT/src/redis-server}" \
      --cores "$CORES" --ratio "$GATE_RATIO" --port "$PORT" --output "$TMPDIR/proof" \
      >"$TMPDIR/proof.log" 2>&1 \
    && ok "netfix NT4.6 query-limit INFO parity" \
    || bad "netfix NT4.6 query-limit INFO parity" "see $TMPDIR/proof.log"
}

job_netfix_unix(){
  row_begin "netfix NT4.11 Unix pathname parity"
  py tests/netfix_unix.py --binary "$CANDIDATE_BINARY" \
      --oracle "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" \
      --tls-oracle "${GATE_TLS_ORACLE_BIN:-$REDIS74_TLS_ROOT/src/redis-server}" \
      --cores "$CORES" --ratio "$GATE_RATIO" --port "$PORT" --output "$TMPDIR/proof" \
      >"$TMPDIR/proof.log" 2>&1 \
    && ok "netfix NT4.11 Unix pathname parity" \
    || bad "netfix NT4.11 Unix pathname parity" "see $TMPDIR/proof.log"
}

job_netfix_config(){
  row_begin "netfix NT4.8 network CONFIG error parity"
  py tests/netfix_config.py --binary "$CANDIDATE_BINARY" \
      --oracle "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" \
      --tls-oracle "${GATE_TLS_ORACLE_BIN:-$REDIS74_TLS_ROOT/src/redis-server}" \
      --cores "$CORES" --ratio "$GATE_RATIO" --port "$PORT" --output "$TMPDIR/proof" \
      >"$TMPDIR/proof.log" 2>&1 \
    && ok "netfix NT4.8 network CONFIG error parity" \
    || bad "netfix NT4.8 network CONFIG error parity" "see $TMPDIR/proof.log"
}

job_netfix_tls(){
  row_begin "netfix NT4.7 TLS default cipher parity"
  py tests/netfix_tls.py --binary "$CANDIDATE_BINARY" \
      --oracle "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" \
      --tls-oracle "${GATE_TLS_ORACLE_BIN:-$REDIS74_TLS_ROOT/src/redis-server}" \
      --cores "$CORES" --ratio "$GATE_RATIO" --port "$PORT" --output "$TMPDIR/proof" \
      >"$TMPDIR/proof.log" 2>&1 \
    && ok "netfix NT4.7 TLS default cipher parity" \
    || bad "netfix NT4.7 TLS default cipher parity" "see $TMPDIR/proof.log"
}

job_netfix_idle_buffers(){
  row_begin "netfix NT4.19 idle buffer reclamation"
  py tests/netfix_idle_buffers.py --binary "$CANDIDATE_BINARY" \
      --oracle "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" \
      --tls-oracle "${GATE_TLS_ORACLE_BIN:-$REDIS74_TLS_ROOT/src/redis-server}" \
      --cores "$CORES" --ratio "$GATE_RATIO" --port "$PORT" --output "$TMPDIR/proof" \
      >"$TMPDIR/proof.log" 2>&1 \
    && ok "netfix NT4.19 idle buffer reclamation" \
    || bad "netfix NT4.19 idle buffer reclamation" "see $TMPDIR/proof.log"
}

job_netcap(){
# Four live rows, collected before the quick exit. Same eight-core/16-shard geometry;
# fixed client ownership makes the second-connection IO-thread claim observable. The same-owner
# victim is found by reconnecting, which balanced accept never allows: --accept-balance 0.
local mode engine label booted
for mode in 1s 2s; do for engine in uring epoll; do
  label="NET1 inline + query cap ($mode, $engine)"
  row_begin "$label"
  booted=0
  if [ "$mode" = 1s ]; then
    boot_fused "$CANDIDATE_BINARY" --net-io "$engine" --enable-debug-command yes \
        --client-lb 0 --accept-balance 0 --save '' && booted=1
  else
    boot "$CANDIDATE_BINARY" --thread-mode 2s --net-io "$engine" --enable-debug-command yes \
        --client-lb 0 --accept-balance 0 --save '' && booted=1
  fi
  if [ "$booted" = 1 ] && py tests/netcap.py 127.0.0.1 "$PORT" \
      >"$TMPDIR/gate-netcap-$mode-$engine.txt" 2>&1; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/gate-netcap-$mode-$engine.txt and $SRVLOG"
  fi
  stop
done; done
}

# 1.1.1 (accept-balance default 1): 23 rows, all collected before the quick exit.
# acceptbalance 2 (serverless + multithreaded units); acceptbalance-spread-{1s,2s}-{uring,epoll}
# 2 each (8); acceptbalance-controllers-* 1 each (4); acceptbalance-flip-2s-* (2);
# acceptbalance-busy-1s-* (2); acceptbalance-slotless-2s-* (2); acceptbalance_asan (1);
# acceptbalance_tsan (2). Every live row boots BOTH knob values explicitly (except the knob-1
# slotless geometry); tests/acceptbalance.py states the asserted bound and why.
job_acceptbalance(){
  local label
  pausable taskset -c "$BUILD_CORES" tools/split_units.sh build -j"$BUILD_JOBS" build/acceptbalance-unit build/acceptbalance-stress \
      >"$TMPDIR/build.log" 2>&1
  label='accept-balance serverless placement and reservation lifetime'
  row_begin "$label"
  if tools/split_units.sh fresh build/acceptbalance-unit &&
      taskset -c "$CORES" build/acceptbalance-unit >"$TMPDIR/unit.log" 2>&1 &&
      grep -Fxq 'PASS acceptbalance serverless' "$TMPDIR/unit.log"; then
    ok "$label"
  else bad "$label" "see $TMPDIR/unit.log and $TMPDIR/build.log"; fi
  label='accept-balance multithreaded chooser and landing stress'
  row_begin "$label"
  if tools/split_units.sh fresh build/acceptbalance-stress &&
      taskset -c "$CORES" build/acceptbalance-stress >"$TMPDIR/stress.log" 2>&1 &&
      grep -q '^PASS acceptbalance multithreaded' "$TMPDIR/stress.log"; then
    ok "$label"
  else bad "$label" "see $TMPDIR/stress.log and $TMPDIR/build.log"; fi
}
job_acceptbalance_spread(){
  local prefix kind mode engine
  IFS=- read -r prefix kind mode engine <<< "$1"
  row_begin "accept-balance sequential placement and storms ($mode, $engine)"
  if py tests/acceptbalance.py --binary "$CANDIDATE_BINARY" --cores "$CORES" --port "$PORT" \
      --mode "$mode" --net-io "$engine" --suite placement --output "$TMPDIR/placement" \
      >"$TMPDIR/placement.log" 2>&1; then
    ok "accept-balance sequential placement and storms ($mode, $engine)"
  else bad "accept-balance sequential placement and storms ($mode, $engine)" "see $TMPDIR/placement.log and results.json"; fi
  row_begin "accept-balance parity, lifecycle and connection storms ($mode, $engine)"
  if py tests/acceptbalance.py --binary "$CANDIDATE_BINARY" --cores "$CORES" --port "$PORT" \
      --mode "$mode" --net-io "$engine" --suite lifecycle --output "$TMPDIR/lifecycle" \
      >"$TMPDIR/lifecycle.log" 2>&1; then
    ok "accept-balance parity, lifecycle and connection storms ($mode, $engine)"
  else bad "accept-balance parity, lifecycle and connection storms ($mode, $engine)" "see $TMPDIR/lifecycle.log and results.json"; fi
}
job_acceptbalance_controllers(){
  local prefix kind mode engine label
  IFS=- read -r prefix kind mode engine <<< "$1"
  label="accept-balance with the shipped balancers and controllers ($mode, $engine)"
  row_begin "$label"
  if py tests/acceptbalance.py --binary "$CANDIDATE_BINARY" --cores "$CORES" --port "$PORT" \
      --mode "$mode" --net-io "$engine" --suite controllers --output "$TMPDIR/controllers" \
      >"$TMPDIR/controllers.log" 2>&1; then
    ok "$label"
  else bad "$label" "see $TMPDIR/controllers.log and results.json"; fi
}
job_acceptbalance_flip(){
  local prefix kind mode engine label
  IFS=- read -r prefix kind mode engine <<< "$1"
  label="accept-balance FLIP under connection churn ($mode, $engine)"
  row_begin "$label"
  if py tests/acceptbalance_flip.py --binary "$CANDIDATE_BINARY" --cores "$CORES" --port "$PORT" \
      --net-io "$engine" --attempts 2 --seconds 30 --flips 20 --output "$TMPDIR/flip" \
      >"$TMPDIR/flip.log" 2>&1; then
    ok "$label"
  else bad "$label" "see $TMPDIR/flip.log and results.json"; fi
}
job_acceptbalance_busy(){
  local prefix kind mode engine label
  IFS=- read -r prefix kind mode engine <<< "$1"
  label="accept-balance busy script and connection storm ($mode, $engine)"
  row_begin "$label"
  if py tests/acceptbalance.py --binary "$CANDIDATE_BINARY" --cores "$CORES" --port "$PORT" \
      --mode "$mode" --net-io "$engine" --suite busy --output "$TMPDIR/busy" \
      >"$TMPDIR/busy.log" 2>&1; then
    ok "$label"
  else bad "$label" "see $TMPDIR/busy.log and results.json"; fi
}
job_acceptbalance_slotless(){
  # More than 1,024 clients on the ONE IO thread with the knob at 1: completions beyond the
  # ready slots go through the client inbox, whose retire_queued classification separates
  # them from fresh accept handoffs (tests/slotless.py geometry, --ratio 1:7).
  local prefix kind mode engine label failed=0
  IFS=- read -r prefix kind mode engine <<< "$1"
  label="slotless remote completions, accept-balance 1 on one IO thread ($mode, $engine)"
  row_begin "$label"
  if boot "$CANDIDATE_BINARY" --ratio 1:7 --net-io "$engine" --read-local 0 --enable-debug-command yes \
      --key-lb 0 --client-lb 0 --flip-auto 0 --accept-balance 1; then
    [ "$(redis-cli -p "$PORT" CONFIG GET accept-balance | tail -1)" = 1 ] || failed=1
    [ "$(redis-cli -p "$PORT" INFO server | tr -d '\r' | sed -n 's/^io_threads://p')" = 1 ] || failed=1
    py tests/slotless.py 127.0.0.1 "$PORT" >"$TMPDIR/live.log" 2>&1 || failed=1
  else failed=1; fi
  stop
  shutdown_clean || failed=1
  [ "$failed" = 0 ] && ok "$label" || bad "$label" "see $TMPDIR/live.log and $SRVLOG"
}
job_acceptbalance_asan(){
  local label='accept-balance SIGTERM during a connect storm (ASAN, 1s and 2s)' failed=0 mode
  row_begin "$label"
  readelf -Ws "$ASAN" | grep -q __asan_init || failed=1
  for mode in 1s 2s; do
    py tests/acceptbalance.py --binary "$ASAN" --cores "$CORES" --port "$PORT" --mode "$mode" \
        --net-io uring --suite sigterm --output "$TMPDIR/sigterm-$mode" \
        --server-env ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
        >"$TMPDIR/sigterm-$mode.log" 2>&1 || failed=1
  done
  [ "$failed" = 0 ] && ok "$label" || bad "$label" "see $TMPDIR/sigterm-*.log and results.json"
}
job_acceptbalance_tsan(){
  # The chooser fixture needs split/FLIP objects; the live 1s row needs the product,
  # including its strict engine. Never share objects between these two TSAN roots.
  local root="$PWD/build/gate-cache/acceptbalance-tsan" label
  local product_root="$PWD/build/gate-cache/acceptbalance-product-tsan" product_ready=0
  local flags='-std=c++20 -O1 -g -Wall -Wextra -march=native -pthread -fsanitize=thread -fno-omit-frame-pointer'
  pausable taskset -c "$BUILD_CORES" make -j"$BUILD_JOBS" BUILD_ROOT="$root" TOMO_SPLIT_BUILD=1 JE=0 CXXFLAGS="$flags" \
      "$root/acceptbalance-stress" >"$TMPDIR/build.log" 2>&1
  if pausable taskset -c "$BUILD_CORES" make -j"$BUILD_JOBS" BUILD_ROOT="$product_root" \
      TOMO_SPLIT_BUILD=0 TOMO_STRICT_ENGINE_LINK=1 JE=0 CXXFLAGS="$flags -fPIE -pie" \
      "$product_root/tomokv" >"$TMPDIR/product-build.log" 2>&1; then product_ready=1; fi
  label='accept-balance chooser and landing stress under TSAN'
  row_begin "$label"
  if make -q BUILD_ROOT="$root" TOMO_SPLIT_BUILD=1 JE=0 CXXFLAGS="$flags" "$root/acceptbalance-stress" &&
      TSAN_OPTIONS=halt_on_error=1:exitcode=66 taskset -c "$CORES" setarch x86_64 -R \
        "$root/acceptbalance-stress" >"$TMPDIR/stress-tsan.log" 2>&1 &&
      grep -q '^PASS acceptbalance multithreaded' "$TMPDIR/stress-tsan.log"; then
    ok "$label"
  else bad "$label" "see $TMPDIR/stress-tsan.log and $TMPDIR/build.log"; fi
  label='accept-balance live spread and parity under TSAN (1s, uring)'
  row_begin "$label"
  # Successful make above proves freshness; make -q always sees the phony strict-engine step.
  if [ "$product_ready" = 1 ] &&
      readelf -h "$product_root/tomokv" | grep -q 'Type:.*DYN' &&
      readelf -Ws "$product_root/tomokv" | grep -q __tsan_init &&
      py tests/acceptbalance.py --binary "$product_root/tomokv" --cores "$CORES" --port "$PORT" \
        --mode 1s --net-io uring --suite short --output "$TMPDIR/live-tsan" --launcher setarch,x86_64,-R \
        --server-env "TSAN_OPTIONS=halt_on_error=1:exitcode=66:suppressions=$PWD/tests/acceptbalance_tsan.supp" \
        >"$TMPDIR/live-tsan.log" 2>&1; then
    ok "$label"
  else bad "$label" "see $TMPDIR/product-build.log, live-tsan.log and results.json"; fi
}

job_ntfix_input(){
  local mode engine compatible=1 boot_fn
  row_begin "INFO received bytes exact (ntfix N1)"
  for mode in 1s 2s; do for engine in uring epoll; do
    boot_fn=boot
    [ "$mode" != 1s ] || boot_fn=boot_fused
    if ! "$boot_fn" "$CANDIDATE_BINARY" --net-io "$engine" --save '' ||
       ! py tests/infofix.py 127.0.0.1 "$PORT" --input-bytes-only \
           >"$TMPDIR/ntfix-input-$mode-$engine.txt" 2>&1; then
      compatible=0
    fi
    stop
  done; done
  [ "$compatible" = 1 ] && ok "INFO received bytes exact (ntfix N1)" \
      || bad "INFO received bytes exact (ntfix N1)" "see $TMPDIR/ntfix-input-*.txt"
}

# One aggregate row, 1s/2s x epoll/uring x atomic 0/1 x databases 1/16.
# Collected before the quick-tier exit: DQ=DF=+1; EXPECT remains owner-owned.
job_crlffix(){
  local label="CRLF line replies match Redis and preserve synchronization"
  row_begin "$label"
  py tests/crlffix.py --binary "$CANDIDATE_BINARY" \
      --oracle "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" \
      --port "$PORT" --cores "$CORES" --ratio "$GATE_RATIO" --output "$TMPDIR/proof" \
      >"$TMPDIR/crlffix.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/crlffix.log"
}

job_respcompat(){
# NET13/14/15/16: one aggregate row, both differential geometries and atomic modes.
# Raw protocol cases own this row and its Redis oracle, outside the valid-command
# fan-out plan. Keep its shell pass total exactly equal to the planned comparisons.
local mode atomic read_local reorder databases compatible=1 booted oracle_ready=0 oracle_port=$((PORT+1))
local oracle_bin=${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server} oracle_dir
row_begin "RESP protocol error compatibility" "protofix-inline-all-parse-paths"
guard_port "$oracle_port"
oracle_dir=$(mktemp -d "$TMPDIR/respcompat-oracle.XXXXXX") || compatible=0
if [ "$compatible" = 1 ] && [ -x "$oracle_bin" ]; then
  taskset -c "${GATE_DIFFER_ORACLE_CORES:-$CORES}" "$oracle_bin" \
      --port "$oracle_port" --bind 127.0.0.1 --save '' --appendonly no --dir "$oracle_dir" \
      >"$TMPDIR/gate-respcompat-oracle.txt" 2>&1 &
  # The gate's existing oracle slot is included in normal and watchdog cleanup.
  GLOBCASE_ORACLE=$!
  for _ in $(seq 100); do
    kill -0 "$GLOBCASE_ORACLE" 2>/dev/null || break
    if [ "$(port_listeners "$oracle_port")" = "$GLOBCASE_ORACLE" ] &&
       (exec 3<>/dev/tcp/127.0.0.1/"$oracle_port") 2>/dev/null; then
      oracle_ready=1
      break
    fi
    sleep 0.1
  done
fi
if [ "$oracle_ready" = 1 ]; then
for atomic in 0 1; do for mode in 1s 2s; do
for read_local in $([ "$mode" = 1s ] && echo "0 1" || echo 0); do for reorder in $([ "$mode" = 1s ] && echo "0 1" || echo 0); do
for databases in 1 16; do
  booted=0
  if [ "$mode" = 1s ]; then
    boot_fused "$CANDIDATE_BINARY" --databases "$databases" --read-local "$read_local" --reorder "$reorder" --atomic "$atomic" --save '' && booted=1
  else
    boot "$CANDIDATE_BINARY" --thread-mode 2s --databases "$databases" --read-local "$read_local" --reorder "$reorder" --atomic "$atomic" --save '' && booted=1
  fi
  if [ "$booted" != 1 ] || ! py tests/respcompat.py 127.0.0.1 "$PORT" \
      --oracle 127.0.0.1 "$oracle_port" >"$TMPDIR/gate-respcompat-$mode-a$atomic-rl$read_local-r$reorder-db$databases.txt" 2>&1; then
    compatible=0
  fi
  if [ "$booted" != 1 ] || ! py tests/inline_protocol.py 127.0.0.1 "$PORT" \
      --oracle 127.0.0.1 "$oracle_port" >"$TMPDIR/gate-inline-$mode-a$atomic-rl$read_local-r$reorder-db$databases.txt" 2>&1; then
    compatible=0
  fi
  stop
done; done; done; done; done
else
  compatible=0
fi
if [ "$GLOBCASE_ORACLE" -gt 0 ]; then
  kill -TERM "$GLOBCASE_ORACLE" 2>/dev/null
  if ! timeout --kill-after=1 10 tail --sleep-interval=.1 --pid="$GLOBCASE_ORACLE" -f /dev/null; then
    compatible=0
    kill -KILL "$GLOBCASE_ORACLE" 2>/dev/null
  fi
  wait "$GLOBCASE_ORACLE" 2>/dev/null || compatible=0
  GLOBCASE_ORACLE=0
fi
[ -z "$(port_listeners "$oracle_port")" ] || compatible=0
if [ "$compatible" = 1 ]; then
  ok "RESP protocol error compatibility"
else
  bad "RESP protocol error compatibility" "see $TMPDIR/gate-respcompat-*.txt and $SRVLOG"
fi
}

# NT4.2: twelve rows, collected before the quick exit (+12 quick/full).
# Fixed gate geometry (16 shards, GATE_RATIO, CORES) applies to every arm.
job_respresume(){
  local prefix kind mode engine booted=0 ready=0 fragment_ok=0 oracle_port=$((PORT+1)) oracle_dir label
  IFS=- read -r prefix kind mode engine <<< "$1"
  label="RESP resumable $kind ($mode, $engine)"
  # The neighbour case finds a same-owner peer by reconnecting, which balanced accept
  # (1.1.1 default) never allows: that case keeps the kernel's spread.
  local placement=()
  [ "$kind" != neighbour ] || placement=(--accept-balance 0)
  row_begin "$label"
  if [ "$mode" = 1s ]; then
    boot_fused "$CANDIDATE_BINARY" --read-local 1 --reorder 1 --net-io "$engine" \
      --client-lb 0 --key-lb 0 --enable-debug-command yes --save '' "${placement[@]}" && booted=1
  else
    boot "$CANDIDATE_BINARY" --thread-mode 2s --net-io "$engine" \
      --client-lb 0 --key-lb 0 --enable-debug-command yes --save '' "${placement[@]}" && booted=1
  fi
  if [ "$booted" = 1 ] && [ "$kind" = fragment ]; then
    guard_port "$oracle_port"
    oracle_dir=$(mktemp -d "$TMPDIR/respresume-oracle.XXXXXX")
    taskset -c "${GATE_DIFFER_ORACLE_CORES:-$CORES}" "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" \
      --port "$oracle_port" --bind 127.0.0.1 --save '' --appendonly no --dir "$oracle_dir" \
      >"$TMPDIR/respresume-oracle.log" 2>&1 &
    GLOBCASE_ORACLE=$!
    for _ in $(seq 100); do
      kill -0 "$GLOBCASE_ORACLE" 2>/dev/null || break
      if [ "$(port_listeners "$oracle_port")" = "$GLOBCASE_ORACLE" ] &&
         (exec 3<>/dev/tcp/127.0.0.1/"$oracle_port") 2>/dev/null; then ready=1; break; fi
      sleep .1
    done
    if [ "$ready" = 1 ] && unit_ready respresume-unit &&
       taskset -c "$CORES" build/respresume-unit >"$TMPDIR/respresume-unit.log" 2>&1 &&
       unit_ready respresume-migration &&
       taskset -c "$CORES" build/respresume-migration >"$TMPDIR/respresume-migration.log" 2>&1 &&
       py tests/respresume.py fragment 127.0.0.1 "$PORT" --oracle-port "$oracle_port" \
         >"$TMPDIR/respresume-fragment.log" 2>&1 &&
       py tests/respresume.py cpu 127.0.0.1 "$PORT" --pid "$SRV" \
         >"$TMPDIR/respresume-fragment-work.log" 2>&1; then
      # Byte-equivalence alone passes PRE. This same row also requires a bounded
      # fragmentation work witness against the actual candidate binary.
      fragment_ok=1
    fi
    if [ "$GLOBCASE_ORACLE" -gt 0 ]; then
      kill -TERM "$GLOBCASE_ORACLE" 2>/dev/null
      if ! timeout --kill-after=1 10 tail --sleep-interval=.1 --pid="$GLOBCASE_ORACLE" -f /dev/null; then
        fragment_ok=0
        kill -KILL "$GLOBCASE_ORACLE" 2>/dev/null
      fi
      wait "$GLOBCASE_ORACLE" 2>/dev/null || fragment_ok=0
      GLOBCASE_ORACLE=0
    fi
    [ -z "$(port_listeners "$oracle_port")" ] || fragment_ok=0
    if [ "$fragment_ok" = 1 ]; then ok "$label"
    else bad "$label" "see $TMPDIR/respresume-*.log and $SRVLOG"; fi
  elif [ "$booted" = 1 ] && py tests/respresume.py "$kind" 127.0.0.1 "$PORT" --pid "$SRV" \
      >"$TMPDIR/respresume-$kind.log" 2>&1; then ok "$label"
  else bad "$label" "see $TMPDIR/respresume-$kind.log and $SRVLOG"; fi
  stop
}

job_acl_metadata(){
if [ "$ORACLE_OK" = 1 ]; then
  row_begin "generated Redis 7.4 ACL categories"
  python3 tools/gen_acl_categories.py --redis-root "$REDIS74_ROOT" \
      --check src/cmd/acl_categories_generated.h \
      && ok "generated Redis 7.4 ACL categories" || bad "generated Redis 7.4 ACL categories"
else
  bad "generated Redis 7.4 ACL categories" "oracle source tree missing at $REDIS74_ROOT"
fi
}

job_boot_grammar(){
row_begin "reject --mode (flag deleted)"
reject_boot --mode 3s      2>&1 | grep -q "unknown" && ok "reject --mode (flag deleted)" || bad "reject --mode (flag deleted)"
row_begin "reject --spread"
reject_boot --spread 4:4   2>&1 | grep -q "unknown"  && ok "reject --spread"    || bad "reject --spread"
row_begin "reject --nodes"
reject_boot --nodes 2      2>&1 | grep -q "unknown"  && ok "reject --nodes"     || bad "reject --nodes"
row_begin "reject 3-part ratio"
reject_boot --ratio 4:4:2  2>&1 | grep -q "deleted"  && ok "reject 3-part ratio"|| bad "reject 3-part ratio"
row_begin "reject missing conf"
reject_boot /nonexistent-conf 2>&1 | grep -q "cannot open" && ok "reject missing conf" || bad "reject missing conf"
printf 'florb 1\n' > $TMPDIR/gate-bad.conf
row_begin "reject bad conf key"
reject_boot $TMPDIR/gate-bad.conf 2>&1 | grep -q "unknown argument" && ok "reject bad conf key" || bad "reject bad conf key"
printf 'aclfile %s\nuser alice on nopass ~* &* +@all\n' "$TMPDIR/gate-users.acl" > $TMPDIR/gate-acl-mixed.conf
row_begin "reject aclfile + conf user lines"
reject_boot $TMPDIR/gate-acl-mixed.conf 2>&1 | grep -q \
    "Configuring Redis with users defined in redis.conf and at the same setting an ACL file path is invalid" \
    && ok "reject aclfile + conf user lines" || bad "reject aclfile + conf user lines"
}

job_cmd_metadata(){
# A registered command with no generated metadata row makes command_metadata_init fail, and the
# server then refuses to boot at all -- every row below goes red at once with no indication which
# command is at fault. Static, so it fires before any server starts.
row_begin "cmdmeta covers every registered command"
py tests/cmdmeta_coverage.py --redis-root "$REDIS74_ROOT" >$TMPDIR/gate-cmdmeta-coverage.txt 2>&1 \
    && py tools/gen_cmddocs.py --redis-root "$REDIS74_ROOT" --check \
        >>$TMPDIR/gate-cmdmeta-coverage.txt 2>&1 \
    && ok "cmdmeta covers every registered command" \
    || bad "cmdmeta covers every registered command" "see $TMPDIR/gate-cmdmeta-coverage.txt"
}

job_wait_units(){
# MERGEWAITS.md: six rows, all BEFORE the quick-tier exit. Build/boot failure belongs to its
# dependent row, so it cannot change the count. The retirement row intentionally includes lazy
# expiry: cx-waits alone still fails that broader no-quiescence-wait law. Never skip/xfail it.
row_begin "waits config publication + admission unit"
unit_ready waits-unit \
    && taskset -c "$CORES" ./build/waits-unit >>$TMPDIR/gate-waits-unit.txt 2>&1 \
    && tsan_unit "$WAITS_TSAN" waits-unit-tsan "waits unit: PASS" \
    && ok "waits config publication + admission unit" \
    || bad "waits config publication + admission unit" "see $TMPDIR/gate-waits-unit.txt, $TMPDIR/tsan-waits-unit-tsan.log, and $RUN_DIR/jobs/waits_tsan_build/build.log"
row_begin "reads never wait for retirement quiescence"
unit_ready rehash-waits-unit \
    && taskset -c "$CORES" ./build/rehash-waits-unit retirement \
        >>$TMPDIR/gate-rehash-waits-unit.txt 2>&1 \
    && ok "reads never wait for retirement quiescence" \
    || bad "reads never wait for retirement quiescence" "see $TMPDIR/gate-rehash-waits-unit.txt"
}

job_readonly(){
for WAIT_MODE in split fused; do
  for WAIT_LOCAL in 0 1; do
    [ "$WAIT_MODE" != split ] || [ "$WAIT_LOCAL" = 0 ] || continue
    row_begin "read-only resize $WAIT_MODE read-local=$WAIT_LOCAL"
    WAIT_BOOTED=0
    if [ "$WAIT_MODE" = split ]; then
      boot "$CANDIDATE_BINARY" --atomic 1 --read-local "$WAIT_LOCAL" \
          --flip-auto 0 --enable-debug-command yes && WAIT_BOOTED=1
    else
      boot_fused "$CANDIDATE_BINARY" --atomic 1 --read-local "$WAIT_LOCAL" \
          --flip-auto 0 --enable-debug-command yes && WAIT_BOOTED=1
    fi
    WAIT_OK=0
    WAIT_LOG="$TMPDIR/gate-rehash-readonly-$WAIT_MODE-$WAIT_LOCAL.txt"
    if [ "$WAIT_BOOTED" = 1 ] && py tests/rehash_readonly.py 127.0.0.1 "$PORT" "$WAIT_MODE" "$WAIT_LOCAL" >"$WAIT_LOG" 2>&1; then
      WAIT_OK=1
    fi
    if [ "$SRV" -gt 0 ]; then stop; fi
    if [ "$WAIT_OK" = 1 ] && shutdown_clean >>"$WAIT_LOG" 2>&1; then
      ok "read-only resize $WAIT_MODE read-local=$WAIT_LOCAL"
    else
      bad "read-only resize $WAIT_MODE read-local=$WAIT_LOCAL" "see $WAIT_LOG and $SRVLOG"
    fi
  done
done
}

job_release_batteries(){
txn_proof_boot "$CANDIDATE_BINARY" --enable-debug-command yes || bad "release boot"
row_begin "torture battery"
py tests/torture.py 127.0.0.1 $PORT >$TMPDIR/gate-tort.txt 2>&1 \
    && ok "torture battery" || bad "torture battery" "see $TMPDIR/gate-tort.txt"
row_begin "RYOW battery"
py tests/ryow.py 127.0.0.1 $PORT >$TMPDIR/gate-ryow.txt 2>&1 \
    && ok "RYOW battery" || bad "RYOW battery" "see $TMPDIR/gate-ryow.txt"
row_begin "ACL category runtime table"
py tests/acl_categories.py 127.0.0.1 $PORT >$TMPDIR/gate-acl-categories.txt 2>&1 \
    && ok "ACL category runtime table" || bad "ACL category runtime table" "see $TMPDIR/gate-acl-categories.txt"
row_begin "ACL LOAD/SAVE no-file errors"
py tests/acl.py 127.0.0.1 $PORT - >$TMPDIR/gate-acl-nofile.txt 2>&1 \
    && ok "ACL LOAD/SAVE no-file errors" || bad "ACL LOAD/SAVE no-file errors" "see $TMPDIR/gate-acl-nofile.txt"
# Idle-loop ceiling: owner-written counters remove scheduler/jiffy noise and name a spinning
# thread. The helper requires two fresh LBSIGNALS captures and a sampling iteration, so a missing
# DEBUG surface or cached/empty dump cannot turn this row green.
row_begin "idle loop ceiling (LBSIGNALS, 1s)"
py tests/spinprobe.py "$PORT" "$SRV" --idle-only >$TMPDIR/gate-idle-signals.txt 2>&1 \
    && ok "idle loop ceiling (LBSIGNALS, 1s)" \
    || bad "idle loop ceiling" "see $TMPDIR/gate-idle-signals.txt"
stop
# shutdown invariants + fired counters, from the TERM dump
row_begin "shutdown invariants (nothing stuck)"
shutdown_clean && py tests/lbsignals.py --shutdown "$SRVLOG" \
    && ok "shutdown invariants (nothing stuck)" || bad "shutdown invariants"
row_begin "direct-reply fired (direct=N)"
D=$(shutdown_value wb.direct)
[ -n "$D" ] && [ "$D" -gt 0 ] && ok "direct-reply fired (direct=$D)" || bad "direct-reply fired"
row_begin "dispatched==executed (N)" "fused=${GATE_TXN_FUSED:-0}"
if [ "${GATE_TXN_FUSED:-0}" = 1 ]; then
  # Retain the historical row identity; its optional fused leg has one work
  # counter, whose nonzero total and complete per-thread sum must agree.
  R=$(py tests/shutdown_report.py "$SRVLOG" fused-work) \
      && ok "fused unified work agrees with thread totals ($R)" \
      || bad "fused work accounting" "see $SRVLOG"
else
  R=$(shutdown_value work.dispatched)
  E=$(shutdown_value work.executed)
  [ -n "$R" ] && [ "$R" = "$E" ] && ok "dispatched==executed ($R)" || bad "dispatched==executed" "$R vs $E"
fi
}

# moverfix: eight conservation rows before the quick exit (DQ=DF=+8).
# Each row runs every family even after an earlier failure, on the candidate's
# matching deterministic owner fixture and its live mode/engine/database image.
job_moverfix(){
  local mode engine databases family rc unit boot_fn label unit_root
  unit_root=$(dirname "$CANDIDATE_BINARY")
  for mode in 1s 2s; do for engine in uring epoll; do for databases in 1 16; do
    label="moverfix conservation ($mode, $engine, databases $databases, atomic 0)"
    row_begin "$label"
    rc=0
    unit="$unit_root/moverfix-unit"
    [ "$databases" != 1 ] || unit="$unit_root/moverfix-db0-unit"
    for family in RPOPLPUSH LMOVE BRPOPLPUSH BLMOVE LMPOP ZMPOP SMOVE; do
      taskset -c "$CORES" "$unit" "$mode" "$family" \
        >"$TMPDIR/unit-$mode-$engine-$databases-$family.log" 2>&1 || rc=1
    done
    boot_fn=boot
    [ "$mode" != 1s ] || boot_fn=boot_fused
    if "$boot_fn" "$CANDIDATE_BINARY" --atomic 0 --net-io "$engine" \
        --databases "$databases" --read-local 0 --key-lb 0 --client-lb 0 \
        --flip-auto 0 --enable-debug-command yes; then
      for family in RPOPLPUSH LMOVE BRPOPLPUSH BLMOVE LMPOP ZMPOP SMOVE; do
        py tests/txn_movers.py 127.0.0.1 "$PORT" --only "$family" \
          >"$TMPDIR/live-$mode-$engine-$databases-$family.log" 2>&1 || rc=1
      done
      for family in T05 G5 EXEC; do
        py tests/moverfix.py 127.0.0.1 "$PORT" --only "$family" \
          >"$TMPDIR/live-$mode-$engine-$databases-$family.log" 2>&1 || rc=1
      done
    else
      rc=1
    fi
    stop
    shutdown_clean || rc=1
    [ "$rc" = 0 ] && ok "$label" || bad "$label" "see $TMPDIR/{unit,live}-$mode-$engine-$databases-*.log"
  done; done; done
}

job_tornread(){
  local prefix mode read_local engine atomic boot_fn=boot writer=mset shape label effective_reorder=0
  IFS=- read -r prefix mode read_local engine atomic <<< "$1"
  [ "$mode" != 1s ] || boot_fn=boot_fused
  [ "$mode" != 1s ] || effective_reorder=${GATE_TORNREAD_REORDER:-0}
  [ "$atomic" != 0 ] || writer=exec
  for shape in pipe seq; do
    label="tornread $shape ($mode read-local $read_local $engine atomic $atomic)"
    row_begin "$label" "requested_reorder=${GATE_TORNREAD_REORDER:-0} effective_reorder=$effective_reorder"
    if "$boot_fn" "$CANDIDATE_BINARY" --net-io "$engine" --atomic "$atomic" \
        --reorder "$effective_reorder" \
        --read-local "$read_local" --key-lb 0 --client-lb 0 --flip-auto 0 \
        --enable-debug-command yes &&
      py tests/tornread.py --port "$PORT" --label "$1-$shape" --seconds 15 \
        --max-violations 1 --geometry debug --require-atomic "$atomic" \
        --require-mode "$mode" --require-read-local "$read_local" --require-reorder "$effective_reorder" \
        --read-mode "$shape" --writer-kind "$writer" --json "$TMPDIR/$shape.json" \
        >"$TMPDIR/$shape.log" 2>&1; then
      ok "$label"
    else
      bad "$label" "see $TMPDIR/$shape.log and $SRVLOG"
    fi
    stop
  done
}

job_tornhold(){
  local prefix mode read_local engine atomic boot_fn=boot writer=mset shape label effective_reorder=0
  local control=()
  IFS=- read -r prefix mode read_local engine atomic <<< "$1"
  [ "$mode" != 1s ] || boot_fn=boot_fused
  [ "$mode" != 1s ] || effective_reorder=${GATE_TORNREAD_REORDER:-0}
  [ "$atomic" != 0 ] || writer=exec
  for shape in getmget getmget-seq; do
    label="tornhold $shape ($mode read-local $read_local $engine atomic $atomic)"
    row_begin "$label" "requested_reorder=${GATE_TORNREAD_REORDER:-0} effective_reorder=$effective_reorder"
    control=(); [ "$shape" != getmget-seq ] || control=(--getmget-sequential)
    if "$boot_fn" "$CANDIDATE_BINARY" --net-io "$engine" --atomic "$atomic" \
        --reorder "$effective_reorder" \
        --read-local "$read_local" --key-lb 0 --client-lb 0 --flip-auto 0 \
        --enable-debug-command yes &&
      py tests/tornread.py --port "$PORT" --label "$1-$shape" --seconds 15 \
        --max-violations 1 --geometry debug --require-atomic "$atomic" \
        --require-mode "$mode" --require-read-local "$read_local" --require-reorder "$effective_reorder" \
        --read-mode getmget --depth 1 --order ab --lag-noise 2 --readers 4 \
        --writer-kind "$writer" "${control[@]}" --json "$TMPDIR/$shape.json" \
        >"$TMPDIR/$shape.log" 2>&1; then
      ok "$label"
    else
      bad "$label" "see $TMPDIR/$shape.log and $SRVLOG"
    fi
    stop
  done
}

job_tornhold_units(){
  row_begin "tornhold generation/bucket/parser/WB lifetimes (normal and db0)"
  # splitout: the units' parser/WB fixtures run the split executors (ExLoop): split tree.
  if pausable taskset -c "$BUILD_CORES" tools/split_units.sh build -j"$BUILD_JOBS" build/tornread-unit build/tornhold-db0-unit \
      >"$TMPDIR/build.log" 2>&1 &&
      taskset -c "$CORES" build/tornread-unit >"$TMPDIR/unit.log" 2>&1 &&
      taskset -c "$CORES" build/tornhold-db0-unit >>"$TMPDIR/unit.log" 2>&1; then
    ok "tornhold generation/bucket/parser/WB lifetimes (normal and db0)"
  else
    bad "tornhold generation/bucket/parser/WB lifetimes (normal and db0)" "see $TMPDIR/{build,unit}.log"
  fi
}

job_tornhold_progress(){
  local prefix kind mode engine boot_fn=boot label hold_binary="$CANDIDATE_BINARY" ptrace_binary='' window_ok=1
  IFS=- read -r prefix kind mode engine <<< "$1"
  [ "$mode" != 1s ] || boot_fn=boot_fused
  label="tornhold $kind cleanup progress ($mode $engine atomic 0)"
  row_begin "$label"
  if [ "$kind" = progress ]; then
    # TCP backlog alone cannot prove a continuously nonempty ROB. Pair the live
    # cleanup counters with the exact sliding-window schedule; the override is
    # the matching unit linked from an isolated negative-control image's objects.
    taskset -c "$CORES" "${GATE_TORNHOLD_PROGRESS_UNIT:-build/tornread-unit}" --progress \
        >"$TMPDIR/window.log" 2>&1 || window_ok=0
  fi
  local placement=()
  if [ "$kind" = flip ]; then
    hold_binary="$PWD/tests/tornhold_progress.py"
    ptrace_binary=$(mode_binary flip)  # splitout: the wrapper execs the server itself
    # The migrating reader is placed by reconnecting until it lands on a chosen IO,
    # which balanced accept (1.1.1 default) never does: keep the kernel's spread.
    placement=(--accept-balance 0)
  fi
  if [ "$window_ok" = 1 ] &&
      TORNHOLD_PTRACE_BINARY="$ptrace_binary" "$boot_fn" "$hold_binary" --net-io "$engine" --atomic 0 --read-local 0 \
      --key-lb 0 --client-lb 0 --flip-auto 0 --enable-debug-command yes "${placement[@]}" &&
      py tests/tornhold_progress.py --port "$PORT" --case "$kind" --seconds 30 \
      --json "$TMPDIR/progress.json" >"$TMPDIR/progress.log" 2>&1; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/{window,progress}.log and $SRVLOG"
  fi
  stop
}

job_atomic_batteries(){
# Explicit ON boot plus the non-vacuous epoch-MVCC gates. atomic_torn includes its own OFF control,
# predecessor/promotion counters, overlapping writers, window liveness, and live CONFIG flips.
local ryow_args=()
case "${GATE_PROOF_NO_RATES:-0}" in
  0) ;;
  1)
    # A lane may be authorized for correctness but not performance measurement.
    # Only partial diagnostic jobs can omit the battery's existing rate check;
    # full gate/receipt semantics remain unchanged, and the driver prints SKIP.
    [ "${GATE_PARTIAL:-0}" = 1 ] || { echo 'GATE_PROOF_NO_RATES requires selected partial jobs' >&2; return 1; }
    ryow_args=(--no-rate-assertions);;
  *) echo 'GATE_PROOF_NO_RATES must be 0 or 1' >&2; return 1;;
esac
txn_proof_boot "$CANDIDATE_BINARY" --atomic 1 --key-lb 0 --flip-auto 0 --enable-debug-command yes || bad "atomic release boot"
row_begin "atomic torn/window battery"
py tests/atomic_torn.py 127.0.0.1 $PORT --release-build >$TMPDIR/gate-atomic-torn.txt 2>&1 \
    && ok "atomic torn/window battery" || bad "atomic torn/window battery" "see $TMPDIR/gate-atomic-torn.txt"
row_begin "atomic RYOW/mixed-write battery"
py tests/atomic_ryow.py 127.0.0.1 $PORT "${ryow_args[@]}" >$TMPDIR/gate-atomic-ryow.txt 2>&1 \
    && ok "atomic RYOW/mixed-write battery" || bad "atomic RYOW/mixed-write battery" "see $TMPDIR/gate-atomic-ryow.txt"
row_begin "atomic owner-local hazard battery"
py tests/atomic_hazards.py 127.0.0.1 $PORT >$TMPDIR/gate-atomic-hazards.txt 2>&1 \
    && ok "atomic owner-local hazard battery" \
    || bad "atomic owner-local hazard battery" "see $TMPDIR/gate-atomic-hazards.txt"
stop
row_begin "atomic shutdown invariants"
shutdown_clean \
    && ok "atomic shutdown invariants" || bad "atomic shutdown invariants"
}

txniso_checks(){
  local mode=$1 atomic=$2 log=$3 passed=1 boot_fn=boot
  [ "$mode" != 1s ] || boot_fn=boot_fused
  py tests/txniso.py 127.0.0.1 "$PORT" --mode "$mode" >"$log" 2>&1 || passed=0
  unit_ready atomic-survivors-unit \
      && taskset -c "$CORES" ./build/atomic-survivors-unit txn_intents >>"$log" 2>&1 \
      && taskset -c "$CORES" ./build/atomic-survivors-unit txn_help >>"$log" 2>&1 \
      && taskset -c "$CORES" ./build/atomic-survivors-unit txnorder_placement >>"$log" 2>&1 || passed=0
  stop
  "$boot_fn" "$CANDIDATE_BINARY" --atomic "$atomic" --enable-debug-command yes \
      --key-lb 0 --client-lb 0 --flip-auto 0 --appendonly yes --appendfsync no \
      && py tests/txniso.py 127.0.0.1 "$PORT" --mode "$mode" --only V4 >>"$log" 2>&1 \
      || passed=0
  stop
  [ "$passed" = 1 ]
}

txngroup_checks(){
  local mode=$1 log=$2 passed=1 boot_fn=boot
  [ "$mode" != 1s ] || boot_fn=boot_fused
  py tests/txngroup.py 127.0.0.1 "$PORT" --mode "$mode" >"$log" 2>&1 || passed=0
  unit_ready atomic-survivors-unit \
      && taskset -c "$CORES" ./build/atomic-survivors-unit txn_group >>"$log" 2>&1 || passed=0
  stop
  "$boot_fn" "$CANDIDATE_BINARY" --atomic 1 --enable-debug-command yes \
      --key-lb 0 --client-lb 0 --flip-auto 0 --appendonly yes --appendfsync no \
      && py tests/txngroup.py 127.0.0.1 "$PORT" --mode "$mode" --only AOF >>"$log" 2>&1 \
      || passed=0
  stop
  [ "$passed" = 1 ]
}

job_fused(){
# ---- FUSED mode: one boot per atomic mode, coarse three-stream production subset --------------
local AT=${1##*-}
  row_begin "fused boot line (atomic $AT)"
  if boot_fused "$CANDIDATE_BINARY" --atomic "$AT" --enable-debug-command yes; then
    FUSED_INFO=$(redis-cli -h 127.0.0.1 -p "$PORT" INFO server 2>/dev/null | tr -d '\r')
    FUSED_MODE=$(printf '%s\n' "$FUSED_INFO" | sed -n 's/^thread_mode://p')
    [ "$FUSED_MODE" = 1s ] \
        && grep -Eq '^tomokv-cpp: .*thread-mode=1s,.*read-local=0([,[:space:]]|$)' "$SRVLOG" \
        && ok "fused boot line (atomic $AT)" \
        || bad "fused boot line (atomic $AT)" "wire mode=$FUSED_MODE; banner must say read-local=0; see $SRVLOG"
  else
    bad "fused boot line (atomic $AT)" "server did not boot; see $SRVLOG"
  fi
  for t in s6 multi_exec edgeproto atomfix; do
    row_begin "fused $t battery (atomic $AT)"
    py tests/feature_atomic.py 127.0.0.1 "$PORT" "$AT" python3 "tests/$t.py" 127.0.0.1 "$PORT" >"$TMPDIR/gate-fused-$t-$AT.txt" 2>&1 \
        && ok "fused $t battery (atomic $AT)" \
        || bad "fused $t battery (atomic $AT)" "see $TMPDIR/gate-fused-$t-$AT.txt"
  done
  row_begin "fused spinprobe battery (atomic $AT)"
  py tests/spinprobe.py "$PORT" "$SRV" >"$TMPDIR/gate-fused-spinprobe-$AT.txt" 2>&1 \
      && ok "fused spinprobe battery (atomic $AT)" \
      || bad "fused spinprobe battery (atomic $AT)" \
             "see $TMPDIR/gate-fused-spinprobe-$AT.txt"
  row_begin "fused shutdown report (atomic $AT)"
  stop
  FUSED_REPORT_MODE=$(shutdown_value thread_mode)
  FUSED_REPORT_KIND=$(shutdown_value work.kind)
  shutdown_clean && [ "$FUSED_REPORT_MODE" = 1s ] && [ "$FUSED_REPORT_KIND" = fused ] \
      && ok "fused shutdown report (atomic $AT)" \
      || bad "fused shutdown report (atomic $AT)" \
             "mode=$FUSED_REPORT_MODE kind=$FUSED_REPORT_KIND; see $SRVLOG"
  row_begin "fused txn_nx battery (atomic $AT)"
  boot_fused "$CANDIDATE_BINARY" --atomic "$AT" --enable-debug-command yes \
      --key-lb 0 --client-lb 0 --flip-auto 0 \
      && py tests/txn_nx.py 127.0.0.1 "$PORT" >"$TMPDIR/gate-fused-txn-nx-$AT.txt" 2>&1 \
      && ok "fused txn_nx battery (atomic $AT)" \
      || bad "fused txn_nx battery (atomic $AT)" "see $TMPDIR/gate-fused-txn-nx-$AT.txt"
  stop
  row_begin "fused txniso battery (atomic $AT)"
  boot_fused "$CANDIDATE_BINARY" --atomic "$AT" --enable-debug-command yes \
      --key-lb 0 --client-lb 0 --flip-auto 0 \
      && txniso_checks 1s "$AT" "$TMPDIR/gate-fused-txniso-$AT.txt" \
      && ok "fused txniso battery (atomic $AT)" \
      || bad "fused txniso battery (atomic $AT)" "see $TMPDIR/gate-fused-txniso-$AT.txt"
  stop
}

job_rlfix5(){
  local case=$1 mode ns engine boot_fn passed label unit_root controls=1
  local oracle_port=$((PORT+1)) oracle_ready=0 oracle_dir
  local oracle_bin=${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}
  py tests/rlfix5_gate_test.py >"$TMPDIR/fixture-controls.log" 2>&1 || controls=0
  local proof_root="$RUN_DIR/rlfix5"
  local proof_make=("RLFIX5_BUILD_DIR=$proof_root/counts"
                    "RLFIX5_REPORT_DIR=$proof_root/reports"
                    "RLFIX5_STAMP=$proof_root/scopes.stamp")
  unit_root=${GATE_RLFIX5_UNITS:-$proof_root/counts/scopes/post}
  if [ -z "${GATE_RLFIX5_UNITS:-}" ]; then
    if tools/build_fresh.sh && cmp -s "$CANDIDATE_BINARY" build/tomokv &&
        make -q TOMO_SPLIT_BUILD=1 BUILD_ROOT=build/split build/split/tomokv-split &&
        cmp -s "$SPLIT_BINARY" build/split/tomokv-split; then
      # The three rlfix5 families share this target and its probe outputs. Concurrent slots
      # once ran the recipe together: one strip read a probe another's linker was rewriting
      # (landing gate-run.0IGVkV). The first holder builds; the others then find it fresh.
      mkdir -p "$proof_root"
      if ! pausable flock "$proof_root/scopes.lock" \
          taskset -c "$BUILD_CORES" make -j"$BUILD_JOBS" -o build/tomokv -o build/split/tomokv-split -f Makefile -f tools/rlfix5.mk \
          "${proof_make[@]}" "$proof_root/scopes.stamp" >"$TMPDIR/build.log" 2>&1 ||
          ! make -o build/tomokv -o build/split/tomokv-split -f Makefile -f tools/rlfix5.mk -q "${proof_make[@]}" "$proof_root/scopes.stamp"; then
        unit_root="$TMPDIR/missing"
      fi
    else
      echo 'External candidate needs matching GATE_RLFIX5_UNITS' >"$TMPDIR/build.log"
      unit_root="$TMPDIR/missing"
    fi
  fi
  for mode in 1s; do
    label="rlfix5 $case ($mode)"; passed=$controls; row_begin "$label"
    guard_port "$oracle_port"
    oracle_dir=$(mktemp -d "$TMPDIR/oracle.XXXXXX")
    taskset -c "$CORES" "$oracle_bin" --port "$oracle_port" --bind 127.0.0.1 \
        --save '' --appendonly no --dir "$oracle_dir" >"$TMPDIR/oracle-$mode.log" 2>&1 &
    GLOBCASE_ORACLE=$!; oracle_ready=0
    for _ in $(seq 100); do
      kill -0 "$GLOBCASE_ORACLE" 2>/dev/null || break
      if [ "$(port_listeners "$oracle_port")" = "$GLOBCASE_ORACLE" ] &&
          (exec 3<>/dev/tcp/127.0.0.1/"$oracle_port") 2>/dev/null; then oracle_ready=1; break; fi
      sleep .1
    done
    if [ "$oracle_ready" = 1 ]; then
      py tests/rlfix5.py 127.0.0.1 "$oracle_port" --case "$case" --oracle \
          >"$TMPDIR/oracle-proof-$mode.log" 2>&1 || passed=0
    else passed=0; fi
    kill -TERM "$GLOBCASE_ORACLE" 2>/dev/null
    if ! timeout --kill-after=1 10 tail --sleep-interval=.1 --pid="$GLOBCASE_ORACLE" -f /dev/null; then
      passed=0; kill -KILL "$GLOBCASE_ORACLE" 2>/dev/null
    fi
    wait "$GLOBCASE_ORACLE" 2>/dev/null || passed=0; GLOBCASE_ORACLE=0
    # The linked fixture declares the gate's 8-CPU 6:2 topology from its own affinity.
    # Job shells inherit the slot's small load set, so pin it to the server cores.
    for ns in normal db0; do
      taskset -c "$CORES" "${unit_root}-$ns/probe" "witness-$case" "$mode" 1 1 0 \
          >"$TMPDIR/unit-$case-$mode-$ns.log" 2>&1 || passed=0
      if [ "$case" = no-yes ]; then
        taskset -c "$CORES" "${unit_root}-$ns/probe" witness-mget-no-yes "$mode" 1 1 0 \
            >"$TMPDIR/unit-mget-$mode-$ns.log" 2>&1 || passed=0
      fi
    done
    boot_fn=boot; [ "$mode" != 1s ] || boot_fn=boot_fused
    for engine in uring epoll; do
      if "$boot_fn" "$CANDIDATE_BINARY" --thread-mode "$mode" --net-io "$engine" \
          --read-local 1 --atomic 1 --enable-debug-command yes --key-lb 0 --client-lb 0 --flip-auto 0 &&
          py tests/rlfix5.py 127.0.0.1 "$PORT" --case "$case" \
              >"$TMPDIR/live-$case-$mode-$engine.log" 2>&1; then :; else passed=0; fi
      stop
    done
    [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/unit-* and live-* logs"
  done
}

job_rlfix3_info(){
  local mode engine lane launch_fn label unit=${GATE_RLFIX3_INFO_UNIT:-build/rlfix3-info-unit}
  local db0_unit=${GATE_RLFIX3_INFO_DB0_UNIT:-build/rlfix3-info-db0-unit}
  # A frozen PRE-linked witness can accompany --candidate-binary for PRE proof.
  local built=0
  if [ -n "${GATE_RLFIX3_INFO_UNIT:-}" ]; then
    [ -x "$unit" ] && [ -x "$db0_unit" ] && built=1
  # Default native witnesses belong to this fresh local server. An external
  # PRE/PAD candidate must explicitly supply its matching native witnesses;
  # otherwise a POST helper could make an unfixed external INFO handler pass.
  elif tools/build_fresh.sh && cmp -s "$CANDIDATE_BINARY" build/tomokv && \
      pausable taskset -c "$BUILD_CORES" make -j"$BUILD_JOBS" build/rlfix3-info-unit build/rlfix3-info-db0-unit \
      >"$TMPDIR/build.log" 2>&1 && make -q build/rlfix3-info-unit build/rlfix3-info-db0-unit; then built=1; fi
  [ "$built" = 1 ] || echo 'INFO native witness build/pairing refused; external candidates need matching GATE_RLFIX3_INFO_{,DB0_}UNIT' >>"$TMPDIR/build.log"
  for mode in 1s 2s; do
    launch_fn=boot; [ "$mode" != 1s ] || launch_fn=boot_fused
    for engine in epoll uring; do for lane in 0 1; do
      [ "$mode" != 2s ] || [ "$lane" = 0 ] || continue
      label="INFO selective collection ($mode, $engine, read-local $lane)"
      row_begin "$label"
      if [ "$built" = 1 ] && "$launch_fn" "$CANDIDATE_BINARY" \
          --net-io "$engine" --read-local "$lane" --atomic 1 && \
          py tests/rlfix3_info.py 127.0.0.1 "$PORT" --unit "$unit" --unit "$db0_unit" \
          >"$TMPDIR/info-$mode-$engine-$lane.log" 2>&1; then
        ok "$label"
      else
        bad "$label" "see $TMPDIR/info-$mode-$engine-$lane.log, build.log and $SRVLOG"
      fi
      stop
    done; done
  done
}

job_rlfix3_zc(){
  local mode engine lane launch_fn label
  # One row per mode/engine/lane, before quick exit: DQ=DF=+8.
  # The serverless witness explains why this capability is read-only zero.
  g++ -std=c++20 -O2 -march=native -pthread -I. tests/rlfix3_lifetime.cc \
      -o "$TMPDIR/rlfix3-lifetime" >"$TMPDIR/lifetime.log" 2>&1 && \
      "$TMPDIR/rlfix3-lifetime" >>"$TMPDIR/lifetime.log" 2>&1
  local lifetime_rc=$?
  for mode in 1s 2s; do
    launch_fn=boot; [ "$mode" != 1s ] || launch_fn=boot_fused
    for engine in epoll uring; do for lane in 0 1; do
      [ "$mode" != 2s ] || [ "$lane" = 0 ] || continue
      label="read-local borrow capability ($mode, $engine, read-local $lane)"
      row_begin "$label"
      if [ "$lifetime_rc" = 0 ] && "$launch_fn" "$CANDIDATE_BINARY" \
          --net-io "$engine" --read-local "$lane" --atomic 1 && \
          py tests/rlfix3_zc.py 127.0.0.1 "$PORT" \
          >"$TMPDIR/zc-$mode-$engine-$lane.log" 2>&1; then
        ok "$label"
      else
        bad "$label" "see $TMPDIR/zc-$mode-$engine-$lane.log, lifetime.log and $SRVLOG"
      fi
      stop
    done; done
  done
}

job_bplus(){
# ---- B+ pending-atomic filter: negative keys stay local, touched keys lower whole commands -----
# DEBUG geometry makes false positives impossible in these arms: A/B share one physical shard but
# use distinct filter cells, as do P/C on the other participating owner. ATOMIC-COMMIT-DELAY holds
# A/P after raw install and atomic_commit_holds proves the reserved/unpublished window was sampled.
# bplus.py gathers nine connections on IO 0 by reconnecting; balanced accept (1.1.1 default)
# never places them there, so this boot keeps the kernel's spread (--accept-balance 0).
boot_fused "$CANDIDATE_BINARY" --atomic 1 --read-local 1 \
    --key-lb 0 --client-lb 0 --flip-auto 0 --enable-debug-command yes --accept-balance 0 \
    || bad "B+ read-local purpose boot"
row_begin "B+ held-group GET/MGET filter battery"
py tests/bplus.py 127.0.0.1 "$PORT" >$TMPDIR/gate-bplus.txt 2>&1 \
    && ok "B+ held-group GET/MGET filter battery" \
    || bad "B+ held-group GET/MGET filter battery" "see $TMPDIR/gate-bplus.txt"
# Lane admission on the same armed boot: the debug cap makes 16 clients pipelining 64 GETs
# deterministically enter pressure. Require fired cap/quota counters, exact clean local
# completions, retired INFO keys absent, and separate mixed order/RYOW checks.
# The existing core route row observes actual owner-task publication under deterministic pressure.
row_begin "read-local lane admission battery"
py tests/read_local_lane.py 127.0.0.1 "$PORT" >$TMPDIR/gate-read-local-lane.txt 2>&1 \
    && ok "read-local lane admission battery" \
    || bad "read-local lane admission battery" "see $TMPDIR/gate-read-local-lane.txt"
# RL1: the held head MSET prevents retirement while INFO must report N local MGETs.
# These two rows, like the unit above, are collected BEFORE the quick-tier exit.
row_begin "read-local MGET fence battery (1s)"
py tests/read_local_lane.py 127.0.0.1 "$PORT" --mget-fence \
    >$TMPDIR/gate-rlfence-1s.txt 2>&1 \
    && ok "read-local MGET fence battery (1s)" \
    || bad "read-local MGET fence battery (1s)" "see $TMPDIR/gate-rlfence-1s.txt"
# RL4.3: each row requires exact local-miss accounting and keymiss delivery.
# Both collection sites precede the quick-tier exit: DQ=DF=+2; EXPECT is owner-owned.
row_begin "read-local GET miss battery (1s)"
py tests/rlfix.py 127.0.0.1 "$PORT" --case miss >$TMPDIR/gate-rlfix-miss-1s.txt 2>&1 \
    && ok "read-local GET miss battery (1s)" \
    || bad "read-local GET miss battery (1s)" "see $TMPDIR/gate-rlfix-miss-1s.txt"
# RL4.4: precise DEL/UNLINK plus same-key RYOW; multi-key control stays broad.
# These two rows also precede quick exit: RL4.3+RL4.4 total DQ=DF=+4.
row_begin "read-local one-key delete battery (1s)"
py tests/rlfix.py 127.0.0.1 "$PORT" --case delete >$TMPDIR/gate-rlfix-del-1s.txt 2>&1 \
    && ok "read-local one-key delete battery (1s)" \
    || bad "read-local one-key delete battery (1s)" "see $TMPDIR/gate-rlfix-del-1s.txt"
stop

stop
}

job_acl_recheck(){
# ---- ACL recheck over a CODED reply: exactly one reply per blocking command -------------------
# A blocking command's reply is discarded and replaced when the live ACL denies it at retire. A
# timeout answers "*-1" / "_", which are ReplyCode-carried, so a discard that clears only the byte
# buffer leaves the code standing and puts TWO replies on the wire. Its own boot in each thread
# mode: the battery creates an ACL user, and a live non-default user makes acl_active() true for
# everything else sharing the boot. Verified discriminating -- with Op::clear_reply() reverted to
# op.reply.clear() the four timeout rows fail and the rest pass.
boot "$CANDIDATE_BINARY" --enable-debug-command yes || bad "ACL-recheck reply boot (2s)"
row_begin "ACL recheck one-reply battery (2s)"
py tests/aclreply.py 127.0.0.1 "$PORT" >$TMPDIR/gate-aclreply-2s.txt 2>&1 \
    && ok "ACL recheck one-reply battery (2s)" \
    || bad "ACL recheck one-reply battery (2s)" "see $TMPDIR/gate-aclreply-2s.txt"
stop
boot_fused "$CANDIDATE_BINARY" --enable-debug-command yes || bad "ACL-recheck reply boot (1s)"
row_begin "ACL recheck one-reply battery (1s)"
py tests/aclreply.py 127.0.0.1 "$PORT" >$TMPDIR/gate-aclreply-1s.txt 2>&1 \
    && ok "ACL recheck one-reply battery (1s)" \
    || bad "ACL recheck one-reply battery (1s)" "see $TMPDIR/gate-aclreply-1s.txt"
stop
}

job_aclfix(){
# ---- round-4 ACL reproductions: each row boots its own listener (tests/aclfix.py) -------------
# sort CC4.8, streams-name CC4.9, save-load CC4.10, capacity CC4.24, wake-pop AT4.4 and
# wake-scatter AT4.6, in both thread modes on this slot's CORES/PORT: 16 shards, 2s at
# GATE_RATIO, 1s with read-local 1. Expectations are Redis 7.4.10 replies; the woken rows also
# require the element/PEL state the denial must leave. A row stays under 60 s (capacity's
# 65535 create/delete pairs plus the live-slot ceiling are about 8 s here).
  local mode case label databases passed
  for mode in 1s 2s; do
    for case in sort streams-name save-load capacity wake-pop wake-scatter; do
      label="aclfix $case ($mode)"
      row_begin "$label"
      passed=1
      for databases in 1 16; do
        py tests/aclfix.py --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" \
            --mode "$mode" --ratio "$GATE_RATIO" --case "$case" --databases "$databases" \
            --output "$TMPDIR/aclfix-$case-$mode-db$databases" \
            >"$TMPDIR/aclfix-$case-$mode-db$databases.log" 2>&1 || passed=0
      done
      [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/aclfix-$case-$mode-db*.log"
    done
  done
}

# datafix1: one aggregate row per issue; each battery owns every declared engine/mode leg.
job_cmdfix2(){
  local case=$1 label="cmdfix2 $1 vs Redis 7.4 (all legs)"
  row_begin "$label"
  py tests/cmdfix2.py --case "$case" --binary "$CANDIDATE_BINARY" \
      --oracle "$REDIS74_ROOT/src/redis-server" --port "$PORT" --cores "$CORES" \
      --ratio "$GATE_RATIO" --output "$TMPDIR/proof" >"$TMPDIR/proof.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/proof.log"
}

job_datafix1_geo(){
  row_begin "datafix1 GEO grammar (both engines and modes)"
  py tests/datafix1_geo.py --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" \
      --ratio "$GATE_RATIO" --output "$TMPDIR/proof" >"$TMPDIR/proof.log" 2>&1 \
      && ok "datafix1 GEO grammar (both engines and modes)" \
      || bad "datafix1 GEO grammar (both engines and modes)" "see $TMPDIR/proof.log"
}

job_datafix1_spop(){
  row_begin "datafix1 SPOP encodings (both engines and modes)"
  py tests/datafix1_spop.py --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" \
      --ratio "$GATE_RATIO" --output "$TMPDIR/proof" >"$TMPDIR/proof.log" 2>&1 \
      && ok "datafix1 SPOP encodings (both engines and modes)" \
      || bad "datafix1 SPOP encodings (both engines and modes)" "see $TMPDIR/proof.log"
}

job_datafix1_lists(){
  row_begin "datafix1 list demotion (both engines and modes)"
  py tests/datafix1_lists.py --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" \
      --ratio "$GATE_RATIO" --output "$TMPDIR/proof" >"$TMPDIR/proof.log" 2>&1 \
      && ok "datafix1 list demotion (both engines and modes)" \
      || bad "datafix1 list demotion (both engines and modes)" "see $TMPDIR/proof.log"
}

job_datafix1_locale(){
  row_begin "datafix1 SORT locale (both engines and modes)"
  py tests/datafix1_locale.py --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" \
      --ratio "$GATE_RATIO" --output "$TMPDIR/proof" >"$TMPDIR/proof.log" 2>&1 \
      && ok "datafix1 SORT locale (both engines and modes)" \
      || bad "datafix1 SORT locale (both engines and modes)" "see $TMPDIR/proof.log"
}

job_datafix1_bitfield(){
  row_begin "datafix1 BITFIELD bounds (both engines and modes)"
  py tests/datafix1_bitfield.py --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" \
      --ratio "$GATE_RATIO" --output "$TMPDIR/proof" >"$TMPDIR/proof.log" 2>&1 \
      && ok "datafix1 BITFIELD bounds (both engines and modes)" \
      || bad "datafix1 BITFIELD bounds (both engines and modes)" "see $TMPDIR/proof.log"
}

job_datafix1_hexpire(){
  row_begin "datafix1 HEXPIRE precedence (both engines and modes)"
  py tests/datafix1_hexpire.py --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" \
      --ratio "$GATE_RATIO" --output "$TMPDIR/proof" >"$TMPDIR/proof.log" 2>&1 \
      && ok "datafix1 HEXPIRE precedence (both engines and modes)" \
      || bad "datafix1 HEXPIRE precedence (both engines and modes)" "see $TMPDIR/proof.log"
}

job_datafix1_randscan(){
  row_begin "datafix1 RAND/SCAN errors (both engines and modes)"
  py tests/datafix1_randscan.py --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" \
      --ratio "$GATE_RATIO" --output "$TMPDIR/proof" >"$TMPDIR/proof.log" 2>&1 \
      && ok "datafix1 RAND/SCAN errors (both engines and modes)" \
      || bad "datafix1 RAND/SCAN errors (both engines and modes)" "see $TMPDIR/proof.log"
}

job_sort(){
# ---- SORT's dynamic keys: exact production gate geometry, both atomic modes -------------------
# The default SORT leg requires 16 shards at 6:2; GATE_TXN_FUSED=1 selects its explicit
# eight-thread fused leg. Both prove actual distinct BY/GET/STORE owners with DEBUG SHARDS.
# No same-owner or one-owner run can satisfy this row.
local sort_mode=2s sort_geometry=(--ratio 6:2)
if [ "${GATE_TXN_FUSED:-0}" = 1 ]; then
  sort_mode=1s
  sort_geometry=(--key-lb 0 --client-lb 0 --flip-auto 0)
fi
for AT in 0 1; do
  txn_proof_boot "$CANDIDATE_BINARY" "${sort_geometry[@]}" --atomic "$AT" --enable-debug-command yes \
      || bad "cross-owner SORT boot (atomic $AT)"
  row_begin "cross-owner SORT battery (atomic $AT)"
  py tests/sort.py 127.0.0.1 "$PORT" 17 "$sort_mode" >$TMPDIR/gate-sort-$AT.txt 2>&1 \
      && ok "cross-owner SORT battery (atomic $AT)" \
      || bad "cross-owner SORT battery (atomic $AT)" "see $TMPDIR/gate-sort-$AT.txt"
  stop
done
}

job_bugs5(){
  # Each row contains every declared mode/engine/atomic leg. Collection is
  # before the quick exit: DQ=+3, DF=+3; EXPECT_* remains owner-maintained.
  local test mode engine atomic boot_fn failed label battery
  for test in scancompact slowlog_identity read_local_lfu; do
    label="bugs5 $test (both modes, both engines, atomic 0/1)"
    case "$test" in
      scancompact) battery=concur;;
      slowlog_identity) battery=slowlog;;
      read_local_lfu) battery=read_local_lane;;
    esac
    row_begin "$label"
    failed=0
    for mode in 1s; do for engine in uring epoll; do for atomic in 0 1; do
      boot_fn=boot
      [ "$mode" != 1s ] || boot_fn=boot_fused
      if "$boot_fn" "$CANDIDATE_BINARY" --net-io "$engine" --atomic "$atomic" \
          --read-local 1 --enable-debug-command yes --key-lb 0 --client-lb 0 --flip-auto 0; then
        py "tests/$test.py" 127.0.0.1 "$PORT" \
            >"$TMPDIR/$test-$mode-$engine-$atomic.log" 2>&1 || failed=1
        # Retain the established battery in every declared leg, even when the
        # new witness fails on PRE. A failed arm must not skip its controls.
        # The threshold-zero identity witness leaves the per-owner slowlog
        # escalation countdown armed. Its legacy battery needs fresh state to
        # witness a NEW escalation, as it does in its original gate job.
        stop
        if "$boot_fn" "$CANDIDATE_BINARY" --net-io "$engine" --atomic "$atomic" \
            --read-local 1 --enable-debug-command yes --key-lb 0 --client-lb 0 --flip-auto 0; then
          py "tests/$battery.py" 127.0.0.1 "$PORT" \
              >"$TMPDIR/$test-control-$mode-$engine-$atomic.log" 2>&1 || failed=1
        else failed=1; fi
      else failed=1; fi
      stop
    done; done; done
    if [ "$failed" = 0 ]; then ok "$label"
    else bad "$label" "see $TMPDIR/$test-*.log"; fi
  done
}

# txnfix4: round-5 CD5.3/CD5.4/CD5.5/CD5.6/TM5.1. tests/txnfix4.py boots every leg itself
# (2s and 1s, atomic 0/1, DB 1/16, the 1s DB16 legs with read-local armed) plus the Redis 7.4
# oracle on $PORT+1, pinned to $CORES. The hash row also runs its serverless capture fixture
# against the source build's own objects.
job_txnfix4(){
  local case=$1 label failed=0
  case "$case" in
    oom) label='txnfix4 CD5.4 movers under maxmemory change nothing or run (all legs)';;
    watch) label='txnfix4 CD5.5 multi-key pops abort a WATCH (all legs)';;
    crash) label='txnfix4 CD5.6 WATCH, multi-key pop, CLIENT TRACKING (all legs)';;
    hash) label='txnfix4 CD5.3 lapsed hash fields during a capture (all legs)';;
    placement) label='txnfix4 TM5.1 execfix proves two owners (all legs)';;
    *) echo "unknown txnfix4 case $case" >&2; return 2;;
  esac
  row_begin "$label"
  if [ "$case" = hash ] && [ "$CANDIDATE_BINARY" = "$PWD/build/tomokv" ]; then
    { taskset -c "$BUILD_CORES" make -f Makefile -f tests/txnfix4.mk -j"$BUILD_JOBS" \
          build/txnfix4-hash-unit build/txnfix4-hash-db0-unit &&
      taskset -c "$CORES" build/txnfix4-hash-unit &&
      taskset -c "$CORES" build/txnfix4-hash-db0-unit; } >"$TMPDIR/hash-unit.log" 2>&1 || failed=1
  fi
  py tests/txnfix4.py --binary "$CANDIDATE_BINARY" --oracle "$REDIS74_ROOT/src/redis-server" \
      --cores "$CORES" --port "$PORT" --engine "${GATE_NET_IO:-uring}" --ratio "$GATE_RATIO" \
      --case "$case" --output "$TMPDIR/$case" >"$TMPDIR/$case.log" 2>&1 || failed=1
  [ "$failed" = 0 ] && ok "$label" || bad "$label" "see $TMPDIR/$case.log and $TMPDIR/$case/"
}

job_debug(){
# ---- debug-surface batteries: these drive DEBUG subcommands, hence their own armed boot -------
local AT=${1##*-} mode=2s
  [ "${GATE_TXN_FUSED:-0}" != 1 ] || mode=1s
  txn_proof_boot "$CANDIDATE_BINARY" --atomic $AT --enable-debug-command yes \
      --key-lb 0 --client-lb 0 --flip-auto 0 \
      || bad "debug-surface boot (atomic $AT)"
  # AT1/AT2: exact owner interleavings plus live, witnessed EXEC/hop/wakeup races. Both
  # debug jobs are collected BEFORE the quick exit: +2 quick, +2 full.
  # EXPECT_* remains maintainer-owned. Boot-only balancers are disabled here; the
  # battery verifies its mode with CONFIG GET and never CONFIG SETs an immutable knob.
  row_begin "plain-write lost updates (atomic $AT)"
  py tests/atomic_plain.py --self-test >$TMPDIR/gate-atomic-plain-$AT.txt 2>&1 \
      && unit_ready atomic-survivors-unit \
      && taskset -c "$CORES" ./build/atomic-survivors-unit "plain_$AT" \
          >>$TMPDIR/gate-atomic-plain-$AT.txt 2>&1 \
      && py tests/atomic_plain.py 127.0.0.1 $PORT --atomic "$AT" \
          >>$TMPDIR/gate-atomic-plain-$AT.txt 2>&1 \
      && ok "plain-write lost updates (atomic $AT)" \
      || bad "plain-write lost updates (atomic $AT)" "see $TMPDIR/gate-atomic-plain-$AT.txt"
  # scriptatomic needs the armed boot for its cross-shard section (DEBUG SHARDS proves the group
  # really spans owners; ATOMIC-COMMIT-DELAY / ATOMIC-READ-DELAY widen the window). It flips
  # `atomic` itself as well, so it covers both modes from either boot.
  # execatomic needs the armed boot too: DEBUG SHARD proves its reads really fan out over more
  # than one owner, and ATOMIC-FANOUT-DEFER parks all but the lead fragment of a cross-shard read
  # so a whole transaction can commit inside the fan-out on demand. It flips `atomic` itself, so
  # either boot covers both modes.
  # execiso is the in-EXEC half of the same story and needs the same armed boot: DEBUG SHARD proves
  # its reads fan out over more than one owner, and ATOMIC-FANOUT-DEFER now parks MULTI-child
  # fragments too, so a foreign transaction can be made to commit BETWEEN two fragments of one
  # in-EXEC read on demand. It flips `atomic` itself, so either boot covers both modes. Its armed
  # arms all assert atomic_exec_read_cuts advanced, so the row cannot print PASS on a run where the
  # transaction never entered the read-cut machinery.
  # execfix needs the armed boot for DEBUG SHARD: without it a "two-owner transaction" arm could
  # silently be a same-owner arm, and every write-loss row below would pass for the wrong reason.
  # It flips `atomic` itself, so either boot covers both modes. Its rows assert counters as well as
  # data -- atomic_predecessor_reads must stay 0 (the resolver never answered from a parked
  # predecessor) and atomic_gauge_underflows must stay 0 (the store returned exactly the version
  # bytes it charged) -- and a build that cannot report either counter FAILS rather than passing.
  # xscript needs the armed boot for the same reason plus one of its own. In 1.1 a writing
  # multi-shard script claims its keys first: SCRIPT-APPLY-DEFER holds it claimed and run but not
  # applied, which lands a plain write on its claims on demand (atomic_txn_writer_marks, claim
  # intents). The optimistic reservation (SCRIPT-STAGE-DEFER, script_keys_armed /
  # script_write_tickets_forced / script_group_occ_retries) now belongs to a script running on a
  # warm read-only hint; xscript seeds that hint itself and races it there.
  # xscript_claimfirst (claim11b) is the claim-first lane's own directed battery, in the same two
  # boots right after xscript: two more rows before the quick exit, DQ=+2, DF=+2 (labels
  # "xscript_claimfirst battery (atomic 0|1)" after "xscript battery (atomic 0|1)").
  # multirace is the withdrawn-candidate half of multires and needs the same armed boot: DEBUG
  # SHARD is what proves the aborting MSETNX's blocker really lives on an owner other than its
  # victims', without which the install-then-veto race cannot occur and every round would pass for
  # the wrong reason. Its armed cases assert atomic_exec_order_holds advanced, so the row cannot
  # print PASS on a run where no transaction fragment ever met an undecided same-connection unit,
  # and its committed-MSETNX control asserts read-your-own-writes still crosses the two units --
  # a "fix" that merely hid the group's candidate would fail there.
  for t in lbsignals slowlog atomfix scriptatomic execatomic execiso execfix multires multirace session_monotonic xacct xmove xscript xscript_claimfirst txn_nx txniso; do
    FEATURE_ARGS=()
    { [ "$t" = xmove ] || [ "$t" = xacct ]; } && [ "${GATE_PROOF_NO_RATES:-0}" != 1 ] && FEATURE_ARGS+=(--release-build)
    row_begin "$t battery (atomic $AT)"
    # TM4.1: earlier batteries change this live flag. Every label must describe
    # the next battery's actual starting configuration, including txniso.
    if ! py tests/atomic_mode.py 127.0.0.1 "$PORT" "$AT" \
        >"$TMPDIR/gate-$t-$AT-atomic.txt" 2>&1; then
      bad "$t battery (atomic $AT)" "TM4.1: see $TMPDIR/gate-$t-$AT-atomic.txt"
      continue
    fi
    if [ "$t" = txniso ]; then
      txniso_checks "$mode" "$AT" "$TMPDIR/gate-txniso-$AT.txt" \
          && ok "txniso battery (atomic $AT)" \
          || bad "txniso battery (atomic $AT)" "see $TMPDIR/gate-txniso-$AT.txt"
    else
      local battery_ok=1
      py tests/$t.py 127.0.0.1 $PORT "${FEATURE_ARGS[@]}" >$TMPDIR/gate-$t-$AT.txt 2>&1 || battery_ok=0
      if [ "$t" = scriptatomic ]; then
        py tests/scriptatomic_strict.py 127.0.0.1 "$PORT" >>"$TMPDIR/gate-$t-$AT.txt" 2>&1 || battery_ok=0
      fi
      [ "$battery_ok" = 1 ] && ok "$t battery (atomic $AT)" \
          || bad "$t battery (atomic $AT)" "see $TMPDIR/gate-$t-$AT.txt"
    fi
  done
  stop
}

job_txn_group_fused(){
  row_begin "fused txngroup battery (atomic 1)"
  boot_fused "$CANDIDATE_BINARY" --atomic 1 --read-local 1 --enable-debug-command yes \
      --key-lb 0 --client-lb 0 --flip-auto 0 \
      && txngroup_checks 1s "$TMPDIR/gate-fused-txngroup.txt" \
      && ok "fused txngroup battery (atomic 1)" \
      || bad "fused txngroup battery (atomic 1)" "see $TMPDIR/gate-fused-txngroup.txt"
  stop
}

job_txn_group_split(){
  row_begin "txngroup battery (atomic 1)"
  boot "$CANDIDATE_BINARY" --atomic 1 --enable-debug-command yes \
      --key-lb 0 --client-lb 0 --flip-auto 0 \
      && txngroup_checks 2s "$TMPDIR/gate-txngroup.txt" \
      && ok "txngroup battery (atomic 1)" \
      || bad "txngroup battery (atomic 1)" "see $TMPDIR/gate-txngroup.txt"
  stop
}

# Version-order stress needs four distinct executor owners. Existing batteries
# retain GATE_RATIO; only these new split boots request the design's 4:4 geometry.
job_txnorder(){
  local prefix mode_label atomic mode=2s db=1 boot_fn=boot passed=1 case_name
  IFS=- read -r prefix mode_label atomic <<< "$1"
  local label="txnorder battery ($mode_label, atomic $atomic)" log="$TMPDIR/txnorder-$mode-$atomic.txt"
  local shape=(--ratio 4:4)
  if [ "$mode_label" = fused ]; then
    mode=1s
    boot_fn=boot_fused
    shape=(--read-local 1)
    [ "$atomic" != 1 ] || db=16
  fi
  row_begin "$label"
  "$boot_fn" "$CANDIDATE_BINARY" "${shape[@]}" --atomic "$atomic" --databases "$db" \
      --enable-debug-command yes --key-lb 0 --client-lb 0 --flip-auto 0 \
      && py tests/txnorder.py 127.0.0.1 "$PORT" --mode "$mode" >"$log" 2>&1 || passed=0
  unit_ready atomic-survivors-unit || passed=0
  for case_name in f1 f2 f4 f5 f6 f8 claims placement readonly; do
    taskset -c "$CORES" ./build/atomic-survivors-unit "txnorder_$case_name" >>"$log" 2>&1 || passed=0
  done
  stop
  "$boot_fn" "$CANDIDATE_BINARY" "${shape[@]}" --atomic "$atomic" --databases "$db" \
      --enable-debug-command yes --key-lb 0 --client-lb 0 --flip-auto 0 \
      --appendonly yes --appendfsync no \
      && py tests/txnorder.py 127.0.0.1 "$PORT" --mode "$mode" --only d >>"$log" 2>&1 || passed=0
  stop
  [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $log"
}

# onewave11 (AUD-A A1): directed liveness of one-wave claim placement beside the EXEC dispatch
# park and the refused-writer inbox gate. One row per thread mode and atomic setting, collected
# after the txnorder rows, before the quick exit: DQ=+4, DF=+4 (EXPECT and label fixture are
# maintainer-owned).
job_onewave11(){
  local prefix mode_label atomic boot_fn=boot label log
  IFS=- read -r prefix mode_label atomic <<< "$1"
  label="onewave11 one-wave liveness ($mode_label, atomic $atomic)"
  log="$TMPDIR/onewave11-$mode_label-$atomic.txt"
  [ "$mode_label" != fused ] || boot_fn=boot_fused
  row_begin "$label"
  "$boot_fn" "$CANDIDATE_BINARY" --atomic "$atomic" --enable-debug-command yes \
      --key-lb 0 --client-lb 0 --flip-auto 0 \
      && py tests/onewave11.py 127.0.0.1 "$PORT" >"$log" 2>&1 \
      && ok "$label" || bad "$label" "see $log"
  stop
}

# A' schedules, WATCH defects, RENAME join and busy-owner wake: seventeen rows before quick exit.
# R12 also runs allocation and invariant/retirement falsifiers. The WATCH rows
# aggregate both thread modes, both databases images and both network engines.
# execfair: one aggregate witness row before quick exit, DQ=DF=+1.
# Both engines, modes and atomic settings must observe actual fast-lane polls.
job_execfair(){
  local label="EXEC fast-lane polls and wave6-wave10 interactions" passed=1 mode atomic engine boot_fn log
  row_begin "$label"
  for mode in 1s 2s; do for atomic in 0 1; do for engine in uring epoll; do
    boot_fn=boot
    [ "$mode" != 1s ] || boot_fn=boot_fused
    log="$TMPDIR/execfair-$mode-$atomic-$engine"
    if "$boot_fn" "$CANDIDATE_BINARY" --atomic "$atomic" --net-io "$engine" \
        --key-lb 0 --client-lb 0 --flip-auto 0 --enable-debug-command yes; then
      py tests/execfair.py 127.0.0.1 "$PORT" --witness --seconds 1 \
          --output "$log.json" >"$log.log" 2>&1 || passed=0
      py tests/wave6_exec.py "$PORT" >"$log-wave6.log" 2>&1 || passed=0
      py tests/wave7.py "$PORT" >"$log-wave7.log" 2>&1 || passed=0
      py tests/wave8.py "$PORT" >"$log-wave8.log" 2>&1 || passed=0
      py tests/wave8b.py "$PORT" >"$log-wave8b.log" 2>&1 || passed=0
      py tests/wave9.py "$PORT" >"$log-wave9.log" 2>&1 || passed=0
      py tests/wave10.py "$PORT" >"$log-wave10.log" 2>&1 || passed=0
    else passed=0; fi
    stop
    shutdown_clean || passed=0
  done; done; done
  [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/execfair-*"
}

# FIFO: ten directed rows and one live row, all before the quick exit.
job_txnorder_fifo(){
  local case_name label passed mode atomic engine unit log
  for case_name in F1 F2 F3 F4 F5 F6 F7 F8 F9 F10; do
    label="txnorder FIFO $case_name"
    row_begin "$label"
    passed=1
    for unit in txnorder-fifo-unit txnorder-fifo-db0-unit; do
      if ! unit_ready "$unit"; then passed=0; continue; fi
      for mode in 1s 2s; do for atomic in 0 1; do for engine in uring epoll; do
        log="$TMPDIR/$case_name-$unit-$mode-$atomic-$engine.log"
        taskset -c "$CORES" "./build/$unit" "$case_name" "$mode" "$atomic" "$engine" >"$log" 2>&1 || passed=0
      done; done; done
    done
    [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/$case_name-*"
  done
}
job_txnorder_fifo_live(){
  local label="txnorder FIFO live fairness" passed=1 mode atomic engine databases boot_fn log load_cpus
  row_begin "$label"
  # The FIFO share was validated with eight driver CPUs (see start_workers and the
  # planner's wide slot). A narrower slot measures its drivers, not the server.
  load_cpus=$(taskset -c "$LOAD_CORES" nproc)
  if [ "$load_cpus" -lt 8 ]; then
    bad "$label" "needs the planner's wide slot (8 load CPUs); this slot has $load_cpus ($LOAD_CORES)"
    return
  fi
  for databases in 1 16; do for mode in 1s 2s; do for atomic in 0 1; do for engine in uring epoll; do
    boot_fn=boot; [ "$mode" != 1s ] || boot_fn=boot_fused
    log="$TMPDIR/fifo-$databases-$mode-$atomic-$engine"
    if "$boot_fn" "$CANDIDATE_BINARY" --databases "$databases" --atomic "$atomic" --net-io "$engine" \
        --key-lb 0 --client-lb 0 --flip-auto 0 --enable-debug-command yes; then
      py tests/execfair.py 127.0.0.1 "$PORT" --fifo --seconds 60 --clients 64 \
          --output "$log.json" >"$log.log" 2>&1 || passed=0
    else passed=0; fi
    stop; shutdown_clean || passed=0
  done; done; done; done
  [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/fifo-*"
}

# C1: four directed rows, before quick exit; DQ=DF=+4.
job_txnorder_chain(){
  local case_name label passed unit mode
  for case_name in local boundary serve hot; do
    label="txnorder chain $case_name"
    row_begin "$label"; passed=1
    for unit in txnorder-chain-unit txnorder-chain-db0-unit; do
      if ! unit_ready "$unit"; then passed=0; continue; fi
      for mode in 1s 2s; do
        taskset -c "$CORES" "./build/$unit" "$case_name" "$mode" \
          >"$TMPDIR/$case_name-$unit-$mode.log" 2>&1 || passed=0
      done
    done
    [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/$case_name-*"
  done
}

# execindex: two aggregate rows collected before the quick-tier exit, DQ=DF=+2.
# EXPECT_QUICK/FULL remain maintainer-owned: 798/815 -> 800/817.
# exec1s: four rows collected BEFORE the quick exit, DQ=DF=+4.
# EXPECT remains owner-owned. Each row requires an actual collapse and sparse map.
job_exec1s(){
  local mode atomic name count label passed log boot_fn scenario
  local wb_args=()
  [ "${GATE_EXEC1S_WB:-0}" != 1 ] || wb_args=(--wb)
  for mode in 1s 2s; do for atomic in 0 1; do
    label="exec1s refinements ($mode, atomic $atomic)"
    row_begin "$label"; passed=1
    if [ "$mode:$atomic" = 1s:0 ]; then
      tsan_unit "$PWD/build/exec1s-word-tsan" exec1s-word-tsan \
          'PASS exec1s word (concurrent reader, byte wrap, wide-write control)' \
          word "$TMPDIR/word-wide-control.log" || passed=0
    fi
    if unit_ready exec1s-unit; then
      for name in ring incoming reclaim floor publication reuse snapshot-prepared snapshot-capturing snapshot-prepared-rl snapshot-capturing-rl; do
        log="$TMPDIR/$name-$mode-$atomic.log"
        taskset -c "$CORES" ./build/exec1s-unit "$name" "$mode" "$atomic" >"$log" 2>&1 || passed=0
      done
      for count in 16 64 256; do
        log="$TMPDIR/participants-$mode-$atomic-$count.log"
        taskset -c "$CORES" ./build/exec1s-unit participants "$mode" "$atomic" "$count" >"$log" 2>&1 || passed=0
      done
    else passed=0; fi
    boot_fn=boot; [ "$mode" != 1s ] || boot_fn=boot_fused
    for scenario in plain exec; do
      log="$TMPDIR/live-$scenario-$mode-$atomic.log"
      if "$boot_fn" "$CANDIDATE_BINARY" --atomic "$atomic" --net-io uring \
          --key-lb 0 --client-lb 0 --flip-auto 0 --wb-policy 1 --enable-debug-command yes; then
        py tests/exec1s.py "$PORT" "$scenario" "${wb_args[@]}" >"$log" 2>&1 || passed=0
      else passed=0; fi
      stop
      shutdown_clean || passed=0
      py tests/exec1s.py shutdown "$SRVLOG" "$mode" "$scenario" "${wb_args[@]}" >>"$log" 2>&1 || passed=0
      cp "$SRVLOG" "$TMPDIR/server-$scenario-$mode-$atomic.log"
    done
    [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/*-$mode-$atomic*"
  done; done
}

job_txnorder_index(){
  local case_name label passed mode atomic engine unit log
  for case_name in oracle complexity; do
    label="txnorder index $case_name"
    row_begin "$label"
    passed=1
    for unit in txnorder-index-unit txnorder-index-db0-unit; do
      if ! unit_ready "$unit"; then passed=0; continue; fi
      for mode in 1s 2s; do for atomic in 0 1; do for engine in uring epoll; do
        log="$TMPDIR/$case_name-$unit-$mode-$atomic-$engine.log"
        taskset -c "$CORES" "./build/$unit" "$case_name" "$mode" "$atomic" \
            10000000 14764691927 "$engine" >"$log" 2>&1 || passed=0
      done; done; done
    done
    if [ "$case_name" = complexity ]; then
      unit_ready txnorder-retry-unit && taskset -c "$CORES" ./build/txnorder-retry-unit \
          >"$TMPDIR/retry.log" 2>&1 || passed=0
    fi
    [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/$case_name-* and retry.log"
  done
}

# AT4-WOUND-1: four aggregate rows before the quick-tier exit, DQ=DF=+4.
# EXPECT_QUICK/FULL remain maintainer-owned.
job_txnorder_wound(){
  local case_name unit mode passed label log
  for case_name in group exec oom d2; do
    label="txnorder wound $case_name"; passed=1
    row_begin "$label"
    for unit in txnorder-wound-unit txnorder-wound-db0-unit; do
      if ! unit_ready "$unit"; then passed=0; continue; fi
      for mode in 1s 2s; do
        log="$TMPDIR/$case_name-$unit-$mode.log"
        taskset -c "$CORES" "./build/$unit" "$case_name" "$mode" >"$log" 2>&1 || passed=0
        grep -q '^PASS:' "$log" || passed=0
        if [ "$case_name" = d2 ]; then
          taskset -c "$CORES" "./build/$unit" abort-gap "$mode" >>"$log" 2>&1 || passed=0
          if taskset -c "$CORES" "./build/$unit" no-arm "$mode" >"$log.no-arm" 2>&1; then
            passed=0
          elif ! grep -q 'FAIL: exactly one successful phase wound counted' "$log.no-arm"; then
            passed=0
          fi
        fi
      done
    done
    [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/$case_name-*"
  done
}

job_txnorder_wake(){
  local label passed mode unit_root
  unit_root=$(dirname "$CANDIDATE_BINARY")
  label="txnorder2 busy owner inbox wake"
  row_begin "$label"
  passed=1
  for mode in 1s 2s; do
    taskset -c "$CORES" "$unit_root/txnorder-wake-unit" "$mode" >>"$TMPDIR/wake.log" 2>&1 || passed=0
  done
  [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/wake.log"
}

job_txnorder2(){
  local case_name label passed mode atomic engine databases boot_fn unit unit_root log
  unit_root=$(dirname "$CANDIDATE_BINARY")
  for case_name in R1 R2 R3 R4 R5 R6 R7 R8 R9 R10 R11 R12; do
    label="txnorder2 writer episode $case_name"
    row_begin "$label"
    passed=1
    log="$TMPDIR/$case_name.log"
    for mode in 1s 2s; do for atomic in 0 1; do
      taskset -c "$CORES" "$unit_root/txnorder-episodes" "$case_name" "$mode" "$atomic" >>"$log" 2>&1 || passed=0
    done; done
    if [ "$case_name" = R8 ]; then
      for mode in 1s 2s; do for atomic in 0 1; do
        for unit in txnorder-watch-unit txnorder-watch-db0-unit; do
          taskset -c "$CORES" "$unit_root/$unit" handshake "$mode" "$atomic" >>"$log" 2>&1 || passed=0
        done
      done; done
    fi
    if [ "$case_name" = R12 ]; then
      for mode in 1s 2s; do for atomic in 0 1; do
        for case_name in invariant failure; do
          taskset -c "$CORES" "$unit_root/txnorder-episodes" "$case_name" "$mode" "$atomic" >>"$log" 2>&1 || passed=0
        done
        taskset -c "$CORES" "$unit_root/txnorder-episodes-debug" retirement "$mode" "$atomic" >>"$log" 2>&1 || passed=0
      done; done
    fi
    [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $log"
  done
  label="txnorder2 direct RENAME owner join"
  row_begin "$label"
  passed=1
  for mode in 1s 2s; do for atomic in 0 1; do
    for unit in txnorder-watch-unit txnorder-watch-db0-unit; do
      taskset -c "$CORES" "$unit_root/$unit" rename "$mode" "$atomic" >>"$TMPDIR/rename.log" 2>&1 || passed=0
    done
  done; done
  [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/rename.log"
  for case_name in serve flush readonly; do
    label="txnorder2 WATCH $case_name"
    row_begin "$label"
    passed=1
    for mode in 1s 2s; do for atomic in 0 1; do for engine in uring epoll; do for databases in 1 16; do
      log="$TMPDIR/$case_name-$mode-$atomic-$engine-$databases.log"
      unit="$unit_root/txnorder-watch-unit"
      [ "$databases" != 1 ] || unit="$unit_root/txnorder-watch-db0-unit"
      if [ "$case_name" != flush ]; then
        taskset -c "$CORES" "$unit" "$case_name" "$mode" "$atomic" >"$log" 2>&1 || passed=0
      fi
      boot_fn=boot
      [ "$mode" != 1s ] || boot_fn=boot_fused
      if "$boot_fn" "$CANDIDATE_BINARY" --net-io "$engine" --databases "$databases" \
          --read-local "$([ "$mode" = 1s ] && echo 1 || echo 0)" --atomic "$atomic" \
          --key-lb 0 --client-lb 0 --flip-auto 0 --enable-debug-command yes; then
        if [ "$case_name" != readonly ]; then
          py tests/txnorder_watch.py 127.0.0.1 "$PORT" --databases "$databases" --only "$case_name" >>"$log" 2>&1 || passed=0
        else
          py tests/txniso.py 127.0.0.1 "$PORT" --mode "$mode" --only W1,W2,S5 >>"$log" 2>&1 || passed=0
        fi
      else passed=0; fi
      stop
      shutdown_clean || passed=0
    done; done; done; done
    [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/$case_name-*.log"
  done
}

# at412 (AT4.12, D4'): eighteen rows -- directed T1-T16 (T11 as T11a/T11b) against the Redis 7.4
# oracle, each over EVAL/EVALSHA/FCALL x 1s/2s x atomic 0/1 x uring/epoll unless the case states
# a single geometry, plus the serverless owner-turn fixture in the same eight legs. All are
# collected before the quick-tier exit: DQ=+18, DF=+18 (on top of execindex's +2/+2).
job_at412(){
  local case=$1 label="at412 $1"
  row_begin "$label"
  if [ "$case" = owner ]; then
    local mode atomic engine passed=1
    if unit_ready at412-owner; then
      for mode in 1s 2s; do for atomic in 0 1; do for engine in uring epoll; do
        taskset -c "$CORES" build/at412-owner "$mode" "$atomic" "$engine" \
            >>"$TMPDIR/at412-owner.log" 2>&1 || passed=0
      done; done; done
    else passed=0; fi
    [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/at412-owner.log"
    return
  fi
  py tests/at412.py --case "$case" --binary "$CANDIDATE_BINARY" \
      --oracle "$REDIS74_ROOT/src/redis-server" --cores "$CORES" --port "$PORT" \
      --output "$TMPDIR/at412-$case" >"$TMPDIR/at412-$case.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/at412-$case.log"
}

job_script_bounds(){
# ---- cross-owner script bounds: production auto budgets and four cut slots per IO ----------
for XS_MODE in limit window; do
  txn_proof_boot "$CANDIDATE_BINARY" --atomic "${GATE_TXN_ATOMIC:-1}" --enable-debug-command yes \
      || bad "xscript $XS_MODE control boot"
  row_begin "xscript $XS_MODE control"
  py tests/xscript.py 127.0.0.1 $PORT "$XS_MODE" >$TMPDIR/gate-xscript-$XS_MODE.txt 2>&1 \
      && ok "xscript $XS_MODE control" || bad "xscript $XS_MODE control" \
             "see $TMPDIR/gate-xscript-$XS_MODE.txt"
  stop
done
}

# CC4.7: one row, all compat3 mode/engine/database/atomic/read-local legs.
# Collected before the quick-tier exit: DQ=DF=+1; EXPECT is maintainer-owned.
job_lualibs(){
  row_begin "lualibs CC4.7 vs Redis 7.4"
  compat3_case lualibs all && ok "lualibs CC4.7 vs Redis 7.4" \
      || bad "lualibs CC4.7 vs Redis 7.4" "see $TMPDIR/all-*.log"
}

job_s1pair(){
  local case label
  for case in EVAL-ROTATE EVAL-GROW EVAL-ADMISSION CONFIG-OWNER; do
    label="s1pair $case (all modes)"
    row_begin "$label"
    py tests/s1pair.py --case "$case" --binary "$CANDIDATE_BINARY" \
        --oracle "$REDIS74_ROOT/src/redis-server" --cores "$CORES" --ratio "$GATE_RATIO" \
        --port "$PORT" --output "$TMPDIR/$case" >"$TMPDIR/$case.log" 2>&1 \
        && ok "$label" || bad "$label" "see $TMPDIR/$case.log"
  done
}

job_scriptfix(){
  # These rows own their boots and their one slot port. Never leave the slot's
  # preboot running while the Python lifetime guard starts a candidate.
  stop
  local mode case label
  for mode in 1s 2s; do
    for case in sandbox functions replies dump; do
      label="scriptfix $case ($mode)"
      row_begin "$label"
      if py tests/scriptfix.py "$case" --binary "$CANDIDATE_BINARY" \
          --port "$PORT" --cores "$CORES" --mode "$mode" \
          --atomic "${GATE_TXN_ATOMIC:-0}" --net-io "${GATE_PROOF_NET_IO:-${GATE_NET_IO:-uring}}" \
          --output "$TMPDIR/scriptfix" >"$TMPDIR/scriptfix-$case-$mode.log" 2>&1; then
        ok "$label"
      else
        bad "$label" "see $TMPDIR/scriptfix-$case-$mode.log"
      fi
    done
  done
}

# scriptfix2: each root is independently red on PRE, in both modes and engines.
# Collected before the quick exit: DQ=DF=+48; EXPECT remains maintainer-owned.
job_scriptfix2(){
  stop
  local mode engine root label databases atomic passed
  for mode in 1s 2s; do
    for engine in uring epoll; do
      for root in EVAL-SHEBANG EVALSHA-SHA-CASE FCALL-NAME-CASE FUNCTION-LOAD-ENV FUNCTION-REGISTER-ARGS FUNCTION-SHEBANG-META FUNCTION-SUBCMD-ARGS LUA-REDIS-API LUA-SANDBOX-GLOBALS SCRIPT-ERROR-WORDING SCRIPT-NUMBER-ARG SCRIPT-REPLY-DEPTH; do
        label="scriptfix2 $root ($mode, $engine)"
        row_begin "$label"
        passed=1
        for databases in 1 16; do
          for atomic in 0 1; do
            py tests/scriptfix3.py --root "$root" --binary "$CANDIDATE_BINARY" \
              --oracle "$REDIS74_ROOT/src/redis-server" --mode "$mode" --net-io "$engine" \
              --cores "$CORES" --oracle-cores "$LOAD_CORES" --ratio "$GATE_RATIO" \
              --databases "$databases" --atomic "$atomic" --port "$PORT" \
              --output "$TMPDIR/$root-$mode-$engine-db$databases-a$atomic" \
              >"$TMPDIR/$root-$mode-$engine-db$databases-a$atomic.log" 2>&1 || passed=0
          done
        done
        if [ "$passed" = 1 ]; then
          ok "$label"
        else bad "$label" "see $TMPDIR/$root-$mode-$engine-db*.log"; fi
      done
    done
  done
}

job_efficiency(){
# ---- efficiency guards: each needs a boot geometry of its own, so each gets its own server ----
# Exact mechanism checks run on every build; timing budgets require the explicit release-build
# flag. A ratio of wall times is still a performance claim (see DESIGN-GATEHYGIENE.md).
# --shards 1 for the same reason as the borrow guard: the sidecar under test is per shard, and the
# battery asserts that precondition rather than quietly measuring a diluted one.
boot "$CANDIDATE_BINARY" --shards 1 --enable-debug-command yes || bad "expire-index guard boot"
row_begin "expire-index growth bound"
py tests/expireindex.py 127.0.0.1 $PORT --release-build >$TMPDIR/gate-expireindex.txt 2>&1 \
    && ok "expire-index growth bound" || bad "expire-index growth bound" "see $TMPDIR/gate-expireindex.txt"
stop

# one shard so every borrow lands in ONE registry (the quantity under test), and a small zc-min so
# an ordinary-sized value still takes the borrow path and pays registry cost.
boot "$CANDIDATE_BINARY" --shards 1 --zc-min 64 --client-output-buffer-limit "normal 0 0 0" \
    --enable-debug-command yes || bad "borrow-registry guard boot"
row_begin "borrow-registry growth bound"
py tests/borrow_registry.py 127.0.0.1 $PORT --release-build >$TMPDIR/gate-borrow.txt 2>&1 \
    && ok "borrow-registry growth bound" || bad "borrow-registry growth bound" "see $TMPDIR/gate-borrow.txt"
stop

# This row restores the original manual ownership geometry: two real owners plus empty fillers.
# It boots its own arms; the maintainer runs it on the quiet box with the rest of the gate.
quiet_wait
row_begin "cross-shard dispatch scaling"
# splitout: the script boots its arms itself with no thread mode, which was split mode (2s) before
# the split: its owner geometry is a tomokv-split geometry.
XDS_PORT=$PORT XDS_CPUS=$CORES XDS_BIN="$(mode_binary split)" bash tests/xshard_dispatch_scale.sh \
    >$TMPDIR/gate-xds.txt 2>&1 \
    && ok "cross-shard dispatch scaling" || bad "cross-shard dispatch scaling" "see $TMPDIR/gate-xds.txt"
}

job_persistfmt(){
  local mode engine case label
  local split_scheduled=${GATE_PERSISTFMT_SPLIT_SCHEDULED:-$PWD/build/persistfmt/scheduled-split/tomokv}
  local scheduled=${GATE_PERSISTFMT_SCHEDULED:-$PWD/build/persistfmt/scheduled/tomokv}
  if [ -z "${GATE_PERSISTFMT_SCHEDULED:-}" ]; then
    taskset -c "$BUILD_CORES" make -f Makefile -f tools/persistfmt.mk -j"$BUILD_JOBS" \
        build/persistfmt/scheduled/tomokv >"$TMPDIR/persistfmt-schedule-build.log" 2>&1 || return 1
  fi
  if [ -z "${GATE_PERSISTFMT_SPLIT_SCHEDULED:-}" ]; then
    taskset -c "$BUILD_CORES" make -f Makefile -f tools/persistfmt.mk -j"$BUILD_JOBS" \
        TOMO_SPLIT_BUILD=1 BUILD_ROOT=build/split PERSISTFMT_OBJECTS=build/split \
        PERSISTFMT_SCHEDULE=build/persistfmt/scheduled-split build/persistfmt/scheduled-split/tomokv \
        >"$TMPDIR/persistfmt-schedule-split-build.log" 2>&1 || return 1
  fi
  local scheduled_image
  for mode in 1s 2s; do for engine in epoll uring; do
    scheduled_image="$scheduled"; [ "$mode" != 2s ] || scheduled_image="$split_scheduled"
    # Native AOF has always required a snapshot preamble. The unsupported no
    # format is documented in `git show v1.0:MEASURE-REQUEST-persistfmt.md`, not a passing row.
    for case in stream-roundtrip stream-interchange stream-options wire-values save bgsave shutdown reload aof-yes aof-failure; do
      label="persistfmt $case ($mode, $engine)"
      row_begin "$label"
      py tests/persistfmt.py "$case" --binary "$CANDIDATE_BINARY" \
          --oracle-binary "$REDIS74_ROOT/src/redis-server" --cores "$CORES" --port "$PORT" \
          --ratio "$GATE_RATIO" --mode "$mode" --engine "$engine" \
          --scheduled-binary "$scheduled_image" \
          --artifacts "$TMPDIR/persistfmt-$case-$mode-$engine" \
          >"$TMPDIR/persistfmt-$case-$mode-$engine.log" 2>&1 \
          && ok "$label" || bad "$label" "see $TMPDIR/persistfmt-$case-$mode-$engine.log"
    done
  done; done
}

job_persistfmt_aof_error(){
  local mode engine label
  for mode in 1s 2s; do for engine in epoll uring; do
    label="persistfmt repeated aoffix2 error ($mode, $engine)"
    row_begin "$label"
    py tests/persistfmt.py aof-repeat --binary "$CANDIDATE_BINARY" \
        --oracle-binary "$REDIS74_ROOT/src/redis-server" --cores "$CORES" --port "$PORT" \
        --ratio "$GATE_RATIO" --mode "$mode" --engine "$engine" \
        --repeats "${GATE_PERSISTFMT_REPEATS:-1}" \
        --artifacts "$TMPDIR/persistfmt-repeat-$mode-$engine" \
        >"$TMPDIR/persistfmt-repeat-$mode-$engine.log" 2>&1 \
        && ok "$label" || bad "$label" "see $TMPDIR/persistfmt-repeat-$mode-$engine.log"
  done; done
}

job_dump_restore(){
# ---- Redis-wire DUMP/RESTORE survives the native snapshot/restart boundary -------------------
DUMPRESTORE_DIR=$(mktemp -d $TMPDIR/gate-dumprestore.XXXXXX)
txn_proof_boot "$CANDIDATE_BINARY" --atomic 1 --dir "$DUMPRESTORE_DIR" --dbfilename dumprestore.tomo \
    || bad "DUMP/RESTORE restart preparation boot"
row_begin "DUMP/RESTORE prepare + native SAVE"
py tests/dumprestore.py 127.0.0.1 $PORT prepare_restart \
    >$TMPDIR/gate-dumprestore-restart.txt 2>&1 \
    && ok "DUMP/RESTORE prepare + native SAVE" \
    || bad "DUMP/RESTORE restart preparation" "see $TMPDIR/gate-dumprestore-restart.txt"
stop
txn_proof_boot "$CANDIDATE_BINARY" --atomic 1 --dir "$DUMPRESTORE_DIR" \
    --dbfilename dumprestore.tomo \
    || bad "DUMP/RESTORE snapshot reload boot"
row_begin "DUMP/RESTORE cross-restart round-trip"
py tests/dumprestore.py 127.0.0.1 $PORT verify_restart \
    >>$TMPDIR/gate-dumprestore-restart.txt 2>&1 \
    && ok "DUMP/RESTORE cross-restart round-trip" \
    || bad "DUMP/RESTORE cross-restart round-trip" "see $TMPDIR/gate-dumprestore-restart.txt"
stop
row_begin "DUMP/RESTORE restart shutdown invariants"
shutdown_clean \
    && ok "DUMP/RESTORE restart shutdown invariants" \
    || bad "DUMP/RESTORE restart shutdown invariants"
}

# CG4.3: one row, four mode/engine legs plus the Redis oracle. Collected before quick exit.
job_serverfix_lines(){
  local label="serverfix CG4.3 physical config lines"
  row_begin "$label"
  py tests/serverfix_lines.py --binary "$CANDIDATE_BINARY" --oracle "$REDIS74_ROOT/src/redis-server" \
      --port "$PORT" --cores "$CORES" --ratio "$GATE_RATIO" --output "$TMPDIR/serverfix-lines" \
      >"$TMPDIR/serverfix-lines.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/serverfix-lines.log"
}

job_serverfix_scalar(){
  local label="serverfix CG4.4 shared scalar grammar"
  row_begin "$label"
  py tests/serverfix_scalar.py --binary "$CANDIDATE_BINARY" --oracle "$REDIS74_ROOT/src/redis-server" \
      --port "$PORT" --cores "$CORES" --ratio "$GATE_RATIO" --output "$TMPDIR/serverfix-scalar" \
      >"$TMPDIR/serverfix-scalar.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/serverfix-scalar.log"
}

# LAT-HIST-1: three rows, each both modes / both engines plus the Redis oracle.
# Collected before the quick exit; DQ=DF=+3. EXPECT values remain owner-owned.
job_latencyfix_grammar(){
  local label="latencyfix LAT-HIST-1 knob grammar"
  row_begin "$label"
  py tests/latencyfix.py --case grammar --binary "$CANDIDATE_BINARY" --oracle "$REDIS74_ROOT/src/redis-server" \
      --port "$PORT" --cores "$CORES" --ratio "$GATE_RATIO" --output "$TMPDIR/latencyfix-grammar" \
      >"$TMPDIR/latencyfix-grammar.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/latencyfix-grammar.log"
}
job_latencyfix_shape(){
  local label="latencyfix LAT-HIST-1 histogram and latencystats"
  row_begin "$label"
  py tests/latencyfix.py --case shape --binary "$CANDIDATE_BINARY" --oracle "$REDIS74_ROOT/src/redis-server" \
      --port "$PORT" --cores "$CORES" --ratio "$GATE_RATIO" --output "$TMPDIR/latencyfix-shape" \
      >"$TMPDIR/latencyfix-shape.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/latencyfix-shape.log"
}
job_latencyfix_off(){
  local label="latencyfix LAT-HIST-1 zero allocations off"
  row_begin "$label"
  py tests/latencyfix.py --case off --binary "$CANDIDATE_BINARY" --oracle "$REDIS74_ROOT/src/redis-server" \
      --port "$PORT" --cores "$CORES" --ratio "$GATE_RATIO" --output "$TMPDIR/latencyfix-off" \
      >"$TMPDIR/latencyfix-off.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/latencyfix-off.log"
}

# wave8b: one serverless witness row, collected before the quick-tier exit.
# DQ=DF=+1. Landing totals belong to the maintainer: 807/824.
job_wave8b_off(){
  local label="wave8b tracking-off EXEC scans and transitions" passed=1 unit
  row_begin "$label"
  pausable taskset -c "$BUILD_CORES" make -j"$BUILD_JOBS" -f Makefile -f tools/wave8b.mk \
      build/wave8b-latency-unit build/wave8b-latency-db0-unit >"$TMPDIR/build.log" 2>&1 || passed=0
  for unit in wave8b-latency-unit wave8b-latency-db0-unit; do
    make -q -f Makefile -f tools/wave8b.mk "build/$unit" && \
      taskset -c "$CORES" "./build/$unit" >"$TMPDIR/$unit.log" 2>&1 || passed=0
  done
  [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/build.log and unit logs"
}

job_serverfix_config(){
  local label="serverfix SV4.6 CONFIG validation matrix"
  row_begin "$label"
  py tests/serverfix_config.py --binary "$CANDIDATE_BINARY" --oracle "$REDIS74_ROOT/src/redis-server" \
      --port "$PORT" --cores "$CORES" --ratio "$GATE_RATIO" --output "$TMPDIR/serverfix-config" \
      >"$TMPDIR/serverfix-config.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/serverfix-config.log"
}

job_serverfix_hello(){
  local label="serverfix SV4.7 HELLO canonical protocol"
  row_begin "$label"
  py tests/serverfix_hello.py --binary "$CANDIDATE_BINARY" --oracle "$REDIS74_ROOT/src/redis-server" \
      --port "$PORT" --cores "$CORES" --ratio "$GATE_RATIO" --output "$TMPDIR/serverfix-hello" \
      >"$TMPDIR/serverfix-hello.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/serverfix-hello.log"
}

job_serverfix_waitaof(){
  local label="serverfix SV4.5 WAITAOF wait lifecycle"
  row_begin "$label"
  py tests/serverfix_waitaof.py --binary "$CANDIDATE_BINARY" --oracle "$REDIS74_ROOT/src/redis-server" \
      --port "$PORT" --cores "$CORES" --ratio "$GATE_RATIO" --output "$TMPDIR/serverfix-waitaof" \
      >"$TMPDIR/serverfix-waitaof.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/serverfix-waitaof.log"
}

job_serverfix_hll(){
  local label="serverfix SV4.8 HyperLogLog self-test controls"
  row_begin "$label"
  py tests/serverfix_hll.py --binary "$CANDIDATE_BINARY" --oracle "$REDIS74_ROOT/src/redis-server" \
      --port "$PORT" --cores "$CORES" --ratio "$GATE_RATIO" --output "$TMPDIR/serverfix-hll" \
      >"$TMPDIR/serverfix-hll.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/serverfix-hll.log"
}

job_serverfix_slowlog(){
  local label="serverfix SV4.14 disabled slowlog allocation"
  row_begin "$label"
  py tests/serverfix_slowlog.py --binary "$CANDIDATE_BINARY" --oracle "$REDIS74_ROOT/src/redis-server" \
      --port "$PORT" --cores "$CORES" --ratio "$GATE_RATIO" --output "$TMPDIR/serverfix-slowlog" \
      >"$TMPDIR/serverfix-slowlog.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/serverfix-slowlog.log"
}

job_serverfix_acllog(){
  local label="serverfix CC4.26 disabled ACL log allocation"
  row_begin "$label"
  py tests/serverfix_acllog.py --binary "$CANDIDATE_BINARY" --oracle "$REDIS74_ROOT/src/redis-server" \
      --port "$PORT" --cores "$CORES" --ratio "$GATE_RATIO" --output "$TMPDIR/serverfix-acllog" \
      >"$TMPDIR/serverfix-acllog.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/serverfix-acllog.log"
}

job_authfix(){
# Each row owns fresh config files, server PIDs and this worker's reserved port.
stop
row_begin "authfix CG4.1 binary config requirepass"
py tests/authfix.py --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" --ratio "$GATE_RATIO" \
    --case config-nul --output "$TMPDIR/authfix-config" >"$TMPDIR/authfix-config.log" 2>&1 \
    && ok "authfix CG4.1 binary config requirepass" \
    || bad "authfix CG4.1 binary config requirepass" "see $TMPDIR/authfix-config.log"
row_begin "authfix CG4.2 missing config value refuses boot"
py tests/authfix.py --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" --ratio "$GATE_RATIO" \
    --case arity --output "$TMPDIR/authfix-arity" >"$TMPDIR/authfix-arity.log" 2>&1 \
    && ok "authfix CG4.2 missing config value refuses boot" \
    || bad "authfix CG4.2 missing config value refuses boot" "see $TMPDIR/authfix-arity.log"
row_begin "authfix SV4.2 binary requirepass rewrite restart"
py tests/authfix.py --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" --ratio "$GATE_RATIO" \
    --case rewrite --output "$TMPDIR/authfix-rewrite" >"$TMPDIR/authfix-rewrite.log" 2>&1 \
    && ok "authfix SV4.2 binary requirepass rewrite restart" \
    || bad "authfix SV4.2 binary requirepass rewrite restart" "see $TMPDIR/authfix-rewrite.log"
row_begin "authfix SV4.1 slowlog credential redaction (1s)"
py tests/authfix.py --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" --ratio "$GATE_RATIO" \
    --case slowlog-1s --output "$TMPDIR/authfix-slowlog-1s" >"$TMPDIR/authfix-slowlog-1s.log" 2>&1 \
    && ok "authfix SV4.1 slowlog credential redaction (1s)" \
    || bad "authfix SV4.1 slowlog credential redaction (1s)" "see $TMPDIR/authfix-slowlog-1s.log"
row_begin "authfix SV4.1 slowlog credential redaction (2s)"
py tests/authfix.py --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" --ratio "$GATE_RATIO" \
    --case slowlog-2s --output "$TMPDIR/authfix-slowlog-2s" >"$TMPDIR/authfix-slowlog-2s.log" 2>&1 \
    && ok "authfix SV4.1 slowlog credential redaction (2s)" \
    || bad "authfix SV4.1 slowlog credential redaction (2s)" "see $TMPDIR/authfix-slowlog-2s.log"
}

# The existing two ACL rows retain their labels and now own all mode/engine legs.
acl_battery_legs(){
  local atomic=$1 mode engine acl_file boot_fn failed=0
  for mode in 1s 2s; do for engine in epoll uring; do
    acl_file="$TMPDIR/acl-$atomic-$mode-$engine.acl"
    : > "$acl_file"
    boot_fn=boot
    [ "$mode" != 1s ] || boot_fn=boot_fused
    if "$boot_fn" "$CANDIDATE_BINARY" --aclfile "$acl_file" --atomic "$atomic" \
        --net-io "$engine" --read-local "$([ "$mode" = 1s ] && echo 1 || echo 0)" &&
       py tests/acl.py 127.0.0.1 "$PORT" "$acl_file" \
         >"$TMPDIR/acl-$atomic-$mode-$engine.log" 2>&1; then :
    else failed=1; fi
    stop
  done; done
  return "$failed"
}

job_auth(){
# ---- auth + audit DEBUG (purpose-booted; each test asserts its gate actually opened) -----------
row_begin "reject bad protected-mode"
reject_boot --protected-mode maybe 2>&1 | grep -q "protected-mode wants" \
    && ok "reject bad protected-mode" || bad "reject bad protected-mode"
row_begin "reject bad enable-debug-command"
reject_boot --enable-debug-command maybe 2>&1 | grep -q "enable-debug-command wants" \
    && ok "reject bad enable-debug-command" || bad "reject bad enable-debug-command"
txn_proof_boot "$CANDIDATE_BINARY" --requirepass gatepass || bad "auth purpose boot"
row_begin "AUTH/HELLO/protected state machine"
py tests/auth.py 127.0.0.1 $PORT gatepass >$TMPDIR/gate-auth.txt 2>&1 \
    && ok "AUTH/HELLO/protected state machine" || bad "AUTH/HELLO/protected state machine" "see $TMPDIR/gate-auth.txt"
stop
row_begin "ACL battery (atomic off)"
acl_battery_legs 0 && ok "ACL battery (atomic off)" \
    || bad "ACL battery (atomic off)" "see $TMPDIR/acl-0-*.log"
row_begin "ACL battery (atomic on)"
acl_battery_legs 1 && ok "ACL battery (atomic on)" \
    || bad "ACL battery (atomic on)" "see $TMPDIR/acl-1-*.log"
DEBUG_DIR=$(mktemp -d $TMPDIR/gate-debug.XXXXXX)
txn_proof_boot "$CANDIDATE_BINARY" --enable-debug-command local --dir "$DEBUG_DIR" --dbfilename reload.tomo \
    || bad "DEBUG purpose boot"
row_begin "DEBUG toggle/reload battery"
py tests/debug.py 127.0.0.1 $PORT >$TMPDIR/gate-debug.txt 2>&1 \
    && ok "DEBUG toggle/reload battery" || bad "DEBUG toggle/reload battery" "see $TMPDIR/gate-debug.txt"
row_begin "typed snapshot round-trip incl stream"
{ redis_cli_expect_ok FLUSHALL \
    && py tests/snap_typed_roundtrip.py $PORT build_save \
    && py tests/debug_load.py 127.0.0.1 "$PORT" RELOAD \
    && py tests/snap_typed_roundtrip.py $PORT verify; } \
    >$TMPDIR/gate-snap-typed.txt 2>&1 \
    && ok "typed snapshot round-trip incl stream" \
    || bad "typed snapshot round-trip incl stream" "see $TMPDIR/gate-snap-typed.txt"
stop
}

persistfix2_case(){
  local case=$1 mode engine arm binary oracle result=0
  for mode in 1s 2s; do for engine in epoll uring; do
    for arm in oracle target; do
      binary=$CANDIDATE_BINARY; oracle=()
      if [ "$arm" = oracle ]; then
        binary=${GATE_DIFFER_ORACLE_BIN:-/home/user/Projects/redis74/src/redis-server}
        oracle=(--oracle)
      fi
      py tests/persistfix2.py --case "$case" --binary "$binary" "${oracle[@]}" \
          --mode "$mode" --engine "$engine" --cores "$CORES" --ratio "$GATE_RATIO" \
          --port "$PORT" --output "$TMPDIR/$case-$arm-$mode-$engine" \
          >"$TMPDIR/$case-$arm-$mode-$engine.log" 2>&1 || result=1
    done
  done; done
  return "$result"
}

job_persistfix2_lastsave(){
  row_begin "persistfix2 LASTSAVE and rewrite INFO"
  persistfix2_case lastsave && ok "persistfix2 LASTSAVE and rewrite INFO" \
      || bad "persistfix2 LASTSAVE and rewrite INFO" "see $TMPDIR/lastsave-*.log"
}

job_persistfix2_shutdown(){
  row_begin "persistfix2 shutdown modifiers and signal policy"
  persistfix2_case shutdown && ok "persistfix2 shutdown modifiers and signal policy" \
      || bad "persistfix2 shutdown modifiers and signal policy" "see $TMPDIR/shutdown-*.log"
}

job_persistfix2_commands(){
  row_begin "persistfix2 persistence command replies and scheduling"
  persistfix2_case commands && ok "persistfix2 persistence command replies and scheduling" \
      || bad "persistfix2 persistence command replies and scheduling" "see $TMPDIR/commands-*.log"
}

job_persistfix2_errors(){
  row_begin "persistfix2 AOF write-error refusal and read availability"
  persistfix2_case errors && ok "persistfix2 AOF write-error refusal and read availability" \
      || bad "persistfix2 AOF write-error refusal and read availability" "see $TMPDIR/errors-*.log"
}

# exit11: shutdown keeps every worker's thread-local storage until no worker can store into it
# (the EXEC retry lane signal). One row per thread mode and databases image; each row boots the
# candidate itself for four SIGTERM cycles on the slot's server CPUs and proves its window opened.
# Collected after snapfix_shutdown, before the quick exit: DQ=+4, DF=+4 (EXPECT and the label
# fixture are maintainer-owned). 1.1 a8d5b95df6: (1s, databases 1) FAIL (SIGSEGV), others ok.
job_exit11(){
  local prefix mode db label log ratio=()
  IFS=- read -r prefix mode db <<< "$1"
  label="exit11 shutdown keeps worker TLS until every worker stops ($mode, databases $db)"
  log="$TMPDIR/exit11-$mode-$db.txt"
  [ "$mode" != 2s ] || ratio=(--ratio "$GATE_RATIO")
  row_begin "$label"
  py tests/exit11_shutdown.py "$CANDIDATE_BINARY" --cpus "$CORES" --port "$PORT" \
      --mode "$mode" --databases "$db" --cycles 4 "${ratio[@]}" >"$log" 2>&1 \
      && grep -q '^EXIT11-SHUTDOWN PASS' "$log" \
      && ok "$label" || bad "$label" "see $log"
}

job_snapshot(){
# ---- snapshot data/sync engines: cut, typed round-trip, and typed preimage race ----------------
local NET_IO=${1##*-}
  SNAP_DIR=$(mktemp -d "$TMPDIR/gate-snapshot-${NET_IO}.XXXXXX")
  txn_proof_boot "$CANDIDATE_BINARY" --protected-mode no --net-io "$NET_IO" \
      --dir "$SNAP_DIR" --dbfilename cut.tomo \
      || bad "snapshot cut boot ($NET_IO)"
  row_begin "snapshot concurrent cut ($NET_IO)"
  py tests/snap_cut_battery.py "$PORT" save \
      >"$TMPDIR/gate-snapshot-cut-${NET_IO}.txt" 2>&1 \
      && ok "snapshot concurrent cut ($NET_IO)" \
      || bad "snapshot concurrent cut ($NET_IO)" \
             "see $TMPDIR/gate-snapshot-cut-${NET_IO}.txt"
  stop
  txn_proof_boot "$CANDIDATE_BINARY" --protected-mode no --net-io "$NET_IO" \
      --dir "$SNAP_DIR" --dbfilename cut.tomo \
      || bad "snapshot cut reload boot ($NET_IO)"
  row_begin "snapshot cut reload ($NET_IO)"
  py tests/snap_cut_battery.py "$PORT" verify_cut \
      >>"$TMPDIR/gate-snapshot-cut-${NET_IO}.txt" 2>&1 \
      && ok "snapshot cut reload ($NET_IO)" \
      || bad "snapshot cut reload ($NET_IO)" \
             "see $TMPDIR/gate-snapshot-cut-${NET_IO}.txt"
  stop

  # The cut battery above writes only single keys, so it passes on a tree whose snapshot tears
  # every cross-shard atomic group. These two arms are the ones that can tell the difference:
  # generation-tagged groups, a live MGET reader that must stay clean throughout, and the
  # cuts_waited counter that separates a real group drain from a vacuous one. Both arms were
  # confirmed to FAIL on the pre-fix tree (44-53 and 10-13 torn groups per cut respectively).
  GROUP_DIR=$(mktemp -d "$TMPDIR/gate-snapshot-groups-${NET_IO}.XXXXXX")
  txn_proof_boot "$CANDIDATE_BINARY" --protected-mode no --net-io "$NET_IO" --atomic 1 \
      --enable-debug-command yes --dir "$GROUP_DIR" --dbfilename groups.tomo \
      || bad "atomic group cut boot ($NET_IO, atomic 1)"
  row_begin "snapshot never tears a cross-shard MSET group ($NET_IO, atomic 1)"
  py tests/snap_cut_battery.py "$PORT" atomic_groups "$GROUP_DIR/groups.tomo" mset 5 \
      >"$TMPDIR/gate-snapshot-groups-mset-${NET_IO}.txt" 2>&1 \
      && grep -q "ATOMIC_GROUP_CUT PASS" "$TMPDIR/gate-snapshot-groups-mset-${NET_IO}.txt" \
      && ok "snapshot never tears a cross-shard MSET group ($NET_IO, atomic 1)" \
      || bad "snapshot never tears a cross-shard MSET group ($NET_IO, atomic 1)" \
             "see $TMPDIR/gate-snapshot-groups-mset-${NET_IO}.txt"
  stop
  # CONTROL ARM: --atomic 0 (the default until 1.1.1; the label keeps that wording). EXEC force-admits a group at either setting, so a
  # transaction is atomic to readers here too and the file must agree with them.
  txn_proof_boot "$CANDIDATE_BINARY" --protected-mode no --net-io "$NET_IO" --atomic 0 \
      --enable-debug-command yes --dir "$GROUP_DIR" --dbfilename groups.tomo \
      || bad "atomic group cut boot ($NET_IO, atomic 0)"
  row_begin "snapshot never tears a MULTI/EXEC group ($NET_IO, default atomic 0)"
  py tests/snap_cut_battery.py "$PORT" atomic_groups "$GROUP_DIR/groups.tomo" exec 3 \
      >"$TMPDIR/gate-snapshot-groups-exec-${NET_IO}.txt" 2>&1 \
      && grep -q "ATOMIC_GROUP_CUT PASS" "$TMPDIR/gate-snapshot-groups-exec-${NET_IO}.txt" \
      && ok "snapshot never tears a MULTI/EXEC group ($NET_IO, default atomic 0)" \
      || bad "snapshot never tears a MULTI/EXEC group ($NET_IO, default atomic 0)" \
             "see $TMPDIR/gate-snapshot-groups-exec-${NET_IO}.txt"
  stop

  TYPED_DIR=$(mktemp -d "$TMPDIR/gate-snapshot-typed-${NET_IO}.XXXXXX")
  txn_proof_boot "$CANDIDATE_BINARY" --protected-mode no --net-io "$NET_IO" \
      --dir "$TYPED_DIR" --dbfilename typed.tomo \
      || bad "typed snapshot boot ($NET_IO)"
  row_begin "typed snapshot save ($NET_IO)"
  py tests/snap_typed_roundtrip.py "$PORT" build_save \
      >"$TMPDIR/gate-snapshot-typed-${NET_IO}.txt" 2>&1 \
      && ok "typed snapshot save ($NET_IO)" \
      || bad "typed snapshot save ($NET_IO)" \
             "see $TMPDIR/gate-snapshot-typed-${NET_IO}.txt"
  stop
  txn_proof_boot "$CANDIDATE_BINARY" --protected-mode no --net-io "$NET_IO" \
      --dir "$TYPED_DIR" --dbfilename typed.tomo \
      || bad "typed snapshot reload boot ($NET_IO)"
  row_begin "typed snapshot reload ($NET_IO)"
  py tests/snap_typed_roundtrip.py "$PORT" verify \
      >>"$TMPDIR/gate-snapshot-typed-${NET_IO}.txt" 2>&1 \
      && ok "typed snapshot reload ($NET_IO)" \
      || bad "typed snapshot reload ($NET_IO)" \
             "see $TMPDIR/gate-snapshot-typed-${NET_IO}.txt"
  stop

  RACE_DIR=$(mktemp -d "$TMPDIR/gate-snapshot-race-${NET_IO}.XXXXXX")
  # The ticket oracle exercises forced EXEC admission at atomic 0 (the default until 1.1.1).
  txn_proof_boot "$CANDIDATE_BINARY" --protected-mode no --net-io "$NET_IO" --atomic 0 \
      --dir "$RACE_DIR" --dbfilename race.tomo --save '' --enable-debug-command yes \
      || bad "typed snapshot race boot ($NET_IO)"
  row_begin "typed snapshot preimage race ($NET_IO)"
  py tests/snap_typed_race.py "$PORT" race "$RACE_DIR/race.tomo" \
      >"$TMPDIR/gate-snapshot-race-${NET_IO}.txt" 2>&1 \
      && grep -q 'PREIMAGE-FIRED PASS' "$TMPDIR/gate-snapshot-race-${NET_IO}.txt" \
      && grep -q 'SNAPSHOT-TICKET-ORACLE PASS' "$TMPDIR/gate-snapshot-race-${NET_IO}.txt" \
      && ok "typed snapshot preimage race ($NET_IO)" \
      || bad "typed snapshot preimage race ($NET_IO)" \
             "see $TMPDIR/gate-snapshot-race-${NET_IO}.txt"
  stop
  txn_proof_boot "$CANDIDATE_BINARY" --protected-mode no --net-io "$NET_IO" \
      --dir "$RACE_DIR" --dbfilename race.tomo.cut \
      || bad "typed snapshot race reload boot ($NET_IO)"
  row_begin "typed snapshot race reload ($NET_IO)"
  py tests/snap_typed_race.py "$PORT" verify "$RACE_DIR/race.tomo.oracle.json" \
      >>"$TMPDIR/gate-snapshot-race-${NET_IO}.txt" 2>&1 \
      && ok "typed snapshot race reload ($NET_IO)" \
      || bad "typed snapshot race reload ($NET_IO)" \
             "see $TMPDIR/gate-snapshot-race-${NET_IO}.txt"
  stop

  # Each savefix row owns its boot and recovery; stop the job's listener first.
  for SAVEFIX_MODE in 1s 2s; do
    for SAVEFIX_ACTION in sigterm command; do
      row_begin "shutdown keeps acknowledged writes ($SAVEFIX_MODE, $SAVEFIX_ACTION, $NET_IO)"
      py tests/savefix.py --binary "$CANDIDATE_BINARY" --cores "$CORES" --port "$PORT" \
          --case acks --mode "$SAVEFIX_MODE" --action "$SAVEFIX_ACTION" \
          --net-io "$NET_IO" --ratio "$GATE_RATIO" \
          --output "$TMPDIR/savefix-acks-$SAVEFIX_MODE-$SAVEFIX_ACTION" \
          >"$TMPDIR/savefix-acks-$SAVEFIX_MODE-$SAVEFIX_ACTION.log" 2>&1 \
          && ok "shutdown keeps acknowledged writes ($SAVEFIX_MODE, $SAVEFIX_ACTION, $NET_IO)" \
          || bad "shutdown keeps acknowledged writes ($SAVEFIX_MODE, $SAVEFIX_ACTION, $NET_IO)" \
                 "see $TMPDIR/savefix-acks-$SAVEFIX_MODE-$SAVEFIX_ACTION.log"
    done
    for SAVEFIX_ATOMIC in 0 1; do
      row_begin "shutdown cancels BGSAVE capture ($SAVEFIX_MODE, atomic $SAVEFIX_ATOMIC, $NET_IO)"
      py tests/savefix.py --binary "$CANDIDATE_BINARY" --cores "$CORES" --port "$PORT" \
          --case bgsave --mode "$SAVEFIX_MODE" --atomic "$SAVEFIX_ATOMIC" \
          --net-io "$NET_IO" --ratio "$GATE_RATIO" \
          --output "$TMPDIR/savefix-bgsave-$SAVEFIX_MODE-$SAVEFIX_ATOMIC" \
          >"$TMPDIR/savefix-bgsave-$SAVEFIX_MODE-$SAVEFIX_ATOMIC.log" 2>&1 \
          && ok "shutdown cancels BGSAVE capture ($SAVEFIX_MODE, atomic $SAVEFIX_ATOMIC, $NET_IO)" \
          || bad "shutdown cancels BGSAVE capture ($SAVEFIX_MODE, atomic $SAVEFIX_ATOMIC, $NET_IO)" \
                 "see $TMPDIR/savefix-bgsave-$SAVEFIX_MODE-$SAVEFIX_ATOMIC.log"
    done
  done
}

datafix2_case(){
local script=$1 case=$2
# One counted row; every declared leg runs even when an earlier leg fails.
local mode atomic engine read_local compatible=1 booted oracle_ready=0
local oracle_port=$((PORT+1)) oracle_dir
local oracle_bin=${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}
guard_port "$oracle_port"
oracle_dir=$(mktemp -d "$TMPDIR/datafix2-oracle.XXXXXX") || compatible=0
if [ "$compatible" = 1 ] && [ -x "$oracle_bin" ]; then
  taskset -c "${GATE_DATAFIX2_ORACLE_CORES:-${GATE_DIFFER_ORACLE_CORES:-$CORES}}" "$oracle_bin" \
      --port "$oracle_port" --bind 127.0.0.1 --save '' --appendonly no \
      --enable-debug-command yes --dir "$oracle_dir" >"$TMPDIR/oracle.log" 2>&1 &
  GLOBCASE_ORACLE=$!
  for _ in $(seq 100); do
    kill -0 "$GLOBCASE_ORACLE" 2>/dev/null || break
    if [ "$(port_listeners "$oracle_port")" = "$GLOBCASE_ORACLE" ] &&
       (exec 3<>/dev/tcp/127.0.0.1/"$oracle_port") 2>/dev/null; then
      oracle_ready=1
      break
    fi
    sleep .1
  done
fi
if [ "$oracle_ready" = 1 ]; then
  for databases in 1 16; do for atomic in 0 1; do for mode in 1s 2s; do for engine in epoll uring; do
    local reads="1 0"
    [ "$mode" = 1s ] || reads=0
    for read_local in $reads; do
      booted=0
      local options=(--databases "$databases" --atomic "$atomic" --net-io "$engine" --read-local "$read_local"
                     --enable-debug-command yes --save '' --client-lb 0 --key-lb 0 --flip-auto 0)
      if [ "$mode" = 1s ]; then
        boot_fused "$CANDIDATE_BINARY" "${options[@]}" && booted=1
      else
        boot "$CANDIDATE_BINARY" --thread-mode 2s "${options[@]}" && booted=1
      fi
      if [ "$booted" != 1 ] || ! py "tests/datafix2_$script.py" 127.0.0.1 "$PORT" \
          --case "$case" --oracle 127.0.0.1 "$oracle_port" \
          --mode "$mode" --engine "$engine" --atomic "$atomic" --read-local "$read_local" \
          >"$TMPDIR/$case-db$databases-$mode-$engine-a$atomic-rl$read_local.log" 2>&1; then
        compatible=0
      fi
      stop
    done
  done; done; done; done
else
  compatible=0
fi
if [ "$GLOBCASE_ORACLE" -gt 0 ]; then
  kill -TERM "$GLOBCASE_ORACLE" 2>/dev/null
  if ! timeout --kill-after=1 10 tail --sleep-interval=.1 --pid="$GLOBCASE_ORACLE" -f /dev/null; then
    compatible=0
    kill -KILL "$GLOBCASE_ORACLE" 2>/dev/null
  fi
  wait "$GLOBCASE_ORACLE" 2>/dev/null || compatible=0
  GLOBCASE_ORACLE=0
fi
[ -z "$(port_listeners "$oracle_port")" ] || compatible=0
[ "$compatible" = 1 ]
}

# snapfix: three directed rows for XS-SHUT-1 and SNAP-STORM-1. Each row runs tests/snapfix.py over
# 1s/2s x uring/epoll x atomic 0/1 plus the Redis 7.4 oracle, owns its boots on this slot's cores
# and PORT/PORT+1, and requires every boot to exit 0 without a forced kill. PRE a214652ec fails
# every TomoKV leg of all three. All are collected before the quick-tier exit: DQ=+3, DF=+3.
# EXPECT_QUICK/EXPECT_FULL remain maintainer-owned.
snapfix_case(){
  py tests/snapfix.py --case "$1" --binary "$CANDIDATE_BINARY" \
      --oracle "$REDIS74_ROOT/src/redis-server" --cores "$CORES" --port "$PORT" \
      --output "$TMPDIR/snapfix-$1" >"$TMPDIR/snapfix-$1.log" 2>&1 \
      && ok "$2" || bad "$2" "see $TMPDIR/snapfix-$1.log"
}
job_wave15_rebind(){
  local label='wave15 CONFIG listener exclusivity and rollback (oracle, both modes, engines and namespaces)'
  row_begin "$label"
  py tests/wave15_rebind.py --binary "$CANDIDATE_BINARY" \
      --oracle "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" \
      --cores "$CORES" --ratio "$GATE_RATIO" --port "$PORT" --output "$TMPDIR/proof" \
      >"$TMPDIR/proof.log" 2>&1 && ok "$label" || bad "$label" "see $TMPDIR/proof.log"
}
job_wave15_survey_harness(){
  local label='wave15 survey harness selftests (native and six Python entry points)' passed=1 script
  row_begin "$label"
  taskset -c "$CORES" g++ -std=c++20 -O2 -pthread tests/survey/survey-client.cc -o "$TMPDIR/survey-client" \
      >"$TMPDIR/build.log" 2>&1 && taskset -c "$CORES" "$TMPDIR/survey-client" --selftest \
      >"$TMPDIR/native.log" 2>&1 || passed=0
  for script in survey survey-cmds survey-latency survey-memory survey-persist survey-scale; do
    py "tests/survey/$script.py" --selftest >"$TMPDIR/$script.log" 2>&1 || passed=0
  done
  [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/*.log"
}
job_wave15_stream(){
  local label='wave15 decided stream deletion before owner notification (both modes and namespaces)' passed=1 unit mode
  row_begin "$label"
  for unit in wave15-stream-unit wave15-stream-db0-unit; do
    if unit_ready "$unit"; then
      for mode in 1s 2s; do
        taskset -c "$CORES" "build/$unit" "$mode" >"$TMPDIR/$unit-$mode.log" 2>&1 || passed=0
      done
    else passed=0; fi
  done
  [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/wave15-stream*"
}
job_wave15_idle(){
  local label='wave15 idle-clock failure accounting and grace (both namespaces)' passed=1 unit
  row_begin "$label"
  for unit in wave15-idle-unit wave15-idle-db0-unit; do
    if unit_ready "$unit"; then
      taskset -c "$CORES" "build/$unit" >"$TMPDIR/$unit.log" 2>&1 || passed=0
    else passed=0; fi
  done
  [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/wave15-idle*"
}
job_wave15_errorstats(){
  local label='wave15 generic errorstats (Redis oracle, both modes, engines, atomic and namespaces)'
  row_begin "$label"
  py tests/wave15_errorstats.py --binary "$CANDIDATE_BINARY" \
      --oracle "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" \
      --cores "$CORES" --ratio "$GATE_RATIO" --port "$PORT" --output "$TMPDIR/proof" \
      >"$TMPDIR/proof.log" 2>&1 && ok "$label" || bad "$label" "see $TMPDIR/proof.log"
}
job_wave15_aof_participants(){
  local label='wave15 AOF EXEC task participants (oracle, both modes, engines, atomic and namespaces)'
  row_begin "$label"
  py tests/wave15_aof.py --case participants --binary "$CANDIDATE_BINARY" \
      --oracle "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" \
      --cores "$CORES" --port "$PORT" --output "$TMPDIR/proof" \
      >"$TMPDIR/proof.log" 2>&1 && ok "$label" || bad "$label" "see $TMPDIR/proof.log"
}
job_wave15_aof_large(){
  local label='wave15 AOF snapshot producer progress (oracle, both modes, engines, atomic and namespaces)'
  row_begin "$label"
  py tests/wave15_aof.py --case large --binary "$CANDIDATE_BINARY" \
      --oracle "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" \
      --cores "$CORES" --port "$PORT" --output "$TMPDIR/proof" \
      >"$TMPDIR/proof.log" 2>&1 && ok "$label" || bad "$label" "see $TMPDIR/proof.log"
}
job_snapfix_shutdown(){
  local label='snapfix XS-SHUT-1 SHUTDOWN NOSAVE in script storm (both modes, both engines, atomic 0/1)'
  row_begin "$label"
  snapfix_case shutdown "$label"
}
job_snapfix_bgsave_script(){
  local label='snapfix SNAP-STORM-1 BGSAVE under script storm (both modes, both engines, atomic 0/1)'
  row_begin "$label"
  snapfix_case bgsave-script "$label"
}
job_snapfix_bgsave_exec(){
  local label='snapfix SNAP-STORM-1 BGSAVE under EXEC + writer storm (both modes, both engines, atomic 0/1)'
  row_begin "$label"
  snapfix_case bgsave-exec "$label"
}
job_snapfix2_tables(){
  local label='snapfix2 repeated BGSAVE bounds RSS (both modes, both engines, atomic 0/1)'
  row_begin "$label"
  snapfix_case bgsave-loop "$label"
}
# frontrun11: the split-mode front RUN hand-off (claim-first Lua RUN on the admitting IO thread).
frontrun11_case(){
  py tests/frontrun11.py --case "$1" --binary "$CANDIDATE_BINARY" \
      --oracle "$REDIS74_ROOT/src/redis-server" --cores "$CORES" --port "$PORT" \
      --output "$TMPDIR/frontrun11-$1" >"$TMPDIR/frontrun11-$1.log" 2>&1 \
      && ok "$2" || bad "$2" "see $TMPDIR/frontrun11-$1.log"
}
job_frontrun11_f1(){
  local label='frontrun11 F1 every snapshot start on the IO owing a front RUN returns (both modes, engines, atomic 0/1)'
  row_begin "$label"
  frontrun11_case f1 "$label"
}
job_frontrun11_f2(){
  local label='frontrun11 F2 SIGTERM with a queued front RUN exits cleanly (both modes, engines, atomic 0/1)'
  row_begin "$label"
  frontrun11_case f2 "$label"
}
job_frontrun11_a4(){
  local label='frontrun11 A4 appendfsync always front RUN without a write replies (both modes, engines, atomic 0/1)'
  row_begin "$label"
  frontrun11_case a4 "$label"
}

job_datafix2_notouch(){
  row_begin "datafix2 CD4.7 no-touch lookups vs Redis 7.4"
  datafix2_case notouch notouch && ok "datafix2 CD4.7 no-touch lookups vs Redis 7.4" \
      || bad "datafix2 CD4.7 no-touch lookups vs Redis 7.4" "see $TMPDIR/notouch-*.log"
}

compat3_case(){
local script=$1 case=$2
# One counted row; every declared leg runs even when an earlier leg fails.
local mode atomic engine read_local compatible=1 booted oracle_ready=0
local oracle_port=$((PORT+1)) oracle_dir
local oracle_bin=${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}
guard_port "$oracle_port"
oracle_dir=$(mktemp -d "$TMPDIR/compat3-oracle.XXXXXX") || compatible=0
if [ "$compatible" = 1 ] && [ -x "$oracle_bin" ]; then
  taskset -c "${GATE_COMPAT3_ORACLE_CORES:-${GATE_DIFFER_ORACLE_CORES:-$CORES}}" "$oracle_bin" \
      --port "$oracle_port" --bind 127.0.0.1 --save '' --appendonly no \
      --enable-debug-command yes --dir "$oracle_dir" >"$TMPDIR/oracle.log" 2>&1 &
  GLOBCASE_ORACLE=$!
  for _ in $(seq 100); do
    kill -0 "$GLOBCASE_ORACLE" 2>/dev/null || break
    if [ "$(port_listeners "$oracle_port")" = "$GLOBCASE_ORACLE" ] &&
       (exec 3<>/dev/tcp/127.0.0.1/"$oracle_port") 2>/dev/null; then
      oracle_ready=1
      break
    fi
    sleep .1
  done
fi
if [ "$oracle_ready" = 1 ]; then
  for databases in 1 16; do for atomic in 0 1; do for mode in 1s 2s; do for engine in epoll uring; do
    local reads="1 0"
    [ "$mode" = 1s ] || reads=0
    for read_local in $reads; do
      booted=0
      local options=(--databases "$databases" --atomic "$atomic" --net-io "$engine" --read-local "$read_local"
                     --enable-debug-command yes --save '' --client-lb 0 --key-lb 0 --flip-auto 0)
      if [ "$mode" = 1s ]; then
        boot_fused "$CANDIDATE_BINARY" "${options[@]}" && booted=1
      else
        boot "$CANDIDATE_BINARY" --thread-mode 2s "${options[@]}" && booted=1
      fi
      if [ "$booted" != 1 ] || ! py "tests/compat3_$script.py" 127.0.0.1 "$PORT" \
          --case "$case" --oracle 127.0.0.1 "$oracle_port" \
          --mode "$mode" --engine "$engine" --atomic "$atomic" --read-local "$read_local" \
          >"$TMPDIR/$case-db$databases-$mode-$engine-a$atomic-rl$read_local.log" 2>&1; then
        compatible=0
      fi
      stop
    done
  done; done; done; done
else
  compatible=0
fi
if [ "$GLOBCASE_ORACLE" -gt 0 ]; then
  kill -TERM "$GLOBCASE_ORACLE" 2>/dev/null
  if ! timeout --kill-after=1 10 tail --sleep-interval=.1 --pid="$GLOBCASE_ORACLE" -f /dev/null; then
    compatible=0
    kill -KILL "$GLOBCASE_ORACLE" 2>/dev/null
  fi
  wait "$GLOBCASE_ORACLE" 2>/dev/null || compatible=0
  GLOBCASE_ORACLE=0
fi
[ -z "$(port_listeners "$oracle_port")" ] || compatible=0
[ "$compatible" = 1 ]
}

job_blockfix4(){
  local case label
  for case in scripts moves creators removed mpop; do
    label="blockfix4 $case (all modes, read-local and atomic)"
    row_begin "$label"
    py tests/blockfix4.py --binary "$CANDIDATE_BINARY" --oracle "$REDIS74_ROOT/src/redis-server" \
        --cores "$CORES" --port "$PORT" --engine "${GATE_NET_IO:-uring}" \
        --case "$case" --output "$TMPDIR/$case" >"$TMPDIR/$case.log" 2>&1 \
        && ok "$label" || bad "$label" "see $TMPDIR/$case.log"
  done
}

job_blockfix_registry(){
  local failed=0 cost="$(dirname "$CANDIDATE_BINARY")/blockfix-cost"
  row_begin "blockfix AT4.8 keyed registry cost and FIFO vs Redis 7.4"
  if [ "$CANDIDATE_BINARY" = "$PWD/build/tomokv" ]; then
    unit_ready blockfix-cost || failed=1
  fi
  sha256sum -c "$CANDIDATE_BINARY.blockfix-cost.sha256" >"$TMPDIR/cost-binding.log" 2>&1 &&
      taskset -c "$CORES" "$cost" --check >"$TMPDIR/instructions.csv" 2>"$TMPDIR/instructions.log" || failed=1
  compat3_case blockfix registry || failed=1
  if [ "$failed" = 0 ]; then ok "blockfix AT4.8 keyed registry cost and FIFO vs Redis 7.4"
  else bad "blockfix AT4.8 keyed registry cost and FIFO vs Redis 7.4" "see $TMPDIR/{instructions,registry-*}.log"; fi
}

# Optional lane proof: the same counted rows must also reject their private
# planted regressions. Build controls first with tools/blockfix2_controls.py.
# No production flag is added, and ordinary gate runs keep the full positive matrix.
blockfix2_case(){
  local case=$1 negative="$TMPDIR/control-$1"
  compat3_case blockfix2 "$case" || return 1
  [ "${GATE_BLOCKFIX2_CONTROLS:-0}" != 1 ] || {
    mkdir -p "$negative"
    if ( CANDIDATE_BINARY="$PWD/build/blockfix2/controls/$case/tomokv"
         TMPDIR="$negative"
         compat3_case blockfix2 "$case" ); then
      echo "blockfix2 $case: planted regression unexpectedly passed" >&2
      return 1
    fi
    py tools/blockfix2_controls.py check-directed --case "$case" --binary "$CANDIDATE_BINARY" \
        --output "$negative" >"$negative/verdict.log" 2>&1 || return 1
    py tools/blockfix2_controls.py check-tcl --case "$case" --binary "$CANDIDATE_BINARY" \
        --cores "$CORES" --port "$PORT" --redis-root "$REDIS74_ROOT" \
        --output "$negative/tcl" >"$negative/tcl.log" 2>&1 || return 1
    if [ "$case" = removed ]; then
      local boundary="$TMPDIR/control-boundary"
      mkdir -p "$boundary"
      if ( CANDIDATE_BINARY="$PWD/build/blockfix3/controls/boundary/tomokv"
           TMPDIR="$boundary"
           compat3_case blockfix2 removed ); then
        echo 'blockfix3 boundary-only regression unexpectedly passed' >&2
        return 1
      fi
      py tools/blockfix3_controls.py check-boundary --binary "$CANDIDATE_BINARY" \
          --output "$boundary" >"$boundary/verdict.log" 2>&1 || return 1
    fi
  }
}

# Seven rows before quick exit; blockfix3 restores the removed-stream row (+1/+1).
# EXPECT_QUICK/FULL remain maintainer-owned.
job_wave15_flip_eof(){
  local label="wave15 half-close input across FLIP (both engines, atomic and namespaces)" unit passed=1
  row_begin "$label"
  for unit in wave15-flip-eof-unit wave15-flip-eof-db0-unit; do
    unit_ready "$unit" && taskset -c "$CORES" "build/$unit" >"$TMPDIR/$unit.log" 2>&1 || passed=0
  done
  py tests/wave15_flip_eof.py --binary "$CANDIDATE_BINARY" --oracle "$REDIS74_ROOT/src/redis-server" \
      --cores "$CORES" --ratio "$GATE_RATIO" --port "$PORT" --output "$TMPDIR/proof" \
      >"$TMPDIR/proof.log" 2>&1 || passed=0
  [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/proof.log and $TMPDIR/*-unit.log"
}

job_wave15_block_repeat(){
  local prefix kind mode engine read_local databases label
  IFS=- read -r prefix kind mode engine read_local databases <<< "$1"
  label="wave15 deleted-stream repeated 200 times ($mode $engine read-local $read_local db $databases)"
  row_begin "$label"
  py tests/wave15_block_repeat.py --binary "$CANDIDATE_BINARY" --oracle "$REDIS74_ROOT/src/redis-server" \
      --cores "$CORES" --ratio "$GATE_RATIO" --port "$PORT" --mode "$mode" --engine "$engine" \
      --read-local "$read_local" --databases "$databases" --output "$TMPDIR/proof" \
      >"$TMPDIR/repeat.log" 2>&1 && ok "$label" || bad "$label" "see $TMPDIR/repeat.log"
}

job_blockfix2(){
  row_begin "blockfix2 BLOCK-WAKE-RENAME-SORTSTORE"
  blockfix2_case rename && ok "blockfix2 BLOCK-WAKE-RENAME-SORTSTORE" || bad "blockfix2 BLOCK-WAKE-RENAME-SORTSTORE"
  row_begin "blockfix2 BLOCK-STREAM-REMOVED-NO-UNBLOCK"
  blockfix2_case removed && ok "blockfix2 BLOCK-STREAM-REMOVED-NO-UNBLOCK" || bad "blockfix2 BLOCK-STREAM-REMOVED-NO-UNBLOCK"
  row_begin "blockfix2 BLOCK-MOVE-WRONGTYPE-STRANDS"
  blockfix2_case wrongtype && ok "blockfix2 BLOCK-MOVE-WRONGTYPE-STRANDS" || bad "blockfix2 BLOCK-MOVE-WRONGTYPE-STRANDS"
  row_begin "blockfix2 MULTI-XREADGROUP-BLOCK-HANG"
  blockfix2_case multi && ok "blockfix2 MULTI-XREADGROUP-BLOCK-HANG" || bad "blockfix2 MULTI-XREADGROUP-BLOCK-HANG"
  row_begin "blockfix2 INFO-TOTAL-BLOCKING-KEYS"
  blockfix2_case counts && ok "blockfix2 INFO-TOTAL-BLOCKING-KEYS" || bad "blockfix2 INFO-TOTAL-BLOCKING-KEYS"
  row_begin "blockfix2 SLOWLOG-BLOCKED-NOT-LOGGED"
  blockfix2_case slowlog && ok "blockfix2 SLOWLOG-BLOCKED-NOT-LOGGED" || bad "blockfix2 SLOWLOG-BLOCKED-NOT-LOGGED"
  row_begin "blockfix2 BLOCK-SERVE-REFUSED-DROP"
  local failed=0 mode target unitdir
  unitdir=$(dirname "$CANDIDATE_BINARY")
  for target in blockfix2-unit blockfix2-db0-unit; do
    if [ "$CANDIDATE_BINARY" = "$PWD/build/tomokv" ]; then unit_ready "$target" || failed=1; fi
    for mode in 1s 2s; do
      taskset -c "$CORES" "$unitdir/$target" "$mode" >"$TMPDIR/$target-$mode.log" 2>&1 || failed=1
    done
  done
  if [ "${GATE_BLOCKFIX2_CONTROLS:-0}" = 1 ]; then
    py tools/blockfix2_controls.py check-refusal --binary "$CANDIDATE_BINARY" \
        --cores "$CORES" --output "$TMPDIR/control-refusal" \
        >"$TMPDIR/control-refusal.log" 2>&1 || failed=1
  fi
  if [ "$failed" = 0 ]; then ok "blockfix2 BLOCK-SERVE-REFUSED-DROP"
  else bad "blockfix2 BLOCK-SERVE-REFUSED-DROP"; fi
}

# blockrace finding (a): deterministic two-offer and no-offer completion schedules via the
# TOMO_BLOCKING_COMPLETION_UNIT hook (compiled out of production). Two counted rows, each run across
# 1s/2s and both namespaces; each FAILs on PRE and PASSes on the fix. The (b) read-after-Done
# use-after-free is an ASAN witness run outside counted rows. Landing delta DQ=DF=+2; EXPECT and the
# label fixture remain maintainer-owned.
job_blockrace(){
  local failed target mode unitdir case
  unitdir=$(dirname "$CANDIDATE_BINARY")
  for case in two-offer no-offer; do
    row_begin "blockrace BLOCK-COMPLETION-${case}"
    failed=0
    for target in blockrace-unit blockrace-db0-unit; do
      if [ "$CANDIDATE_BINARY" = "$PWD/build/tomokv" ]; then unit_ready "$target" || failed=1; fi
      for mode in 1s 2s; do
        taskset -c "$CORES" "$unitdir/$target" "$mode" "$case" \
            >"$TMPDIR/$target-$mode-$case.log" 2>&1 || failed=1
      done
    done
    if [ "$failed" = 0 ]; then ok "blockrace BLOCK-COMPLETION-${case}"
    else bad "blockrace BLOCK-COMPLETION-${case}" "see $TMPDIR/blockrace-*-${case}.log"; fi
  done
}

job_blockfix_structure(){
  row_begin "blockfix CC4.19 XINFO structural counts vs Redis 7.4"
  compat3_case blockfix structure && ok "blockfix CC4.19 XINFO structural counts vs Redis 7.4" \
      || bad "blockfix CC4.19 XINFO structural counts vs Redis 7.4" "see $TMPDIR/structure-*.log"
}

job_blockfix_mkstream(){
  row_begin "blockfix CC4.18 MKSTREAM node rollover vs Redis 7.4"
  compat3_case blockfix mkstream && ok "blockfix CC4.18 MKSTREAM node rollover vs Redis 7.4" \
      || bad "blockfix CC4.18 MKSTREAM node rollover vs Redis 7.4" "see $TMPDIR/mkstream-*.log"
}

job_datafix2_encoding(){
  row_begin "datafix2 CD4.15 string encoding vs Redis 7.4"
  datafix2_case encoding encoding && ok "datafix2 CD4.15 string encoding vs Redis 7.4" \
      || bad "datafix2 CD4.15 string encoding vs Redis 7.4" "see $TMPDIR/encoding-*.log"
}

job_datafix2_subkeys(){
  row_begin "datafix2 CD4.14 expired_subkeys vs Redis 7.4"
  datafix2_case subkeys subkeys && ok "datafix2 CD4.14 expired_subkeys vs Redis 7.4" \
      || bad "datafix2 CD4.14 expired_subkeys vs Redis 7.4" "see $TMPDIR/subkeys-*.log"
}

job_datafix2_watch(){
  row_begin "datafix2 CD4.9 write WATCH table vs Redis 7.4"
  datafix2_case watch watch && ok "datafix2 CD4.9 write WATCH table vs Redis 7.4" \
      || bad "datafix2 CD4.9 write WATCH table vs Redis 7.4" "see $TMPDIR/watch-*.log"
}

job_datafix2_idle(){
  row_begin "datafix2 SO4.2 OBJECT IDLETIME vs Redis 7.4"
  datafix2_case idle idle && ok "datafix2 SO4.2 OBJECT IDLETIME vs Redis 7.4" \
      || bad "datafix2 SO4.2 OBJECT IDLETIME vs Redis 7.4" "see $TMPDIR/idle-*.log"
}

job_streamfix(){
  row_begin "streamfix STREAM-TRIM-APPROX-LIMIT vs Redis 7.4"
  compat3_case streamfix trim && ok "streamfix STREAM-TRIM-APPROX-LIMIT vs Redis 7.4" \
      || bad "streamfix STREAM-TRIM-APPROX-LIMIT vs Redis 7.4" "see $TMPDIR/trim-*.log"
  row_begin "streamfix XREAD-PLUS-LAST vs Redis 7.4"
  compat3_case streamfix xread && ok "streamfix XREAD-PLUS-LAST vs Redis 7.4" \
      || bad "streamfix XREAD-PLUS-LAST vs Redis 7.4" "see $TMPDIR/xread-*.log"
  row_begin "streamfix XRANGE-EXCLUSIVE-SENTINEL vs Redis 7.4"
  compat3_case streamfix ranges && ok "streamfix XRANGE-EXCLUSIVE-SENTINEL vs Redis 7.4" \
      || bad "streamfix XRANGE-EXCLUSIVE-SENTINEL vs Redis 7.4" "see $TMPDIR/ranges-*.log"
  row_begin "streamfix STREAM-GROUP-ID-DASH vs Redis 7.4"
  compat3_case streamfix groupdash && ok "streamfix STREAM-GROUP-ID-DASH vs Redis 7.4" \
      || bad "streamfix STREAM-GROUP-ID-DASH vs Redis 7.4" "see $TMPDIR/groupdash-*.log"
  row_begin "streamfix XAUTOCLAIM-COUNT-RANGE vs Redis 7.4"
  compat3_case streamfix claimcount && ok "streamfix XAUTOCLAIM-COUNT-RANGE vs Redis 7.4" \
      || bad "streamfix XAUTOCLAIM-COUNT-RANGE vs Redis 7.4" "see $TMPDIR/claimcount-*.log"
  row_begin "streamfix MPOP-ARG-ERROR-TEXT vs Redis 7.4"
  compat3_case streamfix mpop && ok "streamfix MPOP-ARG-ERROR-TEXT vs Redis 7.4" \
      || bad "streamfix MPOP-ARG-ERROR-TEXT vs Redis 7.4" "see $TMPDIR/mpop-*.log"
}

job_compat3(){
  row_begin "compat3 CC4.12 pubsub vs Redis 7.4"
  compat3_case pubsub pubsub && ok "compat3 CC4.12 pubsub vs Redis 7.4" \
      || bad "compat3 CC4.12 pubsub vs Redis 7.4" "see $TMPDIR/pubsub-*.log"
  row_begin "compat3 CC4.13 pending vs Redis 7.4"
  compat3_case streams pending && ok "compat3 CC4.13 pending vs Redis 7.4" \
      || bad "compat3 CC4.13 pending vs Redis 7.4" "see $TMPDIR/pending-*.log"
  row_begin "compat3 CC4.14 history vs Redis 7.4"
  compat3_case streams history && ok "compat3 CC4.14 history vs Redis 7.4" \
      || bad "compat3 CC4.14 history vs Redis 7.4" "see $TMPDIR/history-*.log"
  row_begin "compat3 CC4.16 grammar vs Redis 7.4"
  compat3_case streams grammar && ok "compat3 CC4.16 grammar vs Redis 7.4" \
      || bad "compat3 CC4.16 grammar vs Redis 7.4" "see $TMPDIR/grammar-*.log"
  row_begin "compat3 CC4.5 glob vs Redis 7.4"
  compat3_case functions glob && ok "compat3 CC4.5 glob vs Redis 7.4" \
      || bad "compat3 CC4.5 glob vs Redis 7.4" "see $TMPDIR/glob-*.log"
  row_begin "compat3 CC4.17 flags vs Redis 7.4"
  compat3_case functions flags && ok "compat3 CC4.17 flags vs Redis 7.4" \
      || bad "compat3 CC4.17 flags vs Redis 7.4" "see $TMPDIR/flags-*.log"
}

job_trackfix_order(){
# One counted row; every declared leg runs even when an earlier leg fails.
local mode atomic engine read_local compatible=1 booted oracle_ready=0
local oracle_port=$((PORT+1)) oracle_dir
local oracle_bin=${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}
row_begin "tracking delayed-write order vs Redis 7.4"
# Build a scheduling-only copy from the selected arm. Every runtime leg still
# runs through this whole gate job, including both engines and all eight modes.
local scheduled="$PWD/build/trackfix/gate-scheduled-${GATE_TRACKFIX_ARM:-POST}"
local schedule_args=(--objects "${GATE_TRACKFIX_OBJECTS:-build}" --output "$scheduled")
[ -z "${GATE_TRACKFIX_REF:-}" ] || schedule_args+=(--ref "$GATE_TRACKFIX_REF")
if ! taskset -c "$BUILD_CORES" python3 tools/trackfix_schedule.py "${schedule_args[@]}" \
    >"$TMPDIR/schedule-build.log" 2>&1; then
  bad "tracking delayed-write order vs Redis 7.4" "see $TMPDIR/schedule-build.log"
  return
fi
# The scheduling hooks must also be present in every split leg.
local split_scheduled="$scheduled-split"
local split_schedule_args=(--split --objects "${GATE_TRACKFIX_SPLIT_OBJECTS:-build/split}" --output "$split_scheduled")
[ -z "${GATE_TRACKFIX_REF:-}" ] || split_schedule_args+=(--ref "${GATE_TRACKFIX_REF}")
if ! taskset -c "$BUILD_CORES" python3 tools/trackfix_schedule.py "${split_schedule_args[@]}" \
    >"$TMPDIR/schedule-split-build.log" 2>&1; then
  bad "tracking delayed-write order vs Redis 7.4" "see $TMPDIR/schedule-split-build.log"
  return
fi
local SPLIT_BINARY="$split_scheduled/tomokv"
local CANDIDATE_BINARY="$scheduled/tomokv"

guard_port "$oracle_port"
oracle_dir=$(mktemp -d "$TMPDIR/trackfix-oracle.XXXXXX") || compatible=0
if [ "$compatible" = 1 ] && [ -x "$oracle_bin" ]; then
  taskset -c "${GATE_NOTIFY_ORACLE_CORES:-${GATE_DIFFER_ORACLE_CORES:-$CORES}}" "$oracle_bin" \
      --port "$oracle_port" --bind 127.0.0.1 --save '' --appendonly no \
      --enable-debug-command yes --dir "$oracle_dir" >"$TMPDIR/oracle.log" 2>&1 &
  GLOBCASE_ORACLE=$!
  for _ in $(seq 100); do
    kill -0 "$GLOBCASE_ORACLE" 2>/dev/null || break
    if [ "$(port_listeners "$oracle_port")" = "$GLOBCASE_ORACLE" ] &&
       (exec 3<>/dev/tcp/127.0.0.1/"$oracle_port") 2>/dev/null; then
      oracle_ready=1
      break
    fi
    sleep .1
  done
fi
if [ "$oracle_ready" = 1 ]; then
  for atomic in 0 1; do for mode in 1s 2s; do for engine in epoll uring; do
    local reads="0 1"
    [ "$mode" = 1s ] || reads=0
    for read_local in $reads; do
      booted=0
      export TOMO_TRACKFIX_SCHEDULE_DIR="$TMPDIR/schedule-$mode-$engine-a$atomic-rl$read_local"
      mkdir -p "$TOMO_TRACKFIX_SCHEDULE_DIR"
      local options=(--atomic "$atomic" --net-io "$engine" --read-local "$read_local"
                     --enable-debug-command yes --save '' --client-lb 0 --key-lb 0 --flip-auto 0)
      if [ "$mode" = 1s ]; then
        boot_fused "$CANDIDATE_BINARY" "${options[@]}" && booted=1
      else
        boot "$CANDIDATE_BINARY" --thread-mode 2s "${options[@]}" && booted=1
      fi
      if [ "$booted" != 1 ] || ! py tests/trackfix.py 127.0.0.1 "$PORT" \
          --oracle 127.0.0.1 "$oracle_port" \
          --mode "$mode" --engine "$engine" --atomic "$atomic" --read-local "$read_local" \
          --case ordered --schedule-dir "$TOMO_TRACKFIX_SCHEDULE_DIR" \
          >"$TMPDIR/order-$mode-$engine-a$atomic-rl$read_local.log" 2>&1; then
        compatible=0
      fi
      stop
    done
  done; done; done
else
  compatible=0
fi
if [ "$GLOBCASE_ORACLE" -gt 0 ]; then
  kill -TERM "$GLOBCASE_ORACLE" 2>/dev/null
  if ! timeout --kill-after=1 10 tail --sleep-interval=.1 --pid="$GLOBCASE_ORACLE" -f /dev/null; then
    compatible=0
    kill -KILL "$GLOBCASE_ORACLE" 2>/dev/null
  fi
  wait "$GLOBCASE_ORACLE" 2>/dev/null || compatible=0
  GLOBCASE_ORACLE=0
fi
[ -z "$(port_listeners "$oracle_port")" ] || compatible=0
if [ "$compatible" = 1 ]; then
  ok "tracking delayed-write order vs Redis 7.4"
else
  bad "tracking delayed-write order vs Redis 7.4" "see $TMPDIR/order-*.log and $TMPDIR/oracle.log"
fi
}

job_trackfix_accounting(){
# One counted row; every declared leg runs even when an earlier leg fails.
local mode atomic engine read_local compatible=1 booted oracle_ready=0
local oracle_port=$((PORT+1)) oracle_dir
local oracle_bin=${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}
row_begin "tracking-only delivery/drop accounting vs Redis 7.4"
guard_port "$oracle_port"
oracle_dir=$(mktemp -d "$TMPDIR/trackfix-oracle.XXXXXX") || compatible=0
if [ "$compatible" = 1 ] && [ -x "$oracle_bin" ]; then
  taskset -c "${GATE_NOTIFY_ORACLE_CORES:-${GATE_DIFFER_ORACLE_CORES:-$CORES}}" "$oracle_bin" \
      --port "$oracle_port" --bind 127.0.0.1 --save '' --appendonly no \
      --enable-debug-command yes --dir "$oracle_dir" >"$TMPDIR/oracle.log" 2>&1 &
  GLOBCASE_ORACLE=$!
  for _ in $(seq 100); do
    kill -0 "$GLOBCASE_ORACLE" 2>/dev/null || break
    if [ "$(port_listeners "$oracle_port")" = "$GLOBCASE_ORACLE" ] &&
       (exec 3<>/dev/tcp/127.0.0.1/"$oracle_port") 2>/dev/null; then
      oracle_ready=1
      break
    fi
    sleep .1
  done
fi
if [ "$oracle_ready" = 1 ]; then
  for atomic in 0 1; do for mode in 1s 2s; do for engine in epoll uring; do
    local reads="0 1"
    [ "$mode" = 1s ] || reads=0
    for read_local in $reads; do
      booted=0
      local options=(--atomic "$atomic" --net-io "$engine" --read-local "$read_local"
                     --enable-debug-command yes --save '' --client-lb 0 --key-lb 0 --flip-auto 0)
      if [ "$mode" = 1s ]; then
        boot_fused "$CANDIDATE_BINARY" "${options[@]}" && booted=1
      else
        boot "$CANDIDATE_BINARY" --thread-mode 2s "${options[@]}" && booted=1
      fi
      if [ "$booted" != 1 ] || ! py tests/trackfix.py 127.0.0.1 "$PORT" \
          --oracle 127.0.0.1 "$oracle_port" \
          --mode "$mode" --engine "$engine" --atomic "$atomic" --read-local "$read_local" \
          >"$TMPDIR/order-$mode-$engine-a$atomic-rl$read_local.log" 2>&1; then
        compatible=0
      fi
      stop
    done
  done; done; done
else
  compatible=0
fi
if [ "$GLOBCASE_ORACLE" -gt 0 ]; then
  kill -TERM "$GLOBCASE_ORACLE" 2>/dev/null
  if ! timeout --kill-after=1 10 tail --sleep-interval=.1 --pid="$GLOBCASE_ORACLE" -f /dev/null; then
    compatible=0
    kill -KILL "$GLOBCASE_ORACLE" 2>/dev/null
  fi
  wait "$GLOBCASE_ORACLE" 2>/dev/null || compatible=0
  GLOBCASE_ORACLE=0
fi
[ -z "$(port_listeners "$oracle_port")" ] || compatible=0
if [ "$compatible" = 1 ]; then
  ok "tracking-only delivery/drop accounting vs Redis 7.4"
else
  bad "tracking-only delivery/drop accounting vs Redis 7.4" "see $TMPDIR/order-*.log and $TMPDIR/oracle.log"
fi
}

job_notifycompat(){
# Seven counted rows; every declared leg runs even when an earlier leg fails.
local mode atomic engine read_local compatible=1 booted oracle_ready=0 nc_case databases
local oracle_port=$((PORT+1)) oracle_dir
local oracle_bin=${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}

guard_port "$oracle_port"
oracle_dir=$(mktemp -d "$TMPDIR/notifycompat-oracle.XXXXXX") || compatible=0
if [ "$compatible" = 1 ] && [ -x "$oracle_bin" ]; then
  taskset -c "${GATE_NOTIFY_ORACLE_CORES:-${GATE_DIFFER_ORACLE_CORES:-$CORES}}" "$oracle_bin" \
      --port "$oracle_port" --bind 127.0.0.1 --save '' --appendonly no \
      --enable-debug-command yes --dir "$oracle_dir" >"$TMPDIR/oracle.log" 2>&1 &
  GLOBCASE_ORACLE=$!
  for _ in $(seq 100); do
    kill -0 "$GLOBCASE_ORACLE" 2>/dev/null || break
    if [ "$(port_listeners "$oracle_port")" = "$GLOBCASE_ORACLE" ] &&
       (exec 3<>/dev/tcp/127.0.0.1/"$oracle_port") 2>/dev/null; then
      oracle_ready=1
      break
    fi
    sleep .1
  done
fi
for nc_case in setbit setpast emptystore writemiss objectmiss expiredstore flush; do
compatible=1
row_begin "notification compatibility $nc_case vs Redis 7.4"
if [ "$oracle_ready" = 1 ]; then
  local dbcounts=16
  [ "$nc_case" != flush ] || dbcounts="1 16"
  for databases in $dbcounts; do
  for atomic in 0 1; do for mode in 1s 2s; do for engine in epoll uring; do
    local reads="1 0"
    [ "$mode" = 1s ] || reads=0
    for read_local in $reads; do
      booted=0
      local options=(--databases "$databases" --atomic "$atomic" --net-io "$engine" --read-local "$read_local"
                     --enable-debug-command yes --save '' --client-lb 0 --key-lb 0 --flip-auto 0)
      [ "$nc_case" != flush ] || options+=(--appendonly yes --appendfsync always)
      if [ "$mode" = 1s ]; then
        boot_fused "$CANDIDATE_BINARY" "${options[@]}" && booted=1
      else
        boot "$CANDIDATE_BINARY" --thread-mode 2s "${options[@]}" && booted=1
      fi
      if [ "$booted" != 1 ] || ! py tests/notifycompat.py 127.0.0.1 "$PORT" \
          --oracle 127.0.0.1 "$oracle_port" --case "$nc_case" \
          --databases "$databases" --mode "$mode" --engine "$engine" --atomic "$atomic" --read-local "$read_local" \
          >"$TMPDIR/compat-$nc_case-db$databases-$mode-$engine-a$atomic-rl$read_local.log" 2>&1; then
        compatible=0
      fi
      stop
    done
  done; done; done
  done
else
  compatible=0
fi
if [ "$compatible" = 1 ]; then
  ok "notification compatibility $nc_case vs Redis 7.4"
else
  bad "notification compatibility $nc_case vs Redis 7.4" "see $TMPDIR/compat-$nc_case-*.log"
fi
done
if [ "$GLOBCASE_ORACLE" -gt 0 ]; then
  kill -TERM "$GLOBCASE_ORACLE" 2>/dev/null
  if ! timeout --kill-after=1 10 tail --sleep-interval=.1 --pid="$GLOBCASE_ORACLE" -f /dev/null; then
    compatible=0
    kill -KILL "$GLOBCASE_ORACLE" 2>/dev/null
  fi
  wait "$GLOBCASE_ORACLE" 2>/dev/null || compatible=0
  GLOBCASE_ORACLE=0
fi
[ -z "$(port_listeners "$oracle_port")" ] || compatible=0
}

# One directed row, before quick exit. Every mode/engine/atomic/database leg runs.
job_trackorder(){
  row_begin "tracking FLUSH reply order vs Redis 7.4"
  if py tests/trackorder.py --binary "$CANDIDATE_BINARY" \
      --oracle "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" \
      --cores "$CORES" --port "$PORT" --ratio "$GATE_RATIO" --output "$TMPDIR/proof" \
      >"$TMPDIR/trackorder.log" 2>&1; then
    ok "tracking FLUSH reply order vs Redis 7.4"
  else
    bad "tracking FLUSH reply order vs Redis 7.4" "see $TMPDIR/trackorder.log and $TMPDIR/proof"
  fi
}

job_tracking_redirect(){
# One counted row; every declared leg runs even when an earlier leg fails.
local mode atomic engine read_local compatible=1 booted oracle_ready=0
local oracle_port=$((PORT+1)) oracle_dir
local oracle_bin=${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}
row_begin "tracking REDIRECT close vs Redis 7.4"
local scheduled="$PWD/build/notifycompat/scheduled-${GATE_NOTIFYCOMPAT_ARM:-POST}"
local schedule_args=(--objects "${GATE_NOTIFYCOMPAT_OBJECTS:-build}" --output "$scheduled")
[ -z "${GATE_NOTIFYCOMPAT_REF:-}" ] || schedule_args+=(--ref "$GATE_NOTIFYCOMPAT_REF")
if ! taskset -c "$BUILD_CORES" python3 tools/notifycompat_schedule.py "${schedule_args[@]}" \
    >"$TMPDIR/schedule-build.log" 2>&1; then
  bad "tracking REDIRECT close vs Redis 7.4" "see $TMPDIR/schedule-build.log"
  return
fi
# The scheduling hooks must also be present in every split leg.
local split_scheduled="$scheduled-split"
local split_schedule_args=(--split --objects "${GATE_NOTIFYCOMPAT_SPLIT_OBJECTS:-build/split}" --output "$split_scheduled")
[ -z "${GATE_NOTIFYCOMPAT_REF:-}" ] || split_schedule_args+=(--ref "${GATE_NOTIFYCOMPAT_REF}")
if ! taskset -c "$BUILD_CORES" python3 tools/notifycompat_schedule.py "${split_schedule_args[@]}" \
    >"$TMPDIR/schedule-split-build.log" 2>&1; then
  bad "tracking REDIRECT close vs Redis 7.4" "see $TMPDIR/schedule-split-build.log"
  return
fi
local SPLIT_BINARY="$split_scheduled/tomokv"
local CANDIDATE_BINARY="$scheduled/tomokv"

guard_port "$oracle_port"
oracle_dir=$(mktemp -d "$TMPDIR/redirect-oracle.XXXXXX") || compatible=0
if [ "$compatible" = 1 ] && [ -x "$oracle_bin" ]; then
  taskset -c "${GATE_NOTIFY_ORACLE_CORES:-${GATE_DIFFER_ORACLE_CORES:-$CORES}}" "$oracle_bin" \
      --port "$oracle_port" --bind 127.0.0.1 --save '' --appendonly no \
      --enable-debug-command yes --dir "$oracle_dir" >"$TMPDIR/oracle.log" 2>&1 &
  GLOBCASE_ORACLE=$!
  for _ in $(seq 100); do
    kill -0 "$GLOBCASE_ORACLE" 2>/dev/null || break
    if [ "$(port_listeners "$oracle_port")" = "$GLOBCASE_ORACLE" ] &&
       (exec 3<>/dev/tcp/127.0.0.1/"$oracle_port") 2>/dev/null; then
      oracle_ready=1
      break
    fi
    sleep .1
  done
fi
if [ "$oracle_ready" = 1 ]; then
  for atomic in 0 1; do for mode in 1s 2s; do for engine in epoll uring; do
    local reads="1 0"
    [ "$mode" = 1s ] || reads=0
    for read_local in $reads; do
      export TOMO_NOTIFYCOMPAT_SCHEDULE_DIR="$TMPDIR/schedule-$mode-$engine-a$atomic-rl$read_local"
      mkdir -p "$TOMO_NOTIFYCOMPAT_SCHEDULE_DIR"
      booted=0
      local options=(--atomic "$atomic" --net-io "$engine" --read-local "$read_local"
                     --enable-debug-command yes --save '' --client-lb 0 --key-lb 0 --flip-auto 0)
      if [ "$mode" = 1s ]; then
        boot_fused "$CANDIDATE_BINARY" "${options[@]}" && booted=1
      else
        boot "$CANDIDATE_BINARY" --thread-mode 2s "${options[@]}" && booted=1
      fi
      if [ "$booted" != 1 ] || ! py tests/tracking_redirect.py 127.0.0.1 "$PORT" \
          --oracle 127.0.0.1 "$oracle_port" --schedule "$TOMO_NOTIFYCOMPAT_SCHEDULE_DIR" \
          --mode "$mode" --engine "$engine" --atomic "$atomic" --read-local "$read_local" \
          >"$TMPDIR/redirect-$mode-$engine-a$atomic-rl$read_local.log" 2>&1; then
        compatible=0
      fi
      stop
    done
  done; done; done
else
  compatible=0
fi
unset TOMO_NOTIFYCOMPAT_SCHEDULE_DIR
if [ "$GLOBCASE_ORACLE" -gt 0 ]; then
  kill -TERM "$GLOBCASE_ORACLE" 2>/dev/null
  if ! timeout --kill-after=1 10 tail --sleep-interval=.1 --pid="$GLOBCASE_ORACLE" -f /dev/null; then
    compatible=0
    kill -KILL "$GLOBCASE_ORACLE" 2>/dev/null
  fi
  wait "$GLOBCASE_ORACLE" 2>/dev/null || compatible=0
  GLOBCASE_ORACLE=0
fi
[ -z "$(port_listeners "$oracle_port")" ] || compatible=0
if [ "$compatible" = 1 ]; then
  ok "tracking REDIRECT close vs Redis 7.4"
else
  bad "tracking REDIRECT close vs Redis 7.4" "see $TMPDIR/redirect-*.log and $TMPDIR/oracle.log"
fi
}

job_notify_order(){
# One counted row; every declared leg runs even when an earlier leg fails.
local mode atomic engine read_local compatible=1 booted oracle_ready=0
local oracle_port=$((PORT+1)) oracle_dir
local oracle_bin=${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}
row_begin "keyspace lazy-expiry order vs Redis 7.4"
guard_port "$oracle_port"
oracle_dir=$(mktemp -d "$TMPDIR/notifyorder-oracle.XXXXXX") || compatible=0
if [ "$compatible" = 1 ] && [ -x "$oracle_bin" ]; then
  taskset -c "${GATE_NOTIFY_ORACLE_CORES:-${GATE_DIFFER_ORACLE_CORES:-$CORES}}" "$oracle_bin" \
      --port "$oracle_port" --bind 127.0.0.1 --save '' --appendonly no \
      --enable-debug-command yes --dir "$oracle_dir" >"$TMPDIR/oracle.log" 2>&1 &
  GLOBCASE_ORACLE=$!
  for _ in $(seq 100); do
    kill -0 "$GLOBCASE_ORACLE" 2>/dev/null || break
    if [ "$(port_listeners "$oracle_port")" = "$GLOBCASE_ORACLE" ] &&
       (exec 3<>/dev/tcp/127.0.0.1/"$oracle_port") 2>/dev/null; then
      oracle_ready=1
      break
    fi
    sleep .1
  done
fi
if [ "$oracle_ready" = 1 ]; then
  for atomic in 0 1; do for mode in 1s 2s; do for engine in epoll uring; do
    local reads="1 0"
    [ "$mode" = 1s ] || reads=0
    for read_local in $reads; do
      booted=0
      local options=(--atomic "$atomic" --net-io "$engine" --read-local "$read_local"
                     --enable-debug-command yes --save '' --client-lb 0 --key-lb 0 --flip-auto 0)
      if [ "$mode" = 1s ]; then
        boot_fused "$CANDIDATE_BINARY" "${options[@]}" && booted=1
      else
        boot "$CANDIDATE_BINARY" --thread-mode 2s "${options[@]}" && booted=1
      fi
      if [ "$booted" != 1 ] || ! py tests/notify_order.py 127.0.0.1 "$PORT" \
          --oracle 127.0.0.1 "$oracle_port" \
          --mode "$mode" --engine "$engine" --atomic "$atomic" --read-local "$read_local" \
          >"$TMPDIR/order-$mode-$engine-a$atomic-rl$read_local.log" 2>&1; then
        compatible=0
      fi
      stop
    done
  done; done; done
else
  compatible=0
fi
if [ "$GLOBCASE_ORACLE" -gt 0 ]; then
  kill -TERM "$GLOBCASE_ORACLE" 2>/dev/null
  if ! timeout --kill-after=1 10 tail --sleep-interval=.1 --pid="$GLOBCASE_ORACLE" -f /dev/null; then
    compatible=0
    kill -KILL "$GLOBCASE_ORACLE" 2>/dev/null
  fi
  wait "$GLOBCASE_ORACLE" 2>/dev/null || compatible=0
  GLOBCASE_ORACLE=0
fi
[ -z "$(port_listeners "$oracle_port")" ] || compatible=0
if [ "$compatible" = 1 ]; then
  ok "keyspace lazy-expiry order vs Redis 7.4"
else
  bad "keyspace lazy-expiry order vs Redis 7.4" "see $TMPDIR/order-*.log and $TMPDIR/oracle.log"
fi
}

job_notify_aof(){
# One counted row; every declared leg runs even when an earlier leg fails.
local mode atomic engine read_local compatible=1 booted oracle_ready=0
local oracle_port=$((PORT+1)) oracle_dir
local oracle_bin=${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}
row_begin "local script notification AOF vs Redis 7.4"
guard_port "$oracle_port"
oracle_dir=$(mktemp -d "$TMPDIR/notifyaof-oracle.XXXXXX") || compatible=0
if [ "$compatible" = 1 ] && [ -x "$oracle_bin" ]; then
  taskset -c "${GATE_NOTIFY_ORACLE_CORES:-${GATE_DIFFER_ORACLE_CORES:-$CORES}}" "$oracle_bin" \
      --port "$oracle_port" --bind 127.0.0.1 --save '' --appendonly yes --appendfsync always \
      --enable-debug-command yes --dir "$oracle_dir" >"$TMPDIR/oracle.log" 2>&1 &
  GLOBCASE_ORACLE=$!
  for _ in $(seq 100); do
    kill -0 "$GLOBCASE_ORACLE" 2>/dev/null || break
    if [ "$(port_listeners "$oracle_port")" = "$GLOBCASE_ORACLE" ] &&
       (exec 3<>/dev/tcp/127.0.0.1/"$oracle_port") 2>/dev/null; then
      oracle_ready=1
      break
    fi
    sleep .1
  done
fi
if [ "$oracle_ready" = 1 ]; then
  for atomic in 0 1; do for mode in 1s 2s; do for engine in epoll uring; do
    local reads=1
    [ "$mode" = 1s ] || reads=0
    for read_local in $reads; do
      booted=0
      local options=(--atomic "$atomic" --net-io "$engine" --read-local "$read_local"
                     --enable-debug-command yes --save '' --client-lb 0 --key-lb 0 --flip-auto 0
                     --appendonly yes --appendfsync always)
      if [ "$mode" = 1s ]; then
        boot_fused "$CANDIDATE_BINARY" "${options[@]}" && booted=1
      else
        boot "$CANDIDATE_BINARY" --thread-mode 2s "${options[@]}" && booted=1
      fi
      if [ "$booted" != 1 ] || ! py tests/notify_order.py 127.0.0.1 "$PORT" \
          --oracle 127.0.0.1 "$oracle_port" --aof "$TMPDIR/aof-$mode-$engine-a$atomic.json" \
          --mode "$mode" --engine "$engine" --atomic "$atomic" --read-local "$read_local" \
          >"$TMPDIR/order-$mode-$engine-a$atomic-rl$read_local.log" 2>&1; then
        compatible=0
      fi
      stop
    done
  done; done; done
else
  compatible=0
fi
if [ "$GLOBCASE_ORACLE" -gt 0 ]; then
  kill -TERM "$GLOBCASE_ORACLE" 2>/dev/null
  if ! timeout --kill-after=1 10 tail --sleep-interval=.1 --pid="$GLOBCASE_ORACLE" -f /dev/null; then
    compatible=0
    kill -KILL "$GLOBCASE_ORACLE" 2>/dev/null
  fi
  wait "$GLOBCASE_ORACLE" 2>/dev/null || compatible=0
  GLOBCASE_ORACLE=0
fi
[ -z "$(port_listeners "$oracle_port")" ] || compatible=0
if [ "$compatible" = 1 ]; then
  ok "local script notification AOF vs Redis 7.4"
else
  bad "local script notification AOF vs Redis 7.4" "see $TMPDIR/order-*.log and $TMPDIR/oracle.log"
fi
}

job_notify(){
# ---- notify lane: integrated owner/retire seams plus both live atomic settings -----------------
txn_proof_boot "$CANDIDATE_BINARY" --notify-keyspace-events KEAmn --enable-debug-command yes \
    || bad "feature battery boot + notify CLI knob"   # armed: multi_exec.py needs DEBUG SHARD
                                                       # to locate a same-owner key pair, and it
                                                       # FAILS rather than skips without it
row_begin "MULTI feature battery"
py tests/multi_exec.py 127.0.0.1 $PORT >$TMPDIR/gate-multi.txt 2>&1 \
    && ok "MULTI feature battery" || bad "MULTI feature battery" "see $TMPDIR/gate-multi.txt"
row_begin "blocking feature battery"
py tests/blocking.py 127.0.0.1 $PORT >$TMPDIR/gate-blocking.txt 2>&1 \
    && ok "blocking feature battery" || bad "blocking feature battery" "see $TMPDIR/gate-blocking.txt"
row_begin "pubsub feature battery"
py tests/pubsub.py 127.0.0.1 $PORT >$TMPDIR/gate-pubsub.txt 2>&1 \
    && ok "pubsub feature battery" || bad "pubsub feature battery" "see $TMPDIR/gate-pubsub.txt"
row_begin "Lua feature battery"
py tests/lua_scripting.py 127.0.0.1 $PORT >$TMPDIR/gate-lua.txt 2>&1 \
    && ok "Lua feature battery" || bad "Lua feature battery" "see $TMPDIR/gate-lua.txt"
row_begin "keyspace notification battery (atomic 0/1)"
local notify_atomic notify_compatible=1
for notify_atomic in 0 1; do
  py tests/notify.py 127.0.0.1 "$PORT" "$notify_atomic" \
      >"$TMPDIR/gate-notify-$notify_atomic.txt" 2>&1 || notify_compatible=0
done
[ "$notify_compatible" = 1 ] && ok "keyspace notification battery (atomic 0/1)" \
    || bad "keyspace notification battery" "see $TMPDIR/gate-notify-*.txt"
stop
row_begin "feature battery shutdown invariants"
shutdown_clean \
    && ok "feature battery shutdown invariants" || bad "feature battery shutdown invariants"
}

job_flip(){
# ---- FLIP lane: runtime thread reshaping is a shipped feature and gates like one ---------------
# Four rows, each guarding a failure class that actually shipped once:
#   flip.py            the 542-check state battery (incl. same-split no-op moves NOTHING)
#   flip_under_load    value-verified traffic + flips: no drops, no BUSY, no regressions
#   flip_ttl           TTL state AND expiry events survive the shard/client moves a flip performs
#   saturated flips    a one-shot quiesce snapshot once refused ~every flip under 512-conn
#                      pipelined load while 8-conn tests sailed through; this row flips under
#                      real saturation and asserts every one APPLIES (live split == requested)
boot "$CANDIDATE_BINARY" --enable-debug-command yes || bad "flip battery boot"
row_begin "FLIP state battery"
py tests/flip.py 127.0.0.1 $PORT >$TMPDIR/gate-flip.txt 2>&1 \
    && ok "FLIP state battery" || bad "FLIP state battery" "see $TMPDIR/gate-flip.txt"
row_begin "FLIP under verified load"
py tests/flip_under_load.py 127.0.0.1 $PORT 20 >$TMPDIR/gate-flip-load.txt 2>&1 \
    && ok "FLIP under verified load" || bad "FLIP under verified load" "see $TMPDIR/gate-flip-load.txt"
row_begin "FLIP TTL + expiry events"
py tests/flip_ttl.py 127.0.0.1 $PORT >$TMPDIR/gate-flip-ttl.txt 2>&1 \
    && ok "FLIP TTL + expiry events" || bad "FLIP TTL + expiry events" "see $TMPDIR/gate-flip-ttl.txt"
row_begin "partial-frame conn parks (no io spin)"
py tests/spinprobe.py $PORT "$SRV" >$TMPDIR/gate-spinprobe.txt 2>&1 \
    && ok "partial-frame conn parks (no io spin)" || bad "partial-frame conn parks (no io spin)" "see $TMPDIR/gate-spinprobe.txt"
stop
# flipfix (IO4.1, IO4.2). Each row owns its boots on this slot's $PORT, now free. Closing peers
# during FLIPs once wedged the server or held each FLIP to its 5 s deadline; with save clauses
# armed a SIGTERM during a FLIP was not served and a second SIGINT was absorbed.
for NET_IO in uring epoll; do
  row_begin "FLIP close during FLIP ($NET_IO)"
  # Keep both legs even on PRE: the strict churn leg also witnesses arrivals
  # while the automatic controller is enabled. No added ledger row.
  FLIPFIX_OK=1
  for FLIPFIX_CASE in close churn; do
    FLIPFIX_AUTO=0; [ "$FLIPFIX_CASE" != churn ] || FLIPFIX_AUTO=1
    py tests/flipfix.py "$FLIPFIX_CASE" --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" \
        --ratio "$GATE_RATIO" --net-io "$NET_IO" --flip-auto "$FLIPFIX_AUTO" \
        --output "$TMPDIR/flipfix-$FLIPFIX_CASE-$NET_IO" \
        >"$TMPDIR/gate-flipfix-$FLIPFIX_CASE-$NET_IO.txt" 2>&1 || FLIPFIX_OK=0
  done
  [ "$FLIPFIX_OK" = 1 ] \
      && ok "FLIP close during FLIP ($NET_IO)" \
      || bad "FLIP close during FLIP ($NET_IO)" "see $TMPDIR/gate-flipfix-{close,churn}-$NET_IO.txt"
done
row_begin "FLIP signal stop during FLIP + second SIGINT"
FLIPFIX_OK=1
for NET_IO in uring epoll; do
  for FLIPFIX_CASE in sigterm sigint; do
    py tests/flipfix.py "$FLIPFIX_CASE" --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" \
        --ratio "$GATE_RATIO" --net-io "$NET_IO" --output "$TMPDIR/flipfix-$FLIPFIX_CASE-$NET_IO" \
        >"$TMPDIR/gate-flipfix-$FLIPFIX_CASE-$NET_IO.txt" 2>&1 || FLIPFIX_OK=0
  done
done
[ "$FLIPFIX_OK" = 1 ] \
    && ok "FLIP signal stop during FLIP + second SIGINT" \
    || bad "FLIP signal stop during FLIP + second SIGINT" "see $TMPDIR/gate-flipfix-sig*-*.txt"
# IO4.19 rows own this slot's now-free port; both FLIP and default-on client-lb use the transfer.
for CASE in epoll-flip epoll-lb; do
  row_begin "perfio stale epoll registration ($CASE)"
  py tests/perfio.py "$CASE" --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" \
      --ratio "$GATE_RATIO" --output "$TMPDIR/perfio-$CASE" >"$TMPDIR/perfio-$CASE.log" 2>&1 \
      && ok "perfio stale epoll registration ($CASE)" \
      || bad "perfio stale epoll registration ($CASE)" "see $TMPDIR/perfio-$CASE.log"
done
}

# IO4.3 / NT4.4: four rows, each includes both engines and both atomic modes.
# Collected before the quick-tier exit: DQ=DF=+4. EXPECT remains owner-owned.
job_fliplisten(){
  local direction outcome
  for direction in io-ex ex-io; do
    for outcome in complete rollback; do
      row_begin "FLIP listener conservation ($direction, $outcome)"
      # splitout: FLIP-only, and the driver asserts /proc/PID/exe is its --binary: tomokv-split.
      py tests/fliplisten.py --binary "$(mode_binary flip)" --port "$PORT" --cores "$CORES" \
          --direction "$direction" --outcome "$outcome" \
          --output "$TMPDIR/fliplisten-$direction-$outcome" \
          >"$TMPDIR/gate-fliplisten-$direction-$outcome.txt" 2>&1 \
          && ok "FLIP listener conservation ($direction, $outcome)" \
          || bad "FLIP listener conservation ($direction, $outcome)" \
              "see $TMPDIR/gate-fliplisten-$direction-$outcome.txt"
    done
  done
}

job_flip_saturated(){
boot "$CANDIDATE_BINARY" --enable-debug-command yes || bad "flip battery reboot"
quiet_wait
row_begin "FLIP applies under saturated load"
(
  taskset -c "$LOAD_CORES" memtier_benchmark -s 127.0.0.1 -p $PORT --protocol=redis -t 8 -c 32 \
    --pipeline=16 --ratio=1:1 --key-pattern=R:R --key-minimum=1 --key-maximum=200000 -d 64 \
    --test-time=25 --distinct-client-seed --hide-histogram >/dev/null 2>&1 &
  MTPID=$!
  sleep 3
  SATOK=1
  TOTAL=$(redis-cli -p $PORT flip 2>/dev/null | paste - - | awk '/live_io/{a=$2} /live_ex/{b=$2} END{print a+b}')
  for FR in 25 75 50; do
    TIO=$(( TOTAL * FR / 100 )); [ "$TIO" -lt 2 ] && TIO=2; [ "$TIO" -gt $((TOTAL-2)) ] && TIO=$((TOTAL-2))
    OUT=$(redis-cli -p $PORT flip $TIO $((TOTAL-TIO)) 2>&1); sleep 1
    LIVE=$(redis-cli -p $PORT flip 2>/dev/null | paste - - | awk '/live_io/{print $2; exit}')
    { [ "$OUT" = "OK" ] && [ "$LIVE" = "$TIO" ]; } || { SATOK=0; echo "flip $TIO refused/missed: '$OUT' live=$LIVE" >>$TMPDIR/gate-flip-sat.txt; }
  done
  kill -9 $MTPID 2>/dev/null; wait "$MTPID" 2>/dev/null
  # The 256 SIGKILLed connections must REAP before shutdown or the drain line reports them as
  # live (observed: live_conns=256 on the oversubscribed gate cores, where io threads are starved
  # at the moment of the kill). Waiting for reaping keeps the shutdown invariant meaningful: dead
  # clients that never reap would be a real defect and still fail the row.
  for _ in $(seq 100); do
    LEFT=$(redis-cli -p $PORT info clients 2>/dev/null | tr -d '\r' | sed -n 's/^connected_clients://p')
    [ -n "$LEFT" ] && [ "$LEFT" -le 2 ] && break
    sleep 0.1
  done
  exit $((1 - SATOK))
) && ok "FLIP applies under saturated load" \
  || bad "FLIP applies under saturated load" "see $TMPDIR/gate-flip-sat.txt"
stop
# The saturation row kill -9s its memtier, so 256 aborted connections drain at shutdown -- the
# invariant line lands a beat after stop returns. Poll instead of racing it.
row_begin "flip battery shutdown invariants"
FLIPSHUT=0
for _ in $(seq 50); do
  shutdown_clean \
      && { FLIPSHUT=1; break; }
  sleep 0.1
done
[ "$FLIPSHUT" = 1 ] && ok "flip battery shutdown invariants" \
    || bad "flip battery shutdown invariants"
}

job_atomic_floor(){
# ---- atomic multi-key throughput floor -------------------------------------------------------
# A 9x per-op tax on the atomic chain-read path (tripwire armed by --enable-debug-command alone)
# once passed this gate 236/236: nothing here drove MGET/MSET through the resolver and asserted a
# rate. Floor = 120k on the oversubscribed gate cores; healthy measures ~600k (5x margin), the
# regression class this catches lands under 70k. Boots the harness posture on purpose -- debug
# enabled, tripwire NOT armed -- because that is the posture every bench and gate row runs in.
txn_proof_boot "$CANDIDATE_BINARY" --atomic 1 --enable-debug-command yes || bad "atomic mm floor boot"
local run_floor=1
case "${GATE_PROOF_NO_RATES:-0}" in
  0) ;;
  1)
    [ "${GATE_PARTIAL:-0}" = 1 ] || { echo 'GATE_PROOF_NO_RATES requires selected partial jobs' >&2; return 1; }
    run_floor=0
    echo 'NOT RUN: atomic MGET/MSET throughput floor (partial correctness-only request)';;
  *) echo 'GATE_PROOF_NO_RATES must be 0 or 1' >&2; return 1;;
esac
if [ "$run_floor" = 1 ]; then
row_begin "atomic MGET/MSET floor (N/s >= 120k)"
MM_K8="__key__ __key__ __key__ __key__ __key__ __key__ __key__ __key__"
MM_M8="__key__ __data__ __key__ __data__ __key__ __data__ __key__ __data__ __key__ __data__ __key__ __data__ __key__ __data__ __key__ __data__"
quiet_wait
taskset -c "$LOAD_CORES" memtier_benchmark -s 127.0.0.1 -p $PORT --protocol=redis -t 4 -c 16 \
  --pipeline=16 --command="MGET $MM_K8" --command-ratio=9 --command-key-pattern=R \
  --command="MSET $MM_M8" --command-ratio=1 --command-key-pattern=R -d 64 \
  --key-minimum=1 --key-maximum=200000 --test-time=20 --hide-histogram >/dev/null 2>&1 &
MMPID=$!
sleep 8
MM_C0=$(redis-cli -p $PORT info stats 2>/dev/null | tr -d '\r' | sed -n 's/^total_commands_processed://p')
sleep 6
MM_C1=$(redis-cli -p $PORT info stats 2>/dev/null | tr -d '\r' | sed -n 's/^total_commands_processed://p')
kill -9 $MMPID 2>/dev/null; wait $MMPID 2>/dev/null; MMPID=0
MM_RATE=$(( (${MM_C1:-0} - ${MM_C0:-0}) / 6 ))
[ "$MM_RATE" -ge 120000 ] \
    && ok "atomic MGET/MSET floor (${MM_RATE}/s >= 120k)" \
    || bad "atomic MGET/MSET floor" "measured ${MM_RATE}/s < 120000/s"
fi
# Same boot: the explicit arm surface answers OK both ways (observation itself is priced by the
# floor row above -- if arming ever becomes the boot default again, that row fails, not this one).
row_begin "tripwire arm/disarm round-trip"
TWARM=$(redis-cli -p $PORT debug tripwire arm 2>&1)
TWDIS=$(redis-cli -p $PORT debug tripwire disarm 2>&1)
{ [ "$TWARM" = "OK" ] && [ "$TWDIS" = "OK" ]; } \
    && ok "tripwire arm/disarm round-trip" \
    || bad "tripwire arm/disarm round-trip" "arm='$TWARM' disarm='$TWDIS'"
# Same boot: pipelined same-connection program order (the seed-19 divergence). Pre-fix this
# answered stale in ~74% of iterations, so 400 iterations are a decisive non-vacuous roll.
row_begin "pipelined same-conn program order (400 rolls)"
python3 tests/pipeorder.py $PORT 400 >$TMPDIR/gate-pipeorder.txt 2>&1 \
    && ok "pipelined same-conn program order (400 rolls)" \
    || bad "pipelined same-conn program order" "see $TMPDIR/gate-pipeorder.txt"
stop
}

job_aofblock(){
  local NET_IO=${1##*-} AOF_BLOCK_MODE AOF_BLOCK_CASE
  for AOF_BLOCK_MODE in 1s 2s; do
    for AOF_BLOCK_CASE in blpop_now blpop_wake brpop blmpop bzpopmin bzpopmax bzmpop xreadgroup_now xreadgroup_wake; do
      row_begin "aofblock $AOF_BLOCK_CASE ($AOF_BLOCK_MODE, $NET_IO)"
      py tests/aofblock.py --binary "$CANDIDATE_BINARY" --mode "$AOF_BLOCK_MODE" \
          --case "$AOF_BLOCK_CASE" --net-io "$NET_IO" --cores "$CORES" --ratio "$GATE_RATIO" \
          --port "$PORT" --artifacts "$TMPDIR/aofblock" \
          >"$TMPDIR/aofblock-$AOF_BLOCK_CASE-$AOF_BLOCK_MODE.log" 2>&1 \
          && ok "aofblock $AOF_BLOCK_CASE ($AOF_BLOCK_MODE, $NET_IO)" \
          || bad "aofblock $AOF_BLOCK_CASE ($AOF_BLOCK_MODE, $NET_IO)" \
                 "see $TMPDIR/aofblock-$AOF_BLOCK_CASE-$AOF_BLOCK_MODE.log"
    done
  done
}

job_aof(){
# ---- AOF boot/replay + non-vacuous DEBUG LOADAOF ---------------------------------------------
local NET_IO=${1##*-} AOF_MODE=2s
[ "${GATE_TXN_FUSED:-0}" != 1 ] || AOF_MODE=1s
for AOF_ATOMIC in 0 1; do
AOF_DIR=$(mktemp -d "$TMPDIR/gate-aof-${NET_IO}-atomic${AOF_ATOMIC}.XXXXXX")
AOF_STATE=$AOF_DIR/state.json
txn_proof_boot "$CANDIDATE_BINARY" --protected-mode no --atomic "$AOF_ATOMIC" \
    --appendonly yes --appendfsync no \
    --net-io "$NET_IO" --enable-debug-command yes --dir "$AOF_DIR" \
    || bad "AOF purpose boot ($NET_IO, atomic $AOF_ATOMIC)"
row_begin "configuration reduction + actual geometry ($NET_IO, atomic $AOF_ATOMIC)"
py tests/knobs.py 127.0.0.1 "$PORT" "$NET_IO" "$AOF_ATOMIC" "$AOF_MODE" \
    >"$TMPDIR/gate-knobs-${NET_IO}-${AOF_ATOMIC}.txt" 2>&1 \
    && ok "configuration reduction + actual geometry ($NET_IO, atomic $AOF_ATOMIC)" \
    || bad "configuration reduction + actual geometry ($NET_IO, atomic $AOF_ATOMIC)"
row_begin "AOF byte-exact + script groups + DEBUG LOADAOF ($NET_IO, atomic $AOF_ATOMIC)"
py tests/aof.py 127.0.0.1 $PORT populate "$AOF_STATE" >$TMPDIR/gate-aof-$NET_IO-$AOF_ATOMIC.txt 2>&1 \
    && py tests/aof.py 127.0.0.1 $PORT loadaof "$AOF_STATE" >>$TMPDIR/gate-aof-$NET_IO-$AOF_ATOMIC.txt 2>&1 \
    && ok "AOF byte-exact + script groups + DEBUG LOADAOF ($NET_IO, atomic $AOF_ATOMIC)" \
    || bad "AOF byte-exact + script groups + DEBUG LOADAOF ($NET_IO, atomic $AOF_ATOMIC)" \
           "see $TMPDIR/gate-aof-$NET_IO-$AOF_ATOMIC.txt"
row_begin "AOF writer fired (records=N)"
AOF_PRE_MODEL=$(py tests/aof.py 127.0.0.1 $PORT snapshot "$AOF_DIR/dump.tomo" 2>>$TMPDIR/gate-aof-$NET_IO-$AOF_ATOMIC.txt)
printf '%s\n' "$AOF_PRE_MODEL" >"$AOF_DIR/pre-snapshot-model.txt"
AOF_WRITTEN=$(redis-cli -h 127.0.0.1 -p $PORT INFO Persistence 2>/dev/null \
    | tr -d '\r' | sed -n 's/^aof_records_written://p')
[ -n "$AOF_WRITTEN" ] && [ "$AOF_WRITTEN" -gt 0 ] \
    && ok "AOF writer fired (records=$AOF_WRITTEN)" || bad "AOF writer fired"
kill -KILL $SRV 2>/dev/null
wait $SRV 2>/dev/null
settle
txn_proof_boot "$CANDIDATE_BINARY" --protected-mode no --appendonly yes --appendfsync no \
    --atomic "$AOF_ATOMIC" --net-io "$NET_IO" \
    --enable-debug-command yes --dir "$AOF_DIR" \
    || bad "AOF replay boot ($NET_IO, atomic $AOF_ATOMIC)"
row_begin "AOF process-restart script replay ($NET_IO, atomic $AOF_ATOMIC)"
py tests/aof.py 127.0.0.1 $PORT verify "$AOF_STATE" >>$TMPDIR/gate-aof-$NET_IO-$AOF_ATOMIC.txt 2>&1 \
    && ok "AOF process-restart script replay ($NET_IO, atomic $AOF_ATOMIC)" \
    || bad "AOF process-restart script replay ($NET_IO, atomic $AOF_ATOMIC)" \
           "see $TMPDIR/gate-aof-$NET_IO-$AOF_ATOMIC.txt"
row_begin "AOF native snapshot streams byte-exact"
AOF_POST_MODEL=$(py tests/aof.py 127.0.0.1 $PORT snapshot "$AOF_DIR/dump.tomo" 2>>$TMPDIR/gate-aof-$NET_IO-$AOF_ATOMIC.txt)
printf '%s\n' "$AOF_POST_MODEL" >"$AOF_DIR/post-snapshot-model.txt"
[ -n "$AOF_PRE_MODEL" ] && [ "$AOF_PRE_MODEL" = "$AOF_POST_MODEL" ] \
    && ok "AOF native snapshot streams byte-exact" || bad "AOF native snapshot streams byte-exact"
row_begin "AOF replay fired (records=N skipped=N)"
AOF_REPLAYED=$(redis-cli -h 127.0.0.1 -p $PORT INFO Persistence 2>/dev/null \
    | tr -d '\r' | sed -n 's/^aof_replayed_records://p')
AOF_SKIPPED=$(redis-cli -h 127.0.0.1 -p $PORT INFO Persistence 2>/dev/null \
    | tr -d '\r' | sed -n 's/^aof_groups_skipped_on_replay://p')
[ -n "$AOF_REPLAYED" ] && [ "$AOF_REPLAYED" -gt 0 ] && [ -n "$AOF_SKIPPED" ] \
    && ok "AOF replay fired (records=$AOF_REPLAYED skipped=$AOF_SKIPPED)" || bad "AOF replay fired"
stop
done

# ---- AOF atomic-group bracketing + directed interrupted-process recovery ---------------------
AOF_GROUP_DIR=$(mktemp -d "$TMPDIR/gate-aof-group-${NET_IO}.XXXXXX")
AOF_GROUP_STATE=$AOF_GROUP_DIR/state.json
txn_proof_boot "$CANDIDATE_BINARY" --protected-mode no --atomic 1 --appendonly yes --appendfsync no \
    --net-io "$NET_IO" --enable-debug-command yes --dir "$AOF_GROUP_DIR" \
    || bad "AOF group purpose boot ($NET_IO)"
row_begin "AOF directed group interruption fired"
py tests/aof_torn_group.py 127.0.0.1 $PORT prepare "$AOF_GROUP_STATE" \
    >$TMPDIR/gate-aof-group.txt 2>&1 \
    && ok "AOF directed group interruption fired" \
    || bad "AOF directed group interruption" "see $TMPDIR/gate-aof-group.txt"
wait $SRV 2>/dev/null
settle
txn_proof_boot "$CANDIDATE_BINARY" --protected-mode no --atomic 1 --appendonly yes --appendfsync no \
    --net-io "$NET_IO" --enable-debug-command yes --dir "$AOF_GROUP_DIR" \
    || bad "AOF group recovery boot ($NET_IO)"
row_begin "AOF atomic-group recovery + writer order"
py tests/aof_torn_group.py 127.0.0.1 $PORT verify "$AOF_GROUP_STATE" \
    >>$TMPDIR/gate-aof-group.txt 2>&1 \
    && py tests/aof_torn_group.py 127.0.0.1 $PORT scan \
       "$AOF_GROUP_DIR/appendonlydir/appendonly.aof.1.incr.tomo" \
       >>$TMPDIR/gate-aof-group.txt 2>&1 \
    && ok "AOF atomic-group recovery + writer order" \
    || bad "AOF atomic-group recovery + writer order" "see $TMPDIR/gate-aof-group.txt"
stop
row_begin "AOF group shutdown invariants"
shutdown_clean \
    && ok "AOF group shutdown invariants" || bad "AOF group shutdown invariants"

# ---- AOF sync policies, reply gate, idle sync, and durability-window recovery ----------------
AOF_ALWAYS_DIR=$(mktemp -d "$TMPDIR/gate-aof-always-${NET_IO}.XXXXXX")
AOF_ALWAYS_STATE=$AOF_ALWAYS_DIR/state.json
txn_proof_boot "$CANDIDATE_BINARY" --protected-mode no --atomic 1 --appendonly yes --appendfsync always \
    --net-io "$NET_IO" --dir "$AOF_ALWAYS_DIR" \
    || bad "AOF always purpose boot ($NET_IO)"
row_begin "AOF always sync + reply gate fired"
py tests/aof_fsync.py 127.0.0.1 $PORT populate "$AOF_ALWAYS_STATE" always 512 \
    >$TMPDIR/gate-aof-always.txt 2>&1 \
    && ok "AOF always sync + reply gate fired" \
    || bad "AOF always sync + reply gate" "see $TMPDIR/gate-aof-always.txt"
kill -KILL $SRV 2>/dev/null
wait $SRV 2>/dev/null
settle
txn_proof_boot "$CANDIDATE_BINARY" --protected-mode no --atomic 1 --appendonly yes --appendfsync always \
    --net-io "$NET_IO" --dir "$AOF_ALWAYS_DIR" \
    || bad "AOF always recovery boot ($NET_IO)"
row_begin "AOF always recovery after quiescent SIGKILL"
py tests/aof_fsync.py 127.0.0.1 $PORT verify "$AOF_ALWAYS_STATE" always 512 \
    >>$TMPDIR/gate-aof-always.txt 2>&1 \
    && ok "AOF always recovery after quiescent SIGKILL" \
    || bad "AOF always recovery after quiescent SIGKILL" "see $TMPDIR/gate-aof-always.txt"
stop

# Four rows per engine, eight total; this job is collected BEFORE the quick exit.
# stop above reaps the gate-owned server before handing its allocated PORT to the
# driver. The everysec boot below takes ownership back after all four runs exit.
# Each script owns fresh data, both boots and its exact child PID. No existing data
# or server is reused, including by the deliberately broken mainline control arms.
for PERSIST_MODE in 2s 1s; do
  for PERSIST_CASE in kill term; do
    row_begin "AOF in-window $PERSIST_CASE recovery ($PERSIST_MODE, $NET_IO)"
    quiet_wait
    if python3 tests/splitroute.py tests/persistfix.py --binary "$CANDIDATE_BINARY" --mode "$PERSIST_MODE" \
        --case "$PERSIST_CASE" --net-io "$NET_IO" --cores "$CORES" --ratio "$GATE_RATIO" \
        --port "$PORT" --artifacts "$TMPDIR/persistfix" \
        >"$TMPDIR/persistfix-$PERSIST_MODE-$PERSIST_CASE.log" 2>&1; then
      ok "AOF in-window $PERSIST_CASE recovery ($PERSIST_MODE, $NET_IO)"
    else
      bad "AOF in-window $PERSIST_CASE recovery ($PERSIST_MODE, $NET_IO)" \
          "see $TMPDIR/persistfix-$PERSIST_MODE-$PERSIST_CASE.log"
    fi
  done
done

# persistfix rows above own and reap their processes. This row owns the same
# now-free port, including its recovery boot; the following boot takes it back.
for SAVEFIX_MODE in 1s 2s; do
  for SAVEFIX_ATOMIC in 0 1; do
    row_begin "shutdown cancels AOF rewrite capture ($SAVEFIX_MODE, atomic $SAVEFIX_ATOMIC, $NET_IO)"
    py tests/savefix.py --binary "$CANDIDATE_BINARY" --cores "$CORES" --port "$PORT" \
        --case rewrite --mode "$SAVEFIX_MODE" --atomic "$SAVEFIX_ATOMIC" \
        --net-io "$NET_IO" --ratio "$GATE_RATIO" \
        --output "$TMPDIR/savefix-rewrite-$SAVEFIX_MODE-$SAVEFIX_ATOMIC" \
        >"$TMPDIR/savefix-rewrite-$SAVEFIX_MODE-$SAVEFIX_ATOMIC.log" 2>&1 \
        && ok "shutdown cancels AOF rewrite capture ($SAVEFIX_MODE, atomic $SAVEFIX_ATOMIC, $NET_IO)" \
        || bad "shutdown cancels AOF rewrite capture ($SAVEFIX_MODE, atomic $SAVEFIX_ATOMIC, $NET_IO)" \
               "see $TMPDIR/savefix-rewrite-$SAVEFIX_MODE-$SAVEFIX_ATOMIC.log"
  done
done

AOF_EVERY_DIR=$(mktemp -d "$TMPDIR/gate-aof-everysec-${NET_IO}.XXXXXX")
AOF_EVERY_STATE=$AOF_EVERY_DIR/state.json
AOF_EVERY_FILE=$AOF_EVERY_DIR/appendonlydir/appendonly.aof.1.incr.tomo
txn_proof_boot "$CANDIDATE_BINARY" --protected-mode no --atomic 1 --appendonly yes --appendfsync everysec \
    --net-io "$NET_IO" --dir "$AOF_EVERY_DIR" \
    || bad "AOF everysec purpose boot ($NET_IO)"
row_begin "AOF everysec write gate + idle sync fired"
py tests/aof_fsync.py 127.0.0.1 $PORT populate "$AOF_EVERY_STATE" everysec 512 \
    >$TMPDIR/gate-aof-everysec.txt 2>&1 \
    && ok "AOF everysec write gate + idle sync fired" \
    || bad "AOF everysec write gate + idle sync" "see $TMPDIR/gate-aof-everysec.txt"
kill -KILL $SRV 2>/dev/null
wait $SRV 2>/dev/null
AOF_EVERY_SIZE=$(stat -c %s "$AOF_EVERY_FILE" 2>/dev/null || echo 0)
case "$AOF_EVERY_FILE" in
  "$AOF_EVERY_DIR"/appendonlydir/*)
    [ "$AOF_EVERY_SIZE" -gt 7 ] && truncate -s $((AOF_EVERY_SIZE-7)) "$AOF_EVERY_FILE" ;;
  *) bad "AOF everysec tail target" ;;
esac
settle
txn_proof_boot "$CANDIDATE_BINARY" --protected-mode no --atomic 1 --appendonly yes --appendfsync everysec \
    --net-io "$NET_IO" --dir "$AOF_EVERY_DIR" \
    || bad "AOF everysec recovery boot ($NET_IO)"
row_begin "AOF everysec durability window + tail warning"
py tests/aof_fsync.py 127.0.0.1 $PORT verify "$AOF_EVERY_STATE" everysec 512 \
    >>$TMPDIR/gate-aof-everysec.txt 2>&1 \
    && grep -q "AOF warning: truncated AOF tail" "$SRVLOG" \
    && ok "AOF everysec durability window + tail warning" \
    || bad "AOF everysec durability window + tail warning" "see $TMPDIR/gate-aof-everysec.txt"
stop

AOF_NO_DIR=$(mktemp -d "$TMPDIR/gate-aof-no-sync-${NET_IO}.XXXXXX")
txn_proof_boot "$CANDIDATE_BINARY" --protected-mode no --atomic 0 --appendonly yes --appendfsync no \
    --net-io "$NET_IO" --dir "$AOF_NO_DIR" \
    || bad "AOF no-sync purpose boot ($NET_IO)"
row_begin "AOF no-sync bypassed sync + reply gate"
py tests/aof_fsync.py 127.0.0.1 $PORT populate "$AOF_NO_DIR/state.json" no 128 \
    >$TMPDIR/gate-aof-no-sync.txt 2>&1 \
    && ok "AOF no-sync bypassed sync + reply gate" \
    || bad "AOF no-sync bypass" "see $TMPDIR/gate-aof-no-sync.txt"
stop

quiet_wait
row_begin "AOF rewrite atomic/stage/corruption matrix"
NET_IO=$NET_IO GATE_PORT=$PORT GATE_CORES=$CORES tests/aof_rewrite_matrix.sh \
    >$TMPDIR/gate-aof-rewrite.txt 2>&1 \
    && ok "AOF rewrite atomic/stage/corruption matrix" \
    || bad "AOF rewrite matrix" "see $TMPDIR/gate-aof-rewrite.txt"

quiet_wait
row_begin "AOF rewrite triggers + observability matrix"
NET_IO=$NET_IO GATE_PORT=$PORT GATE_CORES=$CORES tests/aof_rewrite_trigger_matrix.sh \
    >$TMPDIR/gate-aof-rewrite-trigger.txt 2>&1 \
    && ok "AOF rewrite triggers + observability matrix" \
    || bad "AOF rewrite triggers" "see $TMPDIR/gate-aof-rewrite-trigger.txt"

AOF_OFF_DIR=$(mktemp -d "$TMPDIR/gate-aof-off-${NET_IO}.XXXXXX")
txn_proof_boot "$CANDIDATE_BINARY" --protected-mode no --net-io "$NET_IO" \
    --appendonly no --dir "$AOF_OFF_DIR" \
    || bad "AOF-off negative-control boot"
row_begin "AOF-off negative-control seed landed"
AOF_OFF_SEED=$(redis-cli -h 127.0.0.1 -p $PORT SET aof-negative-control must-disappear 2>&1 |
    tr -d '\r')
AOF_OFF_PRE_SIZE=$(redis-cli -h 127.0.0.1 -p $PORT DBSIZE 2>/dev/null | tr -d '\r')
[ "$AOF_OFF_SEED" = OK ] && [ "$AOF_OFF_PRE_SIZE" = 1 ] \
    && ok "AOF-off negative-control seed landed" \
    || bad "AOF-off negative-control seed" "SET=$AOF_OFF_SEED DBSIZE=$AOF_OFF_PRE_SIZE"
kill -KILL $SRV 2>/dev/null
wait $SRV 2>/dev/null
settle
txn_proof_boot "$CANDIDATE_BINARY" --protected-mode no --net-io "$NET_IO" \
    --appendonly no --dir "$AOF_OFF_DIR" \
    || bad "AOF-off negative-control reboot"
row_begin "AOF-off negative control lost data"
AOF_OFF_SIZE=$(redis-cli -h 127.0.0.1 -p $PORT DBSIZE 2>/dev/null | tr -d '\r')
[ "$AOF_OFF_SIZE" = 0 ] && [ ! -e "$AOF_OFF_DIR/appendonlydir" ] \
    && ok "AOF-off negative control lost data" || bad "AOF-off negative control"
stop

# All child boots below own the job's PORT only after the historical AOF server
# is reaped. Keeping these in job_aof also serializes its persistence row timings.
for AOFFIX_MODE in 1s 2s; do
  for AOFFIX_CASE in snapshot filename error tickets exec_tickets resurrection rewrite_fail2 manifest_missing; do
    row_begin "aoffix2 $AOFFIX_CASE ($AOFFIX_MODE, $NET_IO)"
    quiet_wait
    if python3 tests/splitroute.py tests/aoffix2.py "$AOFFIX_CASE" --binary "$CANDIDATE_BINARY" \
        --mode "$AOFFIX_MODE" --engine "$NET_IO" --cores "$CORES" --ratio "$GATE_RATIO" \
        --port "$PORT" --artifacts "$TMPDIR/aoffix2-$AOFFIX_CASE-$AOFFIX_MODE-$NET_IO" \
        >"$TMPDIR/aoffix2-$AOFFIX_CASE-$AOFFIX_MODE-$NET_IO.log" 2>&1; then
      ok "aoffix2 $AOFFIX_CASE ($AOFFIX_MODE, $NET_IO)"
    else
      bad "aoffix2 $AOFFIX_CASE ($AOFFIX_MODE, $NET_IO)" \
          "see $TMPDIR/aoffix2-$AOFFIX_CASE-$AOFFIX_MODE-$NET_IO.log"
    fi
  done
  for AOFFIX_POLICY in everysec always; do
    row_begin "aoffix2 off-writer acknowledgement $AOFFIX_POLICY ($AOFFIX_MODE, $NET_IO)"
    quiet_wait
    if python3 tests/splitroute.py tests/aoffix2.py latency --binary "$CANDIDATE_BINARY" \
        --mode "$AOFFIX_MODE" --engine "$NET_IO" --policy "$AOFFIX_POLICY" \
        --cores "$CORES" --ratio "$GATE_RATIO" --port "$PORT" \
        --artifacts "$TMPDIR/aoffix2-latency-$AOFFIX_POLICY-$AOFFIX_MODE-$NET_IO" \
        >"$TMPDIR/aoffix2-latency-$AOFFIX_POLICY-$AOFFIX_MODE-$NET_IO.log" 2>&1; then
      ok "aoffix2 off-writer acknowledgement $AOFFIX_POLICY ($AOFFIX_MODE, $NET_IO)"
    else
      bad "aoffix2 off-writer acknowledgement $AOFFIX_POLICY ($AOFFIX_MODE, $NET_IO)" \
          "see $TMPDIR/aoffix2-latency-$AOFFIX_POLICY-$AOFFIX_MODE-$NET_IO.log"
    fi
  done
done
for AOFFIX_LARGE_CASE in large large_placed; do
row_begin "aoffix2 $AOFFIX_LARGE_CASE (1s, $NET_IO)"
quiet_wait
if python3 tests/splitroute.py tests/aoffix2.py "$AOFFIX_LARGE_CASE" --binary "$CANDIDATE_BINARY" \
    --mode 1s --engine "$NET_IO" --cores "$CORES" --port "$PORT" \
    --artifacts "$TMPDIR/aoffix2-$AOFFIX_LARGE_CASE-$NET_IO" \
    >"$TMPDIR/aoffix2-$AOFFIX_LARGE_CASE-$NET_IO.log" 2>&1; then
  ok "aoffix2 $AOFFIX_LARGE_CASE (1s, $NET_IO)"
else
  bad "aoffix2 $AOFFIX_LARGE_CASE (1s, $NET_IO)" \
      "see $TMPDIR/aoffix2-$AOFFIX_LARGE_CASE-$NET_IO.log"
fi
done
}

job_aof_frame(){
# ---- AOF physical framing: a control frame must never land inside a large record --------------
# A gate run's AOF replay boot exited with "AOF control record interleaves a large record": the
# writer flushed a ready GCMT at the top of a writer pass without checking that a large record
# still held the physical stream. Recovery truncates the file from that large record's first byte,
# so a control frame inside it is discardable -- and the loader refuses to start on the whole file.
# Syscall persistence under epoll is where the defect was demonstrated. The existing rewrite
# pause now queues a complete group before LargeBegin on the last producer; the record exceeds
# both writer budgets. Stable owners and connection placement keep that schedule deterministic.
for AOF_FRAME_ATOMIC in 0 1; do
AOF_FRAME_DIR=$(mktemp -d "$TMPDIR/gate-aof-frameorder-atomic${AOF_FRAME_ATOMIC}.XXXXXX")
txn_proof_boot "$CANDIDATE_BINARY" --protected-mode no --atomic "$AOF_FRAME_ATOMIC" --appendonly yes \
    --appendfsync no --net-io "${GATE_PROOF_NET_IO:-epoll}" --auto-aof-rewrite-percentage 0 \
    --aof-timestamp-enabled no --key-lb 0 --client-lb 0 --flip-auto 0 \
    --enable-debug-command yes --dir "$AOF_FRAME_DIR" \
    || bad "AOF frame-order purpose boot (atomic $AOF_FRAME_ATOMIC)"
row_begin "AOF control frame never inside a large record (atomic $AOF_FRAME_ATOMIC)"
mkdir -p build/persistfix
unit_ready persistfix-units \
    && taskset -c "$CORES" ./build/persistfix-unit frameorder \
    >$TMPDIR/gate-aof-frameorder-$AOF_FRAME_ATOMIC.txt 2>&1 \
    && py tests/aof_frame_order_test.py >>$TMPDIR/gate-aof-frameorder-$AOF_FRAME_ATOMIC.txt 2>&1 \
    && py tests/aof_frame_order.py 127.0.0.1 $PORT "$AOF_FRAME_DIR/appendonlydir" --engine "${GATE_PROOF_NET_IO:-epoll}" \
    >>$TMPDIR/gate-aof-frameorder-$AOF_FRAME_ATOMIC.txt 2>&1 \
    && ok "AOF control frame never inside a large record (atomic $AOF_FRAME_ATOMIC)" \
    || bad "AOF control frame never inside a large record (atomic $AOF_FRAME_ATOMIC)" \
           "see $TMPDIR/gate-aof-frameorder-$AOF_FRAME_ATOMIC.txt"
stop
done
}

job_aoforder(){
# Three rows, collected below BEFORE the quick-tier exit: DQ=+3, DF=+3.
local AOFORDER_CASE AOFORDER_MODE AOFORDER_DB AOFORDER_POLICY AOFORDER_BIN AOFORDER_OK AOFORDER_OPERATION
for AOFORDER_CASE in single crossing rewrite; do
  row_begin "AOF commit order $AOFORDER_CASE"
  AOFORDER_OK=1
  AOFORDER_BIN=$CANDIDATE_BINARY
  if [ "$AOFORDER_CASE" = crossing ]; then
    AOFORDER_BIN=$PWD/build/aoforder-scheduled
    unit_ready aoforder-scheduled || AOFORDER_OK=0
  fi
  for AOFORDER_MODE in 1s 2s; do
    for AOFORDER_DB in 1 16; do
      for AOFORDER_POLICY in everysec always; do
        py tests/aoforder.py --case "$AOFORDER_CASE" --binary "$AOFORDER_BIN" \
          --mode "$AOFORDER_MODE" --databases "$AOFORDER_DB" --policy "$AOFORDER_POLICY" \
          --cores "$CORES" --ratio "$GATE_RATIO" --port "$PORT" --engine "${GATE_PROOF_NET_IO:-${GATE_NET_IO:-uring}}" \
          --artifacts "$TMPDIR/aoforder-$AOFORDER_CASE-$AOFORDER_MODE-$AOFORDER_DB-$AOFORDER_POLICY" \
          >"$TMPDIR/aoforder-$AOFORDER_CASE-$AOFORDER_MODE-$AOFORDER_DB-$AOFORDER_POLICY.log" 2>&1 \
          || AOFORDER_OK=0
      done
    done
  done
  if [ "$AOFORDER_CASE" = single ]; then
    for AOFORDER_MODE in 1s 2s; do
      for AOFORDER_OPERATION in MSETNX DEL UNLINK RENAME LMPOP; do
        py tests/aoforder.py --case single --operation "$AOFORDER_OPERATION" \
          --binary "$CANDIDATE_BINARY" --mode "$AOFORDER_MODE" --policy always \
          --cores "$CORES" --ratio "$GATE_RATIO" --port "$PORT" --engine "${GATE_PROOF_NET_IO:-${GATE_NET_IO:-uring}}" \
          --artifacts "$TMPDIR/aoforder-operation-$AOFORDER_MODE-$AOFORDER_OPERATION" \
          >"$TMPDIR/aoforder-operation-$AOFORDER_MODE-$AOFORDER_OPERATION.log" 2>&1 \
          || AOFORDER_OK=0
      done
    done
  fi
  [ "$AOFORDER_OK" = 1 ] && ok "AOF commit order $AOFORDER_CASE" \
    || bad "AOF commit order $AOFORDER_CASE" "see $TMPDIR/aoforder-*.log"
done
}

job_tls(){
# ---- TLS: independent listener, auth matrix, KeyUpdate, parser/teardown fences ----------------
TLS_PORT=$((PORT+1))
TLS_DIR=$(mktemp -d $TMPDIR/gate-tls.XXXXXX)
row_begin "TLS ephemeral CA/server/client certificates"
py tests/tls.py --generate "$TLS_DIR" >$TMPDIR/gate-tls-generate.txt 2>&1 \
    && ok "TLS ephemeral CA/server/client certificates" \
    || bad "TLS certificate generation" "see $TMPDIR/gate-tls-generate.txt"

row_begin "NET2 serverless RX policy and KeyUpdate controls"
if [ -f "$RUN_DIR/unit-ready/ktls-keyupdate-unit" ] && (
  for arm in rx-policy tls12 userspace tx-rekey tx-failure; do
    taskset -c "$CORES" build/ktls-keyupdate-unit "$TLS_DIR" "$arm" || exit 1
  done
) >$TMPDIR/gate-ktls-unit.txt 2>&1; then
  ok "NET2 serverless RX policy and KeyUpdate controls"
else
  bad "NET2 serverless RX policy and KeyUpdate controls" "see $TMPDIR/gate-ktls-unit.txt"
fi

row_begin "reject TLS listener without certificate"
reject_boot --port 0 --tls-port "$TLS_PORT" --tls-key-file "$TLS_DIR/server.key" \
    --tls-auth-clients no 2>&1 | grep -q "tls-port requires tls-cert-file" \
    && ok "reject TLS listener without certificate" || bad "reject missing TLS certificate"
row_begin "reject invalid tls-protocols"
reject_boot --port 0 --tls-port "$TLS_PORT" --tls-cert-file "$TLS_DIR/server.crt" \
    --tls-key-file "$TLS_DIR/server.key" --tls-auth-clients no --tls-protocols SSLv3 \
    2>&1 | grep -q "Invalid tls-protocols" \
    && ok "reject invalid tls-protocols" || bad "reject invalid tls-protocols"
row_begin "reject invalid tls-ciphers"
reject_boot --port 0 --tls-port "$TLS_PORT" --tls-cert-file "$TLS_DIR/server.crt" \
    --tls-key-file "$TLS_DIR/server.key" --tls-auth-clients no --tls-ciphers NOT-A-CIPHER \
    2>&1 | grep -q "Failed to configure tls-ciphers" \
    && ok "reject invalid tls-ciphers" || bad "reject invalid tls-ciphers"

tlsboot(){ # auth-mode [extra TLS knobs]
  local auth=$1 arg previous= thread_mode=; shift
  local -a ratio=(--ratio "$GATE_RATIO") default_shape=() engine_args=()
  if [ "${GATE_TXN_FUSED:-0}" = 1 ]; then
    thread_mode=fused; default_shape=(--thread-mode fused)
  fi
  [ -z "${GATE_NET_IO:-}" ] || engine_args=(--net-io "$GATE_NET_IO")
  # Only the value following --thread-mode selects the geometry; unrelated
  # values (for example a password of "fused") must retain the split argv.
  for arg in "$@"; do
    [ "$previous" != --thread-mode ] || thread_mode=$arg
    previous=$arg
  done
  case "$thread_mode" in fused|1s) ratio=();; esac
  quiet_wait
  SRV=0; SRVLOG=/dev/null
  guard_port "$PORT"
  guard_port "$TLS_PORT"
  SRVLOG=$(mktemp $TMPDIR/gate-tls-srv.XXXXXX)
  taskset -c $CORES "$(split_image "$CANDIDATE_BINARY" "${default_shape[@]}" "${ratio[@]}" "$@")" \
      --databases 1 --port "$PORT" --tls-port "$TLS_PORT" \
      --bind 127.0.0.1 --shards 16 "${default_shape[@]}" "${ratio[@]}" \
      "${engine_args[@]}" --protected-mode no --dir "$TLS_DIR" --save '' \
      --tls-cert-file "$TLS_DIR/server.crt" --tls-key-file "$TLS_DIR/server.key" \
      --tls-ca-cert-file "$TLS_DIR/ca.crt" --tls-auth-clients "$auth" "$@" \
      >"$SRVLOG" 2>&1 &
  SRV=$!
  for _ in $(seq 50); do
    if ! kill -0 "$SRV" 2>/dev/null; then wait "$SRV" 2>/dev/null; return 1; fi
    if (exec 3<>/dev/tcp/127.0.0.1/$PORT) 2>/dev/null && \
       (exec 4<>/dev/tcp/127.0.0.1/$TLS_PORT) 2>/dev/null; then return 0; fi
    sleep 0.2
  done
  return 1
}

tlsboot yes || bad "TLS client-auth yes purpose boot"
row_begin "TLS client-auth yes matrix"
py tests/tls.py 127.0.0.1 "$TLS_PORT" "$TLS_DIR" yes --plain-port "$PORT" \
    >$TMPDIR/gate-tls-yes.txt 2>&1 \
    && ok "TLS client-auth yes matrix" || bad "TLS client-auth yes matrix" "see $TMPDIR/gate-tls-yes.txt"
stop
row_begin "TLS yes shutdown invariants"
shutdown_clean \
    && ok "TLS yes shutdown invariants" || bad "TLS yes shutdown invariants"
# (tls_ktls_active is a GAUGE — 0 at clean shutdown by design — so kTLS engagement is asserted
# live below, on the optional-mode boot, not from this shutdown dump.)

tlsboot optional || bad "TLS client-auth optional purpose boot"
row_begin "TLS client-auth optional matrix"
py tests/tls.py 127.0.0.1 "$TLS_PORT" "$TLS_DIR" optional --plain-port "$PORT" \
    >$TMPDIR/gate-tls-optional.txt 2>&1 \
    && ok "TLS client-auth optional matrix" \
    || bad "TLS client-auth optional matrix" "see $TMPDIR/gate-tls-optional.txt"
# Live TLS 1.2 kTLS engagement proof on the default boot: a TLS 1.2 client connects and
# must see itself counted in the active gauge. Client-auth 'optional' permits a cert-less client.
row_begin "kTLS TLS 1.2 engaged live (default boot)"
python3 - "$TLS_PORT" "$TLS_DIR" <<'PYEOF' >$TMPDIR/gate-ktls-live.txt 2>&1 \
    && ok "kTLS TLS 1.2 engaged live (default boot)" || bad "kTLS engaged live" "see $TMPDIR/gate-ktls-live.txt"
import socket, ssl, sys
port, certdir = int(sys.argv[1]), sys.argv[2]
ctx = ssl.create_default_context(cafile=f"{certdir}/ca.crt")
ctx.check_hostname = False
ctx.minimum_version = ctx.maximum_version = ssl.TLSVersion.TLSv1_2
s = ctx.wrap_socket(socket.create_connection(("127.0.0.1", port), timeout=5))
s.sendall(b"INFO STATS\r\n")
with s.makefile("rb") as wire:
    header = wire.readline()
    assert header.startswith(b"$") and header.endswith(b"\r\n"), header
    size = int(header[1:-2])
    assert size >= 0, header
    body = wire.read(size)
    assert len(body) == size and wire.read(2) == b"\r\n", "truncated INFO bulk reply"
    d = body.decode(errors="replace")
line = [l for l in d.split("\r\n") if l.startswith("tls_ktls_active:")]
assert line, "no tls_ktls_active in INFO STATS: " + d[:200]
assert int(line[0].split(":")[1]) >= 1, "kTLS did not engage: " + line[0]
print("KTLS_LIVE_OK", line[0])
s.close()
PYEOF
row_begin "TLS 1.3 KeyUpdate survives (NET2)"
[ -f "$RUN_DIR/unit-ready/ktls-keyupdate" ] && \
  taskset -c "$CORES" build/ktls-keyupdate 127.0.0.1 "$TLS_PORT" tx \
    >$TMPDIR/gate-ktls-keyupdate.txt 2>&1 \
    && ok "TLS 1.3 KeyUpdate survives (NET2)" \
    || bad "TLS 1.3 KeyUpdate survives (NET2)" "see $TMPDIR/gate-ktls-keyupdate.txt"
row_begin "TLS 1.3 userspace KeyUpdate survives (NET2)"
[ -f "$RUN_DIR/unit-ready/ktls-keyupdate" ] && \
  taskset -c "$CORES" build/ktls-keyupdate 127.0.0.1 "$TLS_PORT" userspace \
    >$TMPDIR/gate-ktls-keyupdate-userspace.txt 2>&1 \
    && ok "TLS 1.3 userspace KeyUpdate survives (NET2)" \
    || bad "TLS 1.3 userspace KeyUpdate survives (NET2)" "see $TMPDIR/gate-ktls-keyupdate-userspace.txt"
stop
row_begin "TLS optional shutdown invariants"
shutdown_clean \
    && ok "TLS optional shutdown invariants" || bad "TLS optional shutdown invariants"

# Exercise userspace fallback through the retained cipher grammar. TLS 1.2 uses CBC; TLS 1.3
# retains OpenSSL RX for every cipher. Counters must fire.
tlsboot no --tls-protocols "TLSv1.2 TLSv1.3" --tls-ciphers ECDHE-RSA-AES256-SHA384 \
    --tls-ciphersuites TLS_AES_256_GCM_SHA384 --tls-prefer-server-ciphers yes \
    || bad "TLS coexistence purpose boot"
row_begin "TLS pipeline/torn-record/coexistence battery"
py tests/tls.py 127.0.0.1 "$TLS_PORT" "$TLS_DIR" no --plain-port "$PORT" --full \
    --expect-ktls no --oracle "$REDIS74_TLS_ROOT/src/redis-server" \
    --oracle-port "$((PORT+2))" --oracle-cores "$CORES" >$TMPDIR/gate-tls-full.txt 2>&1 \
    && ok "TLS pipeline/torn-record/coexistence battery" \
    || bad "TLS correctness battery" "see $TMPDIR/gate-tls-full.txt"
stop
row_begin "TLS shutdown invariants"
shutdown_clean \
    && ok "TLS shutdown invariants" || bad "TLS shutdown invariants"
row_begin "TLS application send path error-free"
[ "$(shutdown_value wb.send_errors)" = 0 ] \
    && ok "TLS application send path error-free" || bad "TLS send errors"
row_begin "TLS connection slots all freed (N/N)"
TLS_ACCEPTS=$(shutdown_value tls.accepts)
TLS_FREED=$(shutdown_value tls.connections_freed)
TLS_ZC=$(shutdown_value tls.zc_suppressed)
[ -n "$TLS_ACCEPTS" ] && [ "$TLS_ACCEPTS" -gt 0 ] && [ "$TLS_ACCEPTS" = "$TLS_FREED" ] \
    && ok "TLS connection slots all freed ($TLS_FREED/$TLS_ACCEPTS)" \
    || bad "TLS connection-slot cleanup" "$TLS_FREED/$TLS_ACCEPTS"
row_begin "TLS zc borrow gates fired (suppressed=$TLS_ZC)"
[ -n "$TLS_ZC" ] && [ "$TLS_ZC" -gt 0 ] \
    && ok "TLS zc borrow gates fired (suppressed=$TLS_ZC)" || bad "TLS zc borrow gates fired"

local mode engine compatible=1 shape
row_begin "TLS silent-peer close after reply (ntfix N2)"
for mode in 1s 2s; do for engine in uring epoll; do
  shape=(--thread-mode 2s)
  [ "$mode" != 1s ] || shape=(--thread-mode fused --read-local 1)
  if ! tlsboot no --net-io "$engine" "${shape[@]}" ||
     ! py tests/tls.py 127.0.0.1 "$TLS_PORT" "$TLS_DIR" no --plain-port "$PORT" \
         --close-after-reply >"$TMPDIR/ntfix-close-$mode-$engine.txt" 2>&1; then
    compatible=0
  fi
  stop
done; done
[ "$compatible" = 1 ] && ok "TLS silent-peer close after reply (ntfix N2)" \
    || bad "TLS silent-peer close after reply (ntfix N2)" "see $TMPDIR/ntfix-close-*.txt"

# N3/N4 each contribute one aggregate row, both modes/engines and TCP/TLS.
# Collected with tls before the quick-tier exit; EXPECT remains maintainer-owned.
local defect label ntfix_case
for ntfix_case in "preauth-RESP pre-AUTH limit errors (ntfix N3)" \
                  "frontier-RESP query-buffer frontier (ntfix N4)"; do
  IFS=- read -r defect label <<< "$ntfix_case"
  compatible=1
  row_begin "$label"
  if [ "$defect" = frontier ]; then
    if ! unit_ready netcap-unit ||
       ! taskset -c "$CORES" build/netcap-unit frontier >"$TMPDIR/ntfix-frontier-unit.txt" 2>&1; then
      compatible=0
    fi
  fi
  for mode in 1s 2s; do for engine in uring epoll; do
    shape=(--thread-mode 2s)
    [ "$mode" != 1s ] || shape=(--thread-mode fused --read-local 1)
    if ! tlsboot no --net-io "$engine" "${shape[@]}" ||
       ! py tests/respcompat.py 127.0.0.1 "$PORT" --ntfix "$defect" --tls-port "$TLS_PORT" \
           >"$TMPDIR/ntfix-$defect-$mode-$engine.txt" 2>&1; then
      compatible=0
    fi
    stop
  done; done
  [ "$compatible" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/ntfix-$defect-*.txt"
done
}

job_feature_cell(){
  local FEATURE_CELL=${1#feature-cell-}
  row_begin "feature $FEATURE_CELL"
  py tests/feature_gate.py --cell "$FEATURE_CELL" --binary "$CANDIDATE_BINARY" \
        --server-cpus "$CORES" --load-cpus "${GATE_LOAD_CORES:-96-127}" --ratio "$GATE_RATIO" \
        --net-io "${GATE_NET_IO:-uring}" \
        --port "$PORT" --output "$FEATURE_OUTPUT" \
        >"$FEATURE_OUTPUT/$FEATURE_CELL.log" 2>&1 \
        && ok "feature $FEATURE_CELL" \
        || bad "feature $FEATURE_CELL" "see $FEATURE_OUTPUT/$FEATURE_CELL.log"
}

job_reorder_bounds(){
  row_begin "R7 linear scan and lazy construction bounds (both databases)"
  if unit_ready gaterows5-units && taskset -c "$CORES" python3 tests/reorderscan_gate.py >"$TMPDIR/scan.log" 2>&1; then
    ok "R7 linear scan and lazy construction bounds (both databases)"
  else bad "R7 linear scan and lazy construction bounds (both databases)" "see $TMPDIR/scan.log"; fi
}
job_rob_portable(){
  row_begin "ROB portable completion without BMI"
  if unit_ready gaterows5-units && taskset -c "$CORES" build/rlfence-portable-unit >"$TMPDIR/portable.log" 2>&1 \
      && py tests/rob_portable_control.py >>"$TMPDIR/portable.log" 2>&1; then
    ok "ROB portable completion without BMI"
  else bad "ROB portable completion without BMI" "see $TMPDIR/portable.log"; fi
}
job_slotless(){
  local mode engine boot_fn failed rc
  for mode in 1s 2s; do for engine in epoll uring; do
    row_begin "slotless remote completions ($mode, $engine)"
    failed=0
    if unit_ready gaterows5-units; then
      taskset -c "$CORES" build/slotless-unit >"$TMPDIR/unit-$mode-$engine.log" 2>&1 || failed=1
      taskset -c "$CORES" build/slotless-drop-unit >"$TMPDIR/control-$mode-$engine.log" 2>&1
      rc=$?
      [ "$rc" = 1 ] && grep -q 'slotless completion must claim the channel' "$TMPDIR/control-$mode-$engine.log" || failed=1
    else failed=1; fi
    boot_fn=boot; [ "$mode" != 1s ] || boot_fn=boot_fused
    # slotless.py gathers 1030 clients on one owner by reconnecting; balanced accept (1.1.1
    # default) never places them above the minimum. The knob-1 form of this geometry is
    # acceptbalance-slotless-2s-* (one IO thread).
    if "$boot_fn" "$CANDIDATE_BINARY" --net-io "$engine" --read-local 0 --enable-debug-command yes \
        --key-lb 0 --client-lb 0 --flip-auto 0 --accept-balance 0; then
      py tests/slotless.py 127.0.0.1 "$PORT" >"$TMPDIR/live-$mode-$engine.log" 2>&1 || failed=1
    else failed=1; fi
    stop
    shutdown_clean || failed=1
    [ "$failed" = 0 ] && ok "slotless remote completions ($mode, $engine)" \
        || bad "slotless remote completions ($mode, $engine)" "see $TMPDIR/*-$mode-$engine.log"
  done; done
}
job_wb_mixed(){
  local mode engine policy knobs small visits boot_fn failed
  for mode in 1s 2s; do for engine in epoll uring; do
    row_begin "writeback mixed replies and live knob bounds ($mode, $engine)"
    failed=0
    py tests/wb_mixed.py --self-test >"$TMPDIR/controls-$mode-$engine.log" 2>&1 || failed=1
    boot_fn=boot; [ "$mode" != 1s ] || boot_fn=boot_fused
    for policy in 0 1 2; do for knobs in 0:0 2:0 2:1 64:255; do
      # Policy 2 ignores the policy-1 knobs; one boot covers its continuation
      # regressions on each engine/mode without adding a gate row.
      [ "$policy" != 2 ] || [ "$knobs" = 0:0 ] || continue
      IFS=: read -r small visits <<< "$knobs"
      if "$boot_fn" "$CANDIDATE_BINARY" --net-io "$engine" --read-local 0 --enable-debug-command yes \
          --key-lb 0 --client-lb 0 --flip-auto 0 --zc-min 1024 \
          --wb-policy "$policy" --wb-small-pipe "$small" --wb-complete-visits "$visits"; then
        py tests/wb_mixed.py --port "$PORT" --policy "$policy" --small "$small" --visits "$visits" \
            >"$TMPDIR/$mode-$engine-$policy-$small-$visits.log" 2>&1 || failed=1
      else failed=1; fi
      stop
      shutdown_clean || failed=1
    done; done
    [ "$failed" = 0 ] && ok "writeback mixed replies and live knob bounds ($mode, $engine)" \
        || bad "writeback mixed replies and live knob bounds ($mode, $engine)" "see $TMPDIR/$mode-$engine-*.log"
  done; done
}

# TM4.4 and HX-LB-PROBE: standing falsification suites, one row before quick exit.
job_witness_contracts(){
  local failed=0 suite
  row_begin "witness falsification contracts (testmap + placement)"
  for suite in flakeaudit_test flipctl_test cd13b_window_test gaterows_contract_test; do
    py "tests/$suite.py" >"$TMPDIR/$suite.log" 2>&1 || failed=1
  done
  [ "$failed" = 0 ] && ok "witness falsification contracts (testmap + placement)" \
      || bad "witness falsification contracts (testmap + placement)" "see $TMPDIR/*_test.log"
}

job_chaos11_smoke(){
  local label='chaos tool smoke (fused, atomic 1, databases 16, 120s, no faults)'
  row_begin "$label"
  if boot_fused "$CANDIDATE_BINARY" --atomic 1 --databases 16 --save '' \
      --enable-debug-command yes && \
      py tests/chaos11.py --host 127.0.0.1 --port "$PORT" --scenario all \
          --seconds 120 --seed 11011 --workers 4 --conns-per-worker 4 \
          --keys 256 --databases 16 --reply-timeout 20 --out "$TMPDIR/chaos" \
          >"$TMPDIR/chaos.log" 2>&1; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/chaos.log and chaos/summary.json"
  fi
  stop
}

job_abba_selftest(){
# The ABBA tier's own decision logic, saturation rules and rejection paths, exercised serverless so
# a broken comparator is caught on any machine and before any measurement is trusted.
# The suite rejects live candidate probes even in a warm worktree; executable fixtures and an
# explicit missing-candidate control keep this row independent of the concurrent release build.
# Owned-server teardown must retain its drain/identity witnesses too: a success followed by
# unfinished connection cleanup is failed evidence, including in the parallel feature cells.
# Calibrated inputs must also reject changed shapes and forged completion evidence before
# ABBA consumes a floor; keep those controls inside this existing instrument row.
# Quiet controls prove selected-core activity and occupied intended ports can refuse a
# run, while activity outside the allocation cannot invalidate its measurement receipt.
# The actual scheduler controls also run on every gate: a premature performance start,
# partial completion publication or leaked child invalidates every later measurement.
# This expanded row has its own timing context; pre-scheduler samples measured less work.
row_begin "ABBA comparison + saturation negative controls" "with-scheduler-controls"
local controls_ok=1
py tests/abbagate.py --self-test > $TMPDIR/gate-abbagate-unit.txt 2>&1 || controls_ok=0
py tests/gate_quiet.py --self-test >> $TMPDIR/gate-abbagate-unit.txt 2>&1 || controls_ok=0
py tests/gate_measurements.py --self-test >> $TMPDIR/gate-abbagate-unit.txt 2>&1 || controls_ok=0
py tests/gate_receipt.py --self-test >> $TMPDIR/gate-abbagate-unit.txt 2>&1 || controls_ok=0
py tests/abba_instrument.py --self-test >> $TMPDIR/gate-abbagate-unit.txt 2>&1 || controls_ok=0
py tests/background_environment_test.py >> $TMPDIR/gate-abbagate-unit.txt 2>&1 || controls_ok=0
py tests/gate_history.py self-test >> $TMPDIR/gate-abbagate-unit.txt 2>&1 || controls_ok=0
py tests/gate_process_test.py >> $TMPDIR/gate-abbagate-unit.txt 2>&1 || controls_ok=0
py tests/gates_test.py >> $TMPDIR/gate-abbagate-unit.txt 2>&1 || controls_ok=0
py tests/gate_subset_test.py >> $TMPDIR/gate-abbagate-unit.txt 2>&1 || controls_ok=0
py tests/negative_build_cache_test.py >> $TMPDIR/gate-abbagate-unit.txt 2>&1 || controls_ok=0
py tests/blockfix4_arming_test.py >> $TMPDIR/gate-abbagate-unit.txt 2>&1 || controls_ok=0
py tests/redis_tcl_test.py >> $TMPDIR/gate-abbagate-unit.txt 2>&1 || controls_ok=0
py tests/wb_policy.py --self-test >> $TMPDIR/gate-abbagate-unit.txt 2>&1 || controls_ok=0
py tests/lb_stationary.py --self-test >> $TMPDIR/gate-abbagate-unit.txt 2>&1 || controls_ok=0
py tests/netio.py --self-test >> $TMPDIR/gate-abbagate-unit.txt 2>&1 || controls_ok=0
py tests/gateprod.py --self-test >> $TMPDIR/gate-abbagate-unit.txt 2>&1 || controls_ok=0
py tests/tailgen_stall.py --self-test >> $TMPDIR/gate-abbagate-unit.txt 2>&1 || controls_ok=0
[ "$controls_ok" = 1 ] && ok "ABBA comparison + saturation negative controls" \
    || bad "ABBA comparison + saturation negative controls" "see $TMPDIR/gate-abbagate-unit.txt"
}

# multifix: six directed roots in each mode/engine, before the quick exit.
# Each row retains both atomic settings, both read-local settings and both
# compiled namespace variants. DQ=DF=+24; EXPECT remains owner-owned.
# scriptfix4: 5 findings x 2 modes x 2 engines; collected before quick exit.
job_scriptfix4(){
  local case=$1 mode engine label
  for mode in 1s 2s; do for engine in uring epoll; do
    label="scriptfix4 $case ($mode, $engine)"
    row_begin "$label"
    py tests/scriptfix4.py "$case" --binary "$CANDIDATE_BINARY" \
        --redis "$REDIS74_ROOT/src/redis-server" --cores "$CORES" --port "$PORT" \
        --mode "$mode" --engine "$engine" --ratio "$GATE_RATIO" \
        --output "$TMPDIR/$mode-$engine" >"$TMPDIR/$mode-$engine.log" 2>&1 \
        && ok "$label" || bad "$label" "see $TMPDIR/$mode-$engine.log"
  done; done
}

# hang11: busy-script liveness against Redis 7.4.10, one row per case and mode. Named partial
# jobs only (GATE_ONLY_JOBS): no landing rows, EXPECT_QUICK/EXPECT_FULL stay maintainer-owned.
# Each row owns its boots on PORT (candidate) and PORT+1 (oracle); never leave the preboot up.
hang11_case(){
  stop
  local case=$1 mode label
  for mode in 1s 2s; do
    label="hang11 $case ($mode)"
    row_begin "$label"
    py tests/hang11_busy.py --case "$case" --binary "$CANDIDATE_BINARY" \
        --oracle "$REDIS74_ROOT/src/redis-server" --mode "$mode" --cores "$CORES" \
        --oracle-cores "$LOAD_CORES" --ratio "$GATE_RATIO" \
        --net-io "${GATE_PROOF_NET_IO:-${GATE_NET_IO:-uring}}" --port "$PORT" \
        --output "$TMPDIR/$case-$mode" >"$TMPDIR/$case-$mode.log" 2>&1 \
        && ok "$label" || bad "$label" "see $TMPDIR/$case-$mode.log"
  done
}
job_hang11_loadtimeout(){ hang11_case loadtimeout; }
job_hang11_setgrowth(){ hang11_case setgrowth; }
job_hang11_killkind(){ hang11_case killkind; }
job_hang11_shutdown(){ hang11_case shutdown; }
job_hang11_multibusy(){ hang11_case multibusy; }
job_hang11_busyall(){ hang11_case busyall; }
job_hang11_keysgrowth(){ hang11_case keysgrowth; }

# h3fix11: differences from Redis 7.4.10 left open by hang11/claim11a, one row per case and mode.
# Named partial jobs only (GATE_ONLY_JOBS); EXPECT_QUICK/EXPECT_FULL stay maintainer-owned.
# Each row owns its boots on PORT (candidate) and PORT+1 (oracle); never leave the preboot up.
h3fix11_case(){
  stop
  local case=$1 mode label
  for mode in 1s 2s; do
    label="h3fix11 $case ($mode)"
    row_begin "$label"
    py tests/h3fix11.py --case "$case" --binary "$CANDIDATE_BINARY" \
        --oracle "$REDIS74_ROOT/src/redis-server" --mode "$mode" --cores "$CORES" \
        --oracle-cores "$LOAD_CORES" --ratio "$GATE_RATIO" \
        --net-io "${GATE_PROOF_NET_IO:-${GATE_NET_IO:-uring}}" --port "$PORT" \
        --output "$TMPDIR/$case-$mode" >"$TMPDIR/$case-$mode.log" 2>&1 \
        && ok "$label" || bad "$label" "see $TMPDIR/$case-$mode.log"
  done
}
job_h3fix11_oommulti(){ h3fix11_case oommulti; }
job_h3fix11_latency(){ h3fix11_case latency; }

job_wave14_functions(){
  local label="wave14 function snapshot and journal history" scheduled="${WAVE14_CAPTURE_BINARY:-}"
  local split_scheduled="${WAVE14_CAPTURE_SPLIT_BINARY:-}"
  local select=()
  [ "${WAVE14_CAPTURE_SINGLE:-0}" != 1 ] || select=(--single)
  row_begin "$label"
  if [ -z "$scheduled" ]; then
    if ! cmp -s build/tomokv "$CANDIDATE_BINARY" ||
       ! taskset -c "$BUILD_CORES" python3 tools/wave14_capture.py --output "$TMPDIR/scheduled" \
          >"$TMPDIR/build.log" 2>&1; then
      bad "$label" "scheduling twin must use the selected candidate objects; see $TMPDIR/build.log"
      return
    fi
    scheduled="$TMPDIR/scheduled/tomokv"
  fi
  if [ -z "$split_scheduled" ]; then
    if ! cmp -s build/split/tomokv-split "$SPLIT_BINARY" ||
       ! taskset -c "$BUILD_CORES" python3 tools/wave14_capture.py --split --objects build/split \
           --output "$TMPDIR/scheduled-split" >"$TMPDIR/build-split.log" 2>&1; then
      bad "$label" "split scheduling twin must use selected split objects; see $TMPDIR/build-split.log"
      return
    fi
    split_scheduled="$TMPDIR/scheduled-split/tomokv"
  fi
  py tests/wave14_functions.py --binary "$scheduled" --split-binary "$split_scheduled" --oracle "$REDIS74_ROOT/src/redis-server" \
      --port "$PORT" --cores "$CORES" --ratio "$GATE_RATIO" --output "$TMPDIR/proof" \
      "${select[@]}" >"$TMPDIR/proof.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/proof.log"
}

# Diagnostic interaction witness. Kept outside the landing inventory until the
# Redis comparison is classified; it still uses this job's watchdog and ledger.
job_wave14_order(){
  local options=()
  [ "${WAVE14_ORDER_SINGLE:-0}" != 1 ] || options+=(--single)
  row_begin "wave14 script EXEC wake publication order"
  if py tests/wave14_order.py --binary "$CANDIDATE_BINARY" --oracle "$REDIS74_ROOT/src/redis-server" \
      --port "$PORT" --cores "$CORES" --ratio "$GATE_RATIO" --output "$TMPDIR/proof" "${options[@]}" \
      >"$TMPDIR/proof.log" 2>&1; then
    ok "wave14 script EXEC wake publication order"
  else
    bad "wave14 script EXEC wake publication order" "see $TMPDIR/proof.log"
  fi
}

# stall11 S1 (AUD-D D-S1-1): with --reorder 1, held long reads on the SAVE thread's owner are
# admitted while SAVE waits for an AOF rewrite (fused 1s, uring and epoll). Partial-only row.
job_stall11_progress(){
  local label='stall11 held reads progress during SAVE behind an AOF rewrite (1s reorder 1)'
  row_begin "$label"
  if py tests/stall11_progress.py --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" \
      --output "$TMPDIR/proof" >"$TMPDIR/proof.log" 2>&1; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/proof.log"
  fi
}

# stall11 S5: an idle server reaps 100,000 keys of one deadline within 1.5 s with no command
# (split and fused). Partial-only row.
job_stall11_reap(){
  local label='stall11 idle server reaps an expired burst within 1.5 s (2s and 1s)'
  row_begin "$label"
  if py tests/stall11_reap.py --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" \
      --ratio "$GATE_RATIO" --output "$TMPDIR/proof" >"$TMPDIR/proof.log" 2>&1; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/proof.log"
  fi
}

# stall11 S4 (AUD-C C3): a deadline whose expire-index registration fails to allocate (DEBUG
# TABLE-ALLOC-FAIL) fails cleanly or is reaped; 1s read-local 1, 1s read-local 0, 2s. Partial-only.
job_stall11_ttlindex(){
  local label='stall11 failed expire-index registration fails cleanly or is reaped (1s rl1, 1s, 2s)'
  row_begin "$label"
  df -BG --output=avail / >"$TMPDIR/disk-before-build.txt"
  if [ "$(df -BG --output=avail / | tail -1 | tr -dc '0-9')" -lt 25 ]; then
    bad "$label" "less than 25G free before the deadline unit build"
    return
  fi
  if taskset -c "$BUILD_CORES" make -j"$BUILD_JOBS" build/store-regression >"$TMPDIR/unit-build.log" 2>&1 &&
      taskset -c "$CORES" build/store-regression deadline-insert-failure >"$TMPDIR/unit-insert.log" 2>&1 &&
      taskset -c "$CORES" build/store-regression deadline-atomic-failure >"$TMPDIR/unit-atomic.log" 2>&1 &&
      py tests/stall11_ttlindex.py --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" \
      --ratio "$GATE_RATIO" --output "$TMPDIR/proof" >"$TMPDIR/proof.log" 2>&1; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/proof.log"
  fi
}

# stall11 S6: the woken BLPOP's lpop/del keyspace events are published for every wake shape
# (plain, EVAL, MULTI/EXEC, multi-key EXEC/EVAL across shards and owners); 2s and 1s.
# Presence only; the order is recorded for the owner. Partial-only row.
job_stall11_wake_events(){
  local label='stall11 woken BLPOP keyspace events are published for every wake shape (2s, 1s)'
  row_begin "$label"
  if py tests/stall11_wake_events.py --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" \
      --ratio "$GATE_RATIO" --output "$TMPDIR/proof" >"$TMPDIR/proof.log" 2>&1; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/proof.log"
  fi
}

# stall11 S2 CANDIDATE (owner decision, AUD-E E-02): with shutdown-timeout 0 a shutdown wait that
# makes no progress for 10 s fails, so a busy owner cannot hold SHUTDOWN forever (2s). Partial-only.
job_stall11_shutdown(){
  local label='stall11 candidate: SHUTDOWN behind a busy owner fails after 10 s without progress (2s)'
  row_begin "$label"
  if py tests/stall11_shutdown.py --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" \
      --ratio "$GATE_RATIO" --output "$TMPDIR/proof" >"$TMPDIR/proof.log" 2>&1; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/proof.log"
  fi
}

# stall11 S3 CANDIDATE (owner decision, Redis TCL R2): blocked clients woken by one EXEC on one
# shard are served in the order the keys were made ready (2s and 1s). Partial-only row.
job_stall11_wake_order(){
  local label='stall11 candidate: same-shard EXEC wakes blocked clients in Redis order (2s, 1s)'
  row_begin "$label"
  if py tests/stall11_wake_order.py --binary "$CANDIDATE_BINARY" --port "$PORT" --cores "$CORES" \
      --ratio "$GATE_RATIO" --output "$TMPDIR/proof" >"$TMPDIR/proof.log" 2>&1; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/proof.log"
  fi
}

# Native diagnostic: the caller builds each arm from its own headers/objects.
# Private partial job only; no addition to the public landing row inventory.
job_wave14_epoll_eof(){
  local namespace binary label
  for namespace in normal db0; do
    label="wave14 epoll coalesced EOF ($namespace)"
    binary="${WAVE14_EOF_DIRECTORY:?native EOF arm directory required}/$namespace"
    row_begin "$label"
    taskset -c "$CORES" "$binary" >"$TMPDIR/$namespace.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/$namespace.log"
  done
}

job_wave14_eof_data(){
  local label="wave14 half-close accepted input"
  row_begin "$label"
  py tests/wave14_eof_data.py --binary "$CANDIDATE_BINARY" \
      --oracle "$REDIS74_ROOT/src/redis-server" --port "$PORT" --cores "$CORES" \
      --ratio "$GATE_RATIO" --output "$TMPDIR/half-close" >"$TMPDIR/half-close.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/half-close.log"
}

# Private lane proof, never included in EXPECT_QUICK/EXPECT_FULL.
job_eoffix_aof(){
  local namespace engine schedule label binary
  for namespace in normal db0; do for engine in epoll uring; do
    for schedule in open pressure writer; do
      label="eoffix AOF QSBR ($namespace, $engine, $schedule)"
      binary="${EOFFIX_AOF_DIRECTORY:?native AOF arm directory required}/$namespace"
      row_begin "$label"
      taskset -c "$CORES" "$binary" "$engine" "$schedule" >"$TMPDIR/$namespace-$engine-$schedule.log" 2>&1 \
          && ok "$label" || bad "$label" "see $TMPDIR/$namespace-$engine-$schedule.log"
    done
  done; done
}

job_rootcore(){
  local root=${1%% *} label="rootcore $1"
  row_begin "$label"
  if [ "$root" = inbox ]; then
    local revision=()
    [ -z "${ROOTCORE_INBOX_REVISION:-}" ] || revision=(--revision "$ROOTCORE_INBOX_REVISION")
    taskset -c "$CORES" python3 tools/rootcore_inbox.py --output "$TMPDIR/inbox" --kinds "${ROOTCORE_INBOX_KINDS:-client,transfer,task,fused,flush}" "${revision[@]}" \
        >"$TMPDIR/rootcore-inbox.log" 2>&1 \
        && ok "$label" || bad "$label" "see $TMPDIR/rootcore-inbox.log"
    return
  fi
  py tests/rootcore.py --case "$root" --binary "$CANDIDATE_BINARY" \
      --oracle-binary "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" \
      --port "$PORT" --cores "$CORES" --ratio "$GATE_RATIO" \
      --output "$TMPDIR/rootcore-$root" >"$TMPDIR/rootcore-$root.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/rootcore-$root.log"
}

job_multifix(){
  local prefix mode engine root label atomic read_local databases passed boot_fn
  IFS=- read -r prefix mode engine <<< "$1"
  boot_fn=boot
  [ "$mode" != 1s ] || boot_fn=boot_fused
  for root in RESET-IN-MULTI WATCH-SPURIOUS-INVALIDATION EXEC-REPEATED-KEY-LINEAR \
      SLOWLOG-EXEC-BODY-NOT-LOGGED PAUSE-IN-MULTI PAUSE-EXEC-NOT-HELD; do
    label="multifix $root ($mode $engine)"
    row_begin "$label"; passed=1
    for atomic in 0 1; do for read_local in $([ "$mode" = 1s ] && echo "0 1" || echo 0); do for databases in 1 16; do
      if "$boot_fn" "$CANDIDATE_BINARY" --net-io "$engine" --atomic "$atomic" \
          --read-local "$read_local" --databases "$databases" --save '' --enable-debug-command yes; then
        py tests/multifix.py 127.0.0.1 "$PORT" --case "$root" \
          >"$TMPDIR/$root-a$atomic-r$read_local-db$databases.log" 2>&1 || passed=0
      else passed=0; fi
      stop
    done; done; done
    [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/$root-*.log"
  done
}

# Four directed rows; each runs the oracle and both modes/engines/namespaces,
# atomic settings and read-local settings. Collected before the quick exit.
job_pubtrackfix(){
  local root label
  for root in TRACK-BCAST-BATCH PUBSUB-REPLY-OFF-PUSH \
      PUBSUB-IMPLICIT-CONSUMER-EVENT PUBSUB-EVICT-ON-MAXMEMORY; do
    label="pubtrackfix $root"
    row_begin "$label"
    py tests/pubtrackfix.py --case "$root" --binary "$CANDIDATE_BINARY" \
        --oracle "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" \
        --cores "$CORES" --port "$PORT" --ratio "$GATE_RATIO" \
        --output "$TMPDIR/$root" >"$TMPDIR/$root.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/$root.log"
  done
}

# maxmemrace: one directed row; the oracle plus every mode, engine, atomic setting, read-local
# setting and database runtime. Holds the shard-0 owner inside one drain while CONFIG SET
# maxmemory completes, then requires the +OK connection's next SET to see the new limit.
job_maxmemrace(){
  local label="maxmemrace CONFIG SET maxmemory reaches every owner before +OK"
  row_begin "$label"
  py tests/maxmemrace.py --binary "$CANDIDATE_BINARY" \
      --oracle "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" \
      --cores "$CORES" --port "$PORT" --ratio "$GATE_RATIO" \
      --output "$TMPDIR/maxmemrace" >"$TMPDIR/maxmemrace.log" 2>&1 \
    && ok "$label" || bad "$label" "see $TMPDIR/maxmemrace.log"
}

# SO5.2/SO5.3/SO5.6: two rows before the quick exit (DQ=DF=+2).
# Each row preserves the full engine/atomic/read-local/namespace product.
job_storefix5(){
  local mode engine atomic read_local databases boot_fn failed label
  for mode in 1s 2s; do
    label="storefix5 randomkey append idle accounting ($mode)"
    row_begin "$label"; failed=0
    boot_fn=boot; [ "$mode" != 1s ] || boot_fn=boot_fused
    for engine in uring epoll; do for atomic in 0 1; do
      for read_local in $([ "$mode" = 1s ] && echo "0 1" || echo 0); do for databases in 1 16; do
        if "$boot_fn" "$CANDIDATE_BINARY" --net-io "$engine" --atomic "$atomic" \
            --read-local "$read_local" --databases "$databases" --save '' \
            --enable-debug-command yes; then
          py tests/storefix5.py 127.0.0.1 "$PORT" all \
              >"$TMPDIR/$mode-$engine-a$atomic-r$read_local-db$databases.log" 2>&1 || failed=1
        else failed=1; fi
        stop
        shutdown_clean || failed=1
      done; done
    done; done
    [ "$failed" = 0 ] && ok "$label" || bad "$label" "see $TMPDIR/$mode-*.log"
  done
}

# evict11: what a store under maxmemory and an allkeys policy keeps (tests/evict_capacity.py).
# Every cell is a fresh boot on this slot's cores and port, both atomic modes, 16 shards; the
# thresholds come from v1.0. Seven rows before the quick-tier exit: DQ=+7, DF=+7.
evictcap_label(){
  case "$1" in
    split|fused|armed) echo "eviction capacity battery (${1/armed/fused+armed}, both atomic modes)";;
    fused64) echo 'eviction capacity battery (fused, 64 shards)';;
    paths) echo 'eviction string layout under maxmemory (every construction path)';;
    bootload) echo 'eviction restart with maxmemory: keys, layout, capacity (AOF, snapshot)';;
    enable) echo 'eviction CONFIG SET maxmemory on a populated server: keys and writes';;
  esac
}
job_evictcap(){
  local part=$1 label section=capacity modes=$1
  label=$(evictcap_label "$part")
  case "$part" in paths|bootload|enable) section=$part; modes='split fused armed';; esac
  row_begin "$label"
  py tests/evict_capacity.py --binary "$CANDIDATE_BINARY" --cores "$CORES" --port "$PORT" \
      --ratio "$GATE_RATIO" --section "$section" --modes $modes --output "$TMPDIR/$part" \
      >"$TMPDIR/$part.log" 2>&1 && ok "$label" || bad "$label" "see $TMPDIR/$part.log"
}

# infofix: each directed row owns both modes/engines and both database runtimes.
job_infofix_latency(){
  local passed=1 mode tracking batch label="Redis 7.4 infofix exact latency batch witness"
  row_begin "$label"
  pausable taskset -c "$BUILD_CORES" tools/split_units.sh build -j"$BUILD_JOBS" -f Makefile -f tools/infofix_latency.mk \
      build/infofix-latency-unit >"$TMPDIR/build.log" 2>&1 &&
      make -C build/split-units TOMO_SPLIT_BUILD=1 TOMO_SPLIT_TREE=1 BUILD_ROOT=build -q -f Makefile -f tools/infofix_latency.mk build/infofix-latency-unit || passed=0
  for mode in 1s 2s; do for tracking in 0 1; do for batch in 1 32; do
    taskset -c "$CORES" "${GATE_INFOFIX_LATENCY_UNIT:-build/infofix-latency-unit}" "$mode" "$tracking" "$batch" \
        >>"$TMPDIR/latency.log" 2>&1 || passed=0
  done; done; done
  [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/build.log and latency.log"
}

job_rootcompat(){
  if [ "$1" = all ]; then
    local rootcompat_tmp=$TMPDIR case
    for case in proc password replication sort-acl redact xsnotify tracking hscan setpast; do
      TMPDIR="$rootcompat_tmp/$case"; mkdir -p "$TMPDIR"
      job_rootcompat "$case"
    done
    TMPDIR=$rootcompat_tmp
    return
  fi
  local case=$1 label="rootcompat $1 vs Redis 7.4" runner=tests/rootcompat.py
  row_begin "$label"
  mkdir -p "$PWD/build/rootcompat"
  if [ "$case" = proc ]; then
    taskset -c "$BUILD_CORES" cc -shared -fPIC tests/rootcompat_proc_fault.c -ldl \
      -o build/rootcompat/proc-fault.so || { bad "$label" "fault shim build failed"; return; }
  fi
  case "$case" in xsnotify|tracking) runner=tests/rootcompat_tracking/run.py;; esac
  local passed=1
  py "$runner" --case "$case" --binary "$CANDIDATE_BINARY" \
      --oracle "$REDIS74_ROOT/src/redis-server" --port "$PORT" --cores "$CORES" \
      --ratio "$GATE_RATIO" --output "$TMPDIR/proof" >"$TMPDIR/rootcompat.log" 2>&1 \
      || passed=0
  if [ "$case" = xsnotify ]; then
    py tests/rootcompat.py --case xsexpiry --binary "$CANDIDATE_BINARY" \
        --oracle "$REDIS74_ROOT/src/redis-server" --port "$PORT" --cores "$CORES" \
        --ratio "$GATE_RATIO" --output "$TMPDIR/proof-xsexpiry" >"$TMPDIR/xsexpiry.log" 2>&1 \
        || passed=0
  fi
  [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/rootcompat.log and proof"
}

job_infofix_compat(){
  local case=${1#infofix_compat-} label
  label="Redis 7.4 infofix $case (both modes/engines/runtimes)"
  row_begin "$label"
  py tests/infofix_compat.py --case "$case" --binary "$CANDIDATE_BINARY" \
      --oracle "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" \
      --port "$PORT" --cores "$CORES" --ratio "$GATE_RATIO" --output "$TMPDIR/infofix-$case" \
      >"$TMPDIR/infofix-$case.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/infofix-$case.log"
}

# Seven directed roots in both modes/engines, before the quick exit: DQ=DF=+28.
# PAUSE-CLIENT-EXEMPT and CONNECTED-CLIENTS-LAG retain owner-decision skips.
job_climonfix4(){
  local prefix mode engine root label databases atomic read_local passed boot_fn
  IFS=- read -r prefix mode engine <<< "$1"
  boot_fn=boot
  [ "$mode" != 1s ] || boot_fn=boot_fused
  for root in PAUSE-BLOCKED-COUNT PAUSE-MAY-REPLICATE PAUSE-SCRIPT-FLAGS \
      MONITOR-SCRIPT-CMDS RESET-CLEARS-LIBNAME RESET-MONITOR-ECHO \
      CLIENT-LIST-CMD-NAME; do
    label="climonfix4 $root ($mode $engine)"
    row_begin "$label"; passed=1
    for databases in 1 16; do for atomic in 0 1; do for read_local in $([ "$mode" = 1s ] && echo "0 1" || echo 0); do
      if "$boot_fn" "$CANDIDATE_BINARY" --net-io "$engine" --databases "$databases" \
          --atomic "$atomic" --read-local "$read_local" --save ''; then
        py tests/climonfix4.py --host 127.0.0.1 --port "$PORT" --case "$root" \
            >"$TMPDIR/$root-db$databases-a$atomic-r$read_local.log" 2>&1 || passed=0
      else passed=0; fi
      stop
      shutdown_clean || passed=0
    done; done; done
    [ "$passed" = 1 ] && ok "$label" || bad "$label" "see $TMPDIR/$root-*.log"
  done
}

job_clientcompat(){
  local case=$1 label="clientcompat $1"
  row_begin "$label"
  py tests/clientcompat.py --case "$case" --binary "$CANDIDATE_BINARY" \
      --oracle "$REDIS74_ROOT/src/redis-server" --cores "$CORES" --ratio "$GATE_RATIO" \
      --port "$PORT" --output "$TMPDIR/clientcompat-$case" \
      >"$TMPDIR/clientcompat-$case.log" 2>&1 \
      && ok "$label" || bad "$label" "see $TMPDIR/clientcompat-$case.log"
}

job_redis_tcl(){
  local mode passed=1 mode_passed label manifest=${GATE_TCL_MANIFEST:-tests/redis_tcl_passing.json}
  local selection=(--manifest "$manifest" --arm-smove)
  # Focused regression controls use this same runner/watchdog/ledger in a
  # PARTIAL job. Complete gates always require the checked-in full manifest.
  if [ -n "${GATE_TCL_MANIFEST:-}${GATE_TCL_PROBE_TESTS:-}${GATE_TCL_ONLY_FILES:-}" ] && [ "${GATE_PARTIAL:-0}" != 1 ]; then
    echo 'Tcl diagnostic selection is only valid for partial correctness controls' >&2
    return 2
  fi
  if [ -n "${GATE_TCL_PROBE_TESTS:-}" ]; then
    selection=(--probe-tests "$GATE_TCL_PROBE_TESTS")
  fi
  if [ -n "${GATE_TCL_ONLY_FILES:-}" ]; then
    selection=(--only-files "$GATE_TCL_ONLY_FILES")
  fi
  for mode in 2s 1s; do
    label="Redis 7.4.10 Tcl passing subset ($mode)"
    row_begin "$label"
    mode_passed=1
    py tests/redis_tcl.py --redis-root "$REDIS74_ROOT" --binary "$CANDIDATE_BINARY" \
        --mode "$mode" --cores "$CORES" --ratio "$GATE_RATIO" --port "$PORT" --controller-port "$((PORT+1))" \
        --baseport "$((PORT+2))" "${selection[@]}" \
        --output "$TMPDIR/redis-tcl-$mode" >"$TMPDIR/redis-tcl-$mode.log" 2>&1 || mode_passed=0
    py tests/netfix2.py --case tcl-fds --mode "$mode" --binary "$CANDIDATE_BINARY" \
          --oracle "$REDIS74_ROOT/src/redis-server" --cores "$CORES" --ratio "$GATE_RATIO" \
          --port "$PORT" --output "$TMPDIR/netfix2-tcl-$mode" \
          >"$TMPDIR/netfix2-tcl-$mode.log" 2>&1 || mode_passed=0
    if [ "$mode_passed" = 1 ]; then
      say "$label" ok; ledger ok "$label" 0
    else
      passed=0; say "$label" FAIL; ledger FAIL "$label" 0
    fi
  done
  # Private rows retain independent timings and raw evidence. compat2 autharity
  # owns their public verdict; no public row is added (DQ=0, DF=0).
  if [ "$passed" = 1 ] && [ "$FAIL" = 0 ]; then
    mkdir -p "$RUN_DIR/unit-ready"; touch "$RUN_DIR/unit-ready/redis-tcl"
  fi
}

job_asan_batteries(){
# ---- 4. full tier: torture under ASAN ---------------------------------------------------------
txn_proof_boot $ASAN --atomic 1 --key-lb 0 --flip-auto 0 --enable-debug-command yes || bad "ASAN boot"
row_begin "torture under ASAN"
py tests/torture.py 127.0.0.1 $PORT >$TMPDIR/gate-tort-asan.txt 2>&1 \
    && ok "torture under ASAN" || bad "torture under ASAN"
row_begin "RYOW under ASAN"
py tests/ryow.py 127.0.0.1 $PORT >$TMPDIR/gate-ryow-asan.txt 2>&1 \
    && ok "RYOW under ASAN" || bad "RYOW under ASAN"
# Deliberately omit --release-build: coverage/safety checks remain mandatory, including the
# derived-window witnesses; promotion timing prints without scoring its release budget.
row_begin "atomic torn/window under ASAN"
py tests/atomic_torn.py 127.0.0.1 $PORT >$TMPDIR/gate-atomic-torn-asan.txt 2>&1 \
    && ok "atomic torn/window under ASAN" || bad "atomic torn/window under ASAN"
# --no-rate-assertions: the battery's overlap section makes one claim about SPEED (pipelining 24
# atomic groups beats 24 serial round trips by >10%). ASAN does not slow the two arms by the same
# factor, so that ratio inverts here on a correct build -- measured pipe 21,005/s vs serial
# 24,202/s in a full-gate run whose every correctness check passed, on a build that passed 4 of 4
# standalone. The mechanism half of the same section (all 24 admitted, multiple groups observed in flight,
# so a younger cross-key group WAS in flight while an older one decided) still runs on this tier,
# and the measured rates are still printed in the log.
row_begin "atomic RYOW under ASAN"
py tests/atomic_ryow.py 127.0.0.1 $PORT --no-rate-assertions \
    >$TMPDIR/gate-atomic-ryow-asan.txt 2>&1 \
    && ok "atomic RYOW under ASAN" || bad "atomic RYOW under ASAN"
stop
# "No ASAN report" is a finding only if the ASAN server actually ran to its shutdown dump; an
# empty log (boot failed) has no ASAN text either and used to pass this row vacuously.
row_begin "ASAN clean"
if grep -q "ERROR: AddressSanitizer" "$SRVLOG"; then bad "ASAN clean" "see $SRVLOG"
elif shutdown_present; then ok "ASAN clean"
else bad "ASAN clean" "ASAN server never reached its shutdown dump; see $SRVLOG"; fi
}

job_replyoff(){
# ---- CLIENT REPLY OFF/SKIP + cross-shard MGET on a zero-copy boot: suppressed replies leave nothing on the
# wire and release their borrows (regression for the partial-array leak fixed on the netwb lane) ------------
for RA in 0 1; do
  txn_proof_boot "$CANDIDATE_BINARY" --shards 64 --zc-min 64 --atomic $RA --enable-debug-command yes || bad "replyoff boot (atomic $RA)"
  row_begin "CLIENT REPLY OFF/SKIP cross-shard MGET wire silence (atomic $RA)"
  py tests/replyoff_xshard.py 127.0.0.1 $PORT >$TMPDIR/gate-replyoff-$RA.txt 2>&1 \
      && ok "CLIENT REPLY OFF/SKIP cross-shard MGET wire silence (atomic $RA)" \
      || bad "CLIENT REPLY OFF/SKIP cross-shard MGET wire silence (atomic $RA)" "see $TMPDIR/gate-replyoff-$RA.txt"
  stop
done
}

job_zc(){
# ---- 4b. full tier: zero-copy borrow lifetime (release+ASAN) ----------------------------------
zcboot(){
  quiet_wait
  tools/quietcheck.sh "${GATE_CORES:-192-199}" "$PORT" 2>$TMPDIR/gate-quiet.err || {
    sleep 3
    tools/quietcheck.sh "${GATE_CORES:-192-199}" "$PORT" 2>>$TMPDIR/gate-quiet.err || {
      echo "boot preflight: cores/port not quiet: $(tail -1 $TMPDIR/gate-quiet.err)"; return 1; }
  }
  SRV=0; SRVLOG=/dev/null
  guard_port "$PORT"
  SRVLOG=$(mktemp $TMPDIR/gate-srv-zc.XXXXXX)
  local shape=(--ratio "$GATE_RATIO")
  [ "${GATE_TXN_FUSED:-0}" != 1 ] || shape=(--thread-mode fused)
  taskset -c $CORES "$(split_image "$1" "${shape[@]}")" --databases 1 --port $PORT --bind 127.0.0.1 --shards 16 "${shape[@]}" \
      --dir "$(mktemp -d "$TMPDIR/zc-data.XXXXXX")" --save '' --zc-min 16384 \
      --net-io "${GATE_ZC_NET_IO:-uring}" > "$SRVLOG" 2>&1 &
  SRV=$!
  for _ in $(seq 50); do
    if ! kill -0 "$SRV" 2>/dev/null; then wait "$SRV" 2>/dev/null; return 1; fi
    (exec 3<>/dev/tcp/127.0.0.1/$PORT) 2>/dev/null && return 0; sleep 0.2; done
  return 1
}
zcboot "$CANDIDATE_BINARY" || bad "zc boot"
row_begin "zc borrow battery"
py tests/zc.py 127.0.0.1 $PORT >$TMPDIR/gate-zc.txt 2>&1     && ok "zc borrow battery" || bad "zc borrow battery" "see $TMPDIR/gate-zc.txt"
stop
row_begin "zc fired (zc_sends=N)"
ZS=$(shutdown_value wb.zc_sends)
[ -n "$ZS" ] && [ "$ZS" -gt 0 ] && ok "zc fired (zc_sends=$ZS)" || bad "zc fired"
zcboot $ASAN || bad "zc ASAN boot"
row_begin "zc borrow battery under ASAN"
py tests/zc.py 127.0.0.1 $PORT >$TMPDIR/gate-zc-asan.txt 2>&1     && ok "zc borrow battery under ASAN" || bad "zc borrow battery under ASAN"
stop
row_begin "zc ASAN clean"
if grep -q "ERROR: AddressSanitizer" "$SRVLOG"; then bad "zc ASAN clean" "see $SRVLOG"
elif shutdown_present; then ok "zc ASAN clean"
else bad "zc ASAN clean" "ASAN server never reached its shutdown dump; see $SRVLOG"; fi
}

job_rldbg(){
# ---- 4b-bis. full tier: the armed-write block cache's ownership laws ---------------------------
# THE ROW THAT WOULD HAVE CAUGHT THE P0 (DESIGN-P0REPLY.md). A shard's read-local retire sink names
# two structures belonging to ONE thread and protected by nothing else: the owner's single-producer
# QSBR retire ring and the owner's unlocked block-cache free list. When a shard changed owner the
# sink was rebound lazily, on the destination's own later executor pass, so for a window the new
# owner wrote through the old owner's ring and free list -- and the damage surfaced far away, as
# either KvBlockCache::put's abort or a wild free-list head in an unrelated SET.
#
# Nothing in the gate could see it. The differential matrix compares REPLIES; it never rewrites one
# key often enough to cycle a block through put -> grace -> take, and its key distribution is flat
# enough that the load balancer moves no shards at all. So this row supplies both missing halves:
# a debug build that states the ownership laws as assertions, and traffic that forces shard moves.
row_begin "read-local ownership-invariant build"
local source sources=()
for source in src/main.cc src/net/*.cc src/core/*.cc src/cmd/*.cc src/snapshot/*.cc src/persist/*.cc src/store/*.cc third_party/lua/helpers/*.c; do
  # The stand-alone fused image has its own main, with no strict boot wrapper.
  case "$source" in src/core/flipctl.cc|src/core/strict_boot.cc|src/core/order_watermark.cc) continue;; esac
  sources+=("$source")
done
pausable taskset -c "$BUILD_CORES" tests/parbuild.sh $RLDBG "$PWD/build/gate-cache/obj-rlcachedbg" \
    "-std=c++20 -O2 -g -march=native -pthread -DTOMO_JEMALLOC -DTOMO_RL_CACHE_DEBUG -DTOMO_PASS_REQUESTS_FUSED -I." \
    "-ljemalloc -luring -pthread -lssl -lcrypto -lm" \
    "${sources[@]}" 2>$TMPDIR/gate-rlcachedbg-build.txt \
    && ok "read-local ownership-invariant build" \
    || bad "read-local ownership-invariant build" "see $TMPDIR/gate-rlcachedbg-build.txt"
}

job_rlcache(){
quiet_wait
# More shards than workers permit ownership movement. The automatic balancer must move shards;
# the battery's existing positive-movement assertion remains mandatory under the derived policy.
if boot_fused $RLDBG --shards 64 --atomic 1 --read-local 1 --enable-debug-command yes; then
  # The battery carries its own three non-vacuity checks: the armed lane served reads, the block
  # cache actually held blocks, and -- the precondition for this whole class of defect -- the load
  # balancer MOVED shards during the run.
  row_begin "armed block-cache churn battery"
  py tests/rlcache_churn.py 127.0.0.1 $PORT "${GATE_RLCACHE_SECONDS:-25}" 48 \
      >$TMPDIR/gate-rlcache-churn.txt 2>&1 \
      && ok "armed block-cache churn battery" \
      || bad "armed block-cache churn battery" "see $TMPDIR/gate-rlcache-churn.txt"
  stop
  row_begin "read-local ownership invariants"
  if grep -q 'RLSINK-VIOLATION\|RLCACHE-VIOLATION\|RLRING-VIOLATION' "$SRVLOG"; then
    bad "read-local ownership invariants" "see $SRVLOG"
  elif shutdown_present; then
    ok "read-local ownership invariants"
  else
    bad "read-local ownership invariants" "server never reached its shutdown dump; see $SRVLOG"
  fi
else
  bad "armed block-cache churn battery" "boot failed; see $SRVLOG"
  bad "read-local ownership invariants" "boot failed"
fi
}

job_globcase(){
# ---- 4d. full tier: glob / scan-cursor grammar parity -----------------------------------------
# The differential matrix above generates COMMANDS, so it only reaches the glob patterns its
# generators happen to emit. This row drives the specific patterns where the five former glob copies
# disagreed with redis -- case sensitivity, [!x], reversed and high-bit ranges, unterminated classes
# -- plus the cursor and ACL LOG count grammars. It carries its own negative control: the ACL rows
# are permission-WIDENING checks, which every allow-path test passes by construction.
GLOBCASE_ORACLE_PORT=${GATE_GLOBCASE_ORACLE_PORT:-$((PORT+2))}
if boot "$CANDIDATE_BINARY"; then
  taskset -c ${GATE_DIFFER_ORACLE_CORES:-$CORES} \
      "${GATE_DIFFER_ORACLE_BIN:-$REDIS74_ROOT/src/redis-server}" \
      --port "$GLOBCASE_ORACLE_PORT" --bind 127.0.0.1 --save '' --appendonly no --dir "$(mktemp -d "$TMPDIR/glob-data.XXXXXX")" \
      >$TMPDIR/gate-globcase-oracle.txt 2>&1 &
  GLOBCASE_ORACLE=$!
  for _ in $(seq 60); do
    (exec 3<>/dev/tcp/127.0.0.1/$GLOBCASE_ORACLE_PORT) 2>/dev/null && break; sleep 0.25
  done
  row_begin "glob/scan grammar parity vs Redis 7.4"
  py tests/globcase.py 127.0.0.1 "$PORT" 127.0.0.1 "$GLOBCASE_ORACLE_PORT" \
      >$TMPDIR/gate-globcase.txt 2>&1 \
      && ok "glob/scan grammar parity vs Redis 7.4" \
      || bad "glob/scan grammar parity vs Redis 7.4" "see $TMPDIR/gate-globcase.txt"
  kill -TERM $GLOBCASE_ORACLE 2>/dev/null; wait $GLOBCASE_ORACLE 2>/dev/null; GLOBCASE_ORACLE=0
  stop
else
  bad "glob/scan grammar parity vs Redis 7.4" "target boot failed"
fi
}

# TSan complements the existing ASAN/UBSAN controls; neither replaces the other's assertions.
# All core dependencies are instrumented in an isolated cache. Linking release objects here
# would leave command/owner accesses invisible, while sharing the ASAN cache would mix runtimes.
# One compile mode across every TU also gives inline test hooks identical definitions everywhere.
# These builds own no ledger row: the existing seven core rows and waits row require both runs.
job_core_tsan_build(){
  # Match the core unit's Makefile dependencies: reorder's fused boot selector
  # references run_fused_server in genthread.cc even in this serverless binary.
  local source sources=()
  for source in src/net/*.cc src/core/*.cc src/cmd/*.cc src/snapshot/*.cc src/persist/*.cc src/store/*.cc third_party/lua/helpers/*.c; do
    # Match Makefile's SERVER_ONLY_SRC exclusion; this binary has its own main.
    case "$source" in src/core/version.cc|src/core/strict_boot.cc) continue;; esac
    sources+=("$source")
  done
  mkdir -p "$RUN_DIR/unit-ready"
  pausable taskset -c "$BUILD_CORES" tests/parbuild.sh "$CORE_TSAN" \
      "$PWD/build/gate-cache/obj-core-tsan" \
      '-std=c++20 -O1 -g -march=native -pthread -fsanitize=thread -fno-omit-frame-pointer -no-pie -DTOMO_CORE_CONCURRENCY_TEST -DTOMO_SPLIT_BUILD=1 -I.' \
      '-luring -pthread -lssl -lcrypto -lm' tests/core_concurrency_unit.cc "${sources[@]}" \
      >"$TMPDIR/build.log" 2>&1 && : > "$RUN_DIR/unit-ready/core-concurrency-tsan"
}
job_waits_tsan_build(){
  mkdir -p "$RUN_DIR/unit-ready"
  pausable taskset -c "$BUILD_CORES" tests/parbuild.sh "$WAITS_TSAN" \
      "$PWD/build/gate-cache/obj-waits-tsan" \
      '-std=c++20 -O1 -g -march=native -pthread -fsanitize=thread -fno-omit-frame-pointer -no-pie -I.' \
      '-pthread' tests/waits_unit.cc >"$TMPDIR/build.log" 2>&1 \
      && : > "$RUN_DIR/unit-ready/waits-unit-tsan"
}
tsan_unit(){
  local binary=$1 ready=$2 witness=$3 rc log
  shift 3
  log="$TMPDIR/tsan-$ready${1:+-$1}.log"
  [ -f "$RUN_DIR/unit-ready/$ready" ] || {
    echo "TSAN FAIL: $ready build did not complete; see $RUN_DIR/jobs/*tsan_build/build.log" >&2
    return 1
  }
  # Match the existing storage-TSAN address-map workaround, and keep all runtime reports fatal.
  # Do not inherit caller suppression options. A platform/runtime failure is a red row, never skip.
  # Existing fixture arming assertions, waits alarm and core interleaving bounds are unchanged.
  TSAN_OPTIONS=halt_on_error=1:exitcode=66 timeout --foreground 60 \
      setarch x86_64 -R taskset -c "$CORES" "$binary" "$@" >"$log" 2>&1
  rc=$?
  if [ "$rc" -ne 0 ] || grep -q 'ThreadSanitizer' "$log" || ! grep -Fxq "$witness" "$log"; then
    echo "TSAN FAIL: $ready ${*:-} exit=$rc; runtime report, unavailable runtime, or missing state witness; see $log" >&2
    return 1
  fi
}

# SV4.9 uses a fully instrumented server, with its own object cache and readiness
# marker, just like core_tsan_build/waits_tsan_build. Build failure is a red row.
job_racefix_tsan_build(){
  mkdir -p "$RUN_DIR/unit-ready"
  pausable taskset -c "$BUILD_CORES" flock "$PWD/build/.make-tsan.lock" make -j"$BUILD_JOBS" tsan tsan-split \
      >"$TMPDIR/build.log" 2>&1 && : > "$RUN_DIR/unit-ready/racefix-tsan"
}
job_racefix_counters(){
  local mode image failed=0
  row_begin "INFO command/socket counters (TSan, both modes)"
  if unit_ready racefix-tsan; then
    for mode in 2s 1s; do
      image=build/tomokv-tsan; [ "$mode" != 2s ] || image=build/tomokv-split-tsan
      py tests/racefix.py counters --binary "$image" --mode "$mode" \
          --cores "$CORES" --port "$PORT" --output "$TMPDIR/counters-$mode" \
          >"$TMPDIR/counters-$mode.log" 2>&1 || failed=1
    done
  else failed=1; fi
  if [ "$failed" = 0 ]; then ok "INFO command/socket counters (TSan, both modes)"
  else bad "INFO command/socket counters (TSan, both modes)" "see $TMPDIR/counters-*.log"; fi
}
job_racefix_climon(){
  local mode control failed=0
  row_begin "Climon armed refresh + stale-store suppression control"
  if unit_ready racefix-climon; then
    for mode in 2s 1s; do
      for control in store suppress; do
        local args=()
        [ "$control" != suppress ] || args+=(--suppress-stale)
        py tests/racefix.py climon --binary build/racefix-climon --mode "$mode" \
            --cores "$CORES" --port "$PORT" --output "$TMPDIR/climon-$mode-$control" \
            "${args[@]}" >"$TMPDIR/climon-$mode-$control.log" 2>&1 || failed=1
      done
    done
  else failed=1; fi
  if [ "$failed" = 0 ]; then ok "Climon armed refresh + stale-store suppression control"
  else bad "Climon armed refresh + stale-store suppression control" "see $TMPDIR/climon-*.log"; fi
}

job_tailgen_build(){
  mkdir -p "$RUN_DIR/unit-ready"
  pausable taskset -c "$BUILD_CORES" make -j"$BUILD_JOBS" build/tailgen \
      >"$TMPDIR/build.log" 2>&1 && : > "$RUN_DIR/unit-ready/tailgen"
}

job_dbdefault(){
  row_begin "Redis default databases 16 (both modes)"
  # Deliberately bypass launch(): this row alone tests the unqualified default.
  py tests/dbdefault.py --binary "$CANDIDATE_BINARY" --cores "$CORES" --port "$PORT" \
      --ratio "$GATE_RATIO" --output "$TMPDIR/dbdefault" >"$TMPDIR/dbdefault.log" 2>&1 \
      && ok "Redis default databases 16 (both modes)" \
      || bad "Redis default databases 16 (both modes)" "see $TMPDIR/dbdefault.log"
}

job_production_units(){
  local target
  mkdir -p "$RUN_DIR/unit-ready"
  # splitout: these programs link the server objects and use the split executor (ExLoop) and FLIP
  # as harness and subjects, so tools/split_units.sh builds them against the tomokv-split objects
  # (a split-configured copy of the tree) and copies them back to the same build/ paths.
  # mdbqsbr-unit is an order-only build prerequisite of multidb-unit but is also
  # executed separately: request its copy-back explicitly as well.
  pausable taskset -c "$BUILD_CORES" tools/split_units.sh build -k -j"$BUILD_JOBS" \
      build/wave15-stream-unit build/wave15-stream-db0-unit build/wave15-flip-eof-unit build/wave15-flip-eof-db0-unit build/wave15-idle-unit build/wave15-idle-db0-unit build/expire-notify-unit build/ktls-lifetime-unit build/moverfix-unit build/moverfix-db0-unit build/publishfix-unit build/at15-unit build/at15-db0-unit build/execabort-watch-unit build/execabort-watch-db0-unit build/core-concurrency-unit build/atomic-survivors-unit build/exec1s-unit build/exec1s-word-tsan build/at412-owner build/txnorder-fifo-unit build/txnorder-fifo-db0-unit build/txnorder-chain-unit build/txnorder-chain-db0-unit build/txnorder-index-unit build/txnorder-index-db0-unit build/txnorder-retry-unit build/txnorder-wound-unit build/txnorder-wound-db0-unit build/txnorder-wake-unit build/txnorder-episodes build/txnorder-episodes-debug build/txnorder-watch-unit build/txnorder-watch-db0-unit build/netcmd-unit build/encodingfix-unit build/netcap-unit \
      build/waits-unit build/rehash-waits-unit build/multidb-unit build/mdbqsbr-unit build/multidb-boundary-unit build/storesize-unit build/respresume-unit build/respresume-migration \
      build/gaterows5-units build/exbatch-unit build/exbatch-db0-unit build/wb-rule-units build/wbland-units build/rltopo-unit build/lbplanner-units build/shutdown-unit build/persistfix-units build/ktls-keyupdate build/ktls-keyupdate-unit build/flushfix-units build/splitlocal-unit build/reorder-engagement-unit build/reorder-engagement-unit-db0 build/racefix-climon build/aoforder-scheduled >"$TMPDIR/build.log" 2>&1
  # -q verifies prerequisites as well as output existence: a failed compile cannot reuse a stale
  # executable. Each dependent historical row owns the failure; this helper adds no gate row.
  tools/split_units.sh fresh build/respresume-unit && : > "$RUN_DIR/unit-ready/respresume-unit"
  tools/split_units.sh fresh build/respresume-migration && : > "$RUN_DIR/unit-ready/respresume-migration"
  for target in wave15-stream-unit wave15-stream-db0-unit wave15-flip-eof-unit wave15-flip-eof-db0-unit wave15-idle-unit wave15-idle-db0-unit gaterows5-units expire-notify-unit ktls-lifetime-unit moverfix-unit moverfix-db0-unit publishfix-unit at15-unit at15-db0-unit execabort-watch-unit execabort-watch-db0-unit core-concurrency-unit atomic-survivors-unit exec1s-unit exec1s-word-tsan at412-owner txnorder-fifo-unit txnorder-fifo-db0-unit txnorder-chain-unit txnorder-chain-db0-unit txnorder-index-unit txnorder-index-db0-unit txnorder-retry-unit txnorder-wound-unit txnorder-wound-db0-unit txnorder-wake-unit txnorder-episodes txnorder-episodes-debug txnorder-watch-unit txnorder-watch-db0-unit netcmd-unit encodingfix-unit netcap-unit waits-unit rehash-waits-unit multidb-unit mdbqsbr-unit multidb-boundary-unit storesize-unit wb-rule-units wbland-units rltopo-unit lbplanner-units shutdown-unit persistfix-units exbatch-unit exbatch-db0-unit ktls-keyupdate ktls-keyupdate-unit flushfix-units splitlocal-unit reorder-engagement-unit reorder-engagement-unit-db0 racefix-climon aoforder-scheduled; do
    tools/split_units.sh fresh "build/$target" && : > "$RUN_DIR/unit-ready/$target"
  done
  pausable taskset -c "$BUILD_CORES" make -j"$BUILD_JOBS" mdbqsbr-live-arms \
      >"$TMPDIR/mdbqsbr-live-build.log" 2>&1 && : > "$RUN_DIR/unit-ready/mdbqsbr-live-arms"
  # splitout: the split-mode multidb rows' parked/no-wake arms (build/split-units/build/mdbqsbr2-*).
  pausable taskset -c "$BUILD_CORES" tools/split_units.sh build -j"$BUILD_JOBS" mdbqsbr-live-arms \
      >"$TMPDIR/mdbqsbr-live-split-build.log" 2>&1 && : > "$RUN_DIR/unit-ready/mdbqsbr-live-arms-split"
  pausable taskset -c "$BUILD_CORES" make -o build/tomokv -f Makefile -f tools/blockfix_cost.mk \
      -j"$BUILD_JOBS" build/blockfix-cost >"$TMPDIR/blockfix-cost-build.log" 2>&1 &&
      make -o build/tomokv -f Makefile -f tools/blockfix_cost.mk -q build/blockfix-cost \
          build/tomokv.blockfix-cost.sha256 && : > "$RUN_DIR/unit-ready/blockfix-cost"
  # splitout: both fixtures include the split-executor/FLIP survivor checks (split objects).
  local split_make=(make -C build/split-units TOMO_SPLIT_BUILD=1 TOMO_SPLIT_TREE=1 BUILD_ROOT=build)
  pausable taskset -c "$BUILD_CORES" tools/split_units.sh build -f Makefile -f tools/blockfix2.mk \
      -j"$BUILD_JOBS" build/blockfix2-unit build/blockfix2-db0-unit >"$TMPDIR/blockfix2-build.log" 2>&1
  for target in blockfix2-unit blockfix2-db0-unit; do
    "${split_make[@]}" -f Makefile -f tools/blockfix2.mk -q "build/$target" && : > "$RUN_DIR/unit-ready/$target"
  done
  pausable taskset -c "$BUILD_CORES" tools/split_units.sh build -f Makefile -f tools/blockrace.mk \
      -j"$BUILD_JOBS" build/blockrace-unit build/blockrace-db0-unit >"$TMPDIR/blockrace-build.log" 2>&1
  for target in blockrace-unit blockrace-db0-unit; do
    "${split_make[@]}" -f Makefile -f tools/blockrace.mk -q "build/$target" && : > "$RUN_DIR/unit-ready/$target"
  done
  return 0
}
job_multidb(){
  local prefix mode read_local atomic label booted=0 live_ok=0
  IFS=- read -r prefix mode read_local atomic <<< "$1"
  label="multidb ($mode, read-local $read_local, atomic $atomic)"
  row_begin "$label"
  # This existing row now includes fresh parked/load/BLPOP boots and their wake
  # controls before the historical busy + serial-order pair. No new ledger row.
  # splitout: split-mode rows boot the parked/no-wake arms built in the split tree.
  local arms=build arm_image=tomokv arms_ready=mdbqsbr-live-arms
  if [ "$mode" != 1s ]; then
    arms=build/split-units/build arm_image=tomokv-split arms_ready=mdbqsbr-live-arms-split
  fi
  if unit_ready "$arms_ready" && py tests/mdbqsbr_live.py \
      --binary "$CANDIDATE_BINARY" --parked-binary "$arms/mdbqsbr2-park/$arm_image" \
      --no-wake-binary "$arms/mdbqsbr2-no-wake/$arm_image" --mode "$mode" \
      --read-local "$read_local" --atomic "$atomic" --cores "$CORES" --port "$PORT" \
      --output "$TMPDIR/mdbqsbr-live" >"$TMPDIR/mdbqsbr-live.log" 2>&1; then live_ok=1; fi
  local boot_fn=boot
  [ "$mode" != 1s ] || boot_fn=boot_fused
  if "$boot_fn" "$CANDIDATE_BINARY" --atomic "$atomic" --read-local "$read_local" \
        --databases 16 --enable-debug-command yes --appendonly yes --appendfsync no --save '' && booted=1 &&
      py tests/multidb.py 127.0.0.1 "$PORT" --read-local "$read_local" --persistence \
        >"$TMPDIR/multidb.log" 2>&1 && [ "$live_ok" = 1 ]; then
    ok "$label"
  else
    bad "$label" "see $TMPDIR/mdbqsbr-live.log, $TMPDIR/multidb.log and $SRVLOG"
  fi
  row_begin "$label SWAPDB serial order"
  if [ "$booted" = 1 ] && py tests/multidb_serial.py 127.0.0.1 "$PORT" \
        --output "$TMPDIR/multidb-serial-epochs.json" >"$TMPDIR/multidb-serial.log" 2>&1; then
    ok "$label SWAPDB serial order"
  else
    bad "$label SWAPDB serial order" "see $TMPDIR/multidb-serial.log and $SRVLOG"
  fi
  stop
  row_begin "$label XREAD wake after SWAPDB"
  # Fresh map: the sole swap must leave logical DB 0 on physical namespace 1.
  if "$boot_fn" "$CANDIDATE_BINARY" --atomic "$atomic" --read-local "$read_local" \
        --databases 16 --save '' &&
      py tests/aclkeys_wake_state.py 127.0.0.1 "$PORT" \
        >"$TMPDIR/aclkeys-wake-state.log" 2>&1; then
    ok "$label XREAD wake after SWAPDB"
  else
    bad "$label XREAD wake after SWAPDB" "see $TMPDIR/aclkeys-wake-state.log and $SRVLOG"
  fi
  stop
}
unit_ready(){
  [ -f "$RUN_DIR/unit-ready/$1" ] || {
    echo "unit $1 did not build; see $RUN_DIR/jobs/production_units/build.log" >&2
    return 1
  }
}

job_dependencies(){
  # splitout: every job that waits for the release build also waits for tomokv-split, which
  # split/FLIP boots run (split_image); it builds in parallel with the release build.
  local listed
  listed=$(job_dependencies_base "$1")
  printf '%s\n' $listed
  # No command-substitution just to normalize these finite dependency names:
  # selection and initialization use this helper to construct the fixed graph.
  local dependency
  for dependency in $listed; do
    if [ "$dependency" = release ] && [ "$1" != split_release ]; then
      echo split_release
      break
    fi
  done
}
job_dependencies_base(){
  local dependency
  case "$1" in
    perfio_stream)
      # The fixed GET-after-XREADGROUP bounds (median < 3 ms, max < 12 ms) need the
      # same quiet boundary as atomic_ryow. Run after ordinary jobs, then allow atomic_batteries
      # (which already waits for every other family) to follow without a cycle.
      if [ "${GATE_PARTIAL:-0}" = 1 ]; then echo release; return; fi
      for dependency in "${JOB_NAMES[@]}"; do
        [ "$dependency" = perfio_stream ] || [ "$dependency" = atomic_batteries ] ||
          printf '%s\n' "$dependency"
      done
      return;;
    atomic_batteries)
      # A measured 3 ms scheduling pause alone flips atomic_ryow's unchanged 24-command
      # rate assertion. Preserve the entire boot/battery chain and every assertion, but
      # finish all other gate-owned correctness work before this performance check boots.
      # JOB_NAMES is complete before dispatch and no other family depends on this one.
      if [ "${GATE_PARTIAL:-0}" = 1 ]; then echo release; return; fi
      for dependency in "${JOB_NAMES[@]}"; do
        [ "$dependency" = atomic_batteries ] || printf '%s\n' "$dependency"
      done;;
    release|split_release|asan|rldbg|core_tsan_build|waits_tsan_build|racefix_tsan_build|tailgen_build|config_unit|filter_unit|ring_unit|storage_units|acl_metadata|cmd_metadata|abba_selftest|reorder_sync|witness_contracts) ;;
    flip_unit) echo production_units;; # ctlfix-unit links the shared release objects
    stallfix_units|core_units|flipfix_units|flipfix5_units|flipfix6_units|flipfix7_units|atomfix6_units) echo 'production_units core_tsan_build';;
    block11_units|block11_snapshot_units) echo 'production_units core_tsan_build';;
    snapstall11_units|snapstall11_drain_units) echo 'production_units core_tsan_build';;
    snapstall12_units) echo 'production_units core_tsan_build';;
    collapse11_units) echo 'production_units core_tsan_build';;
    hot8hang11_units) echo 'production_units core_tsan_build';;
    hang12_units) echo 'production_units core_tsan_build';;
    # These rows share the mdbqsbr ASAN/TSAN objects. Let their existing build
    # owners finish before another make can write the same output paths.
    rlrelax_units) echo production_units;;
    strictorder_units) echo 'production_units rlrelax_units';;
    rl12strictfix_units) echo strictorder_units;;
    rl12strictfix_negative) echo rl12strictfix_units;;
    rl12strictfix_live) echo release;;
    # The NC linker also consumes strictorder-release objects, which do not
    # exist after the ordinary release build on a clean checkout.
    rl12_broad|rl12_partial)
      if [ "${GATE_RL12_PREBUILT_UNITS:-0}" = 1 ] && [ "$GATE_PARTIAL" = 1 ]; then
        # Diagnostic only: each row requires make -q freshness, not file existence.
        echo release
      else echo 'release strictorder_units'; fi;;
    rl12_ack) echo 'release strictplumb_units';;
    rl12_observe) echo 'release';;
    rl12_multidb) echo 'release';;
    rl12_sensitivity) echo 'release';;
    rl12_identity) echo 'release';;
    rl12_migration) echo 'release';;
    rl12_flip) echo 'release';;
    strictorder-nc) echo strictplumb_units;;
    strict3gate_live|strict3mget_live|strict3live_liveness|strict3live-litmus-*) echo release;;
    strict3mget_units) echo strictplumb_units;;
    # The forced rows read the fixtures strictplumb_units builds (and the release fixture objects
    # the negative-control links reuse); the hold rows boot the candidate or their own builds.
    strict4gate_forced|strict4mk_forced|strict4fix_forced) echo strictplumb_units;;
    strict4mk_hold-*) echo release;;
    # strict5adopt: the forced row reads the owner fixtures strictplumb_units builds (its
    # negative-control trees are whole release fixture builds); the idle chain boots the candidate.
    strict5poll_forced) echo strictplumb_units;;
    strict5poll_idle_chain) echo release;;
    strictv_boot|strictv_identity|strictorder-control|strictorder-*) echo release;;
    rlorder_units) echo 'production_units core_tsan_build';;
    rlxshard_units) echo 'production_units core_tsan_build';;
    racefix_counters) echo racefix_tsan_build;;
    racefix_climon) echo production_units;;
    compat2) echo 'release production_units redis_tcl';;
    wave15_stream|wave15_flip_eof|wave15_idle|tls|blockfix_registry|slotless|blockfix2|blockrace) echo 'release production_units';;
    respresume-*) echo 'release production_units';;
    acceptbalance|acceptbalance_tsan) echo production_units;;
    acceptbalance_asan) echo asan;;
    wait_units) echo 'production_units waits_tsan_build';;
    debug-*|fused-*|txn_group_*|exec1s|txnorder_fifo|txnorder_chain|txnorder_index|txnorder_wound|txnorder2|txnorder_wake|txnorder-*|at412-owner|aof_frame|aoforder|moverfix) echo 'release production_units';;
    lbplanner_units|climonfix|persistfix_units|exbatch_units|wb_rule_units|wbland_units|splitlocal_units|atomic_units|netcmd_units|multidb-*|wb_policy|reorder_engagement|reorder_bounds|rob_portable) echo production_units;;
    tornhold-progress-*|tornhold-wait-*|tornhold-flip-*) echo 'release tornhold_units';;
    asan_batteries) echo asan;;
    zc) echo 'release asan';;
    rlcache) echo rldbg;;
    *) echo release;;
  esac
}
job_ready(){
  local dependency
  [[ ${JOB_DEPENDENCIES[$1]+known} ]] || {
    echo "gate dependency graph has no job: $1" >&2
    return 1
  }
  for dependency in ${JOB_DEPENDENCIES[$1]}; do
    [ -f "$RUN_DIR/jobs/$dependency/done" ] || return 1
  done
  return 0
}

# ---- 0. preflight: tools, oracle tree, intended ports ---------------------------------------
if [ "${GATE_PARTIAL:-0}" = 1 ]; then
  plan_jobs
  select_jobs || exit $?
  # Serverless subsets can omit release. Bind their existing candidate before
  # starting any worker; release-containing runs bind after their initial build.
  if [[ " ${JOB_NAMES[*]} " != *' release '* ]]; then
    candidate_identity_capture || {
      echo 'GATE PREFLIGHT: cannot capture candidate identity' >&2
      exit 2
    }
  fi
fi
MISSING=
for tool in g++ make python3 redis-cli memtier_benchmark ss taskset timeout awk setarch flock; do
  command -v "$tool" >/dev/null 2>&1 || MISSING="$MISSING $tool"
done
[ -z "$MISSING" ] || {
  echo "GATE PREFLIGHT: missing tools:$MISSING -- every row that needs them would fail for that reason alone"
  exit 2; }
ORACLE_MISSING=
for f in src/server.h src/acl.c src/commands.def; do
  [ -f "$REDIS74_ROOT/$f" ] || ORACLE_MISSING="$ORACLE_MISSING $f"
done
if [ "$TIER" = full ] && { [ "${GATE_PARTIAL:-0}" = 0 ] ||
    [[ " ${JOB_NAMES[*]} " == *' differ-'* || " ${JOB_NAMES[*]} " == *' globcase '* ]]; }; then
  for f in src/redis-server src/redis-cli; do
    [ -x "$REDIS74_ROOT/$f" ] || ORACLE_MISSING="$ORACLE_MISSING $f(executable)"
  done
fi
ORACLE_OK=1
if [ -n "$ORACLE_MISSING" ]; then
  ORACLE_OK=0
  echo "GATE PREFLIGHT: $REDIS74_ROOT is not a built vanilla Redis 7.4 checkout (missing:$ORACLE_MISSING)."
  echo "  Expected: symlink /tmp/claude-1000/redis74 -> <redis 7.4 source tree with src/ built>,"
  echo "  or export REDIS74_ROOT=/path/to/redis-7.4."
  if [ "$TIER" = full ] && { [ "${GATE_PARTIAL:-0}" = 0 ] ||
      [[ " ${JOB_NAMES[*]} " == *' differ-'* || " ${JOB_NAMES[*]} " == *' globcase '* ]]; }; then
    echo "  The full tier's differential and globcase rows cannot run against nothing; fix it and re-run."
    exit 2
  fi
  echo "  The 'generated Redis 7.4 ACL categories' row FAILS with this reason; every other row runs."
fi
for reserved_port in "${SLOT_PORTS[@]}"; do
  for reserved_offset in 0 1 2; do guard_port "$((reserved_port+reserved_offset))"; done
done

# ---- 1. builds (the static_asserts on sizeof(Op)/sizeof(Client) gate here) -------------------
start_workers
if [ "${GATE_PARTIAL:-0}" = 1 ]; then
  partial_gate
  exit $?
fi
# rootcore: seven directed rows collected before the quick-tier exit (DQ=DF=+7).
# EXPECT_QUICK / EXPECT_FULL are maintainer-owned.
for root in inbox eval segments notify functions waitaof misconf; do collect_job "rootcore-$root"; done
collect_job wave14_functions
for SF4_CASE in cap tracking blocked shutdown dirty; do collect_job "scriptfix4-$SF4_CASE"; done
collect_job release
collect_job split_release
collect_job splitout_boot
collect_job storefix5

collect_job asan
collect_job config_unit
collect_job source_identity
collect_job atomfix6_units
for atomfix6_mode in 1s 2s; do for atomfix6_rl in 0 1; do for atomfix6_db in 1 16; do
  [ "$atomfix6_mode" != 2s ] || [ "$atomfix6_rl" = 0 ] || continue
  collect_job "atomfix6-live-$atomfix6_mode-$atomfix6_rl-$atomfix6_db"
done; done; done
# mset8fix: five rows before the quick-tier exit (DQ=+5, DF=+5); EXPECT stays maintainer-owned.
for atomwake_mode in 2s 1s; do for atomwake_engine in uring epoll; do
  collect_job "atomwake-live-$atomwake_mode-$atomwake_engine"
done; done
collect_job atomwake_unit
# blockwake: four jobs x two rows (cancel, strand) before the quick-tier exit (DQ=+8, DF=+8).
for blockwake_mode in 2s 1s; do for blockwake_engine in uring epoll; do
  collect_job "blockwake-live-$blockwake_mode-$blockwake_engine"
done; done
# parkwake: 23 rows before the quick-tier exit (DQ=+23, DF=+23; see job_parkwake_live).
for parkwake_case in retry control epoch slotless watchdog; do
  for parkwake_mode in 2s 1s; do for parkwake_engine in uring epoll; do
    collect_job "parkwake-$parkwake_case-$parkwake_mode-$parkwake_engine"
  done; done
done
for parkwake_engine in uring epoll; do collect_job "parkwake-script-2s-$parkwake_engine"; done
collect_job parkwake_unit
collect_job flushfix3
collect_job flushfix3_units
collect_job flushfix2
collect_job flushfix2_units
# iofix rows are collected before the quick-tier exit; EXPECT remains owner-maintained.
# iofix3: restore WB4.1 before quick exit (DQ=+1, DF=+1).
collect_job passrot
collect_job iofix-deferred
collect_job iofix-hz
collect_job iofix-sleep
collect_job iofix-signal

collect_job flip_unit

collect_job filter_unit

collect_job ring_unit

# SV2: collect all seven shutdown rows before the quick-tier exit.
collect_job climonfix
for CM_MODE in 1s 2s; do for CM_ENGINE in uring epoll; do
  collect_job "climonfix4-$CM_MODE-$CM_ENGINE"
done; done
collect_job racefix_counters
collect_job racefix_climon
collect_job lbplanner_units

# EX1/EX3/EX6: three unit rows and two live rows, all before the quick exit.
# Mainline owns EXPECT constants and nullrefresh-ledger-labels.json (+5/+5).
collect_job exbatch_units
collect_job exbatch_live

collect_job persistfix_units
collect_job perfex_units
collect_job perfex_live
collect_job ntnew4_live
collect_job clientfix
# Five clientcompat rows before the quick-tier exit: DQ=DF=+5.
# EXPECT_QUICK / EXPECT_FULL remain maintainer-owned (999/1016 -> 1004/1021).
for CC_CASE in pause disconnect multi-tracking multi-controls enable-race; do
  collect_job "clientcompat-$CC_CASE"
done
# AT4.13: one row before the quick exit, DQ=+1 / DF=+1.
collect_job atomfix5_watch
# AT4.19: one row before the quick exit, DQ=+1 / DF=+1.
collect_job atomfix5_accounting
collect_job stallfix_cuts
collect_job stallfix_units
# block11: its two serverless rows are in JOB_NAMES for every tier; a complete run started them
# but collected neither. Collected here, before the quick exit: DQ=+2, DF=+2 (int4v inventory).
collect_job block11_units
collect_job block11_snapshot_units
# snapstall11: its two serverless rows are in JOB_NAMES for every tier (next to block11's); a
# complete run started them but collected neither. Collected here, before the quick exit:
# DQ=+2, DF=+2 (int6v inventory).
collect_job snapstall11_units
collect_job snapstall11_drain_units
# collapse11 and hot8hang11: one serverless row each, in JOB_NAMES for every tier (next to
# snapstall11's); a complete run started both but collected neither (block11's defect a third
# time). Collected here, before the quick exit: DQ=+2, DF=+2 (int9v inventory).
collect_job collapse11_units
collect_job hot8hang11_units
# hang12: one serverless row in JOB_NAMES for every tier (next to hot8hang11's), collected here,
# before the quick exit: DQ=+1, DF=+1.
collect_job hang12_units
# rlorder: one serverless row and eight live rows (one boot each), in JOB_NAMES for every tier and
# collected here, before the quick exit: DQ=+9, DF=+9.
# RLHASH collect sites are before the quick-tier exit: five units + 8 x 3 live = 29.
collect_job rlhash_units
for RH_ENGINE in uring epoll; do for RH_ATOMIC in 0 1; do for RH_REORDER in 0 1; do
  collect_job "rlhash-$RH_ENGINE-$RH_ATOMIC-$RH_REORDER"
done; done; done
collect_job rlrelax_units
for RK_ENGINE in uring epoll; do for RK_ATOMIC in 0 1; do for RK_REORDER in 0 1; do
  collect_job "rlrelax-$RK_ENGINE-$RK_ATOMIC-$RK_REORDER"
done; done; done
# Strict-order: 23 aggregate rows at this line BEFORE the quick-tier exit.
collect_job strictorder_units
# strictv1: +3 quick/+3 full at these collection lines BEFORE the quick exit.
collect_job strictv_boot
collect_job strictv_identity
collect_job strictv_plumbing
collect_job strictplumb_units
collect_job strictplumb_live
collect_job strict3gate_live
collect_job strict3mget_units
collect_job strict3mget_live
# strict3live: +9 quick / +9 full, counted here BEFORE the quick-tier exit.
collect_job strict3live_liveness
for SL_RL in 0 1; do for SL_RO in 0 1; do for SL_NET in uring epoll; do
  collect_job "strict3live-litmus-rl$SL_RL-ro$SL_RO-$SL_NET"
done; done; done
# strict4val: +6 quick / +6 full, counted here BEFORE the quick-tier exit.
collect_job strict4gate_forced
collect_job strict4mk_forced
collect_job strict4fix_forced
for S4_FLAVOR in release asan tsan; do collect_job "strict4mk_hold-$S4_FLAVOR"; done
# strict5adopt: +2 quick / +2 full, counted here BEFORE the quick-tier exit.
collect_job strict5poll_forced
collect_job strict5poll_idle_chain
# +3 quick / +3 full, counted here BEFORE the quick-tier exit.
collect_job rl12strictfix_units
collect_job rl12strictfix_negative
collect_job rl12strictfix_live
collect_job rl12_ack
collect_job rl12_flip
collect_job rl12_migration
collect_job rl12_identity
collect_job rl12_sensitivity
collect_job rl12_partial
collect_job rl12_multidb
collect_job rl12_observe
collect_job rl12_broad
collect_job rl12_torn_shapes
collect_job strictorder-control
collect_job strictorder-nc
for SO_MODE in 1s 2s; do for SO_RL in 0 1; do for SO_RO in 0 1; do
  [ "$SO_MODE" = 1s ] || { [ "$SO_RL" = 0 ] && [ "$SO_RO" = 0 ]; } || continue
  for SO_AT in 0 1; do for SO_NET in uring epoll; do
    collect_job "strictorder-$SO_MODE-rl$SO_RL-ro$SO_RO-at$SO_AT-$SO_NET"
  done; done
 done; done; done
collect_job rlorder_units
for RO_ENGINE in uring epoll; do for RO_ATOMIC in 0 1; do for RO_REORDER in 0 1; do
  collect_job "rlorder-$RO_ENGINE-$RO_ATOMIC-$RO_REORDER"
done; done; done
# rlxshard: one serverless row in JOB_NAMES for every tier (next to rlorder's), collected here,
# before the quick exit: DQ=+1, DF=+1.
collect_job rlxshard_units
collect_job core_units
# flipfix: two serverless sanitizer rows before the quick exit (+2 quick / +2 full).
collect_job flipfix_units
# flipfix5: two serverless rows before the quick exit (+2 quick / +2 full); EXPECT is owner-owned.
collect_job flipfix5_units
# flipfix6: two serverless rows BEFORE quick exit; EXPECT is owner-owned.
collect_job flipfix6_units
# flipfix7: one serverless row before quick exit; EXPECT remains owner-owned.
collect_job flipfix7_units

collect_job wb_rule_units

# wbland: two rows before the quick exit; maintainer-owned EXPECT counts +2/+2.
collect_job wbland_units

# gaterows5: three native/harness rows plus two four-leg live jobs = 11 rows.
# Protofix owns the four inline_quoted legs. Placement remains non-gate.
# All collection lines are above the quick exit; EXPECT stays maintainer-owned.
collect_job witness_contracts
collect_job reorder_bounds
collect_job rob_portable
collect_job inline_quoted
collect_job slotless
collect_job wb_mixed
# Earlier gaterows: eight independent rows; feature product unchanged.
collect_job reorder_sync
collect_job reorder_engagement
collect_job reorder_identity
collect_job wb_policy
for MODE in 1s 2s; do collect_job "lb-stationary-$MODE"; done
for MODE in 1s 2s; do collect_job "netio-$MODE"; done
collect_job perfio_stream

# WB4/IO5 and IO1: one new row before the quick exit; EXPECT counts stay maintainer-owned.
collect_job splitlocal_units

collect_job storage_units

collect_job atomic_units
collect_job aclkeys_wake
collect_job list_namespace

collect_job netcmd_units

# NET1 contributes one serverless row above plus four live rows here: +5 quick / +5 full.
# EXPECT_QUICK / EXPECT_FULL remain maintainer-owned.
collect_job netcap
# netfix NT4.6/11/8/7/19: five literal rows here, before quick exit.
# DQ +5 / DF +5: proposed counts 690 / 707; constants remain maintainer-owned.
collect_job netfix_query_stats
collect_job netfix_unix
collect_job netfix_config
# cfgfix: one row before the quick exit, DQ=+1 / DF=+1. EXPECT is maintainer-owned.
collect_job cfgfix
# cfgfix2: collected before the quick-tier exit; EXPECT remains maintainer-owned.
collect_job cfgfix2-file
collect_job cfgfix2-acl
collect_job cfgfix2-latency
collect_job cfgfix2-auth
collect_job cfgfix2-shutdown
collect_job cfgfix2-maxmemory
collect_job netfix_tls
collect_job netfix_idle_buffers
# Round-5 S1: five rows BEFORE the quick-tier exit; DQ=DF=+5.
for CASE in tls-watch exclusive fds tls-idle boot; do collect_job "netfix2-$CASE"; done

# respcompat: +1 quick / +1 full, counted here before the quick-tier exit.
# EXPECT counts and ledger fixtures are maintained by the owner.
collect_job respcompat
collect_job crlffix
collect_job ntfix_input
# NT4.2: DQ=+12, DF=+12 (lane base 625/642 -> 637/654; the wave3 total is stated above EXPECT_QUICK).
# Counted by this collection site, before the quick-tier exit below.
for RESP_CASE in fragment cpu neighbour; do for RESP_MODE in 1s 2s; do
  for RESP_ENGINE in epoll uring; do collect_job "respresume-$RESP_CASE-$RESP_MODE-$RESP_ENGINE"; done
done; done

collect_job acl_metadata

# ---- 2. boot matrix: deleted flags stay dead; live grammar boots ------------------------------
collect_job boot_grammar
collect_job dbdefault

collect_job cmd_metadata

# ---- 3. correctness: smoke + torture + RYOW on the release build ------------------------------
collect_job wait_units

collect_job readonly

collect_job release_batteries

# Sixteen boots, two rows each, collected BEFORE the quick exit: DQ=DF=+32.
# EXPECT and the label fixture remain maintainer-owned.
for TR_SHAPE in 2s-0 1s-0 1s-1; do for TR_ENGINE in uring epoll; do
  for TR_ATOMIC in 0 1; do
    collect_job "tornread-$TR_SHAPE-$TR_ENGINE-$TR_ATOMIC"
    collect_job "tornhold-$TR_SHAPE-$TR_ENGINE-$TR_ATOMIC"
  done
 done; done
# tornhold: +32 GET/MGET rows above, +1 directed row and +10 liveness rows here.
# All collection sites precede the quick exit: DQ=DF=+43 beyond tornread.
collect_job tornhold_units
for TH_MODE in 1s 2s; do for TH_ENGINE in uring epoll; do
  collect_job "tornhold-progress-$TH_MODE-$TH_ENGINE"
  collect_job "tornhold-wait-$TH_MODE-$TH_ENGINE"
done; done
for TH_ENGINE in uring epoll; do collect_job "tornhold-flip-2s-$TH_ENGINE"; done
collect_job atomic_batteries
collect_job moverfix
# hexpread: eight independently scored rows before the quick exit (DQ +8 / DF +8).
# EXPECT_QUICK / EXPECT_FULL remain maintainer-owned.
collect_job hexpread
# Three compat2 rows, collected before the quick-tier exit: DQ=+3, DF=+3.
for MF_MODE in 1s 2s; do for MF_ENGINE in uring epoll; do
  collect_job "multifix-$MF_MODE-$MF_ENGINE"
done; done
collect_job compat2
collect_job bugs5
# Six oracle regressions before the quick exit: DQ=+6, DF=+6. EXPECT is owner-owned.
collect_job compat3
# streamfix rows are counted here, before the quick-tier exit.
collect_job streamfix
# blockfix: counted here before the quick exit; EXPECT remains owner-maintained.
collect_job blockfix_registry
collect_job blockfix_mkstream
collect_job blockfix_structure
# Five aggregate rows, at this line BEFORE the quick-tier exit: DQ=DF=+5.
# EXPECT_QUICK / EXPECT_FULL remain maintainer-owned.
collect_job blockfix4
collect_job blockfix2
# blockrace: two completion-race rows before the quick exit; DQ=DF=+2, EXPECT maintainer-owned.
collect_job blockrace
collect_job dispatch_arity
collect_job dispatch_errors
collect_job dispatch_children
collect_job acl_subcommands
collect_job router_uniform
# datafix2 rows are before the quick exit; EXPECT stays maintainer-owned.
collect_job datafix2_notouch
collect_job datafix2_encoding
collect_job datafix2_subkeys
collect_job datafix2_watch
collect_job datafix2_idle

# Whole split boots run independently; their internal battery sequence remains unchanged.
for AT in 0 1; do collect_job "feature-split-$AT"; done

for AT in 0 1; do collect_job "fused-$AT"; done
collect_job txn_group_fused

# Whole armed boots run independently; collect their rows in the original atomic-mode order.
for AT in 0 1; do collect_job "feature-armed-$AT"; done

# ---- eviction accounting on both read paths: owner-served (split) and lane-served (fused+armed) --
# tests/evict_battery.py needs one FRESH boot per section (it sets maxmemory itself and has no
# FLUSHALL). lfu proves OBJECT FREQ rises for ordinary reads and stays put for CLIENT NO-TOUCH
# reads, plus LFU hot-set survival and exact LRU touch/accounting checks under pressure;
# lruclock ages all cohorts across one fixed 256 s
# production bucket (a bounded wait of up to 260 s per boot) before testing the read paths.
# On the armed boot both sections also assert the reads they measure were LANE-served -- a key
# kept hot only by lane reads was never touched before ExLoopT::note_local_read_access and so was
# evicted FIRST, which is the inverse of the policy the boot asked for.
for AT in 0 1; do
  for EVSEC in lfu lruclock; do
    collect_job "evict-$EVSEC-split-$AT"
    collect_job "evict-$EVSEC-armed-$AT"
  done
done
# evict11: capacity under maxmemory and the string layout it needs, seven rows (DQ=+7, DF=+7;
# EXPECT and the label fixture stay with the maintainer).
for EVCAP in split fused armed fused64 paths bootload enable; do collect_job "evictcap-$EVCAP"; done

collect_job bplus
collect_job rlfix3_zc
# Five rows above the quick-tier exit: DQ=+5, DF=+5; EXPECT is owner-owned.
collect_job infofix_latency
for CASE in missing docs loadaof; do collect_job "infofix_compat-$CASE"; done
# rootcompat directed rows, before quick exit; EXPECT remains maintainer-owned.
collect_job rootcompat
collect_job rlfix3_info
# RL5.7: three ordering witnesses x both modes, above the quick exit: DQ=+6, DF=+6.
collect_job rlfix5-monotonic
collect_job rlfix5-yes-no
collect_job rlfix5-no-yes

collect_job acl_recheck
collect_job aclfix

collect_job sort
collect_job datafix1_geo
# Six S1 witnesses collected before the quick exit: DQ=DF=+6; owner changes EXPECT.
for case in geo scores hll lcs channels xsetid; do collect_job "cmdfix2-$case"; done
collect_job datafix1_spop
collect_job datafix1_lists
collect_job datafix1_locale
collect_job datafix1_bitfield
collect_job datafix1_randscan
collect_job datafix1_hexpire

# txnfix4: five directed rows before the quick-tier exit (DQ=+5, DF=+5); EXPECT is owner-owned.
for ITEM in oom watch crash hash placement; do collect_job "txnfix4-$ITEM"; done
for AT in 0 1; do collect_job "debug-$AT"; done
collect_job txn_group_split
collect_job execfair
collect_job exec1s
collect_job txnorder_fifo
collect_job txnorder_fifo_live
collect_job txnorder_chain
collect_job txnorder_index
collect_job txnorder_wound
collect_job txnorder2
collect_job txnorder_wake
for TM in fused split; do for AT in 0 1; do collect_job "txnorder-$TM-$AT"; done; done
for TM in fused split; do for AT in 0 1; do collect_job "onewave11-$TM-$AT"; done; done

collect_job script_bounds
collect_job scriptfix
collect_job scriptfix2
# Four S1 rows before the quick-tier exit; EXPECT and fixture are maintainer-owned.
collect_job s1pair
collect_job lualibs
for AT412_CASE in T1 T2 T3 T4 T5 T6 T7 T8 T9 T10 T11a T11b T12 T13 T14 T15 T16 owner; do collect_job "at412-$AT412_CASE"; done

collect_job efficiency

collect_job dump_restore
collect_job persistfmt
collect_job persistfmt_aof_error

collect_job auth
collect_job authfix
collect_job serverfix_lines
collect_job serverfix_scalar
collect_job latencyfix_grammar
collect_job latencyfix_shape
collect_job latencyfix_off
collect_job wave8b_off
collect_job serverfix_config
collect_job serverfix_hello
collect_job serverfix_waitaof
collect_job serverfix_hll
collect_job serverfix_slowlog
collect_job serverfix_acllog

collect_job persistfix2_lastsave
collect_job persistfix2_shutdown
collect_job persistfix2_commands
collect_job persistfix2_errors
for NET_IO in epoll uring; do collect_job "snapshot-$NET_IO"; done
# snapfix: three rows before the quick exit (DQ=+3, DF=+3); EXPECT stays maintainer-owned.
collect_job wave15_stream
collect_job wave15_rebind
collect_job wave15_idle
collect_job wave15_flip_eof
collect_job wave15_errorstats
collect_job wave15_aof_participants
collect_job wave15_aof_large
collect_job snapfix_shutdown
for TM in 1s 2s; do for DB in 1 16; do collect_job "exit11-$TM-$DB"; done; done
collect_job snapfix_bgsave_script
collect_job snapfix_bgsave_exec
# snapfix2: one independent RSS row before the quick exit, DQ=+1 / DF=+1.
collect_job snapfix2_tables
# frontrun11: three rows before the quick exit, DQ=+3 / DF=+3; EXPECT stays maintainer-owned.
collect_job frontrun11_f1
collect_job frontrun11_f2
collect_job frontrun11_a4

collect_job notify
# pubtrackfix: DQ=DF=+4 here, before quick exit; EXPECT remains owner-owned.
collect_job pubtrackfix
# maxmemrace: DQ=DF=+1 here, before quick exit; EXPECT remains owner-owned.
collect_job maxmemrace
# trackfix CC4.4: one row before the quick exit; EXPECT remains maintainer-owned.
collect_job trackfix_order
collect_job trackfix_accounting
# notifycompat: one row per item here, before the quick exit; EXPECT is maintainer-owned.
collect_job notifycompat
collect_job tracking_redirect
collect_job trackorder
collect_job notify_order
collect_job notify_aof

collect_job flip
collect_job fliplisten

collect_job flipctl
collect_job flip_saturated
# flipfix5: one live directed row before the quick exit (DQ=+1, DF=+1); EXPECT is owner-owned.
collect_job flipfix5
# flipfix6: one live row BEFORE quick exit; total DQ=+3, DF=+3.
collect_job flipfix6
# flipfix7: three fresh-boot live rows before quick exit; total DQ=DF=+4.
collect_job flipfix7_output
collect_job flipfix7_blocked
collect_job flipfix7_tls

collect_job atomic_floor

for NET_IO in epoll uring; do collect_job "aof-$NET_IO"; done
for NET_IO in epoll uring; do collect_job "aofblock-$NET_IO"; done

collect_job aof_frame

collect_job aoforder

collect_job tls

# iowake: four wake-audit witness rows (F5, F4, F9, F13), collected before the quick exit:
# DQ=+4, DF=+4. EXPECT_QUICK/EXPECT_FULL remain maintainer-owned.
for IOWAKE_CASE in tls aof bgsave loadaof; do collect_job "iowake-$IOWAKE_CASE"; done

# 1.1.1: accept-balance rows (23), before the quick exit: DQ=+23, DF=+23.
collect_job acceptbalance
for AB_MODE in 1s 2s; do for AB_ENGINE in uring epoll; do
  collect_job "acceptbalance-spread-$AB_MODE-$AB_ENGINE"
  collect_job "acceptbalance-controllers-$AB_MODE-$AB_ENGINE"
done; done
for AB_ENGINE in uring epoll; do
  collect_job "acceptbalance-flip-2s-$AB_ENGINE"
  collect_job "acceptbalance-busy-1s-$AB_ENGINE"
  collect_job "acceptbalance-slotless-2s-$AB_ENGINE"
done
collect_job acceptbalance_asan
collect_job acceptbalance_tsan

# ---- A. mandatory feature matrix (23 rows, BEFORE the quick-tier exit) -----------------------
# No inherited feature defaults: feature_gate.py sets --thread-mode {1s,2s}, --read-local {0,1},
# --client-lb {0,1}, --reorder {0,1}, --flip-auto {0,1} in the supported 20-cell product, and explicitly
# sets both values of --atomic, --key-lb, --client-lb across it. The last three rows exercise
# --shards {-1,1,16,256}, --ratio, --place, --shard-home (including empty owners), and --no-pin.
# The eight fused + flip-auto=1 cells must refuse the exact documented unsupported combination;
# all other cells must boot and fire their mechanisms. These existing refusal checks remain
# mandatory: accepting the combination or refusing for another reason is a failure. The Python
# inventory assertion refuses a missing value/product entry. See docs/gates.md.
for FM in 1s 2s; do
  for FR in 0 1; do for FC in 0 1; do for FQ in 0 1; do for FF in 0 1; do
    [ "$FM" != 2s ] || { [ "$FR" = 0 ] && [ "$FQ" = 0 ]; } || continue
    FEATURE_CELL=$FM-$FR-$FC-$FQ-$FF
    collect_job "feature-cell-$FEATURE_CELL"
  done; done; done; done
done
for FEATURE_CELL in split-home-min fused-home-max-nopin split-shards-auto; do
  collect_job "feature-cell-$FEATURE_CELL"
done

collect_job abba_selftest

# Eight multidb jobs, two rows each, all before the quick-tier exit. The differential generator
# joins the two existing full-tier matrix rows and does not add public ledger rows.
for MD_MODE in 1s 2s; do
  for MD_RL in 0 1; do for MD_AT in 0 1; do
    [ "$MD_MODE" != 2s ] || [ "$MD_RL" = 0 ] || continue
    collect_job "multidb-$MD_MODE-$MD_RL-$MD_AT"
  done; done
done

# One correctness row, before the quick exit. The open-loop driver needs 16 load
# cores; use the tail cell's complete placement only after every slot has stopped.
# Its build is already done. Budget: ~90 s including the 2M + 16 GiB population.
join_workers
CORES=$PERF_SERVER_CORES; LOAD_CORES=$PERF_LOAD_CORES
export GATE_CORES="$CORES" GATE_LOAD_CORES="$LOAD_CORES"
taskset -pc "$LOAD_CORES" "$BASHPID" >/dev/null
row_begin "tailgen client-lb outstanding bound"
if [ -f "$RUN_DIR/unit-ready/tailgen" ] &&
    boot_fused "$CANDIDATE_BINARY" --shards 256 --atomic 1 --client-lb 1 &&
    py tests/tailgen_stall.py --port "$PORT" --cores "$LOAD_CORES" \
        --output "$TMPDIR/tailgen-stall" >"$TMPDIR/gate-tailgen-stall.txt" 2>&1; then
  ok "tailgen client-lb outstanding bound"
else
  bad "tailgen client-lb outstanding bound" "see $TMPDIR/gate-tailgen-stall.txt and $RUN_DIR/jobs/tailgen_build/build.log"
fi
stop
set_slot 0

# gatefix23: +1 quick/full row; candidate and link-input identities must survive all jobs.
if [ "$TIER" = quick ]; then
  join_workers
  candidate_identity
  phase end
  program_state "$EXPECT_QUICK"
  echo; echo "GATE(quick): $PASS ok, $FAIL FAIL (wall $((SECONDS-GATE_STARTED))s)"; [ $FAIL -eq 0 ] || exit 1; exit 0
fi

# ---- B. mandatory headline performance: ABBA vs the LAST PUSHED BINARY ------------------------
# Replaces the stored-reference tier that stood here. A stored rate goes stale the moment the
# kernel, compiler, microcode or machine changes, and this tree's reference file was pinned to a
# kernel that no longer runs -- which made every verdict it produced provisional and left the tier
# permanently UNARMED, i.e. a guaranteed red row carrying no information. The reference is now the
# last pushed build itself, measured in THIS session on THIS box, interleaved A/B/B/A, with the
# failure threshold derived from the reference's own observed spread rather than a fixed
# percentage. A missing reference is a loud SKIP that still cannot exit green.
# Rationale and the full contract: the module docstring in tests/abbagate.py.
# Reserve this canonical row position; measurement starts only after the correctness barrier.
ABBA_PREFIX_ROWS=$(wc -l < "$LEDGER")

collect_job asan_batteries

collect_job replyoff

collect_job zc

collect_job rldbg

collect_job rlcache

# ---- 4c. full tier: byte-exact differential matrix against pinned vanilla Redis 7.4 ----------
# The four atomic-mode lifetimes and mode-equivalence job use independent slots. Each lifetime
# retains its entire ordered suite/seed chain and repeats; this fold still emits one original row.
collect_job differ-split

# ---- 4c-bis. the same matrix in the ARMED-FUSED geometry ---------------------------------------
# The row above boots the target split, with the read-local lane disarmed, which is the shape the
# gate has always used -- and which structurally cannot reach the fused read-local parse and
# resolve arms at all. A defect that needs `--thread-mode fused --read-local 1` is therefore
# invisible to it, which is how a wire-visible MSETNX/EXEC divergence sat on shipped code (the
# lane that found it had to run the matrix by hand in this geometry). This row boots the same
# binary the other way and runs the same matrix; differ_gate.sh's own non-vacuity check refuses to
# report a pass unless read_local_hits actually advanced, so an accidentally-disarmed boot is a
# FAIL rather than a quiet green.
collect_job differ-armed

collect_job globcase

# Every worker has reaped its servers before this barrier returns. No build, correctness
# driver, or background server can overlap ABBA. Its row is spliced into its historical position.
join_workers
phase abba-begin
ABBA_LEDGER=$LEDGER
ABBA_TIMINGS=$TIMINGS
ABBA_PENDING=1
LEDGER="$RUN_DIR/abba.ledger"; TIMINGS="$RUN_DIR/abba.timings"; : > "$LEDGER"; : > "$TIMINGS"
ROW_T=$(date +%s.%N)
quiet_wait
# Resolve the actual parser's output option, including caller-supplied abbreviations/paths.
# Recording one explicit destination makes the receipt consume this run's result, never a glob
# that could select another lane's or a previous run's results.json.
ABBA_OUTPUT=$(python3 - "$RUN_DIR/abba" "${ABBA_ARGS[@]}" <<'PY'
from pathlib import Path
import sys
default = Path(sys.argv.pop(1))
sys.path.insert(0, 'tests')
from abbagate import parse_args
print((parse_args().output or default).resolve())
PY
) || exit 2
# Bash defers a TERM trap while waiting for a foreground external command. An explicit wait on
# our tracked background child is interruptible, so stopping the gate reaches ABBA's cleanup.
ABBA_HISTORY_CONTEXT=$(python3 tests/gate_history.py abba-context -- "${ABBA_ARGS[@]}") || exit 2
row_begin "headline ABBA vs last pushed binary" "$ABBA_HISTORY_CONTEXT"
# The watchdog still tears down the measurement; its timeout must not score or exit the gate.
trap 'ROW_EXPIRED=1' USR1
# Keep the original headline result at ABBA_OUTPUT for its unchanged receipt.
# The epoll pass writes ABBA_OUTPUT-epoll; combined exit status requires both.
# This extends measurements only: no scored correctness row or label is added.
python3 tests/gateprod.py --run "${ABBA_ARGS[@]}" --output "$ABBA_OUTPUT" &
ABBA_PID=$!
wait "$ABBA_PID"
ABBA_RC=$?
# The headline reports measurements and emits ZERO scored correctness rows.
# Iteration uses correctness for its tally. A full/push/release receipt remains
# stronger: complete correctness evidence AND trusted full comparison rc=0.
# Null collection's PARTIAL/rc=3 is never successful comparison certification.
case "$ABBA_RC" in
  0) say "headline ABBA" "measured; resolving comparison complete (reporting only, not gating)";;
  3) say "headline ABBA" "UNRESOLVED/PARTIAL/SKIP; no full PASS evidence (reporting only, not gating)";;
  *) say "headline ABBA" "measured; see per-cell numbers above and results.json (reporting only, not gating)";;
esac
python3 tests/gate_receipt.py resolution-summary "$ABBA_OUTPUT/results.json" || :

row_finish
ABBA_CLEANUP_RC=${ROW_MONITOR_FAILED:-0}
if [ "$ABBA_CLEANUP_RC" = 0 ]; then
  # An expiry can interrupt the first wait. The watchdog has now finished bounded teardown.
  wait "$ABBA_PID" 2>/dev/null || :
  ABBA_PID=0
fi
if [ "$ROW_EXPIRED" = 1 ]; then
  ABBA_RC=124
  say "headline ABBA" "FAIL-reporting-only (TIMEOUT ${ROW_TIMEOUT}s; $ROW_BASIS)"
fi
ROW_ID=; ROW_EXPIRED=0
trap - USR1
phase abba-end
publish_abba || {
  [ "$ABBA_RC" != 0 ] || ABBA_RC=1
  say "headline ABBA" "FAIL-reporting-only (incomplete publication; rc=$ABBA_RC)"
  # Do not retry this reporting failure in cleanup and prevent owned-child teardown.
  ABBA_PENDING=0
}
ROW_T=$(date +%s.%N)

# ---- 5. full tier: NIC regression cells vs pinned refs ----------------------------------------
NIC_CHECKED=0
NIC_CLI_BIN=; NIC_NOT_RUN=
# An explicit override is authoritative: a typo must not silently select another client.
if [ "${GATE_NIC_CLI+x}" = x ]; then
  NIC_CLI_BIN=$GATE_NIC_CLI
elif [ -f /usr/bin/redis-cli ] && [ -x /usr/bin/redis-cli ]; then
  NIC_CLI_BIN=/usr/bin/redis-cli
elif [ -f "$REDIS74_ROOT/src/redis-cli" ] && [ -x "$REDIS74_ROOT/src/redis-cli" ]; then
  NIC_CLI_BIN=$REDIS74_ROOT/src/redis-cli
fi
if [ ! -f tests/niclib.sh ]; then
  NIC_NOT_RUN='missing tests/niclib.sh'
elif [ ! -f "$NIC_CLI_BIN" ] || [ ! -x "$NIC_CLI_BIN" ]; then
  if [ "${GATE_NIC_CLI+x}" = x ]; then
    NIC_NOT_RUN="GATE_NIC_CLI is not an executable file: ${GATE_NIC_CLI:-<empty>}"
  else
    NIC_NOT_RUN='no NIC client binary; set GATE_NIC_CLI'
  fi
elif [ ! -f tests/gate_refs.txt ]; then
  NIC_NOT_RUN='missing tests/gate_refs.txt'
fi
if [ -z "$NIC_NOT_RUN" ]; then
  # The refs are only comparable on the kernel they were measured on (the 2026-09-02 kernel
  # change shifted race geometry box-wide). A mismatch is a WARN, never a re-pin: re-pinning is
  # an owner action on the box, and the WARN is what says the -3% verdict below is provisional.
  REF_KERNEL=$(sed -n 's/^# *kernel: *//p' tests/gate_refs.txt | head -1)
  if [ -n "$REF_KERNEL" ] && [ "$REF_KERNEL" != "$(uname -r)" ]; then
    say "NIC refs kernel pin" \
        "WARN (refs pinned on '$REF_KERNEL', running $(uname -r): re-pin on the box before trusting a -3% verdict)"
  fi
  row_begin "NIC regression cells (all within -3%)"
  ( set -u
    # All process ownership/teardown is defined in the tracked helper below.
    . tests/niclib.sh
    NIC_PORT=$PORT; BL_LOGDIR=$(mktemp -d)
    nic_gate_cleanup(){
      local rc=$?
      trap - EXIT INT TERM
      # run_cell's command substitution can leave its namespace server reparented.
      # Its private PID/start record retains ownership after that ancestry is gone;
      # ordinary completion and cancellation must both consume that record.
      nic_kill_srv "$NIC_PORT" || rc=1
      exit "$rc"
    }
    trap nic_gate_cleanup EXIT
    trap 'exit 130' INT TERM
    nic_assert_link || exit 9
    # These stored-reference cells keep their original thread, ratio, shard and load geometry.
    # Reuse the pinned CPU IDs when allowed; otherwise remap the same physical CPU counts into
    # the phase's pools. Explicit SMT remains unused here because adding it would change those
    # pinned geometries. Validate EVERY cell before booting any: a smaller budget must not run a
    # partial reference matrix or escape its allocation to reach the 32-server/64-load cell.
    python3 - "$PERF_SERVER_CORES" "$PERF_LOAD_CORES" tests/gate_refs.txt \
        > "$BL_LOGDIR/refs.tsv" <<'PY' || exit 1
import sys
from pathlib import Path
sys.path.insert(0, 'tests')
from gateplan import cpu_string, parse_cpu_range, validate_axes

try:
    pools = validate_axes(sys.argv[1], '', sys.argv[2], '')
    rows = []
    for lineno, line in enumerate(Path(sys.argv[3]).read_text().splitlines(), 1):
        if not line.strip() or line.lstrip().startswith('#'):
            continue
        fields = line.split()
        if len(fields) != 10:
            raise ValueError(f'{sys.argv[3]}:{lineno}: expected ten reference fields')
        for field, axis in ((1, 'server_cores'), (5, 'load_cores')):
            pinned = parse_cpu_range(fields[field])
            allowed = pools[axis]
            if len(allowed) < len(pinned):
                raise ValueError(f'{fields[0]} needs {len(pinned)} {axis.replace("_", " ")} '
                                 f'but the supplied measurement pool has {len(allowed)}; '
                                 'the reference geometry cannot fit this budget')
            chosen = pinned if set(pinned).issubset(allowed) else allowed[:len(pinned)]
            if chosen != pinned:
                print(f'  NIC {fields[0]} {axis}: {cpu_string(pinned)} -> {cpu_string(chosen)}; '
                      'WARN stored reference is provisional after CPU remapping '
                      '(LLC/IRQ locality may differ; no reference was re-pinned)', file=sys.stderr)
            fields[field] = cpu_string(chosen)
        rows.append('\t'.join(fields))
    if not rows:
        raise ValueError('NIC reference matrix contains no cells')
    print('\n'.join(rows))
except (ValueError, OSError) as exc:
    print(f'  NIC resource preflight FAIL: {exc}', file=sys.stderr)
    sys.exit(1)
PY
    nic_tune >/dev/null 2>&1 || true
    CPP="$CANDIDATE_BINARY"; KMAX=2000000
    run_cell(){ # name cores ratio shards pipe lg t conns ratio_rw
      nic_kill_srv $NIC_PORT || return 1
      # --protected-mode no: protected mode (vanilla-compat: no bind check) denies non-local
      # peers when no password is set — which is every NIC cell.
      NIC_SRV_CORES=$2 nic_boot "gate_$1" "$CPP" --databases 1 --port $NIC_PORT --bind $NIC_SRV_IP --thread-mode fused --shards $4 --protected-mode no || return 1
      NIC_TO=1200 NIC_LG_CORES=$6 nic_memtier -t 16 -c 4 --pipeline=32 --ratio=1:0 --key-pattern=P:P \
          --key-minimum=1 --key-maximum=$KMAX -n allkeys -d 64 >/dev/null 2>&1
      local f=$BL_LOGDIR/g_$1.log
      NIC_TO=90 NIC_LG_CORES=$6 nic_memtier -t $7 -c $(( $8 / $7 )) --pipeline=$5 --ratio=$9 \
          --key-pattern=R:R --key-minimum=1 --key-maximum=$KMAX --test-time=15 -d 64 \
          --distinct-client-seed > "$f" 2>&1
      tr '\r' '\n' < "$f" | grep -E '^Totals' | tail -1 | awk '{print $2}'
    }
    RC=0
    while read -r name cores ratio shards pipe lg t conns rw ref; do
      case "$name" in \#*|"") continue;; esac
      if ! got=$(run_cell "$name" "$cores" "$ratio" "$shards" "$pipe" "$lg" "$t" "$conns" "$rw"); then
        printf '  regression %-28s teardown/boot/cell FAIL\n' "$name"
        RC=1
        continue
      fi
      python3 - "$name" "$got" "$ref" <<'PY' || RC=1
import sys
name, got, ref = sys.argv[1], float(sys.argv[2] or 0), float(sys.argv[3])
d = (got - ref) / ref * 100
status = "ok" if d >= -3.0 else "FAIL"
print(f"  regression {name:<28} {got/1e6:.2f}M vs ref {ref/1e6:.2f}M ({d:+.1f}%)  {status}")
sys.exit(0 if d >= -3.0 else 1)
PY
    done < "$BL_LOGDIR/refs.tsv"
    exit $RC
  )
  case $? in
    0) NIC_CHECKED=1; ok "NIC regression cells (all within -3%)";;
    9) row_unwatch; ROW_ID=; say "NIC regression cells" "NOT RUN (NIC link check failed; see LINK-FAIL above)";;
    *) NIC_CHECKED=1; bad "NIC regression cells";;
  esac
else
  say "NIC regression cells" "NOT RUN ($NIC_NOT_RUN)"
fi

candidate_identity
phase end
program_state "$((EXPECT_FULL+NIC_CHECKED))"
GATE_CLEANUP_RC=$ABBA_CLEANUP_RC
cleanup || GATE_CLEANUP_RC=$?
RECEIPT_RC=0
if [ "$RECEIPT_REQUIRED" = 1 ]; then
  # All correctness, ABBA, optional NIC work and owned-child cleanup precede completion. The
  # receipt is an additional certification condition, not a counted row or a weakened EXPECT.
  RECEIPT_COORDINATOR_ARGS=()
  [ -z "$RECEIPT_START" ] || RECEIPT_COORDINATOR_ARGS+=(--start "$RECEIPT_START")
  python3 tests/gate_receipt.py coordinator "${RECEIPT_COORDINATOR_ARGS[@]}" \
      --run-id "$ROW_RUN_ID" --tier "$GATE_PURPOSE" --passed "$PASS" --failed "$FAIL" \
      --abba-rc "$ABBA_RC" --cleanup-rc "$GATE_CLEANUP_RC" --nic "$NIC_CHECKED" \
      --output "$RUN_DIR/gate-result.json" || RECEIPT_RC=1
  if [ -n "$RECEIPT_START" ] && [ "$RECEIPT_RC" = 0 ]; then
    # ABBA freezes its accepted standing control here, including an explicit --null-result
    # override. Re-reading a mutable default could certify or reject against another control.
    python3 tests/gate_receipt.py finish --start "$RECEIPT_START" --gate-result "$RUN_DIR/gate-result.json" \
        --ledger "$LEDGER" --observations "$ROW_HISTORY/row-observations.jsonl" \
        --abba-result "$ABBA_OUTPUT/results.json" --product-result "$ABBA_OUTPUT/product.json" \
        --null-result "$ABBA_OUTPUT/null-control.json" || RECEIPT_RC=1
  else
    echo "GATE RECEIPT WITHHELD: start/binding evidence was unavailable; full gate work has completed; see $RUN_DIR/receipt-begin.log" >&2
    RECEIPT_RC=1
  fi
fi
echo
echo "GATE($GATE_PURPOSE): $PASS ok, $FAIL FAIL (ABBA rc=$ABBA_RC, NIC checked=$NIC_CHECKED, cleanup rc=$GATE_CLEANUP_RC, receipt required=$RECEIPT_REQUIRED rc=$RECEIPT_RC, wall $((SECONDS-GATE_STARTED))s)"
[ "$FAIL" -eq 0 ] && [ "$GATE_CLEANUP_RC" -eq 0 ] && [ "$RECEIPT_RC" -eq 0 ] || exit 1
