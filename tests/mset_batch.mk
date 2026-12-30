# Serverless MSET admission and policy-2 grouping, linked to the four release images.
# The embedded scatter tests step 16 logical owners serially on the allowed CPUs.
# Run from the repository root with make -f tests/mset_batch.mk mset-batch-units.
include Makefile

MSET_STRICT := $(filter-out %/main.o,$(STRICT_ENGINE_OBJ))
MSET_UNITS := build/mset-batch-unit build/mset-batch-db0-unit \
              build/mset-batch-strict-unit build/mset-batch-strict-db0-unit

$(MSET_UNITS): tests/mset_batch_unit.cc tests/mset_batch.mk $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(MSET_FLAGS) -I. $< $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm
build/mset-batch-db0-unit: $(DB0_TEST_OBJ)
build/mset-batch-db0-unit: MSET_FLAGS := -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0
build/mset-batch-strict-unit build/mset-batch-strict-db0-unit: $(MSET_STRICT)
build/mset-batch-strict-unit: MSET_FLAGS := -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1 -Dtomo=tomo_strict
build/mset-batch-strict-db0-unit: MSET_FLAGS := -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1 -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_strict_db0

# Exercise mixed 16-owner pipelines alongside the smaller release fixtures.
MSET_EMBED := build/mset-batch-embed-unit build/mset-batch-embed-db0-unit
build/mset-batch-embed-db0-unit: MSET_FLAGS := -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0
build/mset-batch-embed-db0-unit: $(filter-out %/src/cmd/xshard.o,$(DB0_TEST_OBJ))
build/mset-batch-embed-unit: $(filter-out %/src/cmd/xshard.o,$(CORE_TEST_OBJ))
build/mset-batch-embed-db0-unit: $(CORE_TEST_OBJ)
$(MSET_EMBED): tests/mset_batch_unit.cc tests/mset_batch.mk src/cmd/xshard.cc $(wildcard src/*/*.inc src/*/*.h)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(MSET_FLAGS) -DTOMO_MSET_EMBED -I. tests/mset_batch_unit.cc $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: mset-batch-units
mset-batch-units: $(MSET_UNITS) $(MSET_EMBED)
	@set -e; for unit in $^; do ./$$unit; ./$$unit armed; done

# Replay the experimental mk6 schedules with the current admission and
# continuation contracts. The fixture controls the batch clock at link time.
MSET_REPLAY := build/mset-mk6-unit build/mset-mk6-db0-unit
$(MSET_UNITS) $(MSET_EMBED) $(MSET_REPLAY): tests/fixed_window.h
build/mset-mk6-db0-unit: $(filter-out %/src/cmd/xshard.o,$(DB0_TEST_OBJ)) $(CORE_TEST_OBJ)
build/mset-mk6-db0-unit: MSET_FLAGS := -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0
build/mset-mk6-unit: $(filter-out %/src/cmd/xshard.o,$(CORE_TEST_OBJ))
$(MSET_REPLAY): tests/mset_batch_unit.cc tests/multikey_batch_checks.inc tests/mset_batch.mk src/cmd/xshard.cc $(wildcard src/*/*.inc src/*/*.h)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(MSET_FLAGS) -DTOMO_MSET_EMBED -DTOMO_MSET_REPLAY -I. tests/mset_batch_unit.cc $(filter %.o,$^) -o $@ -Wl,--wrap=clock_gettime $(JELIBS) $(LDLIBS) -lm

.PHONY: mset-mk6-units
mset-mk6-units: $(MSET_REPLAY)
	@set -e; for unit in $^; do ./$$unit; ./$$unit armed; done
