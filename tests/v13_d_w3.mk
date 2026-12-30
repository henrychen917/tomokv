# Run D4 against the four engines linked into the release. The fixture
# initializes storage in memory and never starts a listener or worker loop.
D_W3_UNITS := $(BUILD_ROOT)/v13-d-w3 $(BUILD_ROOT)/v13-d-w3-db0
$(BUILD_ROOT)/v13-d-w3-db0: private D_W3_FLAGS := -DTOMO_SINGLE_DATABASE=1 -Dtomo=$(DB0_NAMESPACE)
$(BUILD_ROOT)/v13-d-w3-db0: $(DB0_TEST_OBJ)
ifeq ($(TOMO_STRICT_ENGINE_LINK)/$(TOMO_STRICT_ENGINE),1/)
D_W3_STRICT := $(BUILD_ROOT)/v13-d-w3-strict $(BUILD_ROOT)/v13-d-w3-strict-db0
D_W3_UNITS += $(D_W3_STRICT)
$(D_W3_STRICT): private D_W3_FLAGS := -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1
$(BUILD_ROOT)/v13-d-w3-strict: private D_W3_FLAGS += -Dtomo=tomo_strict
$(BUILD_ROOT)/v13-d-w3-strict-db0: private D_W3_FLAGS += -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_strict_db0
$(D_W3_STRICT): $(filter-out %/src/main.o,$(STRICT_ENGINE_OBJ))
endif
$(D_W3_UNITS): tests/v13_d_w3_capture.cc tests/v13_d_w5_native.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) -g0 $(JEFLAGS) $(D_W3_FLAGS) -DTOMO_CORE_CONCURRENCY_TEST -I. \
	    -ffunction-sections $< $(filter %.o,$^) -Wl,--gc-sections,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-d-w3-units
v13-d-w3-units: $(D_W3_UNITS)
	@set -e; ulimit -c 0; for test in $^; do echo "$$test"; "$$test"; done
	python3 tests/v13_d_w3_source.py

build/mdbqsbr-asan/tests/v13_d_w3_capture.o build/mdbqsbr-tsan/tests/v13_d_w3_capture.o: tests/v13_d_w5_native.cc
build/v13-d-w3-asan: build/mdbqsbr-asan/tests/v13_d_w3_capture.o $(MDBQSBR_ASAN_OBJ)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=address,undefined $^ -o $@ $(LDLIBS) -lm
build/v13-d-w3-tsan: build/mdbqsbr-tsan/tests/v13_d_w3_capture.o $(MDBQSBR_TSAN_OBJ)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=thread $^ -o $@ $(LDLIBS) -lm

# How often a strict read is collected before it claims its keys.
.PHONY: v13-d-w3-strictread-check
v13-d-w3-strictread-check: $(BUILD_ROOT)/v13-d-w3-lean
	@ulimit -c 0; status=0; $< || status=1; \
	    python3 tests/v13_d_w3_source.py --strict-read || status=1; exit $$status

$(BUILD_ROOT)/v13-d-w3-lean: tests/v13_d_w3_lean.cc tests/atomic_survivors_unit.cc \
        tests/mkopt_checks.inc $(filter-out %/src/main.o $(STRICT_ENGINE_ROOT)/src/cmd/xshard.o,$(STRICT_ENGINE_OBJ)) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) -g0 $(JEFLAGS) -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1 \
	    -Dtomo=tomo_strict -DTOMO_CORE_CONCURRENCY_TEST -I. -ffunction-sections $< $(filter %.o,$^) \
	    -Wl,--gc-sections,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
