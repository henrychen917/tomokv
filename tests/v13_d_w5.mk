# d_w5 unit targets.
.PHONY: v13-d-w5-units
v13-d-w5-units: $(BUILD_ROOT)/v13-d-w5-native $(BUILD_ROOT)/v13-d-w5-controls
	@set -e; ulimit -c 0; for test in $^; do "$$test"; done

$(BUILD_ROOT)/v13-d-w5-native: tests/v13_d_w5_native.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST -I. $^ -o $@ $(JELIBS) $(LDLIBS) -lm

# Same instrumentation as the existing database-map lifetime suite, including
# its implementation objects. No socket or worker loop is started.
build/v13-d-w5-asan: build/mdbqsbr-asan/tests/v13_d_w5_native.o $(MDBQSBR_ASAN_OBJ)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=address,undefined $^ -o $@ $(LDLIBS) -lm
build/v13-d-w5-tsan: build/mdbqsbr-tsan/tests/v13_d_w5_native.o $(MDBQSBR_TSAN_OBJ)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=thread $^ -o $@ $(LDLIBS) -lm

$(BUILD_ROOT)/v13-d-w5-controls: tests/v13_d_w5_controls.cc tests/v13_d_w5_native.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST -I. $< $(CORE_TEST_OBJ) \
	    -Wl,--wrap=_ZnamRKSt9nothrow_t -Wl,--wrap=_ZnwmRKSt9nothrow_t -o $@ $(JELIBS) $(LDLIBS) -lm

$(BUILD_ROOT)/v13-d-w5b: tests/v13_d_w5b.cc tests/v13_d_w5_native.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-d-w5b-units
v13-d-w5b-units: $(BUILD_ROOT)/v13-d-w5b $(BUILD_ROOT)/v13-d-w5b-log $(BUILD_ROOT)/v13-d-w5b-order
	@set -e; ulimit -c 0; for test in $^; do "$$test"; done

$(BUILD_ROOT)/v13-d-w5b-log: tests/v13_d_w5b_log.cc src/core/local_access.inc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

build/v13-d-w5b-asan build/v13-d-w5b-log-asan build/v13-d-w5b-order-asan build/v13-d-w5b-ownership-asan: build/v13-%-asan: $(MDBQSBR_ASAN_OBJ)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=address,undefined tests/v13_$(subst -,_,$*).cc $(filter %.o,$^) -o $@ $(LDLIBS) -lm
build/v13-d-w5b-tsan build/v13-d-w5b-log-tsan build/v13-d-w5b-order-tsan build/v13-d-w5b-ownership-tsan: build/v13-%-tsan: $(MDBQSBR_TSAN_OBJ)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=thread tests/v13_$(subst -,_,$*).cc $(filter %.o,$^) -o $@ $(LDLIBS) -lm
build/v13-d-w5b-asan build/v13-d-w5b-tsan: tests/v13_d_w5b.cc tests/v13_d_w5_native.cc
build/v13-d-w5b-log-asan build/v13-d-w5b-log-tsan: tests/v13_d_w5b_log.cc

$(BUILD_ROOT)/v13-d-w5b-order: tests/v13_d_w5b_order.cc tests/v13_d_w5_native.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
build/v13-d-w5b-order-asan build/v13-d-w5b-order-tsan: tests/v13_d_w5b_order.cc tests/v13_d_w5_native.cc

# Stationary owner, in both database layouts and both release engines.
D_W5_OWNERSHIP := $(BUILD_ROOT)/v13-d-w5b-ownership
D_W5_IMAGES := $(D_W5_OWNERSHIP) $(D_W5_OWNERSHIP)-db0
$(D_W5_OWNERSHIP)-db0: private OWNERSHIP_FLAGS := -DTOMO_SINGLE_DATABASE=1 -Dtomo=$(DB0_NAMESPACE)
$(D_W5_OWNERSHIP)-db0: $(DB0_TEST_OBJ)
ifeq ($(TOMO_STRICT_ENGINE_LINK)/$(TOMO_STRICT_ENGINE),1/)
D_W5_STRICT := $(D_W5_OWNERSHIP)-strict $(D_W5_OWNERSHIP)-strict-db0
D_W5_IMAGES += $(D_W5_STRICT)
$(D_W5_STRICT): private OWNERSHIP_FLAGS := -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1
$(D_W5_OWNERSHIP)-strict: private OWNERSHIP_FLAGS += -Dtomo=tomo_strict
$(D_W5_OWNERSHIP)-strict-db0: private OWNERSHIP_FLAGS += -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_strict_db0
$(D_W5_STRICT): $(filter-out %/src/main.o,$(STRICT_ENGINE_OBJ))
endif
$(D_W5_IMAGES): tests/v13_d_w5b_ownership.cc tests/v13_d_w5_native.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) -g0 $(JEFLAGS) $(OWNERSHIP_FLAGS) -DTOMO_CORE_CONCURRENCY_TEST -I. \
	    -ffunction-sections tests/v13_d_w5b_ownership.cc $(filter %.o,$^) -Wl,--gc-sections,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
v13-d-w5b-units: $(D_W5_IMAGES)
build/v13-d-w5b-ownership-asan build/v13-d-w5b-ownership-tsan: tests/v13_d_w5b_ownership.cc tests/v13_d_w5_native.cc
