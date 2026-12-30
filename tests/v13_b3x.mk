.PHONY: v13-b3x
v13-b3x: $(BUILD_ROOT)/v13-b3x
	@ulimit -c 0; $<
$(BUILD_ROOT)/v13-b3x: tests/v13_b3x_unit.cc $(wildcard src/core/*.h src/core/*wb*.inc src/net/*.h src/net/*.inc)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -UNDEBUG -I. $< -o $@ $(LDLIBS)
