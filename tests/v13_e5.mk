# Count actual record decodes in a test translation unit only. The positive
# XRANGE control must fire even when every readiness assertion passes.
E5_OBJ := $(filter-out $(BUILD_ROOT)/src/cmd/xshard.o $(BUILD_ROOT)/src/cmd/t_stream.o,$(CORE_TEST_OBJ))
E5_SRC := $(wildcard src/*/*.h src/*/*.inc) tests/v13_e5.mk
$(BUILD_ROOT)/e5/stream.o: src/cmd/t_stream.cc $(E5_SRC)
	@mkdir -p $(@D)
	sed -e '1i extern unsigned long e5_decodes;' -e '/RecordView\& out) {/a ++e5_decodes;' $< | $(CXX) $(CXXFLAGS) -g0 $(JEFLAGS) -Isrc/cmd -I. -x c++ -c -o $@ -

$(BUILD_ROOT)/e5/unit: tests/v13_e5_unit.cc src/cmd/xshard.cc $(E5_SRC) $(BUILD_ROOT)/e5/stream.o $(E5_OBJ)
	$(CXX) $(CXXFLAGS) -g0 $(JEFLAGS) -I. $< $(BUILD_ROOT)/e5/stream.o $(E5_OBJ) -o $@ -Wl,--wrap=memmove,--wrap=clock_gettime,--strip-debug $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-e5-unit
v13-e5-unit: $(BUILD_ROOT)/e5/unit
	$<

$(BUILD_ROOT)/e5/transfer: tests/v13_e5_transfer.cc tests/v13_c1p_unit.cc $(E5_SRC) $(CORE_TEST_OBJ)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -O0 -g0 $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) $(C1P_CLOCK) -o $@ -Wl,--strip-debug $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-e5-transfer
v13-e5-transfer: $(BUILD_ROOT)/e5/transfer
	$<
