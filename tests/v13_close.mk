# Close: one hand-driven IO loop, the strict engine's lean reader, then a live server (PORT, CORES).
$(BUILD_ROOT)/v13-close-unit: tests/v13_close_unit.cc tests/v13_loop.h tests/v13_loop.inc tests/core_concurrency_unit.cc $(filter-out $(BUILD_ROOT)/src/cmd/xshard.o,$(CORE_TEST_OBJ)) $(wildcard src/*/*.h src/*/*.inc) Makefile
	$(CXX) $(filter-out -O2 -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -I. $< $(filter-out $(BUILD_ROOT)/src/cmd/xshard.o,$(CORE_TEST_OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
# As in the product, the default objects come first: they own the Lua VM both engines use.
V13_CLOSE_STRICT_OBJ := $(CORE_TEST_OBJ) $(filter-out %/src/main.o,$(STRICT_ENGINE_SRC:%.cc=$(STRICT_ENGINE_ROOT)/%.o))
$(BUILD_ROOT)/v13-close-strict-unit: tests/v13_close_strict_unit.cc tests/core_concurrency_unit.cc $(V13_CLOSE_STRICT_OBJ) Makefile
	$(CXX) $(filter-out -O2 -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1 -Dtomo=tomo_strict -I. $< $(V13_CLOSE_STRICT_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-close-unit v13-close-live
v13-close-unit: $(BUILD_ROOT)/v13-close-unit $(BUILD_ROOT)/v13-close-strict-unit
	$(BUILD_ROOT)/v13-close-unit
	$(BUILD_ROOT)/v13-close-strict-unit
	$(BUILD_ROOT)/v13-close-strict-unit lost
v13-close-live: $(BIN)
	python3 tests/v13_close_live.py --binary $(BIN) --port $(PORT) --cores $(CORES) --output $(BUILD_ROOT)/v13-close-live
