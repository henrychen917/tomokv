# S3 drives the owner and real ROBs without starting a worker or listener.
S3_NATIVE := $(addprefix $(BUILD_ROOT)/v13-s3-,ordinary db0)
$(BUILD_ROOT)/v13-s3-db0 $(BUILD_ROOT)/v13-s3-account-db0: private S3_FLAGS := -DTOMO_SINGLE_DATABASE=1 -Dtomo=$(DB0_NAMESPACE)
$(BUILD_ROOT)/v13-s3-db0 $(BUILD_ROOT)/v13-s3-account-db0: $(DB0_TEST_OBJ)
ifeq ($(TOMO_STRICT_ENGINE_LINK)/$(TOMO_STRICT_ENGINE),1/)
S3_STRICT := $(addprefix $(BUILD_ROOT)/v13-s3-,strict strict-db0)
S3_NATIVE += $(S3_STRICT)
$(S3_STRICT) $(subst /v13-s3-,/v13-s3-account-,$(S3_STRICT)): private S3_FLAGS := -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1
$(BUILD_ROOT)/v13-s3-strict $(BUILD_ROOT)/v13-s3-account-strict: private S3_FLAGS += -Dtomo=tomo_strict
$(BUILD_ROOT)/v13-s3-strict-db0 $(BUILD_ROOT)/v13-s3-account-strict-db0: private S3_FLAGS += -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_strict_db0
$(S3_STRICT) $(subst /v13-s3-,/v13-s3-account-,$(S3_STRICT)): $(filter-out %/src/main.o,$(STRICT_ENGINE_OBJ))
endif
$(S3_NATIVE): tests/v13_s3_native.cc tests/v13_s2_native.cc tests/v13_s2_owner.inc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(S3_FLAGS) -I. tests/v13_s3_native.cc $(filter %.o,$^) -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-s3-units
v13-s3-units: $(S3_NATIVE)
	@set -e; for test in $^; do case "$$test" in \
	    *-tsan) TSAN_OPTIONS=halt_on_error=1:exitcode=66 setarch "$$(uname -m)" -R "$$test";; \
	    *) "$$test";; esac; done

S3_POLICY := $(BUILD_ROOT)/v13-s3-policy
$(S3_POLICY) $(S3_POLICY)-asan $(S3_POLICY)-tsan: tests/v13_s3_policy.cc src/core/long_yield_budget.h src/core/round.h src/core/slice_target.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(if $(findstring asan,$@),-O1 -fsanitize=address -fsanitize=undefined -no-pie) $(if $(findstring tsan,$@),-O1 -fsanitize=thread -no-pie) -I. $< -o $@
v13-s3-units: $(S3_POLICY)

$(BUILD_ROOT)/v13-s3-random: tests/v13_s3_random.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $^ -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
v13-s3-units: $(BUILD_ROOT)/v13-s3-random

S3_FORCED := $(BUILD_ROOT)/v13-s3-forced
$(S3_FORCED) $(S3_FORCED)-asan $(S3_FORCED)-tsan: tests/v13_s3_forced.cc tests/captured_stderr.h src/core/cost_table.h src/base/accounting.h src/net/output_limit.h tests/round_unit.cc tests/v13_s1_round_checks.inc src/core/reorder_held.h src/core/fused_drain_budget.h src/store/pinned_rows.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(if $(findstring asan,$@),-O1 -fsanitize=address -fsanitize=undefined -no-pie) $(if $(findstring tsan,$@),-O1 -fsanitize=thread -no-pie) -I. $< -o $@
v13-s3-units: $(S3_FORCED)

# Instrument only the test TU and its inline owner paths. Link the same
# release handlers to stay inside the lane's unit-only build allowance.
$(BUILD_ROOT)/v13-s3-native-asan $(BUILD_ROOT)/v13-s3-native-tsan: tests/v13_s3_native.cc tests/v13_s2_native.cc tests/v13_s2_owner.inc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) -O1 -fno-omit-frame-pointer $(if $(findstring asan,$@),-fsanitize=address -fsanitize=undefined,-fsanitize=thread) -no-pie $(JEFLAGS) -I. $< $(filter %.o,$^) -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm

# Only the private copy created by the trace driver contains s3_observe.
.PHONY: v13-s3-touches
v13-s3-touches:
	python3 -B tests/v13_s3_trace.py
$(BUILD_ROOT)/v13-s3-trace: tests/v13_s3_trace.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $^ -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm

$(BUILD_ROOT)/v13-s3-parse: tests/v13_s3_parse.cc tests/v13_d_w2_unit.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
v13-s3-units: $(BUILD_ROOT)/v13-s3-parse

# The oracle draws table slots, which is the single database's way; with more databases a sparse one
# is drawn by its index (tests/db_index.py).
$(BUILD_ROOT)/v13-s3-reservoir: tests/v13_s3_reservoir.cc tests/store_regression.cc tests/v13_s3.mk $(wildcard src/store/*.inc src/store/*.h)
	$(CXX) $(CXXFLAGS) -ffunction-sections -fdata-sections -DTOMO_STORE_REGRESSION_TEST -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(filter-out tests/store_regression.cc,$(STORE_REGRESSION_SRC)) src/cmd/multidb.cc -Wl,--gc-sections -o $@
v13-s3-units: $(BUILD_ROOT)/v13-s3-reservoir

$(BUILD_ROOT)/v13-s3-walk: tests/v13_s3_walk.cc tests/v13_s2_native.cc tests/v13_s2_owner.inc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
v13-s3-units: $(BUILD_ROOT)/v13-s3-walk

S3_ACCOUNT := $(subst /v13-s3-,/v13-s3-account-,$(S3_NATIVE))
$(S3_ACCOUNT): tests/v13_s3_account.cc tests/v13_s2_native.cc tests/v13_s2_owner.inc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(JEFLAGS) $(S3_FLAGS) -I. tests/v13_s3_account.cc $(filter %.o,$^) -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
v13-s3-units: $(S3_ACCOUNT)

$(BUILD_ROOT)/v13-s3-peer: tests/v13_s3_peer.cc tests/v13_s2_native.cc tests/v13_s2_owner.inc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
v13-s3-units: $(BUILD_ROOT)/v13-s3-peer

$(BUILD_ROOT)/v13-s3-spill: tests/v13_s3_spill.cc tests/v13_s2_native.cc tests/v13_s2_owner.inc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -Wl,--strip-debug -Wl,--wrap=_ZnamRKSt9nothrow_t -o $@ $(JELIBS) $(LDLIBS) -lm
v13-s3-units: $(BUILD_ROOT)/v13-s3-spill

$(BUILD_ROOT)/v13-s3-steps: tests/v13_s3_steps.cc src/core/slice_target.h src/core/long_yield_budget.h src/core/round.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -o $@
v13-s3-units: $(BUILD_ROOT)/v13-s3-steps

# Long reads on plain rows that pause on demand (docs/design/long-reads.md): the owner and real reply slots, no listener.
PAUSE_NATIVE := $(subst /v13-s3-,/v13-pause-,$(S3_NATIVE))
$(BUILD_ROOT)/v13-pause-db0: private S3_FLAGS := -DTOMO_SINGLE_DATABASE=1 -Dtomo=$(DB0_NAMESPACE)
$(BUILD_ROOT)/v13-pause-db0: $(DB0_TEST_OBJ)
ifeq ($(TOMO_STRICT_ENGINE_LINK)/$(TOMO_STRICT_ENGINE),1/)
PAUSE_STRICT := $(subst /v13-s3-,/v13-pause-,$(S3_STRICT))
$(PAUSE_STRICT): private S3_FLAGS := -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1
$(BUILD_ROOT)/v13-pause-strict: private S3_FLAGS += -Dtomo=tomo_strict
$(BUILD_ROOT)/v13-pause-strict-db0: private S3_FLAGS += -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_strict_db0
$(PAUSE_STRICT): $(filter-out %/src/main.o,$(STRICT_ENGINE_OBJ))
endif
$(PAUSE_NATIVE): tests/v13_pause_native.cc tests/v13_s2_native.cc tests/v13_s2_owner.inc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(S3_FLAGS) -I. tests/v13_pause_native.cc $(filter %.o,$^) -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
# Every order of steps of readers and writers over the real headers of the versions.
$(BUILD_ROOT)/v13-pause-model: tests/v13_pause_model.cc $(wildcard src/*/*.h) $(wildcard src/*/*.inc)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -o $@
.PHONY: v13-pause-units
v13-pause-units: $(BUILD_ROOT)/v13-pause-model $(PAUSE_NATIVE)
	@set -e; for test in $^; do "$$test"; done
# What the owner reads in place was published: the thread sanitizer reports a depth that is not paired.
$(BUILD_ROOT)/v13-lane-publish-tsan: tests/v13_lane_publish.cc src/exec/masked_queue.h src/exec/exqueue.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -O1 -fsanitize=thread -no-pie -I. $< -o $@
v13-s3-units: $(BUILD_ROOT)/v13-lane-publish-tsan

# Held-back and paused work gets its half: every sequence of passes and units, and each rule left out.
$(BUILD_ROOT)/v13-reorder-turns: tests/v13_reorder_turns.cc src/core/reorder_held.h src/core/long_yield_budget.h src/core/round.h $(wildcard src/*/*.h)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -o $@
v13-s3-units: $(BUILD_ROOT)/v13-reorder-turns
