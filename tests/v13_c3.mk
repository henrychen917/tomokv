C3_DEPS := src/core/weighted_lb.h src/core/pull_measure.h $(wildcard src/core/pull.h) tests/v13_c3.mk
.PHONY: v13-c3-unit
$(BUILD_ROOT)/v13-c3-unit: tests/v13_c3_unit.cc $(C3_DEPS)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -o $@
v13-c3-unit: $(BUILD_ROOT)/v13-c3-unit
	$<

# Use the production worker fixture, with a deterministic service stream.
$(BUILD_ROOT)/v13-c3-native.cc: tests/v13_c3_native.py tests/v13_c1p_unit.cc
	@mkdir -p $(@D)
	python3 -B $^ >$@
$(BUILD_ROOT)/v13-c3-native: $(BUILD_ROOT)/v13-c3-native.cc tests/v13_c3_native.inc $(C3_DEPS) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g0 $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-c3-native
v13-c3-native: $(BUILD_ROOT)/v13-c3-native
	$<

.PHONY: v13-c3-controller
$(BUILD_ROOT)/v13-c3-controller: tests/v13_c3_controller.cc $(C3_DEPS)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -o $@
v13-c3-controller: $(BUILD_ROOT)/v13-c3-controller
	$<

.PHONY: v13-c3-edges
$(BUILD_ROOT)/v13-c3-edges: tests/v13_c3_edges.cc
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $< -o $@
v13-c3-edges: $(BUILD_ROOT)/v13-c3-edges
	@python3 -B -c 'import random; [print(*random.Random(seed).getstate()[1]) for seed in (1,2,3)]' | $<

.PHONY: v13-c3-sim
$(BUILD_ROOT)/v13-c3-sim: tests/v13_c3_sim.cc $(C3_DEPS)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -o $@
v13-c3-sim: $(BUILD_ROOT)/v13-c3-sim
	$< $(BUILD_ROOT)/c3 <tests/v13_c3_cost.txt
	python3 -B tests/v13_c3_report.py $(BUILD_ROOT)

.PHONY: v13-c3-sanitizers
$(BUILD_ROOT)/v13-c3-asan $(BUILD_ROOT)/v13-c3-tsan: tests/v13_c3_controller.cc $(C3_DEPS)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -g0 -O1 -fno-omit-frame-pointer -no-pie \
	    $(if $(findstring tsan,$@),-fsanitize=thread,-fsanitize=address,undefined -fno-sanitize-recover=all) -I. $< -o $@
v13-c3-sanitizers: $(BUILD_ROOT)/v13-c3-asan $(BUILD_ROOT)/v13-c3-tsan
	$(BUILD_ROOT)/v13-c3-asan
	TSAN_OPTIONS=halt_on_error=1:exitcode=66 setarch x86_64 -R $(BUILD_ROOT)/v13-c3-tsan

.PHONY: v13-c3-clean-bursts
v13-c3-clean-bursts: $(BUILD_ROOT)/v13-c3-sim
	$< $(BUILD_ROOT)/c3 clean <tests/v13_c3_cost.txt
	cat $(BUILD_ROOT)/c3.rows.clean $(BUILD_ROOT)/c3.events.clean

.PHONY: v13-c3-zipf-check
$(BUILD_ROOT)/v13-c3-zipf-check: tests/v13_c3_zipf.cc
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $< -o $@
v13-c3-zipf-check: $(BUILD_ROOT)/v13-c3-zipf-check
	@{ gzip -dc tests/v13_c3_rows.txt.gz | awk '$$1=="zipf" && $$6=="live" {m+=$$9; r+=$$10} END {print m,r}'; \
	    gzip -dc tests/v13_c3_live.txt.gz; } | $<

# Closed-loop workers under full load: a wrong move is taken back, an even load is left alone.
.PHONY: v13-level-unit
unit: v13-level-unit
$(BUILD_ROOT)/v13-level-unit: tests/v13_level_unit.cc $(C3_DEPS)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -o $@
v13-level-unit: $(BUILD_ROOT)/v13-level-unit
	$<
