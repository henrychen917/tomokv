# D8 uses the Claims parser/owner harness with the release objects. Its TU
# includes xshard.cc, so exclude exactly that copy from each image.
D8_TESTS := $(BUILD_ROOT)/v13-d8 $(BUILD_ROOT)/v13-d8-db0
D8_CORE := $(filter-out %/cmd/xshard.o,$(CORE_TEST_OBJ))
$(BUILD_ROOT)/v13-d8: $(D8_CORE)
$(BUILD_ROOT)/v13-d8-db0: private D8_FLAGS := -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0
$(BUILD_ROOT)/v13-d8-db0: $(filter-out %/cmd/xshard.o,$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ)
ifeq ($(TOMO_STRICT_ENGINE_LINK)/$(TOMO_STRICT_ENGINE),1/)
D8_STRICT := $(BUILD_ROOT)/v13-d8-strict $(BUILD_ROOT)/v13-d8-strict-db0
D8_TESTS += $(D8_STRICT)
$(D8_STRICT): private D8_FLAGS := -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1
$(BUILD_ROOT)/v13-d8-strict: private D8_FLAGS += -Dtomo=tomo_strict
$(BUILD_ROOT)/v13-d8-strict-db0: private D8_FLAGS += -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_strict_db0
$(BUILD_ROOT)/v13-d8-strict: $(filter-out %/src/main.o $(STRICT_ENGINE_ROOT)/src/cmd/xshard.o,$(STRICT_ENGINE_OBJ)) $(CORE_TEST_OBJ)
$(BUILD_ROOT)/v13-d8-strict-db0: $(filter-out %/src/main.o $(STRICT_ENGINE_ROOT)/db0/src/cmd/xshard.o,$(STRICT_ENGINE_OBJ)) $(CORE_TEST_OBJ)
endif
$(D8_TESTS): tests/v13_d8_unit.cc tests/v13_d8.mk tests/v13_claims_unit.cc src/cmd/xshard.cc $(wildcard src/cmd/*.inc src/cmd/inc/*.inc)
	$(CXX) $(CXXFLAGS) -g0 $(JEFLAGS) $(D8_FLAGS) -I. -DTOMO_CORE_CONCURRENCY_TEST -ffunction-sections \
	    tests/v13_d8_unit.cc $(filter %.o,$^) -Wl,--wrap=clock_gettime,--gc-sections,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-d8-units
v13-d8-units: $(D8_TESTS)
	@set -e; ulimit -c 0; for image in $(D8_TESTS); do echo "== $$image"; "$$image"; \
	    status=0; "$$image" no-wound > "$$image.control" 2>&1 || status=$$?; \
	    test $$status = 1 && test "$$(grep -c '^FAIL: older wounds younger' "$$image.control")" = 2 || \
	        { cat "$$image.control"; exit 1; }; echo "PASS both no-wound controls failed"; done

$(BUILD_ROOT)/d8-index-base: tests/v13_d8_index.cc tests/v13_d8_base.py
	@mkdir -p $(@D)
	python3 -B tests/v13_d8_base.py $(@D)/d8-original.inc
	$(CXX) $(CXXFLAGS) -I. -I$(@D) -DD8_BASE $< -o $@
$(BUILD_ROOT)/d8-index: tests/v13_d8_index.cc src/cmd/distinct_keys.h src/base/slice.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -o $@
.PHONY: v13-d8-index
v13-d8-index: $(BUILD_ROOT)/d8-index
	$<
v13-d8-units: v13-d8-index

ifeq ($(TOMO_STRICT_ENGINE_LINK)/$(TOMO_STRICT_ENGINE),1/)
$(BUILD_ROOT)/v13-d8-probe: tests/v13_d8_probe.cc src/core/ex_loop.h $(filter-out %/src/main.o,$(STRICT_ENGINE_OBJ)) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) -g0 $(JEFLAGS) -I. -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1 \
	    -Dtomo=tomo_strict $< $(filter %.o,$^) -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-d8-probe
v13-d8-probe: $(BUILD_ROOT)/v13-d8-probe
	$<
v13-d8-units: v13-d8-probe
endif

# E.X04's control: the same victims on a private copy of src/ in which a refused unit never lists its
# keys (the Claims card's tool). Every one of them must starve, or the pressure cases prove nothing.
D8_COPY := $(BUILD_ROOT)/d8-unlisted
D8_STARVE := $(BUILD_ROOT)/v13-d8-starve $(if $(D8_STRICT),$(BUILD_ROOT)/v13-d8-strict-starve)
$(D8_COPY)/.stamp: tools/v13_claims_control.py $(wildcard src/*/*.h src/*/*.cc src/*/*.inc src/*/*/*.inc)
	python3 -B tools/v13_claims_control.py refusal-unlisted $(@D)
	touch $@
$(BUILD_ROOT)/v13-d8-starve: $(D8_CORE)
$(BUILD_ROOT)/v13-d8-strict-starve: private D8_FLAGS := -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1 -Dtomo=tomo_strict
$(BUILD_ROOT)/v13-d8-strict-starve: $(filter-out %/src/main.o $(STRICT_ENGINE_ROOT)/src/cmd/xshard.o,$(STRICT_ENGINE_OBJ)) $(CORE_TEST_OBJ)
$(D8_STARVE): tests/v13_d8_unit.cc tests/v13_d8.mk tests/v13_claims_unit.cc $(D8_COPY)/.stamp
	$(CXX) $(CXXFLAGS) -g0 $(JEFLAGS) $(D8_FLAGS) -I$(D8_COPY) -I. -DTOMO_CORE_CONCURRENCY_TEST -ffunction-sections \
	    tests/v13_d8_unit.cc $(filter %.o,$^) -Wl,--wrap=clock_gettime,--gc-sections,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-d8-starve
# The shared Claims list can grow. Every named victim and role setting
# must complete on the intact engine and hit this precise refusal on the twin.
v13-d8-starve: $(D8_STARVE) $(D8_STARVE:%-starve=%)
	@set -e; ulimit -c 0; for image in $(D8_STARVE); do \
	    "$${image%-starve}" pressure > "$$image.intact" 2>&1; \
	    sed -n 's/^PASS \(pressure-.*\)$$/\1/p' "$$image.intact" > "$$image.expected"; \
	    count=$$(wc -l < "$$image.expected"); \
	    status=0; "$$image" pressure > "$$image.control" 2>&1 || status=$$?; \
	    sed -n 's/^FAIL \(pressure-.*\) status=256$$/\1/p' "$$image.control" > "$$image.observed"; \
	    test "$$status" = 1 && test "$$count" -gt 0 && \
	        grep -qx "D8 cases=$$count failed=0" "$$image.intact" && \
	        grep -qx "D8 cases=$$count failed=$$count" "$$image.control" && \
	        test "$$(grep -cx 'FAIL: victim progressed' "$$image.control")" = "$$count" && \
	        cmp "$$image.expected" "$$image.observed" || \
	        { cat "$$image.intact" "$$image.control"; exit 1; }; \
	    echo "PASS $$image: all $$count victims starve unlisted"; done
v13-d8-units: v13-d8-starve

.PHONY: v13-d8-claims
v13-d8-claims: $(BUILD_ROOT)/v13-d8 $(filter %/v13-d8-strict,$(D8_STRICT))
	@set -e; ulimit -c 0; for image in $^; do echo "== $$image"; "$$image" claims; done

.PHONY: v13-d8-model
v13-d8-model:
	@mkdir -p $(BUILD_ROOT)
	python3 -B tests/v13_d8_model.py $(BUILD_ROOT)/d8-model.json
	python3 -B tests/v13_d8_model.py $(BUILD_ROOT)/d8-long.json --long
