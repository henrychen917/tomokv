# make -j16 -f tests/slow_wait.mk slow-wait-units
include Makefile

SLOW_WAIT_UNITS := $(BUILD_ROOT)/slow-wait-unit $(BUILD_ROOT)/slow-wait-db0-unit
$(BUILD_ROOT)/slow-wait-db0-unit: private WAIT_FLAGS := -DTOMO_SINGLE_DATABASE=1 -Dtomo=$(DB0_NAMESPACE)
$(BUILD_ROOT)/slow-wait-db0-unit: $(DB0_TEST_OBJ)
ifeq ($(TOMO_STRICT_ENGINE_LINK)/$(TOMO_STRICT_ENGINE),1/)
SLOW_WAIT_STRICT := $(BUILD_ROOT)/slow-wait-strict-unit $(BUILD_ROOT)/slow-wait-strict-db0-unit
SLOW_WAIT_UNITS += $(SLOW_WAIT_STRICT)
$(SLOW_WAIT_STRICT): private WAIT_FLAGS := -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1
$(BUILD_ROOT)/slow-wait-strict-unit: private WAIT_FLAGS += -Dtomo=tomo_strict
$(BUILD_ROOT)/slow-wait-strict-db0-unit: private WAIT_FLAGS += -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_strict_db0
$(SLOW_WAIT_STRICT): $(filter-out %/src/main.o,$(STRICT_ENGINE_OBJ))
endif
$(SLOW_WAIT_UNITS): tests/slow_wait_unit.cc tests/slow_wait.mk $(CORE_TEST_OBJ) $(wildcard src/*/*.h)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(WAIT_FLAGS) -I. tests/slow_wait_unit.cc $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: slow-wait-units
slow-wait-units: $(SLOW_WAIT_UNITS)
	@set -e; for unit in $^; do "$$unit"; done
