# Replay the C1p crew with key balancing armed under C3.
$(BUILD_ROOT)/v13-c1w-crew.cc: tests/v13_c1w_replay.py tests/v13_c1p_unit.cc
	@mkdir -p $(@D)
	python3 $^ > $@.tmp && mv $@.tmp $@

C1W_DEPS := tests/v13_c1w.mk tests/v13_c1w_cases.inc
$(BUILD_ROOT)/v13-c1w-unit: $(BUILD_ROOT)/v13-c1w-crew.cc $(C1W_DEPS) $(CORE_TEST_OBJ)
	$(CXX) $(filter-out -O2 -O3,$(CXXFLAGS)) -O0 -g1 $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) $(C1P_CLOCK) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-c1w-unit
v13-c1w-unit: $(BUILD_ROOT)/v13-c1w-unit
	$<
