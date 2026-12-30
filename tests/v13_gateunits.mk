# The unit programs that a row of the full gate runs by subject (job_gate_units in tests/gate.sh).
# Each target below makes and runs its programs. What is in no row stands in tests/not-in-gate.txt.
.PHONY: gate-units-balance gate-units-shards gate-units-connections gate-units-keys gate-units-storage gate-units-turns
gate-units-balance: v13-level-unit v13-k0-facts v13-c2-unit v13-c2-adapters v13-c2-retries v13-c3-unit \
    v13-c3-controller v13-c3-edges v13-c4-unit v13-transfer-unit v13-balance-model
gate-units-shards: v13-c1p-unit v13-c1p-race v13-c1p-resume v13-c1w-unit v13-c3-sim
gate-units-connections: v13-waiters-unit v13-wake-unit v13-delivery-unit v13-receipts-units v13-close-unit \
    v13-pressure-units v13-writer-units v13-wire-unit v13-listeners-units v13-b4-landing
gate-units-keys: v13-x0-unit v13-watch-unit v13-scripts-unit v13-boundary-unit v13-d8-index v13-d8-probe v13lin-unit \
    v13-representation-units v13-e7-unit v13-e7-views v13-collections-unit v13-collections-extra db-index-units \
    key-walk-model scan-pages-model run-v13-key-table-unit run-v13-pfmerge-unit
gate-units-storage: v13-reclaim-units v13-recovery-units v13-save-unit v13-manifest-units v13-storageio-units \
    v13-local-unit v13-stats-units
gate-units-turns: v13-t0-units v13-s2-units v13-s3-units v13-pause-units v13-b3 v13-b3-room v13-b5-policy run-cleanup-floor-model

# Programs that no other target runs by itself. Their exit code says it all.
.PHONY: run-v13-key-table-unit run-v13-pfmerge-unit run-cleanup-floor-model
run-v13-key-table-unit: $(BUILD_ROOT)/v13-key-table-unit
run-v13-pfmerge-unit: build/v13-pfmerge-unit
run-cleanup-floor-model: $(BUILD_ROOT)/cleanup-floor-model
run-v13-key-table-unit run-v13-pfmerge-unit run-cleanup-floor-model:
	$<
