# The proof's small models (docs/design/balancing.md): every placement of a few units, and every order of the steps of a
# connection's transfer. Both read the rules out of the source first, and both have to fail with any rule taken out.
.PHONY: v13-balance-proof
v13-balance-proof:
	python3 -B tests/v13_balance_proof.py
	python3 -B tests/v13_transfer_model.py

# Where new connections go, on a server (tests/connect_place.py): PORT, CORES for the server, LOAD_CORES for its clients.
.PHONY: v13-connect-place
v13-connect-place: $(BUILD_ROOT)/tomokv
	python3 -B tests/connect_place.py --binary $(or $(BINARY),$<) --port $(PORT) --cores $(CORES) \
	    --load-cores $(LOAD_CORES) --output $(or $(OUTPUT),$(shell mktemp -u))

# The balancer in a closed loop (tests/v13_balance_model.cc): the production Controller in a model world of
# closed-loop connections. The whole model takes about ten minutes of one CPU, so its groups run side by side and it
# is not part of `unit` (tests/v13_level_unit.cc is, and runs the same rule under full load).
BALANCE_DEPS := tests/v13_balance_model.cc src/core/pull.h src/core/connection_pull.h src/core/pull_measure.h src/core/accept_place.h \
    src/core/handoff.h src/core/round.h tests/v13_balance.mk
BALANCE_GROUPS := even1 even16 even32 evenlight neighbour wait hot clients skew dear light kinds place once relief home crowded1 crowded2 cell
$(BUILD_ROOT)/v13-balance-model: $(BALANCE_DEPS)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -o $@
.PHONY: v13-balance-model
v13-balance-model: $(BUILD_ROOT)/v13-balance-model
	@status=0; for group in $(BALANCE_GROUPS); do $< - $$group >$(BUILD_ROOT)/v13-balance-$$group.txt 2>&1 & done; wait; \
	for group in $(BALANCE_GROUPS); do cat $(BUILD_ROOT)/v13-balance-$$group.txt; \
	    if grep -q '^FAIL' $(BUILD_ROOT)/v13-balance-$$group.txt || ! grep -q '^PASS' $(BUILD_ROOT)/v13-balance-$$group.txt; then status=1; fi; done; \
	exit $$status

# The control: the same model against the two rules of commit 6441c827c4 (tests/v13_balance_base_pull.h). It has to
# show their failures, or the model proves nothing: moves on an even load by their own comparison over a few ms,
# and the hot worker that keeps its other shards.
$(BUILD_ROOT)/v13-balance-model-base: $(BALANCE_DEPS) tests/v13_balance_base_pull.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. -DBALANCE_BASE $< -o $@
.PHONY: v13-balance-model-base
v13-balance-model-base: $(BUILD_ROOT)/v13-balance-model-base
	$< - control
