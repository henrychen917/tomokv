# Serverless MSET admission and policy-2 grouping, linked to the four release images.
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

.PHONY: mset-batch-units
mset-batch-units: $(MSET_UNITS)
	@set -e; for unit in $^; do ./$$unit; done
