# Boundary: one hand-driven IO loop, then a live server (PORT, CORES).
V13_BOUNDARY_OBJ := $(filter-out $(BUILD_ROOT)/src/cmd/xshard.o $(BUILD_ROOT)/src/cmd/multidb.o,$(CORE_TEST_OBJ))
$(BUILD_ROOT)/v13-boundary-unit: tests/v13_boundary_unit.cc tests/v13_loop.h tests/v13_loop.inc tests/core_concurrency_unit.cc $(V13_BOUNDARY_OBJ) $(wildcard src/*/*.h src/*/*.inc) Makefile
	$(CXX) $(filter-out -O2 -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -I. $< $(V13_BOUNDARY_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-boundary-unit v13-boundary-live
v13-boundary-unit: $(BUILD_ROOT)/v13-boundary-unit
	$<
v13-boundary-live: $(BIN)
	python3 tests/v13_boundary_live.py --binary $(BIN) --port $(PORT) --cores $(CORES) --output $(BUILD_ROOT)/v13-boundary-live
