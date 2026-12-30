# Wake: the two memory models over the product's ordering edges, then the real handoffs.
$(BUILD_ROOT)/v13-wake-unit: tests/v13_wake_unit.cc $(filter-out $(BUILD_ROOT)/src/cmd/xshard.o,$(CORE_TEST_OBJ)) $(wildcard src/*/*.h src/*/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter-out $(BUILD_ROOT)/src/cmd/xshard.o,$(CORE_TEST_OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-wake-unit
v13-wake-unit: $(BUILD_ROOT)/v13-wake-unit
	python3 tests/v13_wake_litmus.py
	$<
