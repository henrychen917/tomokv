# Serverless tests link the release objects for each engine and database layout.
S2_TESTS := native paths held objects
S2_BINS := $(addprefix $(BUILD_ROOT)/v13-s2-,$(S2_TESTS))
S2_NATIVE := $(addsuffix -ordinary,$(S2_BINS)) $(addsuffix -db0,$(S2_BINS))
$(addsuffix -db0,$(S2_BINS)): private S2_FLAGS := -DTOMO_SINGLE_DATABASE=1 -Dtomo=$(DB0_NAMESPACE)
$(addsuffix -db0,$(S2_BINS)): $(DB0_TEST_OBJ)
ifeq ($(TOMO_STRICT_ENGINE_LINK)/$(TOMO_STRICT_ENGINE),1/)
S2_STRICT := $(addsuffix -strict,$(S2_BINS)) $(addsuffix -strict-db0,$(S2_BINS))
S2_NATIVE += $(S2_STRICT)
$(S2_STRICT): private S2_FLAGS := -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1
$(addsuffix -strict,$(S2_BINS)): private S2_FLAGS += -Dtomo=tomo_strict
$(addsuffix -strict-db0,$(S2_BINS)): private S2_FLAGS += -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_strict_db0
$(S2_STRICT): $(filter-out %/src/main.o,$(STRICT_ENGINE_OBJ))
endif
$(filter $(BUILD_ROOT)/v13-s2-paths-%,$(S2_NATIVE)): tests/v13_s2_paths.cc
$(filter $(BUILD_ROOT)/v13-s2-held-%,$(S2_NATIVE)): tests/v13_s2_held.cc
$(filter $(BUILD_ROOT)/v13-s2-objects-%,$(S2_NATIVE)): tests/v13_s2_objects.cc
$(S2_NATIVE): tests/v13_s2_native.cc tests/v13_s2_owner.inc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(S2_FLAGS) -I. tests/v13_s2_$(word 3,$(subst -, ,$(@F))).cc $(filter %.o,$^) -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm

S2_MODEL := $(BUILD_ROOT)/v13-s2-unit
$(S2_MODEL) $(S2_MODEL)-asan $(S2_MODEL)-tsan: tests/v13_s2_unit.cc tests/v13_s2_replay.inc $(wildcard src/core/cost_table.h src/core/reorder_learn.h src/core/round.h src/exec/op.h src/cmd/command.h)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(if $(findstring asan,$@),-O1 -fsanitize=address -fsanitize=undefined -no-pie) $(if $(findstring tsan,$@),-O1 -fsanitize=thread -no-pie) -I. $< -o $@

$(BUILD_ROOT)/v13-s2-coverage: tests/v13_s2_coverage.cc src/core/cost_table.h src/core/round.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -o $@

.PHONY: v13-s2-units
v13-s2-units: $(S2_MODEL) $(S2_NATIVE) $(BUILD_ROOT)/v13-s2-coverage
	@set -e; for test in $^; do "$$test"; done

.PHONY: v13-s2-c2
v13-s2-c2: $(BUILD_ROOT)/v13-s2-c2
	$<
$(BUILD_ROOT)/v13-s2-c2: tests/v13_s2_c2.cc tests/v13_s2_native.cc tests/v13_s2_owner.inc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter %.o,$^) -Wl,--wrap=clock_gettime,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
