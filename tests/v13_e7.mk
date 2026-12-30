.PHONY: v13-e7-unit v13-e7-open
v13-e7-unit: build/v13-e7-unit
	$<
v13-e7-open: build/v13-e7-unit
	$< open
build/tests/v13_e7_unit.o: tests/v13_local_fixture.h
build/v13-e7-unit: build/tests/v13_e7_unit.o $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-e7-unbracketed
v13-e7-unbracketed: build/v13-e7-unbracketed
	$<
build/v13-e7-unbracketed: tests/v13_e7_unbracketed.cc $(STORE_REGRESSION_SRC) $(wildcard src/*/*.h src/*/*.inc)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -ffunction-sections -fdata-sections -DTOMO_STORE_REGRESSION_TEST -I. $< $(filter-out tests/store_regression.cc src/cmd/t_hash.cc,$(STORE_REGRESSION_SRC)) -Wl,--gc-sections -o $@ $(JELIBS)

.PHONY: v13-e7-classes
v13-e7-classes: build/v13-e7-classes
	$<
build/v13-e7-classes: tests/v13_e7_classes.cc src/cmd/t_set.cc src/cmd/t_list.cc $(STORE_REGRESSION_SRC) $(wildcard src/*/*.h src/*/*.inc)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_STORE_REGRESSION_TEST -ffunction-sections -fdata-sections -I. $< src/cmd/t_set.cc $(filter-out tests/store_regression.cc,$(STORE_REGRESSION_SRC)) -Wl,--gc-sections -o $@ $(JELIBS)

.PHONY: v13-e7-paths
v13-e7-paths: build/v13-e7-paths
	$<
build/v13-e7-paths: tests/v13_e7_paths.cc tests/v13_local_fixture.h $(filter-out build/src/cmd/xshard.o,$(CORE_TEST_OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm
build/v13-e7-paths-strict: tests/v13_e7_paths.cc tests/v13_local_fixture.h $(filter-out %/src/main.o build/strict-engine/src/cmd/xshard.o,$(STRICT_ENGINE_OBJ)) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1 -Dtomo=tomo_strict -I. $< $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-e7-transactions
v13-e7-transactions: build/v13-e7-transactions
	$<
build/v13-e7-transactions: tests/v13_e7_transactions.cc tests/atomic_survivors_unit.cc $(wildcard tests/*_checks.inc) $(filter-out build/src/cmd/xshard.o,$(CORE_TEST_OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-e7-retire
v13-e7-retire: build/v13-e7-retire
	$<
build/v13-e7-retire: tests/v13_e7_retire.cc $(STORE_REGRESSION_SRC) $(wildcard src/*/*.h src/*/*.inc)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -ffunction-sections -fdata-sections -DTOMO_STORE_REGRESSION_TEST -I. $< $(filter-out tests/store_regression.cc,$(STORE_REGRESSION_SRC)) -Wl,--gc-sections -o $@ $(JELIBS)

.PHONY: v13-e7-aggregate
v13-e7-aggregate: build/v13-e7-aggregate
	$<
build/v13-e7-aggregate: tests/v13_e7_aggregate.cc tests/v13_local_fixture.h tests/v13_e8_fit_fixture.h $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-e7-commit
v13-e7-commit: build/v13-e7-commit
	$<
build/v13-e7-commit: tests/v13_e7_commit.cc tests/atomic_survivors_unit.cc $(wildcard tests/*_checks.inc) $(filter-out build/src/cmd/xshard.o,$(CORE_TEST_OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-e7-views
v13-e7-views: build/v13-e7-views
	$<
build/v13-e7-views: tests/v13_e7_views.cc tests/rlhash_view_unit.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-e7-refusal
v13-e7-refusal: build/v13-e7-refusal
	$<
build/v13-e7-refusal: tests/v13_e7_refusal.cc tests/v13_local_unit.cc tests/v13_local_fixture.h $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=$(if $(filter 1,$(JE)),mallocx,malloc)
