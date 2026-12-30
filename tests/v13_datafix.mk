# Data commands (lane datafix): unit targets without a server.
# A consumer's own pending rows: the index against an ordered set, the group commands through the
# real handlers, and every allocation of a claim failing once. The asan target runs the index alone:
# the other parts go through release objects, which free what they allocate past the sanitizer.
DATAFIX_DEPS := tests/v13_local_fixture.h tests/v13_datafix.mk $(wildcard src/*/*.h src/*/*.inc)
$(BUILD_ROOT)/consumer-pending-unit: tests/consumer_pending_unit.cc $(DATAFIX_DEPS) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter %.o,$^) -o $@ -Wl,-S $(JELIBS) $(LDLIBS) -lm
$(BUILD_ROOT)/consumer-pending-db0-unit: tests/consumer_pending_unit.cc $(DATAFIX_DEPS) $(DB0_TEST_OBJ) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=$(DB0_NAMESPACE) -I. $< $(filter %.o,$^) -o $@ -Wl,-S $(JELIBS) $(LDLIBS) -lm
$(BUILD_ROOT)/consumer-pending-asan-unit: tests/consumer_pending_unit.cc $(DATAFIX_DEPS) $(DW_SAN_BASE) $(call DW_SAN_OBJ,asan)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O0 $(DW_ASAN_FLAGS) -I. $< $(filter %.o,$^) -o $@ -Wl,-S $(JELIBS) $(LDLIBS) -lm
# What a trim reads: the allocations of a capped XADD and of an exact XTRIM do not grow with the
# size or the number of the nodes that go whole.
$(BUILD_ROOT)/stream-cut-unit: tests/stream_cut_unit.cc $(DATAFIX_DEPS) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter %.o,$^) -o $@ -Wl,-S $(JELIBS) $(LDLIBS) -lm
$(BUILD_ROOT)/stream-cut-db0-unit: tests/stream_cut_unit.cc $(DATAFIX_DEPS) $(DB0_TEST_OBJ) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=$(DB0_NAMESPACE) -I. $< $(filter %.o,$^) -o $@ -Wl,-S $(JELIBS) $(LDLIBS) -lm
.PHONY: stream-cut-units
stream-cut-units: $(BUILD_ROOT)/stream-cut-unit $(BUILD_ROOT)/stream-cut-db0-unit
	$(BUILD_ROOT)/stream-cut-unit
	$(BUILD_ROOT)/stream-cut-db0-unit
unit: stream-cut-units
.PHONY: consumer-pending-units consumer-pending-asan
consumer-pending-units: $(BUILD_ROOT)/consumer-pending-unit $(BUILD_ROOT)/consumer-pending-db0-unit
	$(BUILD_ROOT)/consumer-pending-unit
	$(BUILD_ROOT)/consumer-pending-db0-unit
consumer-pending-asan: $(BUILD_ROOT)/consumer-pending-asan-unit
	$< index
unit: consumer-pending-units
# Every table of the store without memory for a larger one: it goes on in the slots that are free.
$(BUILD_ROOT)/table-growth-unit: tests/table_growth_unit.cc $(DATAFIX_DEPS) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter %.o,$^) -o $@ -Wl,-S -Wl,--wrap=malloc,--wrap=calloc $(JELIBS) $(LDLIBS) -lm
.PHONY: table-growth-unit
table-growth-unit: $(BUILD_ROOT)/table-growth-unit
	$<
unit: table-growth-unit
# Keys indexed per database: the index against a multiset, the store hooks against a census of the
# table, and what a walk visits. The single-database image has no index; it runs the first part.
$(BUILD_ROOT)/db-index-unit: tests/db_index_unit.cc $(DATAFIX_DEPS) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter %.o,$^) -o $@ -Wl,-S $(JELIBS) $(LDLIBS) -lm
$(BUILD_ROOT)/db-index-db0-unit: tests/db_index_unit.cc $(DATAFIX_DEPS) $(DB0_TEST_OBJ) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_SINGLE_DATABASE=1 -Dtomo=$(DB0_NAMESPACE) -I. $< $(filter %.o,$^) -o $@ -Wl,-S $(JELIBS) $(LDLIBS) -lm
.PHONY: db-index-units
db-index-units: $(BUILD_ROOT)/db-index-unit $(BUILD_ROOT)/db-index-db0-unit
	$(BUILD_ROOT)/db-index-unit
	$(BUILD_ROOT)/db-index-db0-unit
unit: db-index-units
# Takes each rule of the index out of a copy of the sources in turn. The step orders of the unit must
# notice every one, and must pass with the sources as they are. A minute; not part of `unit`.
.PHONY: db-index-rules
db-index-rules: $(CORE_TEST_OBJ)
	python3 -B tests/db_index_rules.py --compile '$(CXX) $(CXXFLAGS) $(JEFLAGS)' \
	    --objects '$(filter-out %/storesize.o %/store/flush.o,$(CORE_TEST_OBJ))' --link '-Wl,-S $(JELIBS) $(LDLIBS) -lm' \
	    --work $(CURDIR)/$(BUILD_ROOT)/db-index-rules
# The same unit with every object under AddressSanitizer and UBSan (the objects of v13-reclaim-asan).
build/db-index-asan-unit: tests/db_index_unit.cc $(DATAFIX_DEPS) $(MDBQSBR_ASAN_OBJ)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=address,undefined $< $(filter %.o,$^) -o $@ $(LDLIBS) -lm
.PHONY: db-index-asan
db-index-asan: build/db-index-asan-unit
	build/db-index-asan-unit

# Dense KEYS spans and SCAN cursor carries, with the same store fixtures as store-regression.
.PHONY: key-walk-model
key-walk-model: $(BUILD_ROOT)/key-walk-model
	$<
$(BUILD_ROOT)/key-walk-model: tests/key_walk_model.cc $(STORE_REGRESSION_SRC) $(DATAFIX_DEPS)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -ffunction-sections -fdata-sections -DTOMO_STORE_REGRESSION_TEST -I. \
	    $< $(filter-out tests/store_regression.cc,$(STORE_REGRESSION_SRC)) -Wl,--gc-sections -o $@
