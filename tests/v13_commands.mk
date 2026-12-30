# Both drivers include xshard.cc so they can step through real owner phases.
V13_COMMANDS_OBJ := $(filter-out $(BUILD_ROOT)/src/cmd/xshard.o,$(CORE_TEST_OBJ))
$(BUILD_ROOT)/tests/v13_commands_unit.o $(BUILD_ROOT)/tests/v13_commands_exec.o: src/cmd/xshard.cc

.PHONY: v13-commands-unit
v13-commands-unit: $(BUILD_ROOT)/v13-commands-unit
	$<
$(BUILD_ROOT)/tests/v13_commands_unit.o: tests/v13_local_fixture.h
$(BUILD_ROOT)/v13-commands-unit: $(BUILD_ROOT)/tests/v13_commands_unit.o $(V13_COMMANDS_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-commands-exec
v13-commands-exec: $(BUILD_ROOT)/v13-commands-exec
	$<
$(BUILD_ROOT)/tests/v13_commands_exec.o: tests/atomic_survivors_unit.cc $(wildcard tests/*_checks.inc)
$(BUILD_ROOT)/v13-commands-exec: $(BUILD_ROOT)/tests/v13_commands_exec.o $(V13_COMMANDS_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm
