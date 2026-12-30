.PHONY: v13-collections-unit
v13-collections-unit: build/v13-collections-unit
	$<
build/tests/v13_collections_unit.o: tests/v13_local_fixture.h
build/v13-collections-unit: build/tests/v13_collections_unit.o $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-collections-pfcount
v13-collections-pfcount: build/v13-collections-pfcount build/v13-collections-pfcount-strict
	$<
	$(word 2,$^)
build/v13-collections-pfcount-strict: private PFCOUNT_FLAGS := -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1 -Dtomo=tomo_strict
build/v13-collections-pfcount-strict: $(filter-out %/src/main.o,$(STRICT_ENGINE_OBJ))
build/v13-collections-pfcount build/v13-collections-pfcount-strict: tests/v13_collections_pfcount.cc tests/v13_local_fixture.h $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(PFCOUNT_FLAGS) -I. tests/v13_collections_pfcount.cc $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-collections-extra
v13-collections-extra: build/v13-collections-extra build/v13-collections-extra-strict
	$<
	$(word 2,$^)
build/v13-collections-extra-strict: private PFCOUNT_FLAGS := -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1 -Dtomo=tomo_strict
build/v13-collections-extra-strict: $(filter-out %/src/main.o,$(STRICT_ENGINE_OBJ))
build/v13-collections-extra build/v13-collections-extra-strict: tests/v13_collections_extra.cc tests/v13_local_fixture.h $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(PFCOUNT_FLAGS) -I. $< $(filter %.o,$^) -o $@ -Wl,-S $(JELIBS) $(LDLIBS) -lm

.PHONY: v13lin-unit
v13lin-unit: build/v13lin-unit
	$<
build/v13lin-unit: tests/v13lin_unit.cc tests/v13_local_fixture.h $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter %.o,$^) -o $@ -Wl,-S $(JELIBS) $(LDLIBS) -lm

# Shapes the pre-freeze audit found out of proportion in hashes, sets and lists (scope cmddata1).
.PHONY: v13collfix-unit
v13collfix-unit: build/v13collfix-unit
	$<
build/v13collfix-unit: tests/v13collfix_unit.cc tests/v13_local_fixture.h $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter %.o,$^) -o $@ -Wl,-S $(JELIBS) $(LDLIBS) -lm

.PHONY: scan-pages-model
scan-pages-model: build/scan-pages-model
	$<
build/scan-pages-model: tests/scan_pages_model.cc $(wildcard src/store/*.h)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< -o $@ $(JELIBS) $(LDLIBS)

# Real pins and every interleaving of two small readers with writers and idle release.
v13-pause-units: $(BUILD_ROOT)/packed-rows
$(BUILD_ROOT)/packed-rows: tests/packed_rows.cc tests/v13_local_fixture.h $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter %.o,$^) -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm

build/v13-pfmerge-unit: tests/v13_pfmerge_unit.cc src/cmd/hll.cc src/cmd/hll.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -o $@
