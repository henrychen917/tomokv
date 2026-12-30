# One task per worker: one hand-driven IO loop with eight owners, then a live server (PORT, CORES).
V13_UNITS_OBJ := $(filter-out $(BUILD_ROOT)/src/cmd/xshard.o $(BUILD_ROOT)/src/cmd/multidb.o,$(CORE_TEST_OBJ))
$(BUILD_ROOT)/v13-units-unit: tests/v13_units_unit.cc tests/v13_loop.h tests/v13_loop.inc tests/core_concurrency_unit.cc $(V13_UNITS_OBJ) $(wildcard src/*/*.h src/*/*.inc) Makefile
	$(CXX) $(filter-out -O2 -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -I. $< $(V13_UNITS_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-units-unit v13-units-live
v13-units-unit: $(BUILD_ROOT)/v13-units-unit
	$(BUILD_ROOT)/v13-units-unit
v13-units-live: $(BIN)
	python3 tests/units_live.py --binary $(BIN) --port $(PORT) --cores $(CORES) --output $(BUILD_ROOT)/v13-units-live
