# Wire tests use the shipping dispatch registry, owner handlers and blocking parser.
.PHONY: v13-wire-unit
v13-wire-unit: $(BUILD_ROOT)/v13-wire-unit
	$<

$(BUILD_ROOT)/v13-wire-unit: tests/v13_wire_unit.cc tests/v13_local_fixture.h tests/v13_wire.mk $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

# Use the same fully instrumented implementation objects as the Children unit.
build/v13-wire-asan: tests/v13_wire_unit.cc tests/v13_local_fixture.h $(MDBQSBR_ASAN_OBJ)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=address,undefined $< $(MDBQSBR_ASAN_OBJ) -o $@ $(LDLIBS) -lm

build/v13-wire-tsan: tests/v13_wire_unit.cc tests/v13_local_fixture.h $(MDBQSBR_TSAN_OBJ)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=thread $< $(MDBQSBR_TSAN_OBJ) -o $@ $(LDLIBS) -lm
