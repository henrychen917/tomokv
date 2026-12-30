# Physical-worker accounting, deterministic clocks and offline service replay.
.PHONY: v13-c2-unit v13-c2-native
$(BUILD_ROOT)/v13-c2-unit: tests/v13_c2_unit.cc $(wildcard src/core/pull_measure.h) src/core/round.h src/core/signalacct.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -o $@
v13-c2-unit: SHELL := /bin/bash
v13-c2-unit: $(BUILD_ROOT)/v13-c2-unit
	@set -o pipefail; $< | tee $(BUILD_ROOT)/v13-c2-trace.txt
	python3 -B tests/v13_c2_census.py <$(BUILD_ROOT)/v13-c2-trace.txt

C2_NATIVE := $(BUILD_ROOT)/v13-c2-native $(BUILD_ROOT)/v13-c2-native-db0
$(BUILD_ROOT)/v13-c2-native-db0: private C2_FLAGS := -DTOMO_SINGLE_DATABASE=1 -Dtomo=$(DB0_NAMESPACE)
$(BUILD_ROOT)/v13-c2-native-db0: $(DB0_TEST_OBJ)
ifeq ($(TOMO_STRICT_ENGINE_LINK)/$(TOMO_STRICT_ENGINE),1/)
C2_STRICT := $(BUILD_ROOT)/v13-c2-native-strict $(BUILD_ROOT)/v13-c2-native-strict-db0
C2_NATIVE += $(C2_STRICT)
$(C2_STRICT): private C2_FLAGS := -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1
$(BUILD_ROOT)/v13-c2-native-strict: private C2_FLAGS += -Dtomo=tomo_strict
$(BUILD_ROOT)/v13-c2-native-strict-db0: private C2_FLAGS += -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_strict_db0
$(C2_STRICT): $(filter-out %/src/main.o,$(STRICT_ENGINE_OBJ))
endif
$(C2_NATIVE): tests/v13_c2_native.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(C2_FLAGS) -I. $< $(filter %.o,$^) -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
v13-c2-native: $(C2_NATIVE)
	@set -e; for unit in $^; do "$$unit"; done

.PHONY: v13-c2-sanitizers
$(BUILD_ROOT)/v13-c2-asan $(BUILD_ROOT)/v13-c2-tsan: tests/v13_c2_unit.cc src/core/pull_measure.h src/core/round.h src/core/signalacct.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -O1 -g0 -fno-omit-frame-pointer -no-pie \
	    $(if $(findstring tsan,$@),-fsanitize=thread,-fsanitize=address,undefined -fno-sanitize-recover=all) -I. $< -o $@
v13-c2-sanitizers: $(BUILD_ROOT)/v13-c2-asan $(BUILD_ROOT)/v13-c2-tsan
	$(BUILD_ROOT)/v13-c2-asan
	TSAN_OPTIONS=halt_on_error=1:exitcode=66 setarch x86_64 -R $(BUILD_ROOT)/v13-c2-tsan

.PHONY: v13-c2-watch
v13-c2-watch:
	python3 -B tests/v13_c2_watch_test.py

.PHONY: v13-c2-adapters
$(BUILD_ROOT)/v13-c2-adapters: tests/v13_c2_adapters.cc src/core/pull_measure.h src/core/round.h src/core/signal.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -Wl,--wrap=clock_gettime -o $@
v13-c2-adapters: $(BUILD_ROOT)/v13-c2-adapters
	$<

.PHONY: v13-c2-retries
$(BUILD_ROOT)/v13-c2-retries: tests/v13_c2_retries.cc src/core/pull_measure.h src/core/atomic_parked.h src/core/fused_drain_budget.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< -o $@ $(JELIBS)
v13-c2-retries: $(BUILD_ROOT)/v13-c2-retries
	$<

.PHONY: v13-c2-sync
v13-c2-sync:
	@mkdir -p $(BUILD_ROOT)
	python3 -B tests/v13_c2_sync.py
