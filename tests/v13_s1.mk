# S1 serverless unit targets
.PHONY: v13-s1-units
v13-s1-units: $(BUILD_ROOT)/v13-s1b-turn $(BUILD_ROOT)/v13-s1-round $(BUILD_ROOT)/v13-s1-strict $(BUILD_ROOT)/v13-s1-native $(BUILD_ROOT)/v13-s1-held $(BUILD_ROOT)/v13-s1-held-db0 $(BUILD_ROOT)/cleanup-floor-model
	@set -e; for test in $^; do "$$test"; done
	python3 -B tests/v13_s1_replay.py

$(BUILD_ROOT)/cleanup-floor-model: tests/cleanup_floor_model.cc src/core/cleanup_floor.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -o $@

$(BUILD_ROOT)/v13-s1-round: tests/round_unit.cc src/core/fused_drain_budget.h $(wildcard src/core/round.h tests/v13_s1_round_checks.inc)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -o $@

$(BUILD_ROOT)/v13-s1-strict: tests/v13_s1_strict.cc src/core/strict_capture_poll.inc
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -o $@

$(BUILD_ROOT)/v13-s1-native: tests/v13_s1_native.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $^ -o $@ $(JELIBS) $(LDLIBS) -lm

$(BUILD_ROOT)/v13-s1-held: tests/v13_s1_held.cc tests/reorder_held_unit.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter-out build/src/core/reorder.o,$(CORE_TEST_OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
$(BUILD_ROOT)/v13-s1-held-db0: tests/v13_s1_held.cc tests/reorder_held_unit.cc $(DB0_TEST_OBJ) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(filter-out build/db0/src/core/reorder.o,$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

$(BUILD_ROOT)/v13-s1b-turn: tests/v13_s1b_turn.cc src/core/round.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -o $@
